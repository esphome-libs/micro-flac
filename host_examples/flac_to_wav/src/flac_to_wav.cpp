// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "file_io.h"
#include "little_endian.h"
#include "md5.h"
#include "micro_flac/flac_decoder.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace micro_flac;

// Named constants to avoid magic numbers
namespace {
constexpr uint16_t BIT_DEPTH_24 = 24;
constexpr uint16_t BIT_DEPTH_32 = 32;
constexpr uint16_t WAVE_FORMAT_EXTENSIBLE = 0xFFFE;
constexpr uint16_t WAV_EXTENSIBLE_CB_SIZE = 22;
constexpr uint32_t PROGRESS_UPDATE_INTERVAL_SECONDS = 10;
constexpr uint64_t PERCENTAGE_MULTIPLIER = 100;
// Fixed RIFF bytes preceding the PCM data, excluding the variable fmt chunk body:
// "WAVE"(4) + "fmt "+size(8) + "data"+size(8).
constexpr uint32_t WAV_RIFF_FIXED_OVERHEAD = 20;
constexpr uint32_t WAV_FMT_PCM_SIZE = 16;
constexpr uint32_t WAV_FMT_EXTENSIBLE_SIZE = 40;
// "RIFF"+size(8), then the fixed overhead and the largest fmt chunk body
constexpr size_t WAV_MAX_HEADER_BYTES = 8 + WAV_RIFF_FIXED_OVERHEAD + WAV_FMT_EXTENSIBLE_SIZE;
// Largest --output-frames: FLAC's maximum block size, so a bigger buffer never helps. It also
// bounds the output buffer's allocation (65535 frames * 8 channels * 4 bytes is about 2 MB).
constexpr size_t MAX_OUTPUT_FRAMES = 65535;
// Largest --streaming chunk size (1 GiB)
constexpr size_t MAX_STREAMING_CHUNK_SIZE = size_t{1} << 30;
// Largest --sync-search-limit (1 GiB)
constexpr size_t MAX_SYNC_SEARCH_LIMIT = size_t{1} << 30;
constexpr int DECIMAL_BASE = 10;
}  // namespace

// Parses a decimal count in [1, max_value], or [0, max_value] with allow_zero. Rejects a sign,
// leading whitespace, trailing characters and overflow: strtoull() would otherwise turn "-1"
// into its maximum value.
static bool parse_count(const char* text, size_t max_value, size_t& value,
                        bool allow_zero = false) {
    if (text[0] < '0' || text[0] > '9') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, DECIMAL_BASE);
    if (errno == ERANGE || *end != '\0' || (parsed == 0 && !allow_zero) || parsed > max_value) {
        return false;
    }
    value = static_cast<size_t>(parsed);
    return true;
}

// Pack samples for MD5 computation according to FLAC spec
// Samples should be sign-extended to the next whole byte in little-endian order
static void pack_samples_for_md5(const uint8_t* padded_samples, uint8_t* packed_output,
                                 uint32_t num_samples, uint32_t bits_per_sample) {
    uint32_t bytes_per_padded_sample = (bits_per_sample + 7) / 8;
    uint32_t shift_amount = (bits_per_sample % 8 != 0) ? (8 - (bits_per_sample % 8)) : 0;

    // For byte-aligned samples, no repacking needed
    if (shift_amount == 0) {
        std::memcpy(packed_output, padded_samples,
                    static_cast<size_t>(num_samples) * bytes_per_padded_sample);
        return;
    }

    // For non-byte-aligned samples, unshift and sign-extend
    for (uint32_t i = 0; i < num_samples; i++) {
        const uint8_t* sample_ptr =
            padded_samples + (static_cast<size_t>(i) * bytes_per_padded_sample);
        uint8_t* output_ptr = packed_output + (static_cast<size_t>(i) * bytes_per_padded_sample);

        // Read the padded sample (LSB-padded by decoder). Assemble, shift, and
        // sign-extend entirely in uint32_t: a signed left-shift into the sign bit
        // (e.g. byte 3 << 24 for 25-31 bps) would be undefined behavior.
        uint32_t sample = 0;
        for (uint32_t byte = 0; byte < bytes_per_padded_sample; byte++) {
            sample |= static_cast<uint32_t>(sample_ptr[byte]) << (byte * 8);
        }

        // Right-shift to remove padding.
        sample >>= shift_amount;

        // Sign-extend to fill the container.
        uint32_t sign_bit = 1U << (bits_per_sample - 1);
        if (sample & sign_bit) {
            // Negative number - set every bit above the sample width.
            uint32_t value_mask =
                (bits_per_sample >= 32) ? UINT32_MAX : ((1U << bits_per_sample) - 1U);
            sample |= ~value_mask;
        }

        for (uint32_t byte = 0; byte < bytes_per_padded_sample; byte++) {
            output_ptr[byte] = static_cast<uint8_t>((sample >> (byte * 8)) & 0xFF);
        }
    }
}

