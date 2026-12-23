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

// Regression test: decode_rice_window(), which only Xtensa uses by default, must stop at a code
// boundary and leave a state from which read_rice_sint_local() reads on as if it had read every
// code itself. Starts from every state that the caller's margins allow: bit buffer fill, position,
// alignment and input size. Inputs end where their heap block does, so ASan sees a load past them.
//
// examples/test_lpc_asm runs it on a device, for the Xtensa instructions.
//
// Built with MICRO_FLAC_FORCE_32BIT_BUFFER it covers the devices' bit buffer, whose margin ahead of
// the position is the tighter one.

#define FLAC_RICE_WINDOW 1
#include "bit_reader.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {

using micro_flac::BitReaderLocal;
using micro_flac::RICE_WINDOW_MARGIN;

struct Decoded {
    std::vector<int64_t> samples;  // Holds either output type whole
    size_t bit_position{0};
    // The code the input ended in, as the decoder saves it to resume from
    bool out_of_data{false};
    uint32_t unary_count{0};
    bool binary_pending{false};
};

// Append codes from `state` until there are `count` samples or the input ends
void read_rest(BitReaderLocal state, uint8_t param, uint32_t count, Decoded& decoded) {
    const uint32_t mask = (1U << param) - 1;
    const uint8_t* clz_table = micro_flac::rice_clz_table();
    while (decoded.samples.size() < count) {
        const int32_t sample =
            micro_flac::read_rice_sint_local(state, param, mask, clz_table, &decoded.out_of_data,
                                             &decoded.unary_count, &decoded.binary_pending);
        if (decoded.out_of_data) {
            break;
        }
        decoded.samples.push_back(sample);
    }
    decoded.bit_position = (state.buffer_index * 8) - state.bit_buffer_length;
}

// Whether the window, then read_rest(), decode the same as `expected` from `state`
template <typename OutputT>
bool window_matches(BitReaderLocal state, uint8_t param, uint32_t count, const Decoded& expected,
                    uint32_t& window_samples) {
    const size_t input_end = state.buffer_index + state.bytes_left;
    std::vector<OutputT> output(count);
    const OutputT* const end =
        micro_flac::decode_rice_window(state, output.data(), output.data() + count, param);
    output.resize(static_cast<size_t>(end - output.data()));
    Decoded actual;
    actual.samples.assign(output.begin(), output.end());
    window_samples += static_cast<uint32_t>(actual.samples.size());
    const bool consistent = state.buffer_index + state.bytes_left == input_end;
    read_rest(state, param, count, actual);
    return consistent && actual.samples == expected.samples &&
           actual.bit_position == expected.bit_position &&
           actual.out_of_data == expected.out_of_data &&
           actual.unary_count == expected.unary_count &&
           actual.binary_pending == expected.binary_pending;
}

}  // namespace

int main() {
    constexpr size_t MAX_BYTES = 40;
    std::mt19937 rng(1);
    uint32_t states = 0;
    uint32_t window_samples = 0;

    for (size_t size = 2 * RICE_WINDOW_MARGIN; size <= MAX_BYTES; size++) {
        for (size_t alignment = 0; alignment < 4; alignment++) {
            // Bits set with probabilities 1/2, 1/8 (long unary runs) and 7/8
            for (uint32_t density = 0; density < 3; density++) {
                std::vector<uint8_t> block(alignment + size);
                for (uint8_t& byte : block) {
                    const uint32_t bits = rng();
                    const uint32_t sparse = bits & (bits >> 8) & (bits >> 16);
                    byte = static_cast<uint8_t>(density == 0   ? bits
                                                : density == 1 ? sparse
                                                               : ~sparse);
                }
                const uint8_t* const input = block.data() + alignment;

                for (size_t index = RICE_WINDOW_MARGIN; index + RICE_WINDOW_MARGIN <= size;
                     index++) {
                    for (uint32_t fill = 0; fill <= BIT_BUFFER_BITS; fill++) {
                        // The last `fill` bits before `index` are unread, below bits already used
                        BitReaderLocal state{};
                        for (size_t i = index - BIT_BUFFER_BYTES; i < index; i++) {
                            state.bit_buffer = (state.bit_buffer << 8) | input[i];
                        }
                        state.buffer = input;
                        state.buffer_index = index;
                        state.bytes_left = size - index;
                        state.bit_buffer_length = fill;

                        const uint8_t param = static_cast<uint8_t>(rng() % (density == 0 ? 31 : 4));
                        const uint32_t count = 1 + (rng() % 64);
                        Decoded expected;
                        read_rest(state, param, count, expected);

                        // The decoder needs int64_t for a 33-bit side channel
                        const bool match32 =
                            window_matches<int32_t>(state, param, count, expected, window_samples);
                        const bool match64 =
                            window_matches<int64_t>(state, param, count, expected, window_samples);
                        if (!match32 || !match64) {
                            std::printf("FAIL (%s output): %u bytes, alignment %u, index %u, "
                                        "%u bits buffered, parameter %u, %u samples\n",
                                        match32 ? "int64_t" : "int32_t",
                                        static_cast<unsigned>(size),
                                        static_cast<unsigned>(alignment),
                                        static_cast<unsigned>(index), static_cast<unsigned>(fill),
                                        static_cast<unsigned>(param), static_cast<unsigned>(count));
                            return 1;
                        }
                        states++;
                    }
                }
            }
        }
    }
    std::printf("PASS: %u states, %u samples from the window\n", static_cast<unsigned>(states),
                static_cast<unsigned>(window_samples));
    return window_samples != 0 ? 0 : 1;
}
