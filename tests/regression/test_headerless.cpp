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

// Regression tests for streams with no "fLaC" marker or STREAMINFO block.
//
// Builds synthetic native FLAC streams of constant-subframe frames that start directly at a
// frame or after other bytes, and checks the decoder's contract at each input chunk size, with
// a whole-block output buffer and with buffers of 1 and 5 interleaved frames, through both the
// uint8_t* and int32_t* overloads:
//
//   1. A stream that starts with a frame decodes by default (no sync search limit), with CRC
//      checking on or off: HEADER_READY comes once the first frame has decoded, with
//      bytes_consumed ending exactly at its end, the whole frame pending and nothing output.
//      get_stream_info() reports the first frame's format and block size, and a total sample
//      count and MD5 of 0.
//   2. Bytes before the first frame, including stray 0xFF bytes and partial sync codes, are
//      skipped up to set_sync_search_limit() and no further: one byte fewer than the prefix
//      returns INPUT_INVALID. Input that ends within the limit just needs more data.
//   3. A header that passes its CRC-8 in a frame that fails its CRC-16 is skipped, and its
//      bytes count toward the limit, even with CRC checking off. Its block size and channel
//      count don't leak into get_stream_info(), and the sample buffer it sized is freed. After
//      a header that fails its CRC-8, the search resumes at the header's second byte.
//   4. A candidate that fails mid-subframe (in its subframe header, or in its residual after
//      warm-up samples) ends right after the failing byte at every chunk size, so the limit it
//      needs doesn't depend on how the input arrives. A candidate whose data keeps a Rice
//      unary run going stops at the largest frame its header describes, and a frame right
//      after it decodes. An uncompressed frame is not larger than that.
//   5. Data that only starts like a frame header (an AAC ADTS frame's FF F9) is rejected.
//   6. A header field coded as "see STREAMINFO" is invalid with no STREAMINFO, so such a
//      frame is never the first one.
//   7. max_block_size() grows with a longer later block once it decodes, which a buffer sized
//      at HEADER_READY outputs across several calls. A longer frame that fails its CRC
//      doesn't raise it, nor (with CRC checking off) one whose header fails its CRC-8, and a
//      65536-sample block (more than the field holds) is rejected.
//   8. Stray sync bytes just before the first frame can cost that frame, never more.
//   9. With format changes enabled, a change after the first frame is reported as in any
//      stream.
//  10. reset() keeps the sync search limit and clears the stream's state, the bytes an earlier
//      search skipped included.
//  11. With a limit, a "fLaC" stream behind other data (an ID3v2 tag) decodes from its first
//      frame like a stream with no STREAMINFO; without one it is rejected.
//  12. A search that passes the limit fails at the same byte at every chunk size.
//  13. A 32-bit stereo stream with a 33-bit side channel decodes, including a longer block
//      after the first, which grows the side channel's buffer.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "synthetic_stream.h"

#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

int synthetic::g_failures = 0;

namespace {

using namespace synthetic;  // NOLINT(google-build-using-namespace)

// Bytes that can't hold a frame sync code (no 0xFF), like the start of file 11 in the
// conformance suite
std::vector<uint8_t> junk(size_t length) {
    std::vector<uint8_t> bytes(length);
    for (size_t i = 0; i < length; ++i) {
        bytes[i] = static_cast<uint8_t>((i * 37 + 11) % 255);
    }
    return bytes;
}

// The result of decoding a whole stream: the first fatal or other error, or SUCCESS
FLACDecoderResult first_error(const DecodeRun& run) {
    return run.errors.empty() ? micro_flac::FLAC_DECODER_SUCCESS : run.errors[0];
}

void expect_first_frame_adopted(const DecodeRun& run, const SyntheticStream& stream,
                                const RunConfig& cfg) {
    EXPECT(run.header_ready_positions.size() == 1 &&
               run.header_ready_positions[0] == stream.frame_ends[0],
           "HEADER_READY must come once, at the end of the first frame (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    const FLACStreamInfo& info = run.header_ready_info;
    EXPECT(format_of(info) == stream.formats[0] && info.min_block_size() == stream.block_sizes[0] &&
               info.max_block_size() == stream.block_sizes[0],
           "stream info must be the first frame's (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(info.total_samples_per_channel() == 0 && md5_is(info, 0),
           "total samples and MD5 must be 0 (unknown) (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
}

// A stream that starts with a frame decodes with the default limit of 0, CRC checks on or off
void test_starts_with_frame(const RunConfig& cfg) {
    SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K, MONO_16_44K});
    for (bool crc_check : {true, false}) {
        DecodeRun run = run_decoder(stream, cfg, crc_check);
        expect_first_frame_adopted(run, stream, cfg);
        EXPECT(run.errors.empty(), "unexpected error %d (crc %d, chunk %zu, frames %u)",
               static_cast<int>(first_error(run)), crc_check, cfg.chunk_size, cfg.output_frames);
        EXPECT(run.change_positions.empty(), "the first frame must not report a change");
        expect_frames(run, stream, all_frames(stream), cfg);
    }
}

// Bytes before the first frame: skipped up to the limit, rejected one byte past it
void test_prefix_limit(const RunConfig& cfg) {
    const size_t prefix = 300;
    SyntheticStream stream = build_headerless({STEREO_16_44K, STEREO_16_44K}, junk(prefix));

    DecodeRun run = run_decoder(stream, cfg, true, prefix);
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d with the limit at the prefix (chunk %zu)",
           static_cast<int>(first_error(run)), cfg.chunk_size);
    expect_frames(run, stream, all_frames(stream), cfg);

