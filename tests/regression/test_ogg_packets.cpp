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

// Regression tests for malformed Ogg FLAC packets.
//
// The Ogg mapping puts exactly one frame in a packet. Bytes after a frame in its packet, or a
// frame that doesn't decode, cost only that packet: the decoder reports one error and resumes
// at the next packet. Checks, at each input chunk size, with whole-block and small output
// buffers, and through both decode() overloads (1 to 4 also with one packet or several on a page,
// and with and without the end-of-stream flag, except after metadata):
//
//   1. A frame with bytes after it is output whole. Then one SYNC_NOT_FOUND, with no samples,
//      and the next frame. The extra bytes may be zeros or another valid frame, follow any
//      frame including the last, and lie on the frame's page or the following ones. A loop that
//      stops when its input and the pending samples run out sees the error for the last packet
//      too, since bytes_consumed ends at the frame.
//      Bytes after the last metadata block are reported in the same way, after HEADER_READY,
//      and don't cost the first frame.
//   2. A frame in a new format is reported and output before the error too.
//   3. A corrupt frame returns its own error once, whatever else its packet holds.
//   4. A packet that ends before its frame does returns one SYNC_NOT_FOUND at its end, and the
//      next packet's frame is not read as the rest of it. That holds for the last packet, and
//      for one whose end only the next page's empty segment marks.
//   5. A valid 255-byte packet, whose end only the next page's empty segment marks, is not
//      mistaken for one with extra bytes. Empty packets are stepped over.
//   6. With no input, a call before the extra bytes are read again asks for more data.
//   7. reset() forgets the rest of a packet, and that the stream was Ogg.
//   8. A first packet that isn't the FLAC mapping's, and a page that isn't one, return a fatal
//      error, which every later call repeats. The mapping's minor version and packet count may
//      hold anything.
//   9. The stream ends where the page with the end-of-stream flag does, whatever follows it:
//      padding, another page, or a chained stream, which decodes after a reset().
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "synthetic_stream.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

int synthetic::g_failures = 0;

