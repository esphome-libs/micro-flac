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

// Synthetic native FLAC streams for the regression tests, and a decode loop that follows
// decode()'s documented contract.
//
// Every frame holds constant subframes, so every byte offset and sample value is known
// exactly. A stream starts with a STREAMINFO block (build_stream()) or with no "fLaC"
// marker at all (build_headerless()), optionally after other bytes.

#pragma once

#include "crc.h"
#include "micro_flac/flac_decoder.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace synthetic {

using micro_flac::calculate_crc8;
using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;
using micro_flac::FLACStreamInfo;
using micro_flac::update_crc16;

// Failures counted by EXPECT; each test program defines it
extern int g_failures;

#define EXPECT(cond, ...)                                    \
    do {                                                     \
        if (!(cond)) {                                       \
            std::printf("FAIL %s:%d: ", __func__, __LINE__); \
            std::printf(__VA_ARGS__);                        \
            std::printf("\n");                               \
            ++synthetic::g_failures;                         \
        }                                                    \
    } while (0)

constexpr uint32_t BLOCK_SIZE = 192;  // Block size code 1, every frame's unless given
constexpr uint8_t STREAMINFO_MD5_BYTE = 0xA5;
constexpr uint64_t STREAMINFO_TOTAL_SAMPLES = 1000;

struct Format {
    uint32_t sample_rate;
    uint32_t channels;         // 1-8 (independent)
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

inline uint8_t sample_rate_code(uint32_t rate) {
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

inline uint8_t bits_per_sample_code(uint32_t bps) {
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

// Block size codes 1-5 and 8-15 (RFC 9639 Table 14); 0 for a size no table code describes,
// which a frame codes in an extra field (codes 6 and 7: up to 256 or 65536 samples)
inline uint8_t block_size_code(uint32_t block_size) {
    if (block_size == 192) {
        return 1;
    }
    for (uint8_t code = 2; code <= 5; ++code) {
        if (block_size == 576U << (code - 2)) {
            return code;
        }
    }
    for (uint8_t code = 8; code <= 15; ++code) {
        if (block_size == 256U << (code - 8)) {
            return code;
        }
    }
    return 0;
}

inline void append_be(std::vector<uint8_t>& out, uint64_t value, size_t num_bytes) {
    for (size_t i = 0; i < num_bytes; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * (num_bytes - 1 - i))));
    }
}

// The constant value of channel `ch` in frame `index`, scaled to fit the bit depth
inline int32_t frame_value(size_t index, uint32_t ch, uint32_t bps) {
    const int32_t value = static_cast<int32_t>(index * 10 + ch + 1);
    return (bps == 8) ? value : value * 100;
}

struct SyntheticStream {
    std::vector<uint8_t> bytes;
    std::vector<Format> formats;        // Per frame
    std::vector<uint32_t> block_sizes;  // Per frame
    std::vector<size_t> frame_ends;     // Byte offset just past each frame
    std::vector<size_t> frame_payload;  // Offset of each frame's first subframe value byte
};

// Header fields a frame codes as "see STREAMINFO" (code 0) instead of explicitly
constexpr uint8_t RATE_FROM_STREAMINFO = 1;
constexpr uint8_t DEPTH_FROM_STREAMINFO = 2;

// The bytes of frame number `index`. With code-0 fields, `format` must be STREAMINFO's.
inline std::vector<uint8_t> make_frame(size_t index, const Format& format, uint8_t code0_fields,
                                       uint32_t block_size, size_t* payload_offset = nullptr) {
    const uint8_t rate_code =
        (code0_fields & RATE_FROM_STREAMINFO) ? 0 : sample_rate_code(format.sample_rate);
    const uint8_t depth_code =
        (code0_fields & DEPTH_FROM_STREAMINFO) ? 0 : bits_per_sample_code(format.bits_per_sample);
    std::vector<uint8_t> frame;
    uint8_t size_code = block_size_code(block_size);
    if (size_code == 0) {
        size_code = (block_size <= 256) ? 6 : 7;  // Block size - 1 in 8 or 16 bits
    }
    frame.push_back(0xFF);
    frame.push_back(0xF8);  // sync + fixed block size strategy
    frame.push_back(static_cast<uint8_t>((size_code << 4) | rate_code));
    frame.push_back(static_cast<uint8_t>(((format.channels - 1) << 4) | (depth_code << 1)));
    frame.push_back(static_cast<uint8_t>(index));  // frame number (< 0x80)
    if (size_code == 6 || size_code == 7) {
        append_be(frame, block_size - 1, size_code == 6 ? 1 : 2);
    }
    frame.push_back(calculate_crc8(frame.data(), frame.size()));

    if (payload_offset != nullptr) {
        *payload_offset = frame.size() + 1;
    }
    for (uint32_t ch = 0; ch < format.channels; ++ch) {
        frame.push_back(0x00);  // Constant subframe, no wasted bits
        const int32_t value = frame_value(index, ch, format.bits_per_sample);
        append_be(frame, static_cast<uint32_t>(value), format.bits_per_sample / 8);
    }
    append_be(frame, update_crc16(0, frame.data(), frame.size()), 2);
    return frame;
}

