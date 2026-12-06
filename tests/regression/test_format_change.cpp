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

// Regression tests for mid-stream format changes (FLAC_DECODER_STREAM_INFO_CHANGED).
//
// Builds synthetic native FLAC streams of constant-subframe frames whose sample rate,
// channel count, and bit depth change between frames, so every byte offset and sample
// value is known exactly, then checks the decoder's contract at each input chunk size,
// with a whole-block output buffer and with buffers of 1 and 5 interleaved frames, through
// both the uint8_t* and int32_t* overloads:
//
//   1. Each change returns STREAM_INFO_CHANGED once, with no samples, bytes_consumed
//      ending exactly at the end of the changed frame, and get_stream_info() reporting
//      the new format with total samples and MD5 cleared.
//   2. The whole new-format frame is then pending (get_pending_samples()), and the next
//      calls output it without consuming input, across several calls when the output
//      buffer is smaller than the frame. An old buffer that can't hold one interleaved
//      frame of the new format returns OUTPUT_TOO_SMALL and keeps the frame pending.
//   3. A change in the stream's last frame is output by calls with no input left.
//   4. A changed-format frame that fails its CRC changes nothing; the next frame in
//      that format reports the change.
//   5. A change at the first frame corrects a wrong STREAMINFO and keeps its total
//      sample count and MD5.
//   6. reset() drops a held frame.
//   7. With CRC checking off, a header whose format fields are corrupt (CRC-8 mismatch)
//      is rejected instead of changing the format.
//   8. Header fields coded as "see STREAMINFO" keep meaning the STREAMINFO block's rate
//      and depth after a change, so returning to them through code 0 is a change too.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "crc.h"
#include "micro_flac/flac_decoder.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using micro_flac::calculate_crc8;
using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;
using micro_flac::FLACStreamInfo;
using micro_flac::update_crc16;

namespace {

int g_failures = 0;

#define EXPECT(cond, ...)                                    \
    do {                                                     \
        if (!(cond)) {                                       \
            std::printf("FAIL %s:%d: ", __func__, __LINE__); \
            std::printf(__VA_ARGS__);                        \
            std::printf("\n");                               \
            ++g_failures;                                    \
        }                                                    \
    } while (0)

constexpr uint32_t BLOCK_SIZE = 192;  // Block size code 1
constexpr uint8_t STREAMINFO_MD5_BYTE = 0xA5;
constexpr uint64_t STREAMINFO_TOTAL_SAMPLES = 1000;

struct Format {
    uint32_t sample_rate;
    uint32_t channels;         // 1 or 2 (independent)
    uint32_t bits_per_sample;  // 8, 16, or 24: whole bytes, so frames need no padding

    bool operator==(const Format& other) const {
        return sample_rate == other.sample_rate && channels == other.channels &&
               bits_per_sample == other.bits_per_sample;
    }
    bool operator!=(const Format& other) const {
        return !(*this == other);
    }
};

constexpr Format MONO_16_44K{44100, 1, 16};
constexpr Format STEREO_16_44K{44100, 2, 16};
constexpr Format MONO_8_48K{48000, 1, 8};
constexpr Format MONO_24_32K{32000, 1, 24};
constexpr Format STEREO_24_44K{44100, 2, 24};

uint8_t sample_rate_code(uint32_t rate) {
    switch (rate) {
        case 32000:
            return 8;
        case 44100:
            return 9;
        case 48000:
            return 10;
        default:
            return 0;
    }
}

uint8_t bits_per_sample_code(uint32_t bps) {
    switch (bps) {
        case 8:
            return 1;
        case 16:
            return 4;
        case 24:
            return 6;
        default:
            return 0;
    }
}

void append_be(std::vector<uint8_t>& out, uint64_t value, size_t num_bytes) {
    for (size_t i = 0; i < num_bytes; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * (num_bytes - 1 - i))));
    }
}