#ifndef MICRO_FLAC_DISABLE_OGG
namespace {

using namespace synthetic;  // NOLINT(google-build-using-namespace)

constexpr Format STEREO_8_48K{48000, 2, 8};

constexpr FLACDecoderResult EXTRA_BYTES = micro_flac::FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
constexpr FLACDecoderResult CUT_FRAME = micro_flac::FLAC_DECODER_ERROR_SYNC_NOT_FOUND;

using Bytes = std::vector<uint8_t>;

// An audio packet (under 255 bytes): a frame, then any extra bytes
struct Packet {
    Format format{};
    Bytes frame;
    Bytes extra;
};

std::vector<Packet> make_packets(const std::vector<Format>& formats) {
    std::vector<Packet> packets;
    for (size_t i = 0; i < formats.size(); ++i) {
        packets.push_back({formats[i], make_frame(i, formats[i], 0, BLOCK_SIZE), {}});
    }
    return packets;
}

struct Layout {
    size_t packets_per_page;
    bool eos;  // The last page has the end-of-stream flag
};

SyntheticStream build_ogg(const std::vector<Packet>& packets, const Layout& layout) {
    SyntheticStream stream;
    append_ogg_header(stream.bytes, build_stream(packets[0].format, {}));
    uint32_t sequence = 1;
    for (size_t start = 0; start < packets.size(); start += layout.packets_per_page) {
        const size_t end = std::min(start + layout.packets_per_page, packets.size());
        const size_t body_start = stream.bytes.size() + 27 + (end - start);  // Header, lacing
        Bytes lacing;
        Bytes body;
        for (size_t i = start; i < end; ++i) {
            const Packet& packet = packets[i];
            lacing.push_back(static_cast<uint8_t>(packet.frame.size() + packet.extra.size()));
            body.insert(body.end(), packet.frame.begin(), packet.frame.end());
            stream.frame_ends.push_back(body_start + body.size());
            body.insert(body.end(), packet.extra.begin(), packet.extra.end());
            stream.formats.push_back(packet.format);
            stream.block_sizes.push_back(BLOCK_SIZE);
        }
        const bool last_page = end == packets.size();
        append_ogg_page(stream.bytes, (layout.eos && last_page) ? PAGE_EOS : 0, sequence++, lacing,
                        body);
    }
    return stream;
}

// Appends a packet of any size, one segment to a page
void append_long_packet(Bytes& out, uint8_t flags, uint32_t& sequence, const Bytes& packet) {
    for (size_t start = 0; start <= packet.size(); start += 255) {
        const size_t length = std::min(packet.size() - start, size_t{255});
        const Bytes segment(packet.begin() + static_cast<std::ptrdiff_t>(start),
                            packet.begin() + static_cast<std::ptrdiff_t>(start + length));
        append_ogg_page(out, start == 0 ? flags : PAGE_CONTINUED, sequence++,
                        {static_cast<uint8_t>(length)}, segment);
    }
}

// An error, and how many frames are output before it
struct ExpectedError {
    FLACDecoderResult result;
    size_t frames_before;
};

// Decode with the documented loop and expect exactly these frames and errors, in order, then
// the stream's end. run_decoder() checks that no error comes in the middle of a frame's output.
DecodeRun expect_decode(const SyntheticStream& stream, const std::vector<size_t>& frames,
                        const std::vector<ExpectedError>& errors, bool eos, const char* name,
                        const RunConfig& cfg) {
    const int failures_before = g_failures;
    FLACDecoder decoder;
    decoder.set_format_change_enabled(true);
    const DecodeRun run = run_decoder(decoder, stream, cfg);
    expect_frames(run, stream, frames, cfg);
    EXPECT(run.errors.size() == errors.size(), "%zu errors, expected %zu", run.errors.size(),
           errors.size());
    for (size_t i = 0; i < run.errors.size() && i < errors.size(); ++i) {
        EXPECT(run.errors[i] == errors[i].result && run.error_frames[i] == errors[i].frames_before,
               "error %d after %zu frames, expected %d after %zu", static_cast<int>(run.errors[i]),
               run.error_frames[i], static_cast<int>(errors[i].result), errors[i].frames_before);
    }

    Bytes output(static_cast<size_t>(BLOCK_SIZE) * 8);
    size_t bytes_consumed = 1;
    size_t samples_decoded = 1;
    const FLACDecoderResult result =
        decoder.decode(nullptr, 0, output.data(), output.size(), bytes_consumed, samples_decoded);
    EXPECT(result == (eos ? micro_flac::FLAC_DECODER_END_OF_STREAM
                          : micro_flac::FLAC_DECODER_NEED_MORE_DATA) &&
               bytes_consumed == 0 && samples_decoded == 0,
           "%d after the last input", static_cast<int>(result));
    if (g_failures != failures_before) {
        std::printf("  ^ %s (chunk %zu, frames %u, 32-bit %d, eos %d)\n", name, cfg.chunk_size,
                    cfg.output_frames, cfg.output_32bit, eos);
    }
    return run;
}

void test_extra_bytes(const Layout& layout, const RunConfig& cfg) {
    const std::vector<Packet> clean =
        make_packets({STEREO_16_44K, STEREO_16_44K, STEREO_16_44K, STEREO_16_44K});
    const std::vector<size_t> all = {0, 1, 2, 3};
    expect_decode(build_ogg(clean, layout), all, {}, layout.eos, "no extra bytes", cfg);

    // Zeros, or a second frame: it is not decoded, or its fate would depend on the chunk size
    for (const Bytes& extra : {Bytes(1, 0x00), Bytes(5, 0x00), Bytes(20, 0x00),
                               make_frame(2, STEREO_16_44K, 0, BLOCK_SIZE)}) {
        for (size_t frame : {size_t{0}, size_t{1}, clean.size() - 1}) {
            std::vector<Packet> packets = clean;
            packets[frame].extra = extra;
            expect_decode(build_ogg(packets, layout), all, {{EXTRA_BYTES, frame + 1}}, layout.eos,
                          "extra bytes after one frame", cfg);
        }
        std::vector<Packet> packets = clean;
        std::vector<ExpectedError> errors;
        for (Packet& packet : packets) {
            packet.extra = extra;
            errors.push_back({EXTRA_BYTES, errors.size() + 1});
        }
        expect_decode(build_ogg(packets, layout), all, errors, layout.eos,
                      "extra bytes after every frame", cfg);
    }
}

// The metadata's last packet holds `extra` bytes after its last block: STREAMINFO, or a PADDING
// block in a packet of its own
void test_extra_bytes_after_metadata(size_t extra, bool padding, const RunConfig& cfg) {
    const SyntheticStream native = build_stream(STEREO_16_44K, {STEREO_16_44K, STEREO_16_44K});
    Bytes packet = {0x7F, 'F', 'L', 'A', 'C', 0x01, 0x00, 0x00, 0x00};
    packet.insert(packet.end(), native.bytes.begin(), native.bytes.begin() + STREAMINFO_END);

    SyntheticStream stream = native;
    stream.bytes.clear();
    stream.frame_payload.clear();
    uint32_t sequence = 0;
    uint8_t flags = PAGE_BOS;
    if (padding) {
        packet[9 + 4] &= 0x7F;  // STREAMINFO is not the last block
        append_long_packet(stream.bytes, flags, sequence, packet);
        flags = 0;
        packet = Bytes(255, 0x00);  // Its end is an empty segment on the next page
        packet[0] = 0x81;
        packet[3] = 251;
    }
    const size_t metadata_end = stream.bytes.size() + 28 + packet.size();  // Page header, lacing
    packet.insert(packet.end(), extra, 0x00);
    append_long_packet(stream.bytes, flags, sequence, packet);
    size_t start = STREAMINFO_END;
    for (size_t& frame_end : stream.frame_ends) {
        append_long_packet(stream.bytes, 0, sequence,
                           Bytes(native.bytes.begin() + static_cast<std::ptrdiff_t>(start),
                                 native.bytes.begin() + static_cast<std::ptrdiff_t>(frame_end)));
        start = frame_end;
        frame_end = stream.bytes.size();
    }

    std::vector<ExpectedError> errors;
    if (extra != 0) {
        errors.push_back({EXTRA_BYTES, 0});
    }
    const DecodeRun run =
        expect_decode(stream, {0, 1}, errors, false, "extra bytes after the metadata", cfg);
    EXPECT(run.header_ready_positions == std::vector<size_t>{metadata_end},
           "%zu extra bytes: HEADER_READY at %zu, not %zu (chunk %zu)", extra,
           run.header_ready_positions.empty() ? 0 : run.header_ready_positions[0], metadata_end,
           cfg.chunk_size);
}

void test_extra_bytes_after_format_change(const Layout& layout, const RunConfig& cfg) {
    std::vector<Packet> packets = make_packets({MONO_16_44K, STEREO_16_44K, STEREO_16_44K});
    packets[1].extra = {0x00, 0x00, 0x00};
    expect_decode(build_ogg(packets, layout), {0, 1, 2}, {{EXTRA_BYTES, 2}}, layout.eos,
                  "extra bytes after a format change", cfg);
}

// Frame 1 is corrupt in a way found at a different point each time. Its error is returned once
// and the rest of its packet skipped, so frame 2 decodes.
void test_corrupt_frames(const Layout& layout, const RunConfig& cfg) {
    const std::vector<Packet> clean = make_packets({STEREO_16_44K, STEREO_16_44K, STEREO_16_44K});
    size_t payload = 0;  // First subframe's value; its header is the byte before
    make_frame(1, STEREO_16_44K, 0, BLOCK_SIZE, &payload);

    for (size_t extra : {size_t{0}, size_t{3}, size_t{20}}) {
        std::vector<Packet> packets = clean;
        packets[1].extra = Bytes(extra, 0x00);
        const Bytes frame = packets[1].frame;

        packets[1].frame[payload] ^= 0x01;
        expect_decode(build_ogg(packets, layout), {0, 2},
                      {{micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH, 1}}, layout.eos, "bad CRC-16",
                      cfg);

        packets[1].frame = frame;
        packets[1].frame[payload - 2] ^= 0x01;  // The frame header's last byte
        expect_decode(build_ogg(packets, layout), {0, 2},
                      {{micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH, 1}}, layout.eos, "bad CRC-8",
                      cfg);

        packets[1].frame = frame;
        packets[1].frame[payload - 1] = 0x04;  // Subframe type 2
        expect_decode(build_ogg(packets, layout), {0, 2},
                      {{micro_flac::FLAC_DECODER_ERROR_RESERVED_SUBFRAME_TYPE, 1}}, layout.eos,
                      "reserved subframe type", cfg);

        packets[1].frame = Bytes(12, 0x00);
        expect_decode(build_ogg(packets, layout), {0, 2},
                      {{micro_flac::FLAC_DECODER_ERROR_SYNC_NOT_FOUND, 1}}, layout.eos, "no frame",
                      cfg);

        packets[1].frame[3] = 0xFF;  // A sync code in the rejected header
        packets[1].frame[4] = 0xF8;
        expect_decode(build_ogg(packets, layout), {0, 2},
                      {{micro_flac::FLAC_DECODER_ERROR_SYNC_NOT_FOUND, 1}}, layout.eos,
                      "a sync code but no frame", cfg);
    }
}

// A packet that ends before its frame does: in the CRC-16, a subframe, or the header, down to
// fewer bytes than the header's first check reads
void test_cut_frames(const Layout& layout, const RunConfig& cfg) {
    const std::vector<Packet> clean = make_packets({STEREO_16_44K, STEREO_16_44K, STEREO_16_44K});
    for (size_t cut : {size_t{1}, size_t{2}, size_t{4}, size_t{9}, size_t{11}}) {
        std::vector<Packet> packets = clean;
        packets[1].frame.resize(packets[1].frame.size() - cut);
        expect_decode(build_ogg(packets, layout), {0, 2}, {{CUT_FRAME, 1}}, layout.eos,
                      "frame cut short", cfg);

        packets = clean;
        packets[2].frame.resize(packets[2].frame.size() - cut);
        expect_decode(build_ogg(packets, layout), {0, 1}, {{CUT_FRAME, 2}}, layout.eos,
                      "last frame cut short", cfg);
    }
}

// A frame of stereo 8-bit samples, stored verbatim: 7 header bytes, two subframes of one byte
// and the samples, and the CRC-16. With LONG_FRAME_SAMPLES it is 255 bytes.
constexpr uint32_t LONG_FRAME_SAMPLES = 122;
Bytes make_verbatim_frame(size_t index, uint32_t samples) {
    // make_frame()'s header, then verbatim subframes in place of its constant ones
    constexpr size_t HEADER_SIZE = 7;
    const Bytes constant = make_frame(index, STEREO_8_48K, 0, samples);
    Bytes frame(constant.begin(), constant.begin() + HEADER_SIZE);
    for (uint32_t ch = 0; ch < STEREO_8_48K.channels; ++ch) {
        frame.push_back(0x02);  // Verbatim subframe, no wasted bits
        frame.insert(frame.end(), samples, static_cast<uint8_t>(frame_value(index, ch, 8)));
    }
    append_be(frame, update_crc16(0, frame.data(), frame.size()), 2);
    return frame;
}

// `frame` (255 bytes) fills its page's only segment, so its packet goes on to the next page:
// with `extra` bytes, over as many pages as they need, or an empty segment that ends it.
// Frame 1 has the page after.
SyntheticStream build_continued_packet(const Bytes& frame, size_t extra) {
    EXPECT(frame.size() == 255, "test frame is %zu bytes, not 255", frame.size());
    SyntheticStream stream;
    append_ogg_header(stream.bytes, build_stream(STEREO_8_48K, {}));
    stream.frame_ends.push_back(stream.bytes.size() + 28 + frame.size());  // Page header, lacing
    uint32_t sequence = 1;
    Bytes packet = frame;
    packet.insert(packet.end(), extra, 0x00);
    append_long_packet(stream.bytes, 0, sequence, packet);
    append_ogg_packet(stream.bytes, 0, sequence, make_frame(1, STEREO_8_48K, 0, BLOCK_SIZE));
    stream.frame_ends.push_back(stream.bytes.size());
    stream.formats = {STEREO_8_48K, STEREO_8_48K};
    stream.block_sizes = {LONG_FRAME_SAMPLES, BLOCK_SIZE};
    return stream;
}

// `frame` (255 bytes) as the stream's only packet, ended by an empty segment alone on the last
// page: the input runs out with that page's header, before the packet's end is reported
SyntheticStream build_empty_last_page(const Bytes& frame, bool eos) {
    EXPECT(frame.size() == 255, "test frame is %zu bytes, not 255", frame.size());
    SyntheticStream stream;
    append_ogg_header(stream.bytes, build_stream(STEREO_8_48K, {}));
    append_ogg_page(stream.bytes, 0, 1, {255}, frame);
    stream.frame_ends.push_back(stream.bytes.size());
    append_ogg_page(stream.bytes, eos ? (PAGE_CONTINUED | PAGE_EOS) : PAGE_CONTINUED, 2, {0}, {});
    stream.formats = {STEREO_8_48K};
    stream.block_sizes = {LONG_FRAME_SAMPLES};
    return stream;
}

// Empty packets, at a page's end and alone on a page
void test_empty_packet(const RunConfig& cfg) {
    SyntheticStream stream;
    append_ogg_header(stream.bytes, build_stream(STEREO_16_44K, {}));
    for (size_t i = 0; i < 2; ++i) {
        const Bytes frame = make_frame(i, STEREO_16_44K, 0, BLOCK_SIZE);
        const uint32_t sequence = static_cast<uint32_t>((2 * i) + 1);
        append_ogg_page(stream.bytes, 0, sequence, {static_cast<uint8_t>(frame.size()), 0}, frame);
        stream.frame_ends.push_back(stream.bytes.size());
        append_ogg_page(stream.bytes, 0, sequence + 1, {0}, {});
        stream.formats.push_back(STEREO_16_44K);
        stream.block_sizes.push_back(BLOCK_SIZE);
    }
    expect_decode(stream, {0, 1}, {}, false, "empty packet", cfg);
}

void test_continued_packet(const RunConfig& cfg) {
    const Bytes frame = make_verbatim_frame(0, LONG_FRAME_SAMPLES);
    expect_decode(build_continued_packet(frame, 0), {0, 1}, {}, false, "valid 255-byte packet",
                  cfg);
    expect_decode(build_continued_packet(frame, 3), {0, 1}, {{EXTRA_BYTES, 1}}, false,
                  "extra bytes on the next page", cfg);
    expect_decode(build_continued_packet(frame, 265), {0, 1}, {{EXTRA_BYTES, 1}}, false,
                  "extra bytes on two more pages", cfg);

    Bytes corrupt = frame;
    corrupt.back() ^= 0x01;
    expect_decode(build_continued_packet(corrupt, 0), {1},
                  {{micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH, 0}}, false,
                  "bad CRC, valid packet", cfg);
    expect_decode(build_continued_packet(corrupt, 265), {1},
                  {{micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH, 0}}, false,
                  "bad CRC, extra bytes on two more pages", cfg);

    // One sample more per channel makes the frame 257 bytes, so its packet lacks the CRC-16
    Bytes cut = make_verbatim_frame(0, LONG_FRAME_SAMPLES + 1);
    cut.resize(255);
    expect_decode(build_continued_packet(cut, 0), {1}, {{CUT_FRAME, 0}}, false,
                  "frame cut short, ended by an empty segment", cfg);

    for (bool eos : {false, true}) {
        const SyntheticStream stream = build_empty_last_page(frame, eos);
        const DecodeRun run =
            expect_decode(stream, {0}, {}, eos, "valid 255-byte packet, empty last page", cfg);
        // The call that reads the last page reports the end: a loop makes no call after it
        EXPECT(run.end_of_stream == eos,
               "wrong end of stream for an empty last page (chunk %zu, eos %d)", cfg.chunk_size,
               eos);
        expect_decode(build_empty_last_page(cut, eos), {}, {{CUT_FRAME, 0}}, eos,
                      "frame cut short, empty last page", cfg);
    }
}

// The frames of `damaged` before the error decode, then nothing does, not even the undamaged bytes
// of `good` from there on: some errors would repeat by themselves on the damaged ones
void expect_fatal(const SyntheticStream& damaged, const SyntheticStream& good,
                  const std::vector<size_t>& frames, FLACDecoderResult error, const char* name,
                  const RunConfig& cfg) {
    FLACDecoder decoder;
    const DecodeRun run = run_decoder(decoder, damaged, cfg);
    expect_frames(run, damaged, frames, cfg);
    if (run.errors.empty()) {
        EXPECT(false, "no error (%s, chunk %zu)", name, cfg.chunk_size);
        return;
    }
    EXPECT(std::all_of(run.errors.begin(), run.errors.end(),
                       [error](FLACDecoderResult result) { return result == error; }),
           "expected only %d (%s, chunk %zu)", static_cast<int>(error), name, cfg.chunk_size);

    const size_t pos = run.error_positions[0];
    Bytes output(static_cast<size_t>(BLOCK_SIZE) * 4);
    size_t bytes_consumed = 1;
    size_t samples_decoded = 1;
    const FLACDecoderResult result =
        decoder.decode(good.bytes.data() + pos, good.bytes.size() - pos, output.data(),
                       output.size(), bytes_consumed, samples_decoded);
    EXPECT(result == error && bytes_consumed == 0 && samples_decoded == 0,
           "%d after a fatal error (%s, chunk %zu)", static_cast<int>(result), name,
           cfg.chunk_size);
}

void test_fatal_errors(const RunConfig& cfg) {
    const SyntheticStream good =
        build_ogg(make_packets({STEREO_16_44K, STEREO_16_44K, STEREO_16_44K}), {1, false});
    constexpr size_t PREFIX = 28;  // Where the first packet starts: after a page header, lacing
    for (size_t i = 0; i < 9; ++i) {
        SyntheticStream stream = good;
        stream.bytes[PREFIX + i] ^= 0x10;
        if (i < 6) {
            expect_fatal(stream, good, {}, micro_flac::FLAC_DECODER_ERROR_OGG_BAD_HEADER,
                         "wrong mapping prefix", cfg);
        } else {
            expect_decode(stream, {0, 1, 2}, {}, false, "minor version or packet count", cfg);
        }
    }

    SyntheticStream stream = good;
    stream.bytes[good.frame_ends[0]] ^= 0x01;  // The second frame's page: not "OggS"
    expect_fatal(stream, good, {0}, micro_flac::FLAC_DECODER_ERROR_OGG_DEMUX, "no page", cfg);
}

// Stop right after a frame whose extra bytes are still to come, on the last page or not
void test_stop_before_extra_bytes(size_t chunk_size, bool eos) {
    std::vector<Packet> packets = make_packets({STEREO_16_44K, STEREO_16_44K});
    const SyntheticStream good = build_ogg(packets, {1, false});
    packets[0].extra = Bytes(5, 0x00);
    if (eos) {
        packets.pop_back();
    }
    const SyntheticStream bad = build_ogg(packets, {1, eos});

    FLACDecoder decoder;
    Bytes output(static_cast<size_t>(BLOCK_SIZE) * 4);
    size_t pos = 0;
    size_t bytes_consumed = 0;
    size_t samples_decoded = 0;
    const auto decode_chunk = [&]() {
        const FLACDecoderResult result =
            decoder.decode(bad.bytes.data() + pos, std::min(chunk_size, bad.bytes.size() - pos),
                           output.data(), output.size(), bytes_consumed, samples_decoded);
        pos += bytes_consumed;
        return result;
    };
    const auto decode_first_frame = [&]() {
        pos = 0;
        FLACDecoderResult result = micro_flac::FLAC_DECODER_NEED_MORE_DATA;
        while (pos < bad.bytes.size() && (result == micro_flac::FLAC_DECODER_NEED_MORE_DATA ||
                                          result == micro_flac::FLAC_DECODER_HEADER_READY)) {
            result = decode_chunk();
        }
        EXPECT(pos == bad.frame_ends[0], "frame ends at %zu, not %zu (chunk %zu)", pos,
               bad.frame_ends[0], chunk_size);
    };

    // A call with no input changes nothing: the next one with input still reports the bytes
    decode_first_frame();
    const FLACDecoderResult drained =
        decoder.decode(nullptr, 0, output.data(), output.size(), bytes_consumed, samples_decoded);
    EXPECT(drained == micro_flac::FLAC_DECODER_NEED_MORE_DATA && bytes_consumed == 0,
           "%d with no input (chunk %zu)", static_cast<int>(drained), chunk_size);
    const FLACDecoderResult next = decode_chunk();
    EXPECT(next == EXTRA_BYTES && samples_decoded == 0, "%d after the frame (chunk %zu)",
           static_cast<int>(next), chunk_size);

    decoder.reset();
    decode_first_frame();
    decoder.reset();
    const RunConfig cfg{chunk_size, 0, false};
    const DecodeRun run = run_decoder(decoder, good, cfg);
    EXPECT(run.errors.empty(), "an error survived reset() (chunk %zu)", chunk_size);
    expect_frames(run, good, all_frames(good), cfg);
}

// One decoder, reset between an Ogg stream and a native one, both ways
void test_reset_between_containers(const RunConfig& cfg) {
    const SyntheticStream native = build_stream(STEREO_16_44K, {STEREO_16_44K, STEREO_16_44K});
    const SyntheticStream ogg = to_ogg(native);
    FLACDecoder decoder;
    for (const SyntheticStream* stream : {&ogg, &native, &ogg}) {
        const DecodeRun run = run_decoder(decoder, *stream, cfg);
        EXPECT(run.errors.empty(), "error %d after reset() (chunk %zu)",
               static_cast<int>(run.errors[0]), cfg.chunk_size);
        expect_frames(run, *stream, all_frames(*stream), cfg);
        decoder.reset();
    }
}

// `stream` ends with a page that has the end-of-stream flag
void test_data_after_last_page(const SyntheticStream& stream, const std::vector<size_t>& frames,
                               const std::vector<ExpectedError>& errors, const RunConfig& cfg) {
    const size_t last_page_end = stream.bytes.size();
    Bytes page;  // As if the stream went on
    append_ogg_packet(page, 0, 3, make_frame(2, STEREO_16_44K, 0, BLOCK_SIZE));
    const SyntheticStream chained =
        build_ogg(make_packets({STEREO_16_44K, STEREO_16_44K, STEREO_16_44K}), {1, true});
    for (const Bytes& after : {Bytes(1, 0x00), Bytes(64, 0x00), page, chained.bytes}) {
        SyntheticStream longer = stream;
        longer.bytes.insert(longer.bytes.end(), after.begin(), after.end());
        const DecodeRun run =
            expect_decode(longer, frames, errors, true, "data after the last page", cfg);
        EXPECT(run.end_of_stream && run.end_position == last_page_end,
               "%zu bytes after the last page: end %d at %zu, not %zu (chunk %zu)", after.size(),
               run.end_of_stream, run.end_position, last_page_end, cfg.chunk_size);
    }

    // The end stays the result, and a reset() decodes the chained stream from where it is
    SyntheticStream both = stream;
    both.bytes.insert(both.bytes.end(), chained.bytes.begin(), chained.bytes.end());
    FLACDecoder decoder;
    const size_t position = run_decoder(decoder, both, cfg).end_position;
    Bytes output(static_cast<size_t>(BLOCK_SIZE) * 4);
    size_t bytes_consumed = 1;
    size_t samples_decoded = 1;
    const FLACDecoderResult result =
        decoder.decode(both.bytes.data() + position, both.bytes.size() - position, output.data(),
                       output.size(), bytes_consumed, samples_decoded);
    EXPECT(result == micro_flac::FLAC_DECODER_END_OF_STREAM && bytes_consumed == 0 &&
               samples_decoded == 0,
           "%d after the end, %zu bytes consumed (chunk %zu)", static_cast<int>(result),
           bytes_consumed, cfg.chunk_size);
    decoder.reset();
    SyntheticStream rest = chained;
    rest.bytes.assign(both.bytes.begin() + static_cast<std::ptrdiff_t>(position), both.bytes.end());
    expect_frames(run_decoder(decoder, rest, cfg), chained, all_frames(chained), cfg);
}

void test_data_after_last_page(const RunConfig& cfg) {
    std::vector<Packet> packets = make_packets({STEREO_16_44K, STEREO_16_44K});
    test_data_after_last_page(build_ogg(packets, {2, true}), {0, 1}, {}, cfg);
    packets.back().extra = Bytes(5, 0x00);
    test_data_after_last_page(build_ogg(packets, {2, true}), {0, 1}, {{EXTRA_BYTES, 2}}, cfg);
    // The last page holds only the empty segment that ends the frame's packet
    test_data_after_last_page(
        build_empty_last_page(make_verbatim_frame(0, LONG_FRAME_SAMPLES), true), {0}, {}, cfg);
}

}  // namespace
#endif  // MICRO_FLAC_DISABLE_OGG

