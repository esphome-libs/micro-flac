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

// Regression tests for streaming error recovery and frame-header validation.
//
// Builds a synthetic native FLAC stream (mono, 16-bit, fixed block size 192,
// constant subframes) so every byte offset and CRC is known exactly, then:
//
//   1. Baseline decode (one-shot and chunked) must produce every frame.
//   2. A corrupted frame body must surface exactly one CRC_MISMATCH whose
//      bytes_consumed lands exactly at the next frame's first byte, so a
//      caller following the documented recovery contract (advance by
//      bytes_consumed, retry) loses only the corrupted frame. Regression
//      test for the missing buffer_index_ re-basing on decode_frame's
//      subframe/footer error paths.
//   3. Frames with a malformed coded frame number (invalid 0xFF leading
//      byte, invalid continuation byte, or the 7-byte sample-number form
//      inside a fixed-block-size stream) must be rejected even though their
//      CRC-8/CRC-16 are internally consistent.
//   4. One decoder reset() between two streams decodes the second, whose
//      blocks are larger than the first's, without overrunning the sample
//      buffer it kept from the first.
//   5. A metadata block header of the forbidden type 127, as read from audio
//      after a block whose length field is too large (faulty corpus file 11),
//      must fail with BAD_HEADER instead of skipping its length and swallowing
//      the stream. Other reserved types are still skipped.
//   6. A header whose STREAMINFO is missing, not first, or repeated must be
//      rejected with a fatal BAD_HEADER, in native and Ogg FLAC, in one call
//      and in small chunks.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "crc.h"
#include "micro_flac/flac_decoder.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using micro_flac::calculate_crc8;
using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;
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

constexpr uint32_t BLOCK_SIZE = 192;
constexpr uint32_t LARGE_BLOCK_SIZE = 256;
constexpr uint32_t SAMPLE_RATE = 44100;
constexpr size_t NUM_FRAMES = 5;
constexpr int16_t FRAME_VALUES[NUM_FRAMES] = {0x1234, 0x2345, 0x3456, 0x4567, 0x5678};
constexpr size_t STREAMINFO_HEADER = 4;  // after "fLaC"
constexpr size_t STREAMINFO_END = STREAMINFO_HEADER + 4 + 34;

// How the coded frame number in a synthetic frame header is encoded
enum class CodedNumberVariant {
    VALID,                 // minimal 1-byte encoding
    INVALID_LEAD_FF,       // 0xFF is not a legal leading byte
    INVALID_CONTINUATION,  // leading byte 0xC2 followed by a non-10xxxxxx byte
    SEVEN_BYTE_FORM,       // 0xFE form only valid for variable-block-size streams
};

// Which metadata blocks precede the frames of a synthetic stream
enum class MetadataLayout {
    STREAMINFO_ONLY,
    PADDING_FIRST,         // PADDING, then STREAMINFO
    DUPLICATE_STREAMINFO,  // STREAMINFO twice
    NO_STREAMINFO,         // PADDING only
};

struct SyntheticStream {
    std::vector<uint8_t> bytes;
    size_t frame_offsets[NUM_FRAMES + 1]{};  // last entry = end of stream
};

void append_be(std::vector<uint8_t>& out, uint64_t value, size_t num_bytes) {
    for (size_t i = 0; i < num_bytes; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * (num_bytes - 1 - i))));
    }
}