// The constant value of channel `ch` in frame `index`, scaled to fit the bit depth
int32_t frame_value(size_t index, uint32_t ch, uint32_t bps) {
    const int32_t value = static_cast<int32_t>(index * 10 + ch + 1);
    return (bps == 8) ? value : value * 100;
}

struct SyntheticStream {
    std::vector<uint8_t> bytes;
    std::vector<Format> formats;        // Per frame
    std::vector<size_t> frame_ends;     // Byte offset just past each frame
    std::vector<size_t> frame_payload;  // Offset of each frame's first subframe value byte
};

// Header fields a frame codes as "see STREAMINFO" (code 0) instead of explicitly
constexpr uint8_t RATE_FROM_STREAMINFO = 1;
constexpr uint8_t DEPTH_FROM_STREAMINFO = 2;

// `format` is the frame's effective format; with code-0 fields it must be STREAMINFO's
void append_frame(SyntheticStream& stream, const Format& format, uint8_t code0_fields = 0) {
    const size_t index = stream.formats.size();
    const uint8_t rate_code =
        (code0_fields & RATE_FROM_STREAMINFO) ? 0 : sample_rate_code(format.sample_rate);
    const uint8_t depth_code =
        (code0_fields & DEPTH_FROM_STREAMINFO) ? 0 : bits_per_sample_code(format.bits_per_sample);
    std::vector<uint8_t> frame;
    frame.push_back(0xFF);
    frame.push_back(0xF8);  // sync + fixed block size strategy
    frame.push_back(static_cast<uint8_t>((1 << 4) | rate_code));
    frame.push_back(static_cast<uint8_t>(((format.channels - 1) << 4) | (depth_code << 1)));
    frame.push_back(static_cast<uint8_t>(index));  // frame number (< 0x80)
    frame.push_back(calculate_crc8(frame.data(), frame.size()));

    const size_t payload = stream.bytes.size() + frame.size() + 1;
    for (uint32_t ch = 0; ch < format.channels; ++ch) {
        frame.push_back(0x00);  // Constant subframe, no wasted bits
        const int32_t value = frame_value(index, ch, format.bits_per_sample);
        append_be(frame, static_cast<uint32_t>(value), format.bits_per_sample / 8);
    }
    append_be(frame, update_crc16(0, frame.data(), frame.size()), 2);

    stream.bytes.insert(stream.bytes.end(), frame.begin(), frame.end());
    stream.formats.push_back(format);
    stream.frame_ends.push_back(stream.bytes.size());
    stream.frame_payload.push_back(payload);
}

SyntheticStream build_stream(const Format& streaminfo_format, const std::vector<Format>& frames,
                             const std::vector<uint8_t>& code0_fields = {}) {
    SyntheticStream stream;
    std::vector<uint8_t>& out = stream.bytes;
    out.insert(out.end(), {'f', 'L', 'a', 'C'});
    out.push_back(0x80);  // last metadata block | STREAMINFO
    append_be(out, 34, 3);
    append_be(out, BLOCK_SIZE, 2);  // min block size
    append_be(out, BLOCK_SIZE, 2);  // max block size
    append_be(out, 0, 6);           // min/max frame size unknown
    // sample_rate(20) | channels-1(3) | bps-1(5) | total_samples(36)
    const uint64_t packed = (static_cast<uint64_t>(streaminfo_format.sample_rate) << 44) |
                            (static_cast<uint64_t>(streaminfo_format.channels - 1) << 41) |
                            (static_cast<uint64_t>(streaminfo_format.bits_per_sample - 1) << 36) |
                            STREAMINFO_TOTAL_SAMPLES;
    append_be(out, packed, 8);
    for (size_t i = 0; i < 16; ++i) {
        out.push_back(STREAMINFO_MD5_BYTE);
    }
    for (const Format& format : frames) {
        const size_t i = stream.formats.size();
        append_frame(stream, format, i < code0_fields.size() ? code0_fields[i] : 0);
    }
    return stream;
}

bool md5_is(const FLACStreamInfo& info, uint8_t byte) {
    for (size_t i = 0; i < 16; ++i) {
        if (info.md5_signature()[i] != byte) {
            return false;
        }
    }
    return true;
}

