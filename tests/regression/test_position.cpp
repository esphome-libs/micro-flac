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

// Regression tests for get_position(): what a frame header's coded number means in each kind of
// stream, with whole-block and small output buffers, in native and Ogg FLAC.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "crc.h"
#include "micro_flac/flac_decoder.h"
#include "stream_bytes.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using micro_flac::calculate_crc8;
using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;
using micro_flac::update_crc16;

int synthetic::g_failures = 0;

namespace {

using namespace synthetic;  // NOLINT(google-build-using-namespace)

constexpr uint32_t CHANNELS = 2;
constexpr uint32_t BLOCK = 192;

struct Frame {
    uint64_t coded_number;
    uint32_t block_size;
    uint64_t position;  // What get_position() must say of its first sample
    bool damaged;       // Fails its CRC-16
};

struct Case {
    const char* name = nullptr;
    bool variable = false;  // The blocking strategy bit
    bool headerless = false;
    uint32_t min_block_size = 0;
    uint32_t max_block_size = 0;
    std::vector<Frame> frames;
};

// The coded number in RFC 9639 Section 9.1.5's variable-length code
std::vector<uint8_t> coded_number(uint64_t value) {
    if (value < 0x80) {
        return {static_cast<uint8_t>(value)};
    }
    size_t length = 2;
    while (length < 7 && (value >> (5 * length + 1)) != 0) {
        ++length;
    }
    std::vector<uint8_t> out(length);
    for (size_t i = length; i-- > 1;) {
        out[i] = static_cast<uint8_t>(0x80 | (value & 0x3F));
        value >>= 6;
    }
    out[0] = static_cast<uint8_t>((0xFF00U >> length) | value);
    return out;
}

// 16-bit stereo, in constant subframes
std::vector<uint8_t> make_frame(const Frame& spec, bool variable) {
    std::vector<uint8_t> frame = {0xFF, static_cast<uint8_t>(variable ? 0xF9 : 0xF8), 0x79, 0x18};
    const std::vector<uint8_t> number = coded_number(spec.coded_number);
    frame.insert(frame.end(), number.begin(), number.end());
    append_be(frame, spec.block_size - 1, 2);
    frame.push_back(calculate_crc8(frame.data(), frame.size()));
    for (uint32_t ch = 0; ch < CHANNELS; ++ch) {
        append_be(frame, 0x001234, 3);
    }
    append_be(frame, update_crc16(0, frame.data(), frame.size()) ^ (spec.damaged ? 1 : 0), 2);
    return frame;
}

std::vector<uint8_t> build(const Case& test, bool ogg) {
    std::vector<uint8_t> header;
    if (!test.headerless) {
        header = {'f', 'L', 'a', 'C'};
        const std::vector<uint8_t> info =
            streaminfo_block({test.min_block_size, test.max_block_size, 44100, CHANNELS, 16, 0, 0});
        header.insert(header.end(), info.begin(), info.end());
    }
#ifndef MICRO_FLAC_DISABLE_OGG
    if (ogg) {
        std::vector<uint8_t> out;
        std::vector<uint8_t> packet = {0x7F, 'F', 'L', 'A', 'C', 0x01, 0x00, 0x00, 0x00};
        packet.insert(packet.end(), header.begin(), header.end());
        append_ogg_packet(out, PAGE_BOS, 0, packet);
        uint32_t sequence = 1;
        for (const Frame& frame : test.frames) {
            append_ogg_packet(out, 0, sequence++, make_frame(frame, test.variable));
        }
        return out;
    }
#else
    (void)ogg;
#endif
    for (const Frame& spec : test.frames) {
        const std::vector<uint8_t> frame = make_frame(spec, test.variable);
        header.insert(header.end(), frame.begin(), frame.end());
    }
    return header;
}

// Decode with an output buffer of `output_frames` samples per channel, checking the position
// before and after every call that outputs samples
void check(FLACDecoder& decoder, const Case& test, bool ogg, uint32_t output_frames) {
    const std::vector<uint8_t> stream = build(test, ogg);
    std::vector<uint8_t> output(size_t{output_frames} * CHANNELS * 2);
    size_t offset = 0;
    size_t frame = 0;   // The frame being output
    uint32_t done = 0;  // How much of it has been, in samples per channel

    decoder.reset();
    EXPECT(decoder.get_position() == 0, "%s: nonzero after reset()", test.name);
    while (offset < stream.size() || decoder.get_pending_samples() > 0) {
        size_t consumed = 0;
        size_t samples = 0;
        const FLACDecoderResult result =
            decoder.decode(stream.data() + offset, stream.size() - offset, output.data(),
                           output.size(), consumed, samples);
        offset += consumed;
        if (result == micro_flac::FLAC_DECODER_HEADER_READY) {
            // With no STREAMINFO, the first frame is already pending
            const uint64_t expected = test.headerless ? test.frames[0].position : 0;
            EXPECT(decoder.get_position() == expected, "%s: %llu at HEADER_READY", test.name,
                   static_cast<unsigned long long>(decoder.get_position()));
            continue;
        }
        if (result == micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH && frame < test.frames.size() &&
            test.frames[frame].damaged) {
            ++frame;
            continue;
        }
        if (result != micro_flac::FLAC_DECODER_SUCCESS || frame >= test.frames.size()) {
            EXPECT(false, "%s: result %d at frame %zu", test.name, result, frame);
            return;
        }
        done += static_cast<uint32_t>(samples / CHANNELS);
        EXPECT(decoder.get_position() == test.frames[frame].position + done,
               "%s: ogg %d, buffer %u, frame %zu: %llu after %u samples", test.name, ogg,
               output_frames, frame, static_cast<unsigned long long>(decoder.get_position()), done);
        if (done >= test.frames[frame].block_size) {
            ++frame;
            done = 0;
        }
    }
    EXPECT(frame == test.frames.size(), "%s: %zu frames", test.name, frame);
}

}  // namespace