// WAV/RIFF stores every chunk size in a 32-bit field, so a .wav cannot exceed
// ~4 GiB. Largest whole-frame PCM data size (bytes) whose value, and the
// resulting RIFF size (data + non_data_bytes), both fit those 32-bit fields.
static uint32_t wav_max_data_bytes(uint32_t num_channels, uint32_t bytes_per_sample,
                                   uint32_t non_data_bytes) {
    const uint64_t frame_bytes = static_cast<uint64_t>(num_channels) * bytes_per_sample;
    if (frame_bytes == 0) {
        return 0;
    }
    // One byte is reserved for the pad an odd-length data chunk needs (see riff_pad())
    const uint64_t max_data = UINT32_MAX - non_data_bytes - 1;
    return static_cast<uint32_t>((max_data / frame_bytes) * frame_bytes);  // whole frames only
}

// RIFF pads every chunk to an even length. The pad byte follows the data but is
// not counted in the data chunk's size; the RIFF size covers it.
static uint32_t riff_pad(uint64_t data_size) {
    return static_cast<uint32_t>(data_size & 1U);
}

// Clamp a WAV data-chunk size to what the 32-bit size fields can hold. Silent:
// the truncation warning is emitted once, where PCM is actually dropped.
static uint32_t clamp_wav_data_size(uint64_t samples_per_channel, uint32_t num_channels,
                                    uint32_t bytes_per_sample, uint32_t non_data_bytes) {
    const uint64_t frame_bytes = static_cast<uint64_t>(num_channels) * bytes_per_sample;
    const uint64_t data_size = samples_per_channel * frame_bytes;
    const uint32_t max_data = wav_max_data_bytes(num_channels, bytes_per_sample, non_data_bytes);
    return (data_size <= max_data) ? static_cast<uint32_t>(data_size) : max_data;
}