    for (size_t limit : {size_t{0}, prefix - 1}) {
        DecodeRun short_run = run_decoder(stream, cfg, true, limit);
        EXPECT(short_run.header_ready_positions.empty() && short_run.frames.empty() &&
                   first_error(short_run) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
               "limit %zu < %zu-byte prefix must return INPUT_INVALID, got %d (chunk %zu)", limit,
               prefix, static_cast<int>(first_error(short_run)), cfg.chunk_size);
    }
}

// A frame whose header passes its CRC-8 but whose data fails its CRC-16 isn't the first
// frame, even with CRC checking off; its bytes count toward the limit
void test_false_frame_skipped(const RunConfig& cfg) {
    std::vector<uint8_t> prefix = junk(50);
    size_t payload = 0;
    // A longer block in more channels than the real frames: none of it may reach the stream info
    std::vector<uint8_t> fake = make_frame(0, STEREO_24_44K, 0, 4096, &payload);
    fake[payload] ^= 0x01;  // Corrupt its value: header CRC-8 good, frame CRC-16 bad
    prefix.insert(prefix.end(), fake.begin(), fake.end());
    SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K}, prefix);

    for (bool crc_check : {true, false}) {
        DecodeRun run = run_decoder(stream, cfg, crc_check, prefix.size());
        expect_first_frame_adopted(run, stream, cfg);
        EXPECT(run.errors.empty(), "unexpected error %d (crc %d, chunk %zu)",
               static_cast<int>(first_error(run)), crc_check, cfg.chunk_size);
        expect_frames(run, stream, all_frames(stream), cfg);

        DecodeRun short_run = run_decoder(stream, cfg, crc_check, prefix.size() - 1);
        EXPECT(short_run.frames.empty() &&
                   first_error(short_run) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
               "the false frame's bytes must count toward the limit (crc %d, chunk %zu)", crc_check,
               cfg.chunk_size);
    }
}

// A false frame of 8 channels claims a sample buffer the mono stream has no use for
void test_false_frame_buffer_freed() {
    std::vector<uint8_t> prefix = make_frame(0, {44100, 8, 24}, 0, 4096);
    prefix.back() ^= 0x01;  // CRC-16
    const SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K}, prefix);
    const RunConfig cfg{SIZE_MAX, 0, false};
    FLACDecoder decoder;
    decoder.set_sync_search_limit(prefix.size());
    const DecodeRun run = run_decoder(decoder, stream, cfg);
    expect_frames(run, stream, all_frames(stream), cfg);
    EXPECT(decoder.subframes_.frame_buffer_capacity_ == BLOCK_SIZE * 2,
           "a false frame left the sample buffer at %zu bytes",
           decoder.subframes_.frame_buffer_capacity_);
}

// A header that fails its CRC-8 because the first frame starts inside it
void test_frame_starts_in_bad_header(const RunConfig& cfg) {
    // An 8-byte header: the first frame's first 3 bytes are its 16-bit block size and CRC-8
    const std::vector<uint8_t> prefix = {0xFF, 0xF8, 0x79, 0x08, 0x00};
    const SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K}, prefix);
    EXPECT(calculate_crc8(stream.bytes.data(), 7) != stream.bytes[7], "the header is valid");
    const DecodeRun run = run_decoder(stream, cfg, true, prefix.size());
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu)",
           static_cast<int>(first_error(run)), cfg.chunk_size);
    expect_frames(run, stream, all_frames(stream), cfg);
}

