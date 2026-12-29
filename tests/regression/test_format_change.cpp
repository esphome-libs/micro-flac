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
//      is rejected with CRC_MISMATCH instead of changing the format, whether format
//      changes are enabled or not (the CRC-8 check comes before FRAME_MISMATCH).
//   8. Header fields coded as "see STREAMINFO" keep meaning the STREAMINFO block's rate
//      and depth after a change, so returning to them through code 0 is a change too.
//   9. With format changes disabled (the default), a frame in another
//      format returns FRAME_MISMATCH with bytes_consumed ending at its header, before its
//      subframes are read; a STREAMINFO with the wrong format rejects the first frame; a
//      stream with no STREAMINFO still takes its first frame's format; Ogg FLAC latches the
//      error; and a stream with no change decodes as with changes enabled. The setting is
//      kept across reset().
//  10. A rejected change leaves the decoder's sample buffer at the stream's size (the test
//      is built with -fno-access-control to read it).
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "synthetic_stream.h"

#include <algorithm>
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

// With CRC checking off, a flipped channel bit in a header must not change the format, and
// fails its CRC-8 before a disabled change could reject it
void test_corrupt_header_crc_off(const RunConfig& cfg, bool format_change) {
    const std::vector<Format> formats = {MONO_16_44K, MONO_16_44K, MONO_16_44K, MONO_16_44K};
    SyntheticStream stream = build_stream(MONO_16_44K, formats);
    const size_t frame1 = stream.frame_ends[0];
    stream.bytes[frame1 + 3] ^= 0x10;  // Channel assignment 0 (mono) -> 1 (stereo)

    DecodeRun run = run_decoder(stream, cfg, false, 0, format_change);
    EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.change_positions.empty(),
           "a corrupt header changed the format (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(!run.errors.empty() && run.errors[0] == micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH,
           "expected CRC_MISMATCH first, got %d (chunk %zu, frames %u, changes %s)",
           run.errors.empty() ? 0 : static_cast<int>(run.errors[0]), cfg.chunk_size,
           cfg.output_frames, format_change ? "enabled" : "disabled");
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

// The first error a run with format changes disabled reports: FRAME_MISMATCH, with the
// stream position at the end of frame `frame`'s header, so none of its subframes was read
void expect_rejected_at(const DecodeRun& run, const SyntheticStream& stream, size_t frame,
                        const RunConfig& cfg) {
    EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.change_positions.empty(), "a rejected change was reported (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(!run.errors.empty() && run.errors[0] == micro_flac::FLAC_DECODER_ERROR_FRAME_MISMATCH,
           "expected FRAME_MISMATCH first, got %d (chunk %zu, frames %u)",
           run.errors.empty() ? 0 : static_cast<int>(run.errors[0]), cfg.chunk_size,
           cfg.output_frames);
    // frame_payload is one byte past the subframe header, which follows the frame header
    const size_t header_end = stream.frame_payload[frame] - 1;
    EXPECT(!run.error_positions.empty() && run.error_positions[0] == header_end,
           "FRAME_MISMATCH at %zu, frame %zu's header ends at %zu (chunk %zu, frames %u)",
           run.error_positions.empty() ? 0 : run.error_positions[0], frame, header_end,
           cfg.chunk_size, cfg.output_frames);
}

// Format changes disabled: a mono stream's stereo frame is rejected at its header, and the
// frames before it decode in the stream's format
void test_change_rejected(const RunConfig& cfg) {
    SyntheticStream stream = build_stream(MONO_16_44K, {MONO_16_44K, MONO_16_44K, STEREO_16_44K});
    DecodeRun run = run_decoder(stream, cfg, true, 0, false);
    expect_rejected_at(run, stream, 2, cfg);
    expect_frames(run, stream, {0, 1}, cfg);

    // Rate and depth changes too, with CRC checking off
    for (const Format& other : {MONO_8_48K, Format{44100, 1, 24}, Format{32000, 1, 16}}) {
        SyntheticStream changed = build_stream(MONO_16_44K, {MONO_16_44K, other});
        DecodeRun changed_run = run_decoder(changed, cfg, false, 0, false);
        expect_rejected_at(changed_run, changed, 1, cfg);
        expect_frames(changed_run, changed, {0}, cfg);
    }
}