Format format_of(const FLACStreamInfo& info) {
    return Format{info.sample_rate(), info.num_channels(), info.bits_per_sample()};
}

// A decoded frame: its format and every sample, channel by channel
struct DecodedFrame {
    Format format{};
    std::vector<std::vector<int32_t>> channels;
};

// How a run sizes its output buffer: a whole block (0), or a fixed number of interleaved
// frames of the current format, which outputs each block across several calls
struct RunConfig {
    size_t chunk_size;
    uint32_t output_frames;
    bool output_32bit;  // The int32_t* decode() overload (left-justified samples)
};

struct DecodeRun {
    std::vector<DecodedFrame> frames;
    std::vector<FLACDecoderResult> errors;
    std::vector<size_t> change_positions;  // Stream position after each STREAM_INFO_CHANGED
    std::vector<Format> change_formats;
    size_t too_small_returns = 0;
    bool kept_totals_on_change = false;    // Some change kept STREAMINFO's total/MD5
    bool cleared_totals_on_change = true;  // Every mid-stream change cleared total/MD5
    bool invariant_violated = false;
};

int32_t read_sample(const std::vector<uint8_t>& output, size_t index, uint32_t bps) {
    const uint32_t bytes = (bps + 7) / 8;
    uint32_t raw = 0;
    for (uint32_t b = 0; b < bytes; ++b) {
        raw |= static_cast<uint32_t>(output[index * bytes + b]) << (8 * b);
    }
    const uint32_t shift = 32 - 8 * bytes;
    return static_cast<int32_t>(raw << shift) >> shift;  // sign-extend
}

// One interleaved frame of the current format, in the overload's buffer units: bytes for
// uint8_t*, samples for int32_t*
size_t frame_units(const FLACStreamInfo& info, bool output_32bit) {
    return output_32bit ? info.num_channels()
                        : static_cast<size_t>(info.num_channels()) * info.bytes_per_sample();
}

size_t buffer_units(const FLACDecoder& decoder, const RunConfig& cfg) {
    const FLACStreamInfo& info = decoder.get_stream_info();
    if (cfg.output_frames == 0) {
        const size_t samples = decoder.get_output_buffer_size_samples();
        return cfg.output_32bit ? samples : samples * info.bytes_per_sample();
    }
    return cfg.output_frames * frame_units(info, cfg.output_32bit);
}