// A first frame whose samples are stored uncompressed, the largest an encoder writes: in
// left-side stereo, so that the second channel has 17 bits a sample
void test_uncompressed_first_frame(const RunConfig& cfg) {
    SyntheticStream stream = build_headerless({STEREO_16_44K});
    const int32_t left = frame_value(0, 0, 16);
    const int32_t right = frame_value(0, 1, 16);
    BitWriter writer;
    writer.bytes.assign(stream.bytes.begin(), stream.bytes.begin() + 5);
    writer.bytes[3] = static_cast<uint8_t>(0x80 | (writer.bytes[3] & 0x0F));  // Left-side
    writer.put(calculate_crc8(writer.bytes.data(), writer.bytes.size()), 8);
    for (uint32_t ch = 0; ch < 2; ++ch) {
        writer.put(0x02, 8);  // Verbatim subframe, no wasted bits
        for (uint32_t i = 0; i < BLOCK_SIZE; ++i) {
            writer.put_signed(ch == 0 ? left : left - right, 16 + ch);
        }
    }
    append_be(writer.bytes, update_crc16(0, writer.bytes.data(), writer.bytes.size()), 2);
    stream.bytes = writer.bytes;
    stream.frame_ends[0] = stream.bytes.size();
    const DecodeRun run = run_decoder(stream, cfg);
    expect_first_frame_adopted(run, stream, cfg);
    expect_frames(run, stream, all_frames(stream), cfg);
}

// A candidate cut off at the largest frame its header describes leaves nothing behind: the frame
// right after it decodes
void test_frame_after_cut_off_candidate(const RunConfig& cfg) {
    const std::vector<uint8_t> frame = make_frame(0, MONO_16_44K, 0, BLOCK_SIZE);
    std::vector<uint8_t> prefix(frame.begin(), frame.begin() + 6);
    prefix.push_back(0x10);  // FIXED order 0, then an endless unary run
    // The header, 17 bits a sample, the subframe header and wasted-bits count, and the CRC-16
    prefix.resize(6 + ((BLOCK_SIZE * 17 + 8 + 16 + 7) / 8) + 2, 0x00);
    const SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K}, prefix);
    const DecodeRun run = run_decoder(stream, cfg, true, prefix.size());
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu)",
           static_cast<int>(first_error(run)), cfg.chunk_size);
    expect_frames(run, stream, all_frames(stream), cfg);
}

// A candidate that fails in its first subframe header (a reserved subframe type) ends right
// after that byte, whatever the chunking: the limit it needs is the same at every chunk size
void test_failed_candidate_mid_subframe(const RunConfig& cfg) {
    std::vector<uint8_t> prefix = junk(2);
    const std::vector<uint8_t> frame = make_frame(0, MONO_16_44K, 0, BLOCK_SIZE);
    prefix.insert(prefix.end(), frame.begin(), frame.begin() + 6);  // A valid header
    prefix.push_back(0x04);  // Subframe type 000010: reserved
    SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K, MONO_16_44K}, prefix);

    DecodeRun run = run_decoder(stream, cfg, true, prefix.size());
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu, frames %u)",
           static_cast<int>(first_error(run)), cfg.chunk_size, cfg.output_frames);
    expect_frames(run, stream, all_frames(stream), cfg);

    DecodeRun short_run = run_decoder(stream, cfg, true, prefix.size() - 1);
    EXPECT(short_run.frames.empty() &&
               first_error(short_run) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
           "the candidate must end after its failing byte (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
}

// A limit below the 4 detection bytes, passed by them alone: the search must fail there, not
// scan the rest of the input first, whatever the chunking
void test_limit_within_detection_bytes(const RunConfig& cfg) {
    const std::vector<uint8_t> bytes = junk(100000);
    for (size_t limit : {size_t{0}, size_t{2}, size_t{3}}) {
        FLACDecoder decoder;
        decoder.set_sync_search_limit(limit);
        size_t pos = 0;
        FLACDecoderResult result = micro_flac::FLAC_DECODER_NEED_MORE_DATA;
        while (pos < bytes.size() && result == micro_flac::FLAC_DECODER_NEED_MORE_DATA) {
            const size_t len = std::min(cfg.chunk_size, bytes.size() - pos);
            size_t consumed = 0;
            size_t samples = 0;
            result = decoder.decode(bytes.data() + pos, len, static_cast<uint8_t*>(nullptr), 0,
                                    consumed, samples);
            pos += consumed;
        }
        EXPECT(result == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID && pos <= 4,
               "limit %zu: result %d after %zu bytes (chunk %zu)", limit, static_cast<int>(result),
               pos, cfg.chunk_size);
    }
}

// Feed `bytes` in `chunk_size` pieces until the search fails; returns the bytes consumed by
// then (SIZE_MAX if it never failed with INPUT_INVALID)
size_t input_invalid_position(const std::vector<uint8_t>& bytes, size_t limit, size_t chunk_size) {
    FLACDecoder decoder;
    decoder.set_sync_search_limit(limit);
    size_t pos = 0;
    FLACDecoderResult result = micro_flac::FLAC_DECODER_NEED_MORE_DATA;
    while (pos < bytes.size() && result == micro_flac::FLAC_DECODER_NEED_MORE_DATA) {
        const size_t len = std::min(chunk_size, bytes.size() - pos);
        size_t consumed = 0;
        size_t samples = 0;
        result = decoder.decode(bytes.data() + pos, len, static_cast<uint8_t*>(nullptr), 0,
                                consumed, samples);
        pos += consumed;
    }
    return result == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID ? pos : SIZE_MAX;
}