// Format changes disabled: a STREAMINFO whose format is wrong rejects the first frame
void test_first_frame_rejected(const RunConfig& cfg) {
    SyntheticStream stream = build_stream(STEREO_24_44K, {MONO_16_44K, MONO_16_44K});
    DecodeRun run = run_decoder(stream, cfg, true, 0, false);
    EXPECT(run.header_ready_positions.size() == 1, "expected HEADER_READY (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    expect_rejected_at(run, stream, 0, cfg);
    expect_frames(run, stream, {}, cfg);
}

// Format changes disabled: a stream with no STREAMINFO takes its first frame's format, and
// rejects a later frame in another
void test_headerless_change_rejected(const RunConfig& cfg) {
    SyntheticStream stream = build_headerless({STEREO_16_44K, STEREO_16_44K, MONO_16_44K});
    DecodeRun run = run_decoder(stream, cfg, true, 0, false);
    EXPECT(run.header_ready_positions.size() == 1 &&
               run.header_ready_positions[0] == stream.frame_ends[0],
           "expected HEADER_READY at the first frame's end (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    expect_rejected_at(run, stream, 2, cfg);
    expect_frames(run, stream, {0, 1}, cfg);
}

// Format changes disabled: a stream that never changes decodes as with them enabled
void test_unchanged_stream_with_changes_disabled(const RunConfig& cfg) {
    SyntheticStream stream = build_stream(STEREO_16_44K, {STEREO_16_44K, STEREO_16_44K});
    DecodeRun run = run_decoder(stream, cfg, true, 0, false);
    EXPECT(!run.invariant_violated, "decode contract violated (chunk %zu, frames %u)",
           cfg.chunk_size, cfg.output_frames);
    EXPECT(run.errors.empty() && run.change_positions.empty(),
           "%zu errors, %zu changes (chunk %zu, frames %u)", run.errors.size(),
           run.change_positions.size(), cfg.chunk_size, cfg.output_frames);
    expect_frames(run, stream, all_frames(stream), cfg);
}

#ifndef MICRO_FLAC_DISABLE_OGG
// In Ogg FLAC a change is reported as in a native stream, and with changes disabled it is
// rejected under its own code and latched: the rest of its packet can't be skipped
void test_ogg_change(const RunConfig& cfg) {
    const SyntheticStream ogg =
        to_ogg(build_stream(MONO_16_44K, {MONO_16_44K, STEREO_16_44K, STEREO_16_44K}));

    DecodeRun enabled = run_decoder(ogg, cfg);
    EXPECT(!enabled.invariant_violated && enabled.errors.empty(),
           "Ogg decode failed: %zu errors (chunk %zu, frames %u)", enabled.errors.size(),
           cfg.chunk_size, cfg.output_frames);
    EXPECT(enabled.change_positions.size() == 1 && enabled.change_formats[0] == STEREO_16_44K,
           "expected one change in Ogg (chunk %zu, frames %u)", cfg.chunk_size, cfg.output_frames);
    expect_frames(enabled, ogg, all_frames(ogg), cfg);

    // The last frame is in the stream's format again: it would decode if the error weren't latched
    const SyntheticStream back =
        to_ogg(build_stream(MONO_16_44K, {MONO_16_44K, STEREO_16_44K, MONO_16_44K}));
    DecodeRun disabled = run_decoder(back, cfg, true, 0, false);
    EXPECT(!disabled.invariant_violated && disabled.change_positions.empty(),
           "a rejected Ogg change was reported (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    EXPECT(disabled.errors.size() >= 2 &&
               std::all_of(disabled.errors.begin(), disabled.errors.end(),
                           [](FLACDecoderResult r) {
                               return r == micro_flac::FLAC_DECODER_ERROR_FRAME_MISMATCH;
                           }),
           "expected FRAME_MISMATCH, latched (chunk %zu, frames %u)", cfg.chunk_size,
           cfg.output_frames);
    expect_frames(disabled, back, {0}, cfg);
}
#endif

// A rejected 8-channel frame in a mono stream allocates nothing: the sample buffer keeps the
// stream's one channel of BLOCK_SIZE 2-byte samples. Enabled, the same frame grows it to 8
// channels.
void test_rejected_change_allocates_nothing() {
    const Format octo{44100, 8, 16};
    SyntheticStream stream = build_stream(MONO_16_44K, {MONO_16_44K, octo});
    for (size_t chunk_size : {SIZE_MAX, size_t{1}}) {
        const RunConfig cfg{chunk_size, 0, false};
        FLACDecoder rejecting;
        DecodeRun run = run_decoder(rejecting, stream, cfg);
        expect_rejected_at(run, stream, 1, cfg);
        EXPECT(rejecting.frame_buffer_capacity_ == BLOCK_SIZE * 2,
               "a rejected frame grew the sample buffer to %zu bytes (chunk %zu)",
               rejecting.frame_buffer_capacity_, chunk_size);

        FLACDecoder decoding;
        decoding.set_format_change_enabled(true);
        DecodeRun decoded = run_decoder(decoding, stream, cfg);
        expect_frames(decoded, stream, all_frames(stream), cfg);
        EXPECT(decoding.frame_buffer_capacity_ == BLOCK_SIZE * octo.channels * 2,
               "a decoded 8-channel frame left the sample buffer at %zu bytes (chunk %zu)",
               decoding.frame_buffer_capacity_, chunk_size);
    }
}

// The setting defaults to disabled, rejecting a change, and is kept across reset()
void test_format_change_setting() {
    SyntheticStream stream = build_stream(MONO_16_44K, {MONO_16_44K, STEREO_16_44K});
    const RunConfig cfg{SIZE_MAX, 0, false};

    FLACDecoder decoder;
    EXPECT(!decoder.is_format_change_enabled(), "format changes enabled by default");
    DecodeRun run = run_decoder(decoder, stream, cfg);
    expect_rejected_at(run, stream, 1, cfg);

    decoder.reset();
    decoder.set_format_change_enabled(true);
    decoder.reset();
    EXPECT(decoder.is_format_change_enabled(), "reset() disabled format changes");
    DecodeRun enabled = run_decoder(decoder, stream, cfg);
    EXPECT(enabled.errors.empty() && enabled.change_positions.size() == 1,
           "expected the change decoded once enabled");
    expect_frames(enabled, stream, all_frames(stream), cfg);
}

// reset() while a frame is held must not hand it out for the next stream
void test_reset_drops_held_frame() {
    SyntheticStream first = build_stream(MONO_16_44K, {MONO_16_44K, STEREO_16_44K});
    SyntheticStream second = build_stream(MONO_8_48K, {MONO_8_48K});

    FLACDecoder decoder;
    decoder.set_format_change_enabled(true);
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
                test_corrupt_header_crc_off(cfg, true);
                test_corrupt_header_crc_off(cfg, false);
                test_streaminfo_coded_fields(cfg);
                test_change_rejected(cfg);
                test_first_frame_rejected(cfg);
                test_headerless_change_rejected(cfg);
                test_unchanged_stream_with_changes_disabled(cfg);
#ifndef MICRO_FLAC_DISABLE_OGG
                test_ogg_change(cfg);
#endif
            }
        }
    }
    test_reset_drops_held_frame();
    test_format_change_setting();
    test_rejected_change_allocates_nothing();

    if (synthetic::g_failures == 0) {
        std::printf("All format-change regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", synthetic::g_failures);
    return 1;
}