// Writes the RIFF header, every field little-endian. Returns false if a write
// fails.
static bool write_wav_header(FILE* file, uint32_t sample_rate, uint16_t num_channels,
                             uint16_t bits_per_sample, uint64_t num_samples) {
    // Calculate container size (round up to byte boundary)
    uint16_t container_bits = static_cast<uint16_t>(((bits_per_sample + 7) / 8) * 8);
    uint32_t bytes_per_sample = container_bits / 8;

    // Use WAVE_FORMAT_EXTENSIBLE for high bit depths, more than two channels,
    // and any depth that doesn't fill its container: plain PCM has no
    // valid-bits field
    bool use_extensible = (bits_per_sample != container_bits) ||
                          (bits_per_sample >= BIT_DEPTH_24) || (num_channels > 2);

    const uint32_t fmt_size = use_extensible ? WAV_FMT_EXTENSIBLE_SIZE : WAV_FMT_PCM_SIZE;
    const uint32_t non_data_bytes = WAV_RIFF_FIXED_OVERHEAD + fmt_size;
    const uint32_t data_size =
        clamp_wav_data_size(num_samples, num_channels, bytes_per_sample, non_data_bytes);

    uint8_t header[WAV_MAX_HEADER_BYTES];
    size_t size = 0;
    const auto put_id = [&](const char* id) {
        std::memcpy(header + size, id, 4);
        size += 4;
    };
    const auto put_u16 = [&](uint16_t value) {
        store_le16(header + size, value);
        size += 2;
    };
    const auto put_u32 = [&](uint32_t value) {
        store_le32(header + size, value);
        size += 4;
    };

    // RIFF chunk: its size covers "WAVE" and every chunk after it
    put_id("RIFF");
    put_u32(non_data_bytes + data_size + riff_pad(data_size));
    put_id("WAVE");

    // fmt chunk
    put_id("fmt ");
    put_u32(fmt_size);
    put_u16(use_extensible ? WAVE_FORMAT_EXTENSIBLE : 1);  // 1: PCM
    put_u16(num_channels);
    put_u32(sample_rate);
    put_u32(sample_rate * num_channels * bytes_per_sample);           // Byte rate
    put_u16(static_cast<uint16_t>(num_channels * bytes_per_sample));  // Block align
    put_u16(use_extensible ? container_bits : bits_per_sample);

    if (use_extensible) {
        put_u16(WAV_EXTENSIBLE_CB_SIZE);
        put_u16(bits_per_sample);  // Valid bits in the container
        // Microsoft channel masks per FLAC spec channel assignments
        // 1: FC, 2: FL+FR, 3: FL+FR+FC, 4: FL+FR+BL+BR,
        // 5: FL+FR+FC+BL+BR, 6: FL+FR+FC+LFE+BL+BR,
        // 7: FL+FR+FC+LFE+BL+BR+BC, 8: FL+FR+FC+LFE+BL+BR+SL+SR
        static const uint32_t CHANNEL_MASKS[] = {
            0x4,    // 1ch: FC
            0x3,    // 2ch: FL | FR
            0x7,    // 3ch: FL | FR | FC
            0x33,   // 4ch: FL | FR | BL | BR
            0x37,   // 5ch: FL | FR | FC | BL | BR
            0x3F,   // 6ch: FL | FR | FC | LFE | BL | BR
            0x13F,  // 7ch: FL | FR | FC | LFE | BL | BR | BC
            0x63F,  // 8ch: FL | FR | FC | LFE | BL | BR | SL | SR
        };
        put_u32((num_channels >= 1 && num_channels <= 8) ? CHANNEL_MASKS[num_channels - 1] : 0);

        // GUID for PCM: {00000001-0000-0010-8000-00aa00389b71}
        static const uint8_t PCM_GUID[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                             0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
        std::memcpy(header + size, PCM_GUID, sizeof(PCM_GUID));
        size += sizeof(PCM_GUID);
    }

    // data chunk
    put_id("data");
    put_u32(data_size);

    return write_all(file, header, size);
}

struct Args {
    size_t streaming_chunk_size = 65536;
    size_t output_frames = 0;  // Output buffer size in interleaved frames; 0 = a whole block
    bool output_32bit = false;
    bool split_on_format_change = false;
    size_t sync_search_limit = 0;  // Bytes that may precede a headerless stream's first frame
    const char* input_file = nullptr;
    const char* output_file = nullptr;
};

// Returns true on success, false on error (error messages already printed)
static bool parse_args(int argc, const char* const argv[], Args& args) {
    int arg_idx = 1;
    while (arg_idx < argc) {
        const char* arg = argv[arg_idx];
        if (std::strcmp(arg, "--streaming") == 0) {
            if (arg_idx + 1 >= argc) {
                std::fprintf(stderr, "Error: --streaming requires a chunk_size argument\n");
                return false;
            }
            if (!parse_count(argv[arg_idx + 1], MAX_STREAMING_CHUNK_SIZE,
                             args.streaming_chunk_size)) {
                std::fprintf(stderr, "Error: invalid chunk_size '%s' (must be 1 to %zu)\n",
                             argv[arg_idx + 1], MAX_STREAMING_CHUNK_SIZE);
                return false;
            }
            arg_idx += 2;
        } else if (std::strcmp(arg, "--output-frames") == 0) {
            if (arg_idx + 1 >= argc) {
                std::fprintf(stderr, "Error: --output-frames requires a frame count argument\n");
                return false;
            }
            if (!parse_count(argv[arg_idx + 1], MAX_OUTPUT_FRAMES, args.output_frames)) {
                std::fprintf(stderr, "Error: invalid frame count '%s' (must be 1 to %zu)\n",
                             argv[arg_idx + 1], MAX_OUTPUT_FRAMES);
                return false;
            }
            arg_idx += 2;
        } else if (std::strcmp(arg, "--output-32bit") == 0) {
            args.output_32bit = true;
            arg_idx += 1;
        } else if (std::strcmp(arg, "--split-on-format-change") == 0) {
            args.split_on_format_change = true;
            arg_idx += 1;
        } else if (std::strcmp(arg, "--sync-search-limit") == 0) {
            if (arg_idx + 1 >= argc) {
                std::fprintf(stderr, "Error: --sync-search-limit requires a byte count argument\n");
                return false;
            }
            if (!parse_count(argv[arg_idx + 1], MAX_SYNC_SEARCH_LIMIT, args.sync_search_limit,
                             true)) {
                std::fprintf(stderr, "Error: invalid byte count '%s' (must be 0 to %zu)\n",
                             argv[arg_idx + 1], MAX_SYNC_SEARCH_LIMIT);
                return false;
            }
            arg_idx += 2;
        } else {
            break;
        }
    }

    if (argc - arg_idx != 2) {
        std::fprintf(stderr,
                     "Usage: %s [--streaming <chunk_size>] [--output-frames <n>] [--output-32bit] "
                     "[--split-on-format-change] [--sync-search-limit <bytes>] "
                     "<input.flac|.ogg|.oga> <output.wav>\n"
                     "\n"
                     "  --split-on-format-change  When the sample rate, channel count, or bit\n"
                     "                            depth changes mid-stream, start a new WAV file\n"
                     "                            (output.1.wav, output.2.wav, ...) instead of\n"
                     "                            stopping with an error\n"
                     "  --sync-search-limit       For a stream with no fLaC header, skip up to\n"
                     "                            this many bytes of other data before its\n"
                     "                            first frame (default: it must start with one)\n",
                     argv[0]);
        return false;
    }

    args.input_file = argv[arg_idx];
    args.output_file = argv[arg_idx + 1];
    return true;
}

// Output path of WAV segment `index`: the given path for the first, then "out.1.wav",
// "out.2.wav", ... (or "out.1" when the path has no extension)
static std::string segment_path(const char* output_file, size_t index) {
    std::string path(output_file);
    if (index == 0) {
        return path;
    }
    const std::string suffix = "." + std::to_string(index);
    const size_t dot = path.find_last_of('.');
    const size_t slash = path.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return path + suffix;
    }
    return path.insert(dot, suffix);
}