int main() {
    const std::vector<Case> cases = {
        // Frames are missing between the numbers, up to the largest there is
        {"fixed block size",
         false,
         false,
         BLOCK,
         BLOCK,
         {{0, BLOCK, 0, false},
          {1, BLOCK, 192, true},
          {2, BLOCK, 384, false},
          {200, BLOCK, 38400, false},
          {70000, BLOCK, 13440000, false},
          {0x7FFFFFFF, 50, 412316860224, false}}},
        {"variable block size",
         true,
         false,
         BLOCK,
         1000,
         {{0, BLOCK, 0, false}, {192, 1000, 192, false}, {0xFFFFFF000, 500, 0xFFFFFF000, false}}},
        // From before the blocking strategy bit
        {"variable block size, only in STREAMINFO",
         false,
         false,
         BLOCK,
         1000,
         {{0, BLOCK, 0, false}, {192, 1000, 192, false}, {1192, 500, 1192, false}}},
        {"no STREAMINFO, fixed block size",
         false,
         true,
         0,
         0,
         {{1000, BLOCK, 192000, false}, {1001, BLOCK, 192192, false}, {1002, 50, 192384, false}}},
        // Only the blocking strategy bit tells what the numbers count
        {"no STREAMINFO, variable block size",
         true,
         true,
         0,
         0,
         {{192000, BLOCK, 192000, false}, {192192, 1000, 192192, false}}},
        // Joined on one track's short last frame: the next track's full blocks set the block size
        {"no STREAMINFO, short first frame",
         false,
         true,
         0,
         0,
         {{0, 50, 0, false}, {0, BLOCK, 0, false}, {1, BLOCK, 192, false}, {2, 50, 384, false}}},
    };

    FLACDecoder decoder;
    for (const Case& test : cases) {
        for (const uint32_t output_frames : {1000U, 5U}) {
            check(decoder, test, false, output_frames);
#ifndef MICRO_FLAC_DISABLE_OGG
            if (!test.headerless) {
                check(decoder, test, true, output_frames);
            }
#endif
        }
    }

    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("All position tests passed\n");
    return 0;
}