inline void append_frame(SyntheticStream& stream, const Format& format, uint8_t code0_fields = 0,
                         uint32_t block_size = BLOCK_SIZE) {
    const size_t index = stream.formats.size();
    size_t payload = 0;
    const std::vector<uint8_t> frame =
        make_frame(index, format, code0_fields, block_size, &payload);
    stream.frame_payload.push_back(stream.bytes.size() + payload);
    stream.bytes.insert(stream.bytes.end(), frame.begin(), frame.end());
    stream.formats.push_back(format);
    stream.block_sizes.push_back(block_size);
    stream.frame_ends.push_back(stream.bytes.size());
}

inline SyntheticStream build_stream(const Format& streaminfo_format,
                                    const std::vector<Format>& frames,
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

// A stream with no "fLaC" marker or metadata: `prefix` (any bytes), then the frames, each
// with the given block size (BLOCK_SIZE when `block_sizes` is shorter)
inline SyntheticStream build_headerless(const std::vector<Format>& frames,
                                        const std::vector<uint8_t>& prefix = {},
                                        const std::vector<uint32_t>& block_sizes = {}) {
    SyntheticStream stream;
    stream.bytes = prefix;
    for (const Format& format : frames) {
        const size_t i = stream.formats.size();
        append_frame(stream, format, 0, i < block_sizes.size() ? block_sizes[i] : BLOCK_SIZE);
    }
    return stream;
}

#ifndef MICRO_FLAC_DISABLE_OGG
// Ogg page CRC-32: polynomial 0x04C11DB7, no reflection, zero init, computed with the
// CRC field zeroed
inline uint32_t ogg_crc(const std::vector<uint8_t>& data) {
    uint32_t crc = 0;
    for (uint8_t byte : data) {
        crc ^= static_cast<uint32_t>(byte) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80000000U) ? (crc << 1) ^ 0x04C11DB7U : crc << 1;
        }
    }
    return crc;
}

// One packet (under 255 bytes: one lacing value) per page, granule position 0
inline void append_ogg_page(std::vector<uint8_t>& out, const std::vector<uint8_t>& packet,
                            uint32_t sequence, bool first) {
    if (packet.size() >= 255) {
        std::printf("FAIL: a %zu-byte Ogg packet needs more than one lacing value\n",
                    packet.size());
        ++g_failures;
        return;
    }
    std::vector<uint8_t> page = {'O', 'g', 'g', 'S', 0x00, static_cast<uint8_t>(first ? 0x02 : 0)};
    page.insert(page.end(), 8, 0x00);                 // granule position
    for (uint32_t field : {0x1234U, sequence, 0U}) {  // serial, sequence, CRC placeholder
        for (int i = 0; i < 4; ++i) {
            page.push_back(static_cast<uint8_t>(field >> (8 * i)));
        }
    }
    page.push_back(1);  // one segment
    page.push_back(static_cast<uint8_t>(packet.size()));
    page.insert(page.end(), packet.begin(), packet.end());

    const uint32_t crc = ogg_crc(page);
    for (int i = 0; i < 4; ++i) {
        page[22 + i] = static_cast<uint8_t>(crc >> (8 * i));
    }
    out.insert(out.end(), page.begin(), page.end());
}