// Feed the stream in fixed-size chunks following the documented contract, and keep calling
// while samples are pending (with no input once it runs out). After each STREAM_INFO_CHANGED
// whose first interleaved frame no longer fits the old buffer, first retry with the old buffer
// (expecting OUTPUT_TOO_SMALL), then resize. A whole-block buffer only grows; a small one is
// resized to the new format.
DecodeRun run_decoder(FLACDecoder& decoder, const SyntheticStream& stream, const RunConfig& cfg) {
    DecodeRun run;
    std::vector<uint8_t> output;     // uint8_t* overload
    std::vector<int32_t> output_32;  // int32_t* overload
    size_t capacity = 0;             // Buffer size in the overload's units
    bool retry_with_old_buffer = false;
    bool draining_change = false;  // Outputting the frame held at a STREAM_INFO_CHANGED
    DecodedFrame current;          // The frame being output, possibly across calls

    size_t pos = 0;
    size_t stalled_calls = 0;
    while (run.errors.size() < 8 && stalled_calls < 3) {
        if (pos >= stream.bytes.size() && decoder.get_pending_samples() == 0) {
            break;
        }
        const size_t len = std::min(cfg.chunk_size, stream.bytes.size() - pos);
        if (!retry_with_old_buffer && decoder.get_stream_info().is_valid()) {
            const size_t wanted = buffer_units(decoder, cfg);
            if (cfg.output_frames != 0 || capacity < wanted) {
                capacity = wanted;
                if (cfg.output_32bit) {
                    output_32.resize(capacity);
                } else {
                    output.resize(capacity);
                }
            }
        }
        retry_with_old_buffer = false;
        size_t bytes_consumed = 0;
        size_t samples_decoded = 0;
        const uint8_t* input = (len > 0) ? stream.bytes.data() + pos : nullptr;
        FLACDecoderResult result =
            cfg.output_32bit
                ? decoder.decode(input, len, capacity == 0 ? nullptr : output_32.data(), capacity,
                                 bytes_consumed, samples_decoded)
                : decoder.decode(input, len, capacity == 0 ? nullptr : output.data(), capacity,
                                 bytes_consumed, samples_decoded);

        if (bytes_consumed > len) {
            std::printf("FAIL: bytes_consumed %zu exceeds input length %zu (result %d)\n",
                        bytes_consumed, len, static_cast<int>(result));
            run.invariant_violated = true;
            return run;
        }
        stalled_calls = (bytes_consumed == 0 && samples_decoded == 0 &&
                         result != micro_flac::FLAC_DECODER_STREAM_INFO_CHANGED &&
                         result != micro_flac::FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL)
                            ? stalled_calls + 1
                            : 0;
        pos += bytes_consumed;

        if (result == micro_flac::FLAC_DECODER_STREAM_INFO_CHANGED) {
            const FLACStreamInfo& info = decoder.get_stream_info();
            // The whole new-format frame is pending and none of it was output
            if (samples_decoded != 0 ||
                decoder.get_pending_samples() != BLOCK_SIZE * info.num_channels()) {
                std::printf("FAIL: STREAM_INFO_CHANGED output %zu samples, %u pending\n",
                            samples_decoded, decoder.get_pending_samples());
                run.invariant_violated = true;
            }
            run.change_positions.push_back(pos);
            run.change_formats.push_back(format_of(info));
            const bool cleared = info.total_samples_per_channel() == 0 && md5_is(info, 0);
            const bool kept = info.total_samples_per_channel() == STREAMINFO_TOTAL_SAMPLES &&
                              md5_is(info, STREAMINFO_MD5_BYTE);
            if (run.frames.empty()) {
                run.kept_totals_on_change = run.kept_totals_on_change || kept;
            } else {
                run.cleared_totals_on_change = run.cleared_totals_on_change && cleared;
            }
            draining_change = true;
            retry_with_old_buffer = capacity != 0 && capacity < frame_units(info, cfg.output_32bit);
        } else if (result == micro_flac::FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL) {
            ++run.too_small_returns;
            if (bytes_consumed != 0 || decoder.get_pending_samples() == 0) {
                std::printf("FAIL: OUTPUT_TOO_SMALL consumed input or dropped the held frame\n");
                run.invariant_violated = true;
            }
        } else if (result == micro_flac::FLAC_DECODER_SUCCESS && samples_decoded > 0) {
            if (draining_change && bytes_consumed != 0) {
                std::printf("FAIL: outputting the held frame consumed %zu bytes\n", bytes_consumed);
                run.invariant_violated = true;
            }
            const Format format = format_of(decoder.get_stream_info());
            if (current.channels.empty()) {
                current = DecodedFrame{format, std::vector<std::vector<int32_t>>(format.channels)};
            }
            const size_t frames = samples_decoded / format.channels;
            for (size_t i = 0; i < frames; ++i) {
                for (uint32_t ch = 0; ch < format.channels; ++ch) {
                    const size_t index = i * format.channels + ch;
                    current.channels[ch].push_back(
                        cfg.output_32bit ? output_32[index] >> (32 - format.bits_per_sample)
                                         : read_sample(output, index, format.bits_per_sample));
                }
            }
            if (decoder.get_pending_samples() == 0) {
                run.frames.push_back(current);
                current = DecodedFrame{};
                draining_change = false;
            }
        } else if (result == micro_flac::FLAC_DECODER_END_OF_STREAM) {
            break;
        } else if (result < 0) {
            run.errors.push_back(result);
        }
    }
    return run;
}