int main() {
#ifndef MICRO_FLAC_DISABLE_OGG
    for (size_t chunk_size : {SIZE_MAX, size_t{64}, size_t{7}, size_t{3}, size_t{1}}) {
        // A whole-block buffer, and buffers of 1 and 50 interleaved frames, for both overloads
        for (uint32_t output_frames : {0U, 1U, 50U}) {
            for (bool output_32bit : {false, true}) {
                const RunConfig cfg{chunk_size, output_frames, output_32bit};
                for (size_t packets_per_page : {size_t{1}, size_t{3}}) {
                    for (bool eos : {false, true}) {
                        const Layout layout{packets_per_page, eos};
                        test_extra_bytes(layout, cfg);
                        test_extra_bytes_after_format_change(layout, cfg);
                        test_corrupt_frames(layout, cfg);
                        test_cut_frames(layout, cfg);
                    }
                }
                // 204 and 255 make packets that end in an empty segment
                for (size_t extra : {0, 1, 5, 20, 204, 255, 300}) {
                    test_extra_bytes_after_metadata(extra, false, cfg);
                    test_extra_bytes_after_metadata(extra, true, cfg);
                }
                test_continued_packet(cfg);
                test_empty_packet(cfg);
                test_fatal_errors(cfg);
                test_data_after_last_page(cfg);
                test_reset_between_containers(cfg);
            }
        }
        test_stop_before_extra_bytes(chunk_size, false);
        test_stop_before_extra_bytes(chunk_size, true);
    }
#endif

    if (synthetic::g_failures == 0) {
        std::printf("All Ogg packet regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", synthetic::g_failures);
    return 1;
}
