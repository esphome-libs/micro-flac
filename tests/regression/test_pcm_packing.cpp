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

// Regression test: write_samples() must produce the same PCM whichever of its paths a depth,
// channel count, buffer alignment and frame count select, and write nothing outside the frames
// asked for. The decoder suites always pass an aligned buffer, so only this test checks misaligned
// output.

#include "pcm_packing.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr uint8_t GUARD = 0xA5;
constexpr size_t GUARD_BYTES = 16;

bool check(uint32_t bps, uint32_t channels, bool output_32bit, size_t misalignment,
           uint32_t frames) {
    const uint32_t bytes = output_32bit ? 4 : (bps + 7) / 8;
    const uint32_t stride = frames + 3;  // As when output starts inside a block
    std::vector<int32_t> samples(static_cast<size_t>(stride) * channels);
    uint32_t random = 1;
    for (int32_t& sample : samples) {
        random = random * 1664525U + 1013904223U;
        sample = static_cast<int32_t>(random) >> (32 - bps);
    }

    const size_t start = GUARD_BYTES + misalignment;
    const size_t length = static_cast<size_t>(frames) * channels * bytes;
    std::vector<uint8_t> expected(start + length + GUARD_BYTES, GUARD);
    std::vector<uint8_t> actual = expected;
    uint8_t* out = expected.data() + start;
    for (uint32_t i = 0; i < frames; i++) {
        for (uint32_t ch = 0; ch < channels; ch++) {
            const uint32_t word =
                static_cast<uint32_t>(samples[static_cast<size_t>(ch) * stride + i])
                << (bytes * 8 - bps);
            if (output_32bit) {
                std::memcpy(out, &word, 4);  // Host byte order
                out += 4;
                continue;
            }
            for (uint32_t byte = 0; byte < bytes; byte++) {
                *out++ = static_cast<uint8_t>(word >> (byte * 8));
            }
        }
    }

    micro_flac::write_samples(actual.data() + start, samples.data(), stride, frames, bps, channels,
                              output_32bit);
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL: %u-bit, %u channels, %s output, %u bytes off alignment, %u frames\n",
                static_cast<unsigned>(bps), static_cast<unsigned>(channels),
                output_32bit ? "32-bit" : "native", static_cast<unsigned>(misalignment),
                static_cast<unsigned>(frames));
    return false;
}

}  // namespace

int main() {
    // Both sides of the unrolled loops' tails and of a 256-frame slice
    const uint32_t frame_counts[] = {0, 1, 2, 3, 4, 5, 255, 256, 257, 515};
    bool ok = true;
    for (uint32_t bps = 4; bps <= 32; bps++) {
        for (uint32_t channels = 1; channels <= 8; channels++) {
            for (const uint32_t frames : frame_counts) {
                for (size_t misalignment = 0; misalignment < 4; misalignment++) {
                    ok = check(bps, channels, false, misalignment, frames) && ok;
                }
                // decode()'s int32_t* is always aligned
                ok = check(bps, channels, true, 0, frames) && ok;
            }
        }
    }
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