void append_frame(std::vector<uint8_t>& out, uint32_t frame_number, int16_t value,
                  CodedNumberVariant variant, uint32_t block_size) {
    std::vector<uint8_t> frame;
    frame.push_back(0xFF);
    frame.push_back(0xF8);  // sync (15 bits) + mandatory 0 + fixed block size strategy
    // block size code 1 (192) or 8 (256) | sample rate code 9 (44100)
    frame.push_back(block_size == LARGE_BLOCK_SIZE ? 0x89 : 0x19);
    frame.push_back(0x08);  // channel assignment 0 (mono) | bit depth code 4 (16) | 0

    switch (variant) {
        case CodedNumberVariant::VALID:
            frame.push_back(static_cast<uint8_t>(frame_number));  // frame_number <= 0x7F
            break;
        case CodedNumberVariant::INVALID_LEAD_FF:
            frame.push_back(0xFF);
            for (size_t i = 0; i < 6; ++i) {
                frame.push_back(static_cast<uint8_t>(0x80 + i));  // valid continuations
            }
            break;
        case CodedNumberVariant::INVALID_CONTINUATION:
            frame.push_back(0xC2);
            frame.push_back(0x00);  // not 10xxxxxx
            break;
        case CodedNumberVariant::SEVEN_BYTE_FORM:
            frame.push_back(0xFE);
            for (size_t i = 0; i < 6; ++i) {
                frame.push_back(static_cast<uint8_t>(0x80 + i));  // valid continuations
            }
            break;
    }

    frame.push_back(calculate_crc8(frame.data(), frame.size()));

    // Constant subframe: header byte (type 0, no wasted bits) + 16-bit value.
    // All fields are whole bytes, so the frame needs no alignment padding.
    frame.push_back(0x00);
    append_be(frame, static_cast<uint16_t>(value), 2);

    append_be(frame, update_crc16(0, frame.data(), frame.size()), 2);
    out.insert(out.end(), frame.begin(), frame.end());
}

std::vector<uint8_t> padding_block(bool last) {
    std::vector<uint8_t> out;
    out.push_back(last ? 0x81 : 0x01);  // last-block flag | type 1 (PADDING)
    append_be(out, 4, 3);
    append_be(out, 0, 4);
    return out;
}

std::vector<uint8_t> streaminfo_block(uint32_t block_size, bool last) {
    std::vector<uint8_t> out;
    out.push_back(last ? 0x80 : 0x00);  // last-block flag | type 0 (STREAMINFO)
    append_be(out, 34, 3);

    append_be(out, block_size, 2);  // min block size
    append_be(out, block_size, 2);  // max block size
    append_be(out, 0, 3);           // min frame size (unknown)
    append_be(out, 0, 3);           // max frame size (unknown)
    // sample_rate(20) | channels-1(3) | bps-1(5) | total_samples(36)
    // The channels-1 term is a literal 0 (mono), kept spelled out so the OR chain lines
    // up one-to-one with the bit-layout comment above.
    // cppcheck-suppress badBitmaskCheck
    uint64_t packed = (static_cast<uint64_t>(SAMPLE_RATE) << 44) | (0ULL << 41) | (15ULL << 36) |
                      (NUM_FRAMES * block_size);
    append_be(out, packed, 8);
    for (size_t i = 0; i < 16; ++i) {
        out.push_back(0x00);  // MD5 unknown
    }
    return out;
}

std::vector<std::vector<uint8_t>> metadata_blocks(MetadataLayout layout, uint32_t block_size) {
    switch (layout) {
        case MetadataLayout::PADDING_FIRST:
            return {padding_block(false), streaminfo_block(block_size, true)};
        case MetadataLayout::DUPLICATE_STREAMINFO:
            return {streaminfo_block(block_size, false), streaminfo_block(block_size, true)};
        case MetadataLayout::NO_STREAMINFO:
            return {padding_block(true)};
        case MetadataLayout::STREAMINFO_ONLY:
            break;
    }
    return {streaminfo_block(block_size, true)};
}