// The search fails at the same byte however the input is chunked: a header that fails its
// CRC-8, prefixes full of partial sync codes at limits around their length, and a candidate
// that runs to its size cap
void test_error_position_independent_of_chunking() {
    std::vector<std::pair<std::vector<uint8_t>, size_t>> cases;
    std::vector<uint8_t> bad_header = {0xFF, 0xF8, 0x19, 0x08};
    bad_header.resize(bad_header.size() + 17, 0x00);
    cases.emplace_back(bad_header, 0);

    std::vector<uint8_t> syncs = {0xFF, 0x00, 0xFF, 0xFF, 0xF8, 0x12, 0x34, 0xFF, 0xF9, 0xFF,
                                  0xF8, 0xFF, 0xFF, 0xFF, 0xF8, 0xC9, 0x08, 0x00, 0x00};
    syncs.resize(syncs.size() + 300, 0x00);
    for (size_t limit = 0; limit <= 40; ++limit) {
        cases.emplace_back(syncs, limit);
    }

    std::vector<uint8_t> endless = junk(3);
    const std::vector<uint8_t> frame = make_frame(0, MONO_16_44K, 0, BLOCK_SIZE);
    endless.insert(endless.end(), frame.begin(), frame.begin() + 6);
    endless.push_back(0x10);  // FIXED order 0, then an endless unary run
    endless.resize(endless.size() + 5000, 0x00);
    cases.emplace_back(endless, 3);

    for (const auto& test_case : cases) {
        const size_t whole = input_invalid_position(test_case.first, test_case.second, SIZE_MAX);
        EXPECT(whole != SIZE_MAX, "limit %zu: the search must fail", test_case.second);
        for (size_t chunk_size : {size_t{1}, size_t{2}, size_t{3}, size_t{7}, size_t{64}}) {
            const size_t chunked =
                input_invalid_position(test_case.first, test_case.second, chunk_size);
            EXPECT(chunked == whole,
                   "limit %zu: failed after %zu bytes in %zu-byte chunks, %zu "
                   "whole",
                   test_case.second, chunked, chunk_size, whole);
        }
    }
}

// A candidate failing in its residual, after its warm-up samples were read across calls:
// FIXED order 1 with a Rice partition order (15) that doesn't divide the block size
void test_failed_candidate_in_residual(const RunConfig& cfg) {
    std::vector<uint8_t> prefix = junk(2);
    const std::vector<uint8_t> frame = make_frame(0, MONO_16_44K, 0, BLOCK_SIZE);
    prefix.insert(prefix.end(), frame.begin(), frame.begin() + 6);  // A valid header
    // Subframe: FIXED order 1; 16-bit warm-up sample; residual method 0, partition order 15
    prefix.insert(prefix.end(), {0x12, 0x00, 0x05, 0x3C});
    SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K}, prefix);

    DecodeRun run = run_decoder(stream, cfg, true, prefix.size());
    expect_first_frame_adopted(run, stream, cfg);
    expect_frames(run, stream, all_frames(stream), cfg);
    DecodeRun short_run = run_decoder(stream, cfg, true, prefix.size() - 1);
    EXPECT(short_run.frames.empty() &&
               first_error(short_run) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
           "the candidate must end after its failing byte (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
}

// A candidate whose data keeps a residual's unary run going (zeros) must not hold the search
// open: it stops at the largest frame its header describes, then the limit applies
void test_endless_candidate_stops(const RunConfig& cfg) {
    std::vector<uint8_t> bytes = junk(3);
    const std::vector<uint8_t> frame = make_frame(0, MONO_16_44K, 0, BLOCK_SIZE);
    bytes.insert(bytes.end(), frame.begin(), frame.begin() + 6);  // 192 samples, mono 16-bit
    bytes.push_back(0x10);                                        // FIXED order 0
    bytes.resize(bytes.size() + 200000, 0x00);  // Rice parameter 0, then one endless unary run

    for (size_t limit : {size_t{0}, size_t{3}, size_t{1000}}) {
        FLACDecoder decoder;
        decoder.set_sync_search_limit(limit);
        size_t pos = 0;
        FLACDecoderResult result = micro_flac::FLAC_DECODER_NEED_MORE_DATA;
        while (pos < bytes.size() && result == micro_flac::FLAC_DECODER_NEED_MORE_DATA) {
            const size_t len = std::min(cfg.chunk_size, bytes.size() - pos);
            size_t consumed = 0;
            size_t samples = 0;
            result = decoder.decode(bytes.data() + pos, len, static_cast<uint8_t*>(nullptr), 0,
                                    consumed, samples);
            pos += consumed;
        }
        // The candidate may read the largest 192-sample mono 16-bit frame (420 bytes); a
        // chunk may carry the search a little further before the call returns
        const size_t bound = limit + 420 + std::min(cfg.chunk_size, size_t{4096});
        EXPECT(result == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID && pos <= bound,
               "limit %zu: result %d after %zu bytes (bound %zu, chunk %zu)", limit,
               static_cast<int>(result), pos, bound, cfg.chunk_size);
    }
}