// A build_stream() stream in Ogg FLAC: the mapping's first packet carries "fLaC" and the
// STREAMINFO block, then each frame takes a packet and page of its own. Each frame ends at
// its page's end; frame_payload is cleared, since no frame header error is expected in it.
inline SyntheticStream to_ogg(const SyntheticStream& native) {
    constexpr size_t STREAMINFO_END = 4 + 4 + 34;  // "fLaC", block header, STREAMINFO
    std::vector<uint8_t> first = {0x7F, 'F', 'L', 'A', 'C', 0x01, 0x00, 0x00, 0x00};
    first.insert(first.end(), native.bytes.begin(), native.bytes.begin() + STREAMINFO_END);

    SyntheticStream ogg = native;
    ogg.bytes.clear();
    ogg.frame_payload.clear();
    append_ogg_page(ogg.bytes, first, 0, true);
    size_t start = STREAMINFO_END;
    for (size_t i = 0; i < native.frame_ends.size(); ++i) {
        const std::vector<uint8_t> frame(native.bytes.begin() + start,
                                         native.bytes.begin() + native.frame_ends[i]);
        append_ogg_page(ogg.bytes, frame, static_cast<uint32_t>(i + 1), false);
        start = native.frame_ends[i];
        ogg.frame_ends[i] = ogg.bytes.size();
    }
    return ogg;
}
#endif  // MICRO_FLAC_DISABLE_OGG

inline bool md5_is(const FLACStreamInfo& info, uint8_t byte) {
    for (size_t i = 0; i < 16; ++i) {
        if (info.md5_signature()[i] != byte) {
            return false;
        }
    }
    return true;
}

inline Format format_of(const FLACStreamInfo& info) {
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
    std::vector<size_t> error_frames;            // Whole frames output before each error
    std::vector<size_t> error_positions;         // Stream position after each error
    std::vector<size_t> header_ready_positions;  // Stream position after each HEADER_READY
    FLACStreamInfo header_ready_info{};          // get_stream_info() at the last HEADER_READY
    std::vector<size_t> change_positions;        // Stream position after each STREAM_INFO_CHANGED
    std::vector<Format> change_formats;
    size_t too_small_returns = 0;
    bool kept_totals_on_change = true;  // Every change kept STREAMINFO's total and MD5
    bool invariant_violated = false;
    bool end_of_stream = false;  // The loop itself got END_OF_STREAM
};