DecodeRun run_decoder(const SyntheticStream& stream, const RunConfig& cfg, bool crc_check = true) {
    FLACDecoder decoder;
    decoder.set_crc_check_enabled(crc_check);
    return run_decoder(decoder, stream, cfg);
}

// Check every frame decoded whole, with its own format and values
void expect_frames(const DecodeRun& run, const SyntheticStream& stream,
                   const std::vector<size_t>& expected_indices, const RunConfig& cfg) {
    EXPECT(run.frames.size() == expected_indices.size(),
           "decoded %zu/%zu frames (chunk %zu, frames %u)", run.frames.size(),
           expected_indices.size(), cfg.chunk_size, cfg.output_frames);
    for (size_t i = 0; i < run.frames.size() && i < expected_indices.size(); ++i) {
        const size_t index = expected_indices[i];
        const Format& format = stream.formats[index];
        const DecodedFrame& frame = run.frames[i];
        EXPECT(frame.format == format,
               "frame %zu decoded as %u Hz/%u ch/%u-bit (chunk %zu, frames %u)", index,
               frame.format.sample_rate, frame.format.channels, frame.format.bits_per_sample,
               cfg.chunk_size, cfg.output_frames);
        for (uint32_t ch = 0; ch < frame.channels.size(); ++ch) {
            const int32_t expected = frame_value(index, ch, format.bits_per_sample);
            const std::vector<int32_t>& samples = frame.channels[ch];
            const bool all_match = samples.size() == BLOCK_SIZE &&
                                   std::all_of(samples.begin(), samples.end(),
                                               [expected](int32_t v) { return v == expected; });
            EXPECT(all_match, "frame %zu ch %u: %zu samples, not all %d (chunk %zu, frames %u)",
                   index, ch, samples.size(), expected, cfg.chunk_size, cfg.output_frames);
        }
    }
}

size_t format_frame_units(const Format& format, bool output_32bit) {
    return output_32bit ? format.channels
                        : static_cast<size_t>(format.channels) * ((format.bits_per_sample + 7) / 8);
}

// Changes in rate, channels (up and down), and depth (down and up), the last in the
// stream's final frame
void test_format_changes(const RunConfig& cfg) {
    const std::vector<Format> formats = {MONO_16_44K, MONO_16_44K, STEREO_16_44K, STEREO_16_44K,
                                         MONO_8_48K,  MONO_24_32K, MONO_24_32K,   STEREO_24_44K};
    SyntheticStream stream = build_stream(MONO_16_44K, formats);
    DecodeRun run = run_decoder(stream, cfg);

    EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.errors.empty(), "%zu unexpected errors, first %d (chunk %zu, frames %u)",
           run.errors.size(), run.errors.empty() ? 0 : static_cast<int>(run.errors[0]),
           cfg.chunk_size, cfg.output_frames);

    std::vector<size_t> change_frames;
    size_t expected_too_small = 0;
    for (size_t i = 1; i < formats.size(); ++i) {
        if (formats[i] != formats[i - 1]) {
            change_frames.push_back(i);
            // A buffer of output_frames old-format frames that can't hold one new-format
            // frame; a whole-block buffer always can
            if (cfg.output_frames != 0 &&
                cfg.output_frames * format_frame_units(formats[i - 1], cfg.output_32bit) <
                    format_frame_units(formats[i], cfg.output_32bit)) {
                ++expected_too_small;
            }
        }
    }
    EXPECT(run.change_positions.size() == change_frames.size(),
           "%zu changes, expected %zu (chunk %zu, frames %u)", run.change_positions.size(),
           change_frames.size(), cfg.chunk_size, cfg.output_frames);
    for (size_t i = 0; i < run.change_positions.size() && i < change_frames.size(); ++i) {
        const size_t frame = change_frames[i];
        EXPECT(run.change_positions[i] == stream.frame_ends[frame],
               "change %zu reported at %zu, frame %zu ends at %zu (chunk %zu, frames %u)", i,
               run.change_positions[i], frame, stream.frame_ends[frame], cfg.chunk_size,
               cfg.output_frames);
        EXPECT(run.change_formats[i] == formats[frame],
               "change %zu reports the wrong format (chunk %zu, frames %u)", i, cfg.chunk_size,
               cfg.output_frames);
    }
    EXPECT(run.cleared_totals_on_change,
           "a mid-stream change kept total samples/MD5 (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(run.too_small_returns == expected_too_small,
           "%zu OUTPUT_TOO_SMALL returns, expected %zu (chunk %zu, frames %u)",
           run.too_small_returns, expected_too_small, cfg.chunk_size, cfg.output_frames);

    std::vector<size_t> all;
    for (size_t i = 0; i < formats.size(); ++i) {
        all.push_back(i);
    }
    expect_frames(run, stream, all, cfg);
}