SyntheticStream build_stream(CodedNumberVariant first_frame_variant,
                             uint32_t block_size = BLOCK_SIZE,
                             MetadataLayout layout = MetadataLayout::STREAMINFO_ONLY) {
    SyntheticStream stream;
    std::vector<uint8_t>& out = stream.bytes;

    out.insert(out.end(), {'f', 'L', 'a', 'C'});
    for (const auto& block : metadata_blocks(layout, block_size)) {
        out.insert(out.end(), block.begin(), block.end());
    }

    for (size_t i = 0; i < NUM_FRAMES; ++i) {
        stream.frame_offsets[i] = out.size();
        CodedNumberVariant variant = (i == 0) ? first_frame_variant : CodedNumberVariant::VALID;
        append_frame(out, static_cast<uint32_t>(i), FRAME_VALUES[i], variant, block_size);
    }
    stream.frame_offsets[NUM_FRAMES] = out.size();
    return stream;
}

#ifndef MICRO_FLAC_DISABLE_OGG
// Ogg page CRC-32: polynomial 0x04C11DB7, no reflection, zero init, computed with the
// CRC field zeroed
uint32_t ogg_crc(const std::vector<uint8_t>& data) {
    uint32_t crc = 0;
    for (uint8_t byte : data) {
        crc ^= static_cast<uint32_t>(byte) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80000000U) ? (crc << 1) ^ 0x04C11DB7U : crc << 1;
        }
    }
    return crc;
}

// One packet (under 255 bytes) per page, granule position 0
void append_ogg_page(std::vector<uint8_t>& out, const std::vector<uint8_t>& packet,
                     uint32_t sequence, bool first) {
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

// The Ogg FLAC header pages only: the mapping's first packet carries "fLaC" and the first
// metadata block, and each later block takes a packet of its own
std::vector<uint8_t> build_ogg_header(MetadataLayout layout) {
    const std::vector<std::vector<uint8_t>> blocks = metadata_blocks(layout, BLOCK_SIZE);
    std::vector<uint8_t> first = {0x7F, 'F', 'L', 'A', 'C', 0x01, 0x00};  // mapping 1.0
    append_be(first, blocks.size() - 1, 2);                               // header packets
    first.insert(first.end(), {'f', 'L', 'a', 'C'});
    first.insert(first.end(), blocks[0].begin(), blocks[0].end());

    std::vector<uint8_t> out;
    append_ogg_page(out, first, 0, true);
    for (size_t i = 1; i < blocks.size(); ++i) {
        append_ogg_page(out, blocks[i], static_cast<uint32_t>(i), false);
    }
    return out;
}
#endif  // MICRO_FLAC_DISABLE_OGG

struct DecodeRun {
    std::vector<int16_t> frame_values;  // first sample of each decoded frame
    std::vector<FLACDecoderResult> errors;
    std::vector<size_t> error_resume_positions;  // stream position after each error
    bool header_ready = false;
    bool invariant_violated = false;
};

// Feed the stream in fixed-size chunks, following the documented recovery
// contract: after an error, advance by bytes_consumed and keep decoding.
DecodeRun run_decoder(FLACDecoder& decoder, const std::vector<uint8_t>& stream, size_t chunk_size) {
    DecodeRun run;
    std::vector<uint8_t> output(LARGE_BLOCK_SIZE * sizeof(int16_t));

    size_t pos = 0;
    size_t stalled_calls = 0;
    while (pos < stream.size() && run.errors.size() < 32 && stalled_calls < 3) {
        size_t len = std::min(chunk_size, stream.size() - pos);
        size_t bytes_consumed = 0;
        size_t samples_decoded = 0;
        FLACDecoderResult result = decoder.decode(stream.data() + pos, len, output.data(),
                                                  output.size(), bytes_consumed, samples_decoded);

        if (bytes_consumed > len) {
            std::printf("FAIL: bytes_consumed %zu exceeds input length %zu (result %d)\n",
                        bytes_consumed, len, static_cast<int>(result));
            run.invariant_violated = true;
            return run;
        }
        stalled_calls = (bytes_consumed == 0) ? stalled_calls + 1 : 0;
        pos += bytes_consumed;

        if (result == micro_flac::FLAC_DECODER_HEADER_READY) {
            run.header_ready = true;
        } else if (result == micro_flac::FLAC_DECODER_SUCCESS) {
            // The uint8_t* output is little-endian on every host
            const int16_t first_sample =
                static_cast<int16_t>(static_cast<uint16_t>(output[0] | (output[1] << 8)));
            run.frame_values.push_back(first_sample);
        } else if (result < 0) {
            run.errors.push_back(result);
            run.error_resume_positions.push_back(pos);
        } else if (result == micro_flac::FLAC_DECODER_END_OF_STREAM) {
            break;
        }
    }
    return run;
}

DecodeRun run_decoder(const std::vector<uint8_t>& stream, size_t chunk_size) {
    FLACDecoder decoder;
    return run_decoder(decoder, stream, chunk_size);
}

std::string values_to_string(const std::vector<int16_t>& values) {
    std::string s;
    for (int16_t v : values) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "0x%04X ", static_cast<uint16_t>(v));
        s += buf;
    }
    return s;
}