// Stray 0xFF bytes and partial sync codes before the first frame are skipped. Every one is at
// least 16 bytes before the frame, except a lone 0xFF just before it, which can't start a sync
// code with the frame's own 0xFF.
void test_prefix_with_sync_bytes(const RunConfig& cfg) {
    std::vector<uint8_t> prefix = {0xFF, 0x00, 0xFF, 0xFF, 0xF8, 0x12, 0x34, 0xFF, 0xF9, 0xFF,
                                   0xF8, 0xFF, 0xFF, 0xFF, 0xF8, 0xC9, 0x08, 0x00, 0x00};
    const std::vector<uint8_t> gap = junk(16);
    prefix.insert(prefix.end(), gap.begin(), gap.end());
    prefix.push_back(0xFF);
    SyntheticStream stream = build_headerless({STEREO_16_44K, STEREO_16_44K}, prefix);

    DecodeRun run = run_decoder(stream, cfg, true, prefix.size());
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu, frames %u)",
           static_cast<int>(first_error(run)), cfg.chunk_size, cfg.output_frames);
    expect_frames(run, stream, all_frames(stream), cfg);
}

// A sync code just before the first frame starts a candidate header that runs into the frame.
// The search may then lose the frame (see set_sync_search_limit()), but nothing after it.
void test_stray_sync_before_frame(const RunConfig& cfg) {
    const std::vector<uint8_t> prefix = {0x01, 0x02, 0xFF, 0xF8, 0xFF};
    SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K, MONO_16_44K}, prefix);
    DecodeRun run = run_decoder(stream, cfg, true, 64);
    const bool from_first = !run.header_ready_positions.empty() &&
                            run.header_ready_positions[0] == stream.frame_ends[0];
    const bool from_second = !run.header_ready_positions.empty() &&
                             run.header_ready_positions[0] == stream.frame_ends[1];
    EXPECT(run.errors.empty() && (from_first || from_second),
           "decoding must start at frame 0 or 1 (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    expect_frames(run, stream,
                  from_first ? std::vector<size_t>{0, 1, 2} : std::vector<size_t>{1, 2}, cfg);
}

// Input that ends within the limit before any frame is not an error: the decoder waits for
// more (end of input then means no stream was found)
void test_input_ends_within_limit(const RunConfig& cfg) {
    SyntheticStream stream;
    stream.bytes = junk(100);
    DecodeRun run = run_decoder(stream, cfg, true, 1000);
    EXPECT(run.header_ready_positions.empty() && run.errors.empty() && run.frames.empty(),
           "junk within the limit must only need more data (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
}

// An MPEG-2 AAC ADTS stream starts with FF F9, FLAC's variable block size sync code
void test_adts_rejected(const RunConfig& cfg) {
    SyntheticStream stream;
    for (int frame = 0; frame < 20; ++frame) {
        // ADTS header: sync FFF, MPEG-2, layer 0, no CRC; AAC LC, 44.1 kHz, stereo, 64 bytes
        const std::vector<uint8_t> header = {0xFF, 0xF9, 0x50, 0x80, 0x08, 0x1F, 0xFC};
        stream.bytes.insert(stream.bytes.end(), header.begin(), header.end());
        for (size_t i = header.size(); i < 64; ++i) {
            stream.bytes.push_back(static_cast<uint8_t>(i * 13 + frame));
        }
    }
    // Within the stream's 1280 bytes, so the search ends rather than waits for more input
    for (size_t limit : {size_t{0}, size_t{512}}) {
        DecodeRun run = run_decoder(stream, cfg, true, limit);
        EXPECT(run.header_ready_positions.empty() && run.frames.empty() &&
                   first_error(run) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
               "ADTS data must return INPUT_INVALID, got %d (limit %zu, chunk %zu)",
               static_cast<int>(first_error(run)), limit, cfg.chunk_size);
    }
}

// A frame with a field coded as "see STREAMINFO" can't start a stream with no STREAMINFO;
// the search skips it for the next frame
void test_streaminfo_code_invalid(const RunConfig& cfg) {
    for (uint8_t field : {RATE_FROM_STREAMINFO, DEPTH_FROM_STREAMINFO}) {
        const std::vector<uint8_t> coded = make_frame(0, MONO_16_44K, field, BLOCK_SIZE);
        SyntheticStream stream = build_headerless({MONO_16_44K, MONO_16_44K}, coded);

        DecodeRun no_search = run_decoder(stream, cfg, true, 0);
        EXPECT(no_search.frames.empty() &&
                   first_error(no_search) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
               "a code-0 field (%u) must not start the stream (chunk %zu)", field, cfg.chunk_size);

        DecodeRun run = run_decoder(stream, cfg, true, coded.size());
        expect_first_frame_adopted(run, stream, cfg);
        expect_frames(run, stream, all_frames(stream), cfg);
    }
}

// A longer block raises max_block_size(); a buffer sized at HEADER_READY takes it across calls
void test_block_size_grows(const RunConfig& cfg) {
    SyntheticStream stream =
        build_headerless({STEREO_16_44K, STEREO_16_44K, STEREO_16_44K, STEREO_16_44K}, {},
                         {BLOCK_SIZE, 576, BLOCK_SIZE, 256});
    FLACDecoder decoder;
    DecodeRun run = run_decoder(decoder, stream, cfg);
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu, frames %u)",
           static_cast<int>(first_error(run)), cfg.chunk_size, cfg.output_frames);
    EXPECT(decoder.get_stream_info().max_block_size() == 576 &&
               decoder.get_stream_info().min_block_size() == BLOCK_SIZE,
           "max_block_size() must grow to 576, min stays the first frame's (got %u/%u)",
           decoder.get_stream_info().min_block_size(), decoder.get_stream_info().max_block_size());
    expect_frames(run, stream, all_frames(stream), cfg);
}

