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
//      the new format, with STREAMINFO's total sample count and MD5 kept (they describe
//      the whole stream).
//   2. The whole new-format frame is then pending (get_pending_samples()), and the next
//      calls output it without consuming input, across several calls when the output
//      buffer is smaller than the frame. An old buffer that can't hold one interleaved
//      frame of the new format returns OUTPUT_TOO_SMALL and keeps the frame pending.
//   3. A change in the stream's last frame is output by calls with no input left.
//   4. A changed-format frame that fails its CRC changes nothing; the next frame in
//      that format reports the change.
//   5. A change at the first frame (a wrong STREAMINFO) is reported like any other.
//   6. reset() drops a held frame.
//   7. With CRC checking off, a header whose format fields are corrupt (CRC-8 mismatch)
//      is rejected instead of changing the format.
//   8. Header fields coded as "see STREAMINFO" keep meaning the STREAMINFO block's rate
//      and depth after a change, so returning to them through code 0 is a change too.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "synthetic_stream.h"

#include <cstdint>
#include <cstdio>
#include <vector>

int synthetic::g_failures = 0;

namespace {

using namespace synthetic;  // NOLINT(google-build-using-namespace)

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
    EXPECT(run.kept_totals_on_change,
           "a change cleared STREAMINFO's total samples or MD5 (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.too_small_returns == expected_too_small,
           "%zu OUTPUT_TOO_SMALL returns, expected %zu (chunk %zu, frames %u)",
           run.too_small_returns, expected_too_small, cfg.chunk_size, cfg.output_frames);

    expect_frames(run, stream, all_frames(stream), cfg);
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
// STREAMINFO's format, then STREAM_INFO_CHANGED reports the frames' before any audio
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
           "a first-frame change cleared STREAMINFO's total samples or MD5 (chunk %zu, frames %u)",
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
        expect_frames(run, *stream, all_frames(*stream), cfg);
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

    if (synthetic::g_failures == 0) {
        std::printf("All format-change regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", synthetic::g_failures);
    return 1;
}