// Returns false if the file cannot be reopened or written
static bool update_wav_header(const char* output_file, long header_end_pos,
                              uint64_t samples_per_channel_decoded, uint32_t num_channels,
                              uint32_t bytes_per_sample) {
    FILE* f = std::fopen(output_file, "r+b");
    if (!f) {
        return false;
    }
    uint32_t non_data_bytes = static_cast<uint32_t>(header_end_pos) - 8;
    uint32_t data_size = clamp_wav_data_size(samples_per_channel_decoded, num_channels,
                                             bytes_per_sample, non_data_bytes);
    uint8_t file_size_le[4];
    uint8_t data_size_le[4];
    store_le32(file_size_le, non_data_bytes + data_size + riff_pad(data_size));
    store_le32(data_size_le, data_size);

    const bool written = std::fseek(f, 4, SEEK_SET) == 0 && write_all(f, file_size_le, 4) &&
                         std::fseek(f, header_end_pos - 4, SEEK_SET) == 0 &&
                         write_all(f, data_size_le, 4);
    return close_checked(f) && written;
}

static void verify_md5(MD5& md5_ctx, const uint8_t (&md5_sig)[16], bool md5_all_zero) {
    std::printf("\n=== MD5 Verification ===\n");
    if (md5_all_zero) {
        std::printf("Status: SKIPPED (no MD5 signature in file)\n");
        return;
    }

    auto computed_md5 = md5_ctx.finalize();

    bool md5_match = true;
    for (size_t i = 0; i < 16; i++) {
        if (computed_md5[i] != md5_sig[i]) {
            md5_match = false;
            break;
        }
    }

    std::printf("Expected MD5: ");
    for (unsigned char i : md5_sig) {
        std::printf("%02x", i);
    }
    std::printf("\n");

    std::printf("Computed MD5: ");
    for (size_t i = 0; i < 16; i++) {
        std::printf("%02x", computed_md5[i]);
    }
    std::printf("\n");

    if (md5_match) {
        std::printf("Result: PASS - MD5 signatures match!\n");
    } else {
        std::printf("Result: FAIL - MD5 signatures do NOT match!\n");
    }
}