// A longer frame raises max_block_size() only once it decodes: a corrupt one doesn't, and a
// 65536-sample block, which max_block_size() can't hold, is rejected outright
void test_block_size_checked(const RunConfig& cfg) {
    SyntheticStream corrupt = build_headerless({MONO_16_44K, MONO_16_44K, MONO_16_44K}, {},
                                               {BLOCK_SIZE, 576, BLOCK_SIZE});
    corrupt.bytes[corrupt.frame_payload[1]] ^= 0x01;  // Frame 1 fails its CRC-16
    FLACDecoder decoder;
    DecodeRun run = run_decoder(decoder, corrupt, cfg);
    EXPECT(run.errors.size() == 1 && run.errors[0] == micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH,
           "expected one CRC_MISMATCH (chunk %zu, frames %u)", cfg.chunk_size, cfg.output_frames);
    EXPECT(decoder.get_stream_info().max_block_size() == BLOCK_SIZE,
           "a corrupt longer frame raised max_block_size() to %u (chunk %zu, frames %u)",
           decoder.get_stream_info().max_block_size(), cfg.chunk_size, cfg.output_frames);
    expect_frames(run, corrupt, {0, 2}, cfg);

    SyntheticStream huge = build_headerless({MONO_16_44K, MONO_16_44K, MONO_16_44K}, {},
                                            {BLOCK_SIZE, 65536, BLOCK_SIZE});
    FLACDecoder huge_decoder;
    DecodeRun huge_run = run_decoder(huge_decoder, huge, cfg);
    // The rejected header leaves its frame's data to resync past (SYNC_NOT_FOUND follows)
    EXPECT(!huge_run.errors.empty() &&
               huge_run.errors[0] == micro_flac::FLAC_DECODER_ERROR_BAD_BLOCK_SIZE &&
               huge_decoder.get_stream_info().max_block_size() == BLOCK_SIZE,
           "a 65536-sample block must return BAD_BLOCK_SIZE (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    expect_frames(huge_run, huge, {0, 2}, cfg);

    // With CRC checking off, a header whose block size field is corrupt (CRC-8 mismatch)
    // must not raise max_block_size() either
    SyntheticStream bad_field = build_headerless({MONO_16_44K, MONO_16_44K, MONO_16_44K});
    bad_field.bytes[bad_field.frame_ends[0] + 2] =
        static_cast<uint8_t>((12 << 4) | sample_rate_code(MONO_16_44K.sample_rate));  // 4096
    FLACDecoder crc_off;
    crc_off.set_crc_check_enabled(false);
    DecodeRun crc_off_run = run_decoder(crc_off, bad_field, cfg);
    EXPECT(!crc_off_run.errors.empty() &&
               crc_off_run.errors[0] == micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH &&
               crc_off.get_stream_info().max_block_size() == BLOCK_SIZE,
           "a corrupt block size field raised max_block_size() to %u with CRC off (chunk %zu)",
           crc_off.get_stream_info().max_block_size(), cfg.chunk_size);

    // As the first frame: never adopted, and skipped when the limit covers it
    const std::vector<uint8_t> first = make_frame(0, MONO_16_44K, 0, 65536);
    SyntheticStream after = build_headerless({MONO_16_44K, MONO_16_44K}, first);
    DecodeRun no_search = run_decoder(after, cfg, true, 0);
    EXPECT(no_search.frames.empty() &&
               first_error(no_search) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
           "a 65536-sample first frame must not start the stream (chunk %zu)", cfg.chunk_size);
    DecodeRun skipped = run_decoder(after, cfg, true, first.size());
    expect_first_frame_adopted(skipped, after, cfg);
    expect_frames(skipped, after, all_frames(after), cfg);
}

// A 32-bit stereo frame coded left/side: constant subframes, the side channel 33 bits wide
std::vector<uint8_t> make_left_side_frame(size_t index, uint32_t block_size, int32_t left,
                                          int32_t right) {
    std::vector<uint8_t> frame = {
        0xFF, 0xF8,
        static_cast<uint8_t>((block_size_code(block_size) << 4) | sample_rate_code(44100)),
        static_cast<uint8_t>((8 << 4) | (7 << 1)),  // LEFT_SIDE, 32-bit
        static_cast<uint8_t>(index)};
    frame.push_back(calculate_crc8(frame.data(), frame.size()));
    const int64_t side = static_cast<int64_t>(left) - right;
    BitWriter bits;
    bits.put(0x00, 8);  // Constant subframe, no wasted bits
    bits.put(static_cast<uint32_t>(left), 32);
    bits.put(0x00, 8);
    bits.put(static_cast<uint64_t>(side) & ((uint64_t{1} << 33) - 1), 33);
    bits.align();
    frame.insert(frame.end(), bits.bytes.begin(), bits.bytes.end());
    append_be(frame, update_crc16(0, frame.data(), frame.size()), 2);
    return frame;
}

// A headerless 32-bit left/side stream, its second block longer than the first: the 33-bit
// side channel's buffer is sized from the frame's block, then grows with it
void test_32bit_side_channel(const RunConfig& cfg) {
    const Format stereo_32{44100, 2, 32};
    const std::vector<uint32_t> block_sizes = {BLOCK_SIZE, 576, BLOCK_SIZE};
    // Left and right far apart, so the side (left - right) needs all 33 bits
    const std::vector<std::pair<int32_t, int32_t>> values = {
        {INT32_MAX - 7, INT32_MIN + 3}, {INT32_MIN + 11, INT32_MAX - 5}, {123456789, -987654321}};
    SyntheticStream stream;
    for (size_t i = 0; i < block_sizes.size(); ++i) {
        const std::vector<uint8_t> frame =
            make_left_side_frame(i, block_sizes[i], values[i].first, values[i].second);
        stream.bytes.insert(stream.bytes.end(), frame.begin(), frame.end());
        stream.formats.push_back(stereo_32);
        stream.block_sizes.push_back(block_sizes[i]);
        stream.frame_ends.push_back(stream.bytes.size());
    }

    FLACDecoder decoder;
    DecodeRun run = run_decoder(decoder, stream, cfg);
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu, frames %u)",
           static_cast<int>(first_error(run)), cfg.chunk_size, cfg.output_frames);
    EXPECT(decoder.get_stream_info().max_block_size() == 576,
           "max_block_size() must grow to 576, got %u", decoder.get_stream_info().max_block_size());
    EXPECT(run.frames.size() == values.size(), "decoded %zu/%zu frames (chunk %zu, frames %u)",
           run.frames.size(), values.size(), cfg.chunk_size, cfg.output_frames);
    for (size_t i = 0; i < run.frames.size() && i < values.size(); ++i) {
        const std::vector<std::vector<int32_t>>& channels = run.frames[i].channels;
        const int32_t expected[2] = {values[i].first, values[i].second};
        for (size_t ch = 0; ch < 2 && ch < channels.size(); ++ch) {
            const bool all_match = channels[ch].size() == block_sizes[i] &&
                                   std::all_of(channels[ch].begin(), channels[ch].end(),
                                               [&](int32_t v) { return v == expected[ch]; });
            EXPECT(all_match, "frame %zu ch %zu: not all %d (chunk %zu, frames %u, 32bit %d)", i,
                   ch, expected[ch], cfg.chunk_size, cfg.output_frames, cfg.output_32bit);
        }
    }
}