void test_baseline_decode(size_t chunk_size) {
    SyntheticStream stream = build_stream(CodedNumberVariant::VALID);
    DecodeRun run = run_decoder(stream.bytes, chunk_size);

    EXPECT(!run.invariant_violated, "bytes_consumed invariant violated (chunk %zu)", chunk_size);
    EXPECT(run.header_ready, "no HEADER_READY (chunk %zu)", chunk_size);
    EXPECT(run.errors.empty(), "unexpected errors on clean stream (chunk %zu)", chunk_size);
    EXPECT(run.frame_values.size() == NUM_FRAMES, "decoded %zu/%zu frames (chunk %zu): %s",
           run.frame_values.size(), NUM_FRAMES, chunk_size,
           values_to_string(run.frame_values).c_str());
    for (size_t i = 0; i < run.frame_values.size() && i < NUM_FRAMES; ++i) {
        EXPECT(run.frame_values[i] == FRAME_VALUES[i], "frame %zu value 0x%04X != 0x%04X", i,
               static_cast<uint16_t>(run.frame_values[i]), static_cast<uint16_t>(FRAME_VALUES[i]));
    }
}

void test_crc_error_recovery(size_t chunk_size) {
    SyntheticStream stream = build_stream(CodedNumberVariant::VALID);

    // Corrupt the constant-subframe payload of frame 2 (0-indexed):
    // frame layout = 6-byte header + [subframe header, value hi, value lo] + CRC-16.
    constexpr size_t CORRUPT_FRAME = 2;
    stream.bytes[stream.frame_offsets[CORRUPT_FRAME] + 7] ^= 0x01;

    DecodeRun run = run_decoder(stream.bytes, chunk_size);

    EXPECT(!run.invariant_violated, "bytes_consumed invariant violated (chunk %zu)", chunk_size);
    EXPECT(run.errors.size() == 1, "expected 1 error, got %zu (chunk %zu)", run.errors.size(),
           chunk_size);
    if (run.errors.size() == 1) {
        EXPECT(run.errors[0] == micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH,
               "expected CRC_MISMATCH, got %d (chunk %zu)", static_cast<int>(run.errors[0]),
               chunk_size);
        // The recovery contract only works if the failed decode's bytes_consumed
        // lands exactly on the next frame's sync code.
        EXPECT(run.error_resume_positions[0] == stream.frame_offsets[CORRUPT_FRAME + 1],
               "error resume position %zu != next frame offset %zu (chunk %zu)",
               run.error_resume_positions[0], stream.frame_offsets[CORRUPT_FRAME + 1], chunk_size);
    }

    std::vector<int16_t> expected;
    for (size_t i = 0; i < NUM_FRAMES; ++i) {
        if (i != CORRUPT_FRAME) {
            expected.push_back(FRAME_VALUES[i]);
        }
    }
    EXPECT(run.frame_values == expected, "recovered frames [%s] != expected [%s] (chunk %zu)",
           values_to_string(run.frame_values).c_str(), values_to_string(expected).c_str(),
           chunk_size);
}