int main(int argc, char* argv[]) {  // NOLINT(bugprone-exception-escape)
    Args args;
    if (!parse_args(argc, argv, args)) {
        return 1;
    }

    const char* input_file = args.input_file;
    const char* output_file = args.output_file;
    size_t streaming_chunk_size = args.streaming_chunk_size;
    size_t output_frames = args.output_frames;
    bool output_32bit = args.output_32bit;

    // Open input file
    FILE* flac_file = std::fopen(input_file, "rb");
    if (!flac_file) {
        std::fprintf(stderr, "Error: Could not open input file: %s\n", input_file);
        return 1;
    }
    if (is_same_file(output_file, input_file)) {
        std::fprintf(stderr, "Error: The output file is the input file: %s\n", output_file);
        std::fclose(flac_file);
        return 1;
    }

    FLACDecoder decoder;
    decoder.set_crc_check_enabled(true);
    decoder.set_sync_search_limit(args.sync_search_limit);
    decoder.set_format_change_enabled(true);  // Handled below (STREAM_INFO_CHANGED)

    // State for WAV output. A mid-stream format change (with --split-on-format-change)
    // closes the current WAV file and opens the next segment's.
    FILE* wav_file = nullptr;
    std::string wav_path;
    long header_end_pos = 0;
    uint32_t sample_rate = 0;
    uint32_t num_channels = 0;
    uint32_t bits_per_sample = 0;
    uint64_t total_samples = 0;
    uint32_t bytes_per_sample_out = 0;
    uint8_t md5_sig[16]{};

    // One entry per WAV file written
    struct Segment {
        std::string path;
        uint32_t sample_rate{0};
        uint32_t num_channels{0};
        uint32_t bits_per_sample{0};
        uint64_t samples_per_channel{0};
    };
    std::vector<Segment> segments;

    // WAV size cap: never write PCM past the 32-bit RIFF size limit (~4 GiB).
    uint32_t wav_frame_bytes_out = 0;
    uint32_t wav_data_byte_limit = 0;
    uint64_t wav_data_bytes_written = 0;
    bool wav_size_capped = false;

    std::vector<uint8_t> output_buffer;
    std::vector<int32_t> output_buffer_32;
    size_t output_buffer_size = 0;

    // MD5 verification state
    MD5 md5_ctx;
    bool md5_all_zero = true;
    std::vector<uint8_t> md5_scratch_buffer;  // Pre-allocated for MD5 packing

    // Decode state
    uint32_t frames_decoded = 0;
    uint64_t samples_per_channel_decoded = 0;  // Current segment
    uint64_t total_samples_per_channel_decoded = 0;

    // Adopt the decoder's current format: size the output buffers and open the next
    // segment's WAV file. Returns false (error already printed) on failure.
    auto open_segment = [&]() -> bool {
        const FLACStreamInfo& stream_info = decoder.get_stream_info();
        sample_rate = stream_info.sample_rate();
        num_channels = stream_info.num_channels();
        bits_per_sample = stream_info.bits_per_sample();
        // STREAMINFO's total covers the whole stream, so it sizes only the first segment's header
        // (close_segment() fixes it if a change cuts the segment short); later ones are unknown
        total_samples = segments.empty() ? stream_info.total_samples_per_channel() : 0;

        size_t output_samples = decoder.get_output_buffer_size_samples();
        if (output_frames > 0) {
            // A buffer smaller (or larger) than a block: decode() outputs whole
            // interleaved frames and drains the rest on later calls
            output_samples = output_frames * num_channels;
        }
        if (output_32bit) {
            bytes_per_sample_out = 4;
            output_buffer_32.resize(output_samples);
            output_buffer_size = output_samples;
            output_buffer.resize(output_samples * 4);  // Little-endian WAV bytes
        } else {
            bytes_per_sample_out = stream_info.bytes_per_sample();
            output_buffer_size = output_samples * bytes_per_sample_out;
            output_buffer.resize(output_buffer_size);
        }

        // Pre-allocate MD5 scratch buffer for reuse across frames
        md5_scratch_buffer.resize(output_samples * bytes_per_sample_out);

        wav_path = segment_path(output_file, segments.size());
        if (is_same_file(wav_path.c_str(), input_file)) {
            std::fprintf(stderr, "Error: The output file is the input file: %s\n",
                         wav_path.c_str());
            return false;
        }
        wav_file = std::fopen(wav_path.c_str(), "wb");
        if (!wav_file) {
            std::fprintf(stderr, "Error: Could not create output file: %s\n", wav_path.c_str());
            return false;
        }
        uint16_t wav_bps = output_32bit ? BIT_DEPTH_32 : static_cast<uint16_t>(bits_per_sample);
        if (!write_wav_header(wav_file, sample_rate, static_cast<uint16_t>(num_channels), wav_bps,
                              total_samples)) {
            std::fprintf(stderr, "Error: Could not write output file: %s\n", wav_path.c_str());
            std::fclose(wav_file);
            wav_file = nullptr;
            return false;
        }
        header_end_pos = std::ftell(wav_file);
        wav_frame_bytes_out = num_channels * bytes_per_sample_out;
        wav_data_byte_limit = wav_max_data_bytes(num_channels, bytes_per_sample_out,
                                                 static_cast<uint32_t>(header_end_pos) - 8);
        wav_data_bytes_written = 0;
        wav_size_capped = false;
        samples_per_channel_decoded = 0;
        segments.push_back({wav_path, sample_rate, num_channels, bits_per_sample, 0});
        return true;
    };

    // Close the current WAV file, fixing its header if total_samples was unknown (0) or
    // incorrect. Returns false (error already printed) on failure.
    auto close_segment = [&]() -> bool {
        if (!wav_file) {
            return true;
        }
        // An odd-length data chunk ends with a pad byte, which the header's RIFF size counts
        static const uint8_t PAD_BYTE = 0;
        const bool pad_ok =
            riff_pad(wav_data_bytes_written) == 0 || write_all(wav_file, &PAD_BYTE, 1);
        bool wav_ok = close_checked(wav_file) && pad_ok;
        wav_file = nullptr;
        if (wav_ok && samples_per_channel_decoded != total_samples &&
            samples_per_channel_decoded > 0) {
            wav_ok =
                update_wav_header(wav_path.c_str(), header_end_pos, samples_per_channel_decoded,
                                  num_channels, bytes_per_sample_out);
        }
        if (!wav_ok) {
            std::fprintf(stderr, "Error: Could not write output file: %s\n", wav_path.c_str());
            return false;
        }
        segments.back().samples_per_channel = samples_per_channel_decoded;
        return true;
    };

    // Helper lambda to process decoded samples (MD5 update + WAV write).
    // Returns false if the WAV write fails.
    auto process_decoded_samples = [&](size_t num_samples) -> bool {
        uint32_t num_samples_u32 = static_cast<uint32_t>(num_samples);
        uint32_t bytes_to_write = num_samples_u32 * bytes_per_sample_out;

        if (!md5_all_zero) {
            if (output_32bit) {
                // 32-bit mode: right-shift samples back to native bit depth for MD5
                uint32_t native_bytes_per_sample = (bits_per_sample + 7) / 8;
                uint32_t md5_size = num_samples_u32 * native_bytes_per_sample;
                uint32_t shift = BIT_DEPTH_32 - bits_per_sample;

                for (uint32_t i = 0; i < num_samples_u32; i++) {
                    int32_t sample = output_buffer_32[i] >> shift;

                    // Pack to native byte width in little-endian
                    // For 8-bit: the right-shifted value is already signed (-128..127),
                    // which matches the FLAC MD5 spec when cast to uint8_t
                    for (uint32_t b = 0; b < native_bytes_per_sample; b++) {
                        md5_scratch_buffer[i * native_bytes_per_sample + b] =
                            static_cast<uint8_t>((sample >> (b * 8)) & 0xFF);
                    }
                }
                md5_ctx.update(md5_scratch_buffer.data(), md5_size);
            } else {
                pack_samples_for_md5(output_buffer.data(), md5_scratch_buffer.data(),
                                     num_samples_u32, bits_per_sample);
                md5_ctx.update(md5_scratch_buffer.data(), bytes_to_write);
            }
        }

        if (wav_file) {
            // WAV/RIFF size fields are 32-bit, so never write PCM past ~4 GiB.
            // Decoding continues past this point so the MD5 still covers the whole
            // stream; only the .wav is truncated.
            uint32_t writable = bytes_to_write;
            if (wav_data_bytes_written + writable > wav_data_byte_limit) {
                writable = static_cast<uint32_t>(wav_data_byte_limit - wav_data_bytes_written);
                if (!wav_size_capped) {
                    wav_size_capped = true;
                    std::fprintf(
                        stderr,
                        "Warning: decoded audio exceeds the ~4 GiB WAV/RIFF limit; the "
                        ".wav is truncated to %llu bytes (%llu samples/channel). The full "
                        "stream is still decoded, so the MD5 check covers all of it.\n",
                        static_cast<unsigned long long>(wav_data_byte_limit),
                        static_cast<unsigned long long>(wav_data_byte_limit / wav_frame_bytes_out));
                }
            }
            if (writable > 0) {
                if (output_32bit) {
                    // The int32_t* overload's samples are in the host's byte
                    // order; RIFF's are little-endian
                    for (uint32_t i = 0; i < writable / 4; i++) {
                        store_le32(&output_buffer[static_cast<size_t>(i) * 4],
                                   static_cast<uint32_t>(output_buffer_32[i]));
                    }
                } else if (bytes_per_sample_out == 1) {
                    // 1-byte WAV PCM is unsigned (RIFF's one exception), whatever
                    // its valid bit count, so 4-7 bit streams need the bias too
                    for (uint32_t i = 0; i < writable; i++) {
                        output_buffer[i] =
                            static_cast<uint8_t>(static_cast<int8_t>(output_buffer[i]) + 128);
                    }
                }
                if (!write_all(wav_file, output_buffer.data(), writable)) {
                    return false;
                }
            }
            wav_data_bytes_written += writable;
        }

        uint32_t samples_this_frame = (num_channels > 0) ? (num_samples_u32 / num_channels) : 0;
        samples_per_channel_decoded += samples_this_frame;
        total_samples_per_channel_decoded += samples_this_frame;
        if (decoder.get_pending_samples() == 0) {
            frames_decoded++;  // A small output buffer takes a frame across several calls
        }

        const uint64_t progress_interval =
            static_cast<uint64_t>(sample_rate) * PROGRESS_UPDATE_INTERVAL_SECONDS;
        if (total_samples > 0 && samples_per_channel_decoded % progress_interval == 0) {
            std::printf("  Decoded %llu / %llu samples per channel (%llu%%)\n",
                        static_cast<unsigned long long>(samples_per_channel_decoded),
                        static_cast<unsigned long long>(total_samples),
                        static_cast<unsigned long long>(samples_per_channel_decoded *
                                                        PERCENTAGE_MULTIPLIER / total_samples));
        }
        return true;
    };

    // One decode() call into the output buffer for the current format
    // Once the chunk is used up, input_len is 0 and input may be null: the call only drains
    // output still pending from the last decoded frame.
    auto decode_into_output = [&](const uint8_t* input, size_t input_len, size_t& consumed,
                                  size_t& samples) {
        if (output_32bit) {
            return decoder.decode(input, input_len, output_buffer_32.data(), output_buffer_size,
                                  consumed, samples);
        }
        return decoder.decode(input, input_len, output_buffer.data(), output_buffer_size, consumed,
                              samples);
    };

    // What the decode loop does after handling one decode() result
    enum class Step : uint8_t { CONTINUE, NEED_DATA, DONE, FAIL };

    auto handle_result = [&](FLACDecoderResult result, size_t samples) -> Step {
        switch (result) {
            case FLAC_DECODER_HEADER_READY: {
                // Header is complete: get stream info and set up output
                const FLACStreamInfo& stream_info = decoder.get_stream_info();
                std::printf("FLAC file info:\n");
                std::printf("  Sample rate: %u Hz\n", stream_info.sample_rate());
                std::printf("  Channels: %u\n", stream_info.num_channels());
                std::printf("  Bits per sample: %u\n", stream_info.bits_per_sample());
                std::printf(
                    "  Total samples: %llu\n",
                    static_cast<unsigned long long>(stream_info.total_samples_per_channel()));
                std::printf("  Max block size: %u\n", stream_info.max_block_size());

                std::memcpy(md5_sig, stream_info.md5_signature(), 16);
                std::printf("  MD5 signature: ");
                for (unsigned char i : md5_sig) {
                    std::printf("%02x", i);
                }
                std::printf("\n");

                const auto& metadata = decoder.get_metadata_blocks();
                std::printf("  Metadata blocks: %zu\n", metadata.size());
                for (const auto& block : metadata) {
                    std::printf("    - Type %u, size: %u bytes\n", block.type, block.length);
                }

                md5_all_zero = true;
                for (unsigned char i : md5_sig) {
                    if (i != 0) {
                        md5_all_zero = false;
                        break;
                    }
                }

                return open_segment() ? Step::CONTINUE : Step::FAIL;
            }
            case FLAC_DECODER_STREAM_INFO_CHANGED: {
                // The decoder holds the new-format frame as pending output; the loop keeps
                // calling while samples are pending, so the next calls write it out
                const FLACStreamInfo& info = decoder.get_stream_info();
                if (total_samples_per_channel_decoded == 0) {
                    // Before any audio: STREAMINFO's format was wrong. Rewrite the one WAV
                    // file in the frames' format; the MD5 still covers the whole stream.
                    std::fprintf(stderr,
                                 "Warning: STREAMINFO says %u Hz, %u channels, %u-bit, but the "
                                 "frames are %u Hz, %u channels, %u-bit; using the frames' "
                                 "format\n",
                                 sample_rate, num_channels, bits_per_sample, info.sample_rate(),
                                 info.num_channels(), info.bits_per_sample());
                    if (!close_segment()) {
                        return Step::FAIL;
                    }
                    segments.pop_back();
                    return open_segment() ? Step::CONTINUE : Step::FAIL;
                }
                if (!args.split_on_format_change) {
                    std::fprintf(stderr,
                                 "Error: stream format changed after frame %u: "
                                 "%u Hz, %u channels, %u-bit -> %u Hz, %u channels, %u-bit\n"
                                 "  Pass --split-on-format-change to write each format to its "
                                 "own WAV file\n",
                                 frames_decoded, sample_rate, num_channels, bits_per_sample,
                                 info.sample_rate(), info.num_channels(), info.bits_per_sample());
                    // Leave a valid WAV file of the audio before the change
                    close_segment();
                    return Step::FAIL;
                }
                std::printf("Stream format changed after frame %u: "
                            "%u Hz, %u channels, %u-bit -> %u Hz, %u channels, %u-bit\n",
                            frames_decoded, sample_rate, num_channels, bits_per_sample,
                            info.sample_rate(), info.num_channels(), info.bits_per_sample());
                if (!close_segment()) {
                    return Step::FAIL;
                }
                if (!open_segment()) {
                    return Step::FAIL;
                }
                std::printf("  Writing %s\n", wav_path.c_str());
                return Step::CONTINUE;
            }
            case FLAC_DECODER_SUCCESS:
                if (!process_decoded_samples(samples)) {
                    std::fprintf(stderr, "Error: Could not write output file: %s\n",
                                 wav_path.c_str());
                    return Step::FAIL;
                }
                return Step::CONTINUE;
            case FLAC_DECODER_NEED_MORE_DATA:
                return Step::NEED_DATA;
            case FLAC_DECODER_END_OF_STREAM:
                if (decoder.get_pending_samples() > 0) {
                    // The decoder outputs every pending sample before reporting the end
                    std::fprintf(stderr, "Error: END_OF_STREAM with %u samples pending\n",
                                 decoder.get_pending_samples());
                    return Step::FAIL;
                }
                return Step::DONE;
            default:
                std::fprintf(stderr, "Error: Failed to decode. Error code: %d\n",
                             static_cast<int>(result));
                std::fprintf(stderr, "  Frames decoded: %u\n", frames_decoded);
                return Step::FAIL;
        }
    };

    auto fail = [&]() {
        if (wav_file) {
            std::fclose(wav_file);
        }
        std::fclose(flac_file);
        return 1;
    };

    // Main decode loop using unified decode() API
    std::vector<uint8_t> chunk_buffer(streaming_chunk_size);
    bool done = false;

    std::printf("Decoding...\n");
    std::printf("  Chunk size: %zu bytes\n", streaming_chunk_size);
    if (output_frames > 0) {
        std::printf("  Output buffer: %zu frames\n", output_frames);
    }

    while (!done && !std::feof(flac_file)) {
        size_t chunk_len = std::fread(chunk_buffer.data(), 1, streaming_chunk_size, flac_file);
        if (chunk_len == 0) {
            break;
        }
        if (std::ferror(flac_file)) {
            std::fprintf(stderr, "Error: Failed to read input file\n");
            return fail();
        }

        // Keep calling while output is pending: a frame larger than the output buffer
        // is output across calls that consume no input, even after the last chunk.
        // Once the chunk is used up, those calls pass a null input (valid with length 0).
        size_t offset = 0;
        while (offset < chunk_len || decoder.get_pending_samples() > 0) {
            size_t consumed = 0;
            size_t samples = 0;
            const uint8_t* input = (offset < chunk_len) ? chunk_buffer.data() + offset : nullptr;
            FLACDecoderResult result =
                decode_into_output(input, chunk_len - offset, consumed, samples);
            offset += consumed;

            Step step = handle_result(result, samples);
            if (step == Step::FAIL) {
                return fail();
            }
            if (step == Step::DONE) {
                done = true;
                if (offset < chunk_len || std::fgetc(flac_file) != EOF) {
                    std::fprintf(stderr,
                                 "Warning: the file goes on after the Ogg stream's last page; the "
                                 "rest was not decoded\n");
                }
                break;
            }
            if (step == Step::NEED_DATA) {
                break;  // The decoder consumed the rest of the chunk
            }
        }
    }

    std::printf(done ? "Reached end of stream.\n" : "Reached end of file.\n");

    if (segments.empty()) {
        // No HEADER_READY: a truncated header, or with no fLaC header, no frame found before
        // the input ended (within --sync-search-limit, the decoder waits for more input)
        std::fprintf(stderr, "Error: The input ended before a FLAC stream was found\n");
        return fail();
    }

    std::fclose(flac_file);

    if (!close_segment()) {
        return 1;
    }

    std::printf("Successfully converted to WAV!\n");
    std::printf("Frames decoded: %u\n", frames_decoded);
    std::printf("Samples per channel decoded: %llu\n",
                static_cast<unsigned long long>(total_samples_per_channel_decoded));
    if (segments.size() > 1) {
        // One line per WAV file, for scripts
        std::printf("Output files: %zu (the stream format changed mid-stream)\n", segments.size());
        for (size_t i = 0; i < segments.size(); i++) {
            const Segment& seg = segments[i];
            std::printf("Segment %zu: %u Hz, %u channels, %u-bit, %llu samples per channel: %s\n",
                        i, seg.sample_rate, seg.num_channels, seg.bits_per_sample,
                        static_cast<unsigned long long>(seg.samples_per_channel), seg.path.c_str());
        }
    } else {
        std::printf("Output file: %s\n", output_file);
    }

    // The MD5 covers the whole stream: each frame's samples at that frame's own channel count
    // and bit depth, so it is accumulated straight through any format changes
    verify_md5(md5_ctx, md5_sig, md5_all_zero);

    return 0;
}