inline int32_t read_sample(const std::vector<uint8_t>& output, size_t index, uint32_t bps) {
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
inline size_t frame_units(const FLACStreamInfo& info, bool output_32bit) {
    return output_32bit ? info.num_channels()
                        : static_cast<size_t>(info.num_channels()) * info.bytes_per_sample();
}

inline size_t buffer_units(const FLACDecoder& decoder, const RunConfig& cfg) {
    const FLACStreamInfo& info = decoder.get_stream_info();
    if (cfg.output_frames == 0) {
        const size_t samples = decoder.get_output_buffer_size_samples();
        return cfg.output_32bit ? samples : samples * info.bytes_per_sample();
    }
    return cfg.output_frames * frame_units(info, cfg.output_32bit);
}

// The samples a result that leaves a frame pending must report: the whole frame that ends at
// stream position `pos`, in its own format (0 if no frame ends there)
inline uint32_t held_frame_samples(const SyntheticStream& stream, size_t pos) {
    for (size_t i = 0; i < stream.frame_ends.size(); ++i) {
        if (stream.frame_ends[i] == pos) {
            return stream.block_sizes[i] * stream.formats[i].channels;
        }
    }
    return 0;
}

// Feed the stream in fixed-size chunks following the documented contract, and keep calling
// while samples are pending (with no input once it runs out). After each STREAM_INFO_CHANGED
// whose first interleaved frame no longer fits the old buffer, first retry with the old buffer
// (expecting OUTPUT_TOO_SMALL), then resize. A whole-block buffer is sized at HEADER_READY and
// only grows at a format change, so a longer block later is output across several calls; a
// small one is resized to the new format.
inline DecodeRun run_decoder(FLACDecoder& decoder, const SyntheticStream& stream,
                             const RunConfig& cfg) {
    DecodeRun run;
    std::vector<uint8_t> output;     // uint8_t* overload
    std::vector<int32_t> output_32;  // int32_t* overload
    size_t capacity = 0;             // Buffer size in the overload's units
    bool resize = false;             // Size the buffer for the current format before the call
    bool retry_with_old_buffer = false;
    bool draining_held = false;  // Outputting the frame held at HEADER_READY/STREAM_INFO_CHANGED
    DecodedFrame current;        // The frame being output, possibly across calls

    size_t pos = 0;
    size_t stalled_calls = 0;
    while (run.errors.size() < 8 && stalled_calls < 3) {
        if (pos >= stream.bytes.size() && decoder.get_pending_samples() == 0) {
            break;
        }
        const size_t len = std::min(cfg.chunk_size, stream.bytes.size() - pos);
        if (resize && !retry_with_old_buffer) {
            const size_t wanted = buffer_units(decoder, cfg);
            if (cfg.output_frames != 0 || capacity < wanted) {
                capacity = wanted;
                if (cfg.output_32bit) {
                    output_32.resize(capacity);
                } else {
                    output.resize(capacity);
                }
            }
            resize = false;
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
                         result != micro_flac::FLAC_DECODER_HEADER_READY &&
                         result != micro_flac::FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL)
                            ? stalled_calls + 1
                            : 0;
        pos += bytes_consumed;

        if (result == micro_flac::FLAC_DECODER_HEADER_READY) {
            // A stream with no STREAMINFO holds its first frame, which ends here; one with
            // STREAMINFO holds none (no frame ends where its metadata does)
            const uint32_t pending = decoder.get_pending_samples();
            const uint32_t held = held_frame_samples(stream, pos);
            if (samples_decoded != 0 || pending != held) {
                std::printf("FAIL: HEADER_READY output %zu samples, %u pending (frame: %u)\n",
                            samples_decoded, pending, held);
                run.invariant_violated = true;
            }
            run.header_ready_positions.push_back(pos);
            run.header_ready_info = decoder.get_stream_info();
            draining_held = held != 0;
            resize = true;
        } else if (result == micro_flac::FLAC_DECODER_STREAM_INFO_CHANGED) {
            const FLACStreamInfo& info = decoder.get_stream_info();
            // The whole new-format frame is pending and none of it was output
            if (samples_decoded != 0 ||
                decoder.get_pending_samples() != held_frame_samples(stream, pos)) {
                std::printf("FAIL: STREAM_INFO_CHANGED output %zu samples, %u pending\n",
                            samples_decoded, decoder.get_pending_samples());
                run.invariant_violated = true;
            }
            run.change_positions.push_back(pos);
            run.change_formats.push_back(format_of(info));
            run.kept_totals_on_change =
                run.kept_totals_on_change &&
                info.total_samples_per_channel() ==
                    run.header_ready_info.total_samples_per_channel() &&
                std::memcmp(info.md5_signature(), run.header_ready_info.md5_signature(), 16) == 0;
            draining_held = true;
            retry_with_old_buffer = capacity != 0 && capacity < frame_units(info, cfg.output_32bit);
            resize = true;
        } else if (result == micro_flac::FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL) {
            ++run.too_small_returns;
            if (bytes_consumed != 0 || decoder.get_pending_samples() == 0) {
                std::printf("FAIL: OUTPUT_TOO_SMALL consumed input or dropped the held frame\n");
                run.invariant_violated = true;
            }
            resize = true;
        } else if (result == micro_flac::FLAC_DECODER_SUCCESS && samples_decoded > 0) {
            if (draining_held && bytes_consumed != 0) {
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
                draining_held = false;
            }
        } else if (result == micro_flac::FLAC_DECODER_END_OF_STREAM) {
            run.end_of_stream = true;
            break;
        } else if (result < 0) {
            // A frame's samples are all output before anything after it is read
            if (!current.channels.empty()) {
                std::printf("FAIL: error %d in the middle of a frame's output\n",
                            static_cast<int>(result));
                run.invariant_violated = true;
            }
            run.errors.push_back(result);
            run.error_frames.push_back(run.frames.size());
            run.error_positions.push_back(pos);
        }
    }
    return run;
}

// Format changes are enabled unless `format_change` is false (the library's default): most
// rows exercise them
inline DecodeRun run_decoder(const SyntheticStream& stream, const RunConfig& cfg,
                             bool crc_check = true, size_t sync_search_limit = 0,
                             bool format_change = true) {
    FLACDecoder decoder;
    decoder.set_crc_check_enabled(crc_check);
    decoder.set_sync_search_limit(sync_search_limit);
    decoder.set_format_change_enabled(format_change);
    return run_decoder(decoder, stream, cfg);
}

// Check every frame decoded whole, with its own format and values
inline void expect_frames(const DecodeRun& run, const SyntheticStream& stream,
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
            const bool all_match = samples.size() == stream.block_sizes[index] &&
                                   std::all_of(samples.begin(), samples.end(),
                                               [expected](int32_t v) { return v == expected; });
            EXPECT(all_match, "frame %zu ch %u: %zu samples, not all %d (chunk %zu, frames %u)",
                   index, ch, samples.size(), expected, cfg.chunk_size, cfg.output_frames);
        }
    }
}

inline std::vector<size_t> all_frames(const SyntheticStream& stream) {
    std::vector<size_t> all;
    for (size_t i = 0; i < stream.formats.size(); ++i) {
        all.push_back(i);
    }
    return all;
}

}  // namespace synthetic