// With format changes enabled, a change in a stream with no STREAMINFO is reported as in any
// other
void test_format_change(const RunConfig& cfg) {
    SyntheticStream stream =
        build_headerless({MONO_16_44K, MONO_16_44K, STEREO_24_44K, STEREO_24_44K}, junk(10));
    DecodeRun run = run_decoder(stream, cfg, true, 10);
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu, frames %u)",
           static_cast<int>(first_error(run)), cfg.chunk_size, cfg.output_frames);
    EXPECT(run.change_positions.size() == 1 && run.change_positions[0] == stream.frame_ends[2] &&
               run.change_formats[0] == STEREO_24_44K,
           "expected one change at frame 2 (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(run.kept_totals_on_change, "a change set a total sample count or MD5");
    expect_frames(run, stream, all_frames(stream), cfg);
}

// A "fLaC" stream behind an ID3v2 tag: rejected by default, and with a limit decoded from its
// first frame like a stream with no STREAMINFO (the STREAMINFO block is skipped with the tag)
void test_flac_behind_tag(const RunConfig& cfg) {
    const SyntheticStream inner = build_stream(STEREO_16_44K, {STEREO_16_44K, STEREO_16_44K});
    std::vector<uint8_t> tag = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 20};
    const std::vector<uint8_t> tag_body = junk(20);
    tag.insert(tag.end(), tag_body.begin(), tag_body.end());
    const size_t frames_start = inner.frame_ends[0] - (inner.frame_ends[1] - inner.frame_ends[0]);
    std::vector<uint8_t> prefix = tag;
    prefix.insert(prefix.end(), inner.bytes.begin(), inner.bytes.begin() + frames_start);
    SyntheticStream stream = build_headerless({STEREO_16_44K, STEREO_16_44K}, prefix);

    DecodeRun rejected = run_decoder(stream, cfg, true, 0);
    EXPECT(rejected.frames.empty() &&
               first_error(rejected) == micro_flac::FLAC_DECODER_ERROR_INPUT_INVALID,
           "a tagged stream must be rejected without a limit (chunk %zu)", cfg.chunk_size);

    DecodeRun run = run_decoder(stream, cfg, true, 1000);
    expect_first_frame_adopted(run, stream, cfg);
    EXPECT(run.errors.empty(), "unexpected error %d (chunk %zu, frames %u)",
           static_cast<int>(first_error(run)), cfg.chunk_size, cfg.output_frames);
    expect_frames(run, stream, all_frames(stream), cfg);
}