// A changed-format frame that fails its CRC must not change the stream's format
void test_corrupt_changed_frame(const RunConfig& cfg) {
    const std::vector<Format> formats = {MONO_16_44K, STEREO_16_44K, STEREO_16_44K, STEREO_16_44K};
    SyntheticStream stream = build_stream(MONO_16_44K, formats);
    stream.bytes[stream.frame_payload[1]] ^= 0x01;  // Corrupt frame 1's first value

    DecodeRun run = run_decoder(stream, cfg);
    EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.errors.size() == 1 && run.errors[0] == micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH,
           "expected one CRC_MISMATCH, got %zu errors (chunk %zu, frames %u)", run.errors.size(),
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.change_positions.size() == 1 && run.change_positions[0] == stream.frame_ends[2],
           "the change must come from frame 2, the first good stereo frame (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    expect_frames(run, stream, {0, 2, 3}, cfg);
}

// STREAMINFO says 24-bit stereo, but every frame is 16-bit mono: HEADER_READY reports
// STREAMINFO's format, then STREAM_INFO_CHANGED corrects it before any audio
void test_first_frame_correction(const RunConfig& cfg) {
    const std::vector<Format> formats = {MONO_16_44K, MONO_16_44K, MONO_16_44K};
    SyntheticStream stream = build_stream(STEREO_24_44K, formats);

    DecodeRun run = run_decoder(stream, cfg);
    EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.errors.empty(), "unexpected errors (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(run.change_positions.size() == 1 && run.change_positions[0] == stream.frame_ends[0],
           "expected one change at the first frame (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(run.kept_totals_on_change,
           "a first-frame change must keep STREAMINFO's total samples and MD5 (chunk %zu, "
           "frames %u)",
           cfg.chunk_size, cfg.output_frames);
    expect_frames(run, stream, {0, 1, 2}, cfg);
}

// With CRC checking off, a flipped channel bit in a header must not change the format
void test_corrupt_header_crc_off(const RunConfig& cfg) {
    const std::vector<Format> formats = {MONO_16_44K, MONO_16_44K, MONO_16_44K, MONO_16_44K};
    SyntheticStream stream = build_stream(MONO_16_44K, formats);
    const size_t frame1 = stream.frame_ends[0];
    stream.bytes[frame1 + 3] ^= 0x10;  // Channel assignment 0 (mono) -> 1 (stereo)

    DecodeRun run = run_decoder(stream, cfg, false);
    EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.change_positions.empty(),
           "a corrupt header changed the format (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(!run.errors.empty() && run.errors[0] == micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH,
           "expected CRC_MISMATCH first (chunk %zu, frames %u)", cfg.chunk_size, cfg.output_frames);
    expect_frames(run, stream, {0, 2, 3}, cfg);
}