void test_malformed_coded_number(CodedNumberVariant variant, const char* name) {
    SyntheticStream stream = build_stream(variant);
    DecodeRun run = run_decoder(stream.bytes, stream.bytes.size());

    EXPECT(!run.invariant_violated, "bytes_consumed invariant violated (%s)", name);
    EXPECT(!run.errors.empty(), "%s: malformed coded number was accepted", name);
    if (!run.errors.empty()) {
        EXPECT(run.errors[0] == micro_flac::FLAC_DECODER_ERROR_BAD_HEADER,
               "%s: expected BAD_HEADER, got %d", name, static_cast<int>(run.errors[0]));
    }
    // The malformed frame must never surface as decoded audio.
    for (int16_t value : run.frame_values) {
        EXPECT(value != FRAME_VALUES[0], "%s: malformed frame was decoded", name);
    }
}

void test_reset_to_larger_blocks() {
    FLACDecoder decoder;
    for (uint32_t block_size : {BLOCK_SIZE, LARGE_BLOCK_SIZE}) {
        SyntheticStream stream = build_stream(CodedNumberVariant::VALID, block_size);
        decoder.reset();
        DecodeRun run = run_decoder(decoder, stream.bytes, stream.bytes.size());
        EXPECT(run.errors.empty(), "errors decoding %u-sample blocks after a reset", block_size);
        EXPECT(run.frame_values.size() == NUM_FRAMES, "decoded %zu/%zu %u-sample frames",
               run.frame_values.size(), NUM_FRAMES, block_size);
    }
}

// Inserts a metadata block of the given type and length (all-zero body) after STREAMINFO,
// which is then no longer the last block. The inserted block carries the last-block flag, so
// its header's first byte is 0x80 | type.
std::vector<uint8_t> with_metadata_block(const std::vector<uint8_t>& stream, uint8_t type,
                                         uint32_t length) {
    std::vector<uint8_t> out(stream.begin(), stream.begin() + STREAMINFO_END);
    out[STREAMINFO_HEADER] &= 0x7F;  // STREAMINFO is no longer the last block
    out.push_back(static_cast<uint8_t>(0x80 | type));
    append_be(out, length, 3);
    out.insert(out.end(), length, 0x00);
    out.insert(out.end(), stream.begin() + STREAMINFO_END, stream.end());
    return out;
}

void test_forbidden_metadata_type(size_t chunk_size) {
    SyntheticStream stream = build_stream(CodedNumberVariant::VALID);

    // FF FF FF FF, as file 11's parser reads from its audio: the last block, type 127, 16 MB
    // long. Without the check, the decoder skips it and asks for more data until input ends.
    std::vector<uint8_t> forbidden =
        with_metadata_block(stream.bytes, micro_flac::FLAC_METADATA_TYPE_INVALID, 0);
    const size_t length_field = STREAMINFO_END + 1;
    std::fill(forbidden.begin() + length_field, forbidden.begin() + length_field + 3, 0xFF);
    DecodeRun run = run_decoder(forbidden, chunk_size);
    EXPECT(!run.invariant_violated, "bytes_consumed invariant violated (chunk %zu)", chunk_size);
    EXPECT(!run.header_ready, "HEADER_READY despite a type-127 block (chunk %zu)", chunk_size);
    EXPECT(!run.errors.empty() && run.errors[0] == micro_flac::FLAC_DECODER_ERROR_BAD_HEADER,
           "type-127 block: expected BAD_HEADER, got %d (chunk %zu)",
           run.errors.empty() ? 0 : static_cast<int>(run.errors[0]), chunk_size);
    EXPECT(run.frame_values.empty(), "decoded %zu frames past a type-127 block (chunk %zu)",
           run.frame_values.size(), chunk_size);

    // A reserved type other than 127 is skipped, and the stream decodes
    run = run_decoder(with_metadata_block(stream.bytes, 126, 8), chunk_size);
    EXPECT(run.header_ready && run.errors.empty() && run.frame_values.size() == NUM_FRAMES,
           "type-126 block: %zu errors, %zu/%zu frames (chunk %zu)", run.errors.size(),
           run.frame_values.size(), NUM_FRAMES, chunk_size);
}