// reset() keeps the limit and forgets the previous stream: a stream with STREAMINFO, then
// a headerless one with a prefix as long as the limit, twice, then the first again
void test_reset() {
    const RunConfig cfg{SIZE_MAX, 0, false};
    SyntheticStream with_header = build_stream(MONO_8_48K, {MONO_8_48K, MONO_8_48K});
    SyntheticStream headerless = build_headerless({STEREO_16_44K, STEREO_16_44K}, junk(20));

    FLACDecoder decoder;
    decoder.set_sync_search_limit(20);
    DecodeRun first = run_decoder(decoder, with_header, cfg);
    EXPECT(first.errors.empty() &&
               first.header_ready_info.total_samples_per_channel() == STREAMINFO_TOTAL_SAMPLES,
           "a stream with STREAMINFO must decode as usual with a limit set");
    expect_frames(first, with_header, all_frames(with_header), cfg);

    decoder.reset();
    EXPECT(decoder.get_sync_search_limit() == 20, "reset() must keep the sync search limit");
    for (int i = 0; i < 2; ++i) {
        DecodeRun second = run_decoder(decoder, headerless, cfg);
        expect_first_frame_adopted(second, headerless, cfg);
        expect_frames(second, headerless, all_frames(headerless), cfg);
        decoder.reset();
    }

    DecodeRun third = run_decoder(decoder, with_header, cfg);
    EXPECT(third.errors.empty() && third.header_ready_info.max_block_size() == BLOCK_SIZE &&
               third.header_ready_info.total_samples_per_channel() == STREAMINFO_TOTAL_SAMPLES,
           "after a headerless stream, reset() must restore STREAMINFO handling");
    expect_frames(third, with_header, all_frames(with_header), cfg);
}

}  // namespace

int main() {
    for (size_t chunk_size : {SIZE_MAX, size_t{7}, size_t{1}}) {
        // A whole-block buffer, and buffers of 1 and 5 interleaved frames, for both overloads
        for (uint32_t output_frames : {0U, 1U, 5U}) {
            for (bool output_32bit : {false, true}) {
                const RunConfig cfg{chunk_size, output_frames, output_32bit};
                test_starts_with_frame(cfg);
                test_prefix_limit(cfg);
                test_false_frame_skipped(cfg);
                test_frame_starts_in_bad_header(cfg);
                test_uncompressed_first_frame(cfg);
                test_frame_after_cut_off_candidate(cfg);
                test_failed_candidate_mid_subframe(cfg);
                test_failed_candidate_in_residual(cfg);
                test_endless_candidate_stops(cfg);
                test_limit_within_detection_bytes(cfg);
                test_prefix_with_sync_bytes(cfg);
                test_stray_sync_before_frame(cfg);
                test_input_ends_within_limit(cfg);
                test_adts_rejected(cfg);
                test_streaminfo_code_invalid(cfg);
                test_block_size_grows(cfg);
                test_block_size_checked(cfg);
                test_format_change(cfg);
                test_flac_behind_tag(cfg);
                test_32bit_side_channel(cfg);
            }
        }
    }
    test_reset();
    test_false_frame_buffer_freed();
    test_error_position_independent_of_chunking();

    if (synthetic::g_failures == 0) {
        std::printf("All headerless-stream regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", synthetic::g_failures);
    return 1;
}