// Header fields coded as "see STREAMINFO" mean the STREAMINFO block's values even after the
// stream changed format (RFC 9639 Sections 9.1.2 and 9.1.4): coming back to STREAMINFO's
// depth or rate through code 0 is itself a change
void test_streaminfo_coded_fields(const RunConfig& cfg) {
    // 16-bit, an explicit 8-bit frame, then 16-bit again through bit depth code 0
    const std::vector<Format> depth = {MONO_16_44K, MONO_16_44K, MONO_8_48K, MONO_16_44K};
    SyntheticStream by_depth =
        build_stream(MONO_16_44K, depth, {DEPTH_FROM_STREAMINFO, 0, 0, DEPTH_FROM_STREAMINFO});
    // 44.1 kHz, an explicit 32 kHz frame, then 44.1 kHz again through sample rate code 0
    const std::vector<Format> rate = {MONO_16_44K, Format{32000, 1, 16}, MONO_16_44K};
    SyntheticStream by_rate =
        build_stream(MONO_16_44K, rate, {RATE_FROM_STREAMINFO, 0, RATE_FROM_STREAMINFO});

    for (const SyntheticStream* stream : {&by_depth, &by_rate}) {
        DecodeRun run = run_decoder(*stream, cfg);
        EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
               cfg.chunk_size, cfg.output_frames);
        EXPECT(run.errors.empty(), "%zu unexpected errors, first %d (chunk %zu, frames %u)",
               run.errors.size(), run.errors.empty() ? 0 : static_cast<int>(run.errors[0]),
               cfg.chunk_size, cfg.output_frames);
        EXPECT(run.change_positions.size() == 2 && !run.change_formats.empty() &&
                   run.change_formats.back() == MONO_16_44K,
               "expected a change back to STREAMINFO's format, got %zu changes (chunk %zu, "
               "frames %u)",
               run.change_positions.size(), cfg.chunk_size, cfg.output_frames);
        std::vector<size_t> all;
        for (size_t i = 0; i < stream->formats.size(); ++i) {
            all.push_back(i);
        }
        expect_frames(run, *stream, all, cfg);
    }
}

// reset() while a frame is held must not hand it out for the next stream
void test_reset_drops_held_frame() {
    SyntheticStream first = build_stream(MONO_16_44K, {MONO_16_44K, STEREO_16_44K});
    SyntheticStream second = build_stream(MONO_8_48K, {MONO_8_48K});

    FLACDecoder decoder;
    std::vector<uint8_t> output(BLOCK_SIZE * 2 * 3);
    size_t pos = 0;
    FLACDecoderResult result = micro_flac::FLAC_DECODER_SUCCESS;
    for (int calls = 0; calls < 16 && result != micro_flac::FLAC_DECODER_STREAM_INFO_CHANGED;
         ++calls) {
        size_t consumed = 0;
        size_t samples = 0;
        result = decoder.decode(first.bytes.data() + pos, first.bytes.size() - pos, output.data(),
                                output.size(), consumed, samples);
        pos += consumed;
    }
    EXPECT(result == micro_flac::FLAC_DECODER_STREAM_INFO_CHANGED, "no change in the first stream");

    decoder.reset();
    EXPECT(decoder.get_pending_samples() == 0, "reset() kept the held frame pending");
    const RunConfig cfg{second.bytes.size(), 0, false};
    DecodeRun run = run_decoder(decoder, second, cfg);
    EXPECT(run.errors.empty() && run.change_positions.empty(), "second stream had errors/changes");
    expect_frames(run, second, {0}, cfg);
}

}  // namespace

int main() {
    for (size_t chunk_size : {SIZE_MAX, size_t{7}, size_t{1}}) {
        // A whole-block buffer, and buffers of 1 and 5 interleaved frames, for both overloads
        for (uint32_t output_frames : {0U, 1U, 5U}) {
            for (bool output_32bit : {false, true}) {
                const RunConfig cfg{chunk_size, output_frames, output_32bit};
                test_format_changes(cfg);
                test_corrupt_changed_frame(cfg);
                test_first_frame_correction(cfg);
                test_corrupt_header_crc_off(cfg);
                test_streaminfo_coded_fields(cfg);
            }
        }
    }
    test_reset_drops_held_frame();

    if (g_failures == 0) {
        std::printf("All format-change regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", g_failures);
    return 1;
}