void expect_bad_header(const std::vector<uint8_t>& stream, const char* name, size_t chunk_size) {
    DecodeRun run = run_decoder(stream, chunk_size);

    EXPECT(!run.invariant_violated, "bytes_consumed invariant violated (%s, chunk %zu)", name,
           chunk_size);
    EXPECT(!run.header_ready, "%s: header accepted (chunk %zu)", name, chunk_size);
    EXPECT(!run.errors.empty(), "%s: no error (chunk %zu)", name, chunk_size);
    // Fatal: every later call repeats BAD_HEADER without consuming input
    for (size_t i = 0; i < run.errors.size(); ++i) {
        EXPECT(run.errors[i] == micro_flac::FLAC_DECODER_ERROR_BAD_HEADER,
               "%s: error %zu is %d, not BAD_HEADER (chunk %zu)", name, i,
               static_cast<int>(run.errors[i]), chunk_size);
        EXPECT(run.error_resume_positions[i] == run.error_resume_positions[0],
               "%s: input advanced after the error (chunk %zu)", name, chunk_size);
    }
    EXPECT(run.frame_values.empty(), "%s: decoded %zu frames (chunk %zu)", name,
           run.frame_values.size(), chunk_size);
}

void test_bad_streaminfo_placement(MetadataLayout layout, const char* name, size_t chunk_size) {
    expect_bad_header(build_stream(CodedNumberVariant::VALID, BLOCK_SIZE, layout).bytes, name,
                      chunk_size);
#ifndef MICRO_FLAC_DISABLE_OGG
    expect_bad_header(build_ogg_header(layout), name, chunk_size);
#endif
}

#ifndef MICRO_FLAC_DISABLE_OGG
// Control for the Ogg cases: the same pages with a well-formed header are accepted
void test_ogg_header_accepted() {
    DecodeRun run = run_decoder(build_ogg_header(MetadataLayout::STREAMINFO_ONLY), SIZE_MAX);
    EXPECT(run.header_ready, "well-formed Ogg FLAC header rejected");
    EXPECT(run.errors.empty(), "%zu errors on a well-formed Ogg FLAC header", run.errors.size());
}
#endif

}  // namespace

int main() {
    test_baseline_decode(SIZE_MAX);  // one-shot
    test_baseline_decode(7);
    test_baseline_decode(1);

    test_crc_error_recovery(SIZE_MAX);
    test_crc_error_recovery(7);
    test_crc_error_recovery(1);

    test_malformed_coded_number(CodedNumberVariant::INVALID_LEAD_FF, "lead_0xFF");
    test_malformed_coded_number(CodedNumberVariant::INVALID_CONTINUATION, "bad_continuation");
    test_malformed_coded_number(CodedNumberVariant::SEVEN_BYTE_FORM, "7byte_in_fixed");

    test_reset_to_larger_blocks();

    test_forbidden_metadata_type(SIZE_MAX);
    test_forbidden_metadata_type(7);
    test_forbidden_metadata_type(1);

#ifndef MICRO_FLAC_DISABLE_OGG
    test_ogg_header_accepted();
#endif
    for (size_t chunk_size : {SIZE_MAX, size_t{7}, size_t{1}}) {
        test_bad_streaminfo_placement(MetadataLayout::PADDING_FIRST, "padding_first", chunk_size);
        test_bad_streaminfo_placement(MetadataLayout::DUPLICATE_STREAMINFO, "duplicate",
                                      chunk_size);
        test_bad_streaminfo_placement(MetadataLayout::NO_STREAMINFO, "missing", chunk_size);
    }

    if (g_failures == 0) {
        std::printf("All error-recovery regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", g_failures);
    return 1;
}
