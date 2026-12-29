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

// Regression test: pack_samples(), decorrelate_packed() and the output functions must produce the
// PCM their contracts describe, whichever of their loops a depth, channel count, slice length and
// alignment select, and write nothing outside the samples asked for.
//
// The unpack functions must read the same samples whichever of their paths (word loads, vector
// kernels, the loops for what is left) a depth, channel count, alignment and frame count select,
// and nothing past the input: every input ends where its buffer does, so ASan sees an overread.

#include "compiler.h"
#include "decorrelation.h"
#include "flac_format.h"
#include "pcm_packing.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr uint8_t GUARD = 0xA5;
constexpr size_t GUARD_BYTES = 16;

uint32_t random_state = 1;

// A sample of `bits` bits, one in four at an end of its range
int64_t random_sample(uint32_t bits) {
    uint64_t random = 0;
    for (int i = 0; i < 3; i++) {
        random_state = random_state * 1664525U + 1013904223U;
        random = (random << 24) | (random_state >> 8);
    }
    const int64_t limit = static_cast<int64_t>(1) << (bits - 1);
    if (random % 4 == 0) {
        return (random & 4) ? limit - 1 : -limit;
    }
    return static_cast<int64_t>((random >> 3) % (2 * static_cast<uint64_t>(limit))) - limit;
}

void put(uint8_t* out, int64_t sample, uint32_t bps, uint32_t bytes) {
    const uint64_t word = static_cast<uint64_t>(sample) << (bytes * 8 - bps);
    for (uint32_t byte = 0; byte < bytes; byte++) {
        out[byte] = static_cast<uint8_t>(word >> (byte * 8));
    }
}

bool report(const char* what, uint32_t bps, uint32_t channels, uint32_t count) {
    std::printf("FAIL: %s, %u-bit, %u channels, %u samples\n", what, static_cast<unsigned>(bps),
                static_cast<unsigned>(channels), static_cast<unsigned>(count));
    return false;
}

// Packs channels a slice at a time as the decoder does, and outputs them through both overloads
bool check_pack_and_output(uint32_t bps, uint32_t channels, uint32_t count) {
    const uint32_t bytes = (bps + 7) / 8;
    const size_t row_bytes = (static_cast<size_t>(count) * bytes + 3) & ~static_cast<size_t>(3);
    std::vector<uint8_t> packed(GUARD_BYTES + row_bytes * channels + GUARD_BYTES, GUARD);
    uint8_t* const buffer = packed.data() + GUARD_BYTES;
    std::vector<uint8_t> expected(static_cast<size_t>(count) * channels * bytes);
    std::vector<int32_t> samples(count);
    const uint32_t first_slice = (count > 4) ? 4 : count;
    for (uint32_t ch = 0; ch < channels; ch++) {
        for (uint32_t i = 0; i < count; i++) {
            samples[i] = static_cast<int32_t>(random_sample(bps));
            put(&expected[(static_cast<size_t>(i) * channels + ch) * bytes], samples[i], bps,
                bytes);
        }
        const uint32_t stride = (channels == 2) ? 2 : 1;
        uint8_t* const out = buffer + ch * ((channels <= 2) ? size_t{bytes} : row_bytes);
        micro_flac::pack_samples(out, samples.data(), first_slice, stride, bytes, bytes * 8 - bps);
        micro_flac::pack_samples(out + static_cast<size_t>(first_slice) * stride * bytes,
                                 samples.data() + first_slice, count - first_slice, stride, bytes,
                                 bytes * 8 - bps);
    }
    for (size_t i = 0; i < GUARD_BYTES; i++) {
        if (packed[i] != GUARD || packed[packed.size() - 1 - i] != GUARD) {
            return report("pack_samples() outside the buffer", bps, channels, count);
        }
    }

    // From every frame near the start, as when output starts inside a block
    for (uint32_t first = 0; first < 5 && first <= count; first++) {
        const uint32_t frames = count - first;
        const size_t total = static_cast<size_t>(frames) * channels;
        const uint8_t* const want = expected.data() + static_cast<size_t>(first) * channels * bytes;
        for (size_t misalignment = 0; misalignment < 4; misalignment++) {
            const size_t start = GUARD_BYTES + misalignment;
            std::vector<uint8_t> native(start + total * bytes + GUARD_BYTES, GUARD);
            std::vector<uint8_t> want_native = native;
            if (total != 0) {
                std::memcpy(&want_native[start], want, total * bytes);
                if (channels <= 2) {
                    std::memcpy(&native[start],
                                buffer + static_cast<size_t>(first) * channels * bytes,
                                total * bytes);
                } else {
                    micro_flac::interleave_rows(&native[start],
                                                buffer + static_cast<size_t>(first) * bytes,
                                                row_bytes, frames, channels, bytes);
                }
            }
            if (native != want_native) {
                return report("uint8_t* output", bps, channels, count);
            }
        }
        std::vector<int32_t> wide(total + 1, 0x5A5A5A5A);
        if (channels <= 2) {
            micro_flac::widen_samples(
                wide.data(), buffer + static_cast<size_t>(first) * channels * bytes, total, bytes);
        } else {
            micro_flac::widen_rows(wide.data(), buffer + static_cast<size_t>(first) * bytes,
                                   row_bytes, frames, channels, bytes);
        }
        for (size_t i = 0; i < total; i++) {
            uint32_t word = 0;
            for (uint32_t byte = 0; byte < bytes; byte++) {
                word |= static_cast<uint32_t>(want[i * bytes + byte]) << (8 * (byte + 4 - bytes));
            }
            if (wide[i] != static_cast<int32_t>(word)) {
                return report("int32_t* output", bps, channels, count);
            }
        }
        if (wide[total] != 0x5A5A5A5A) {
            return report("int32_t* output past the end", bps, channels, count);
        }
    }
    return true;
}

// A pair coded from random left and right samples must come back: random full-scale ones give a
// side channel that needs its extra bit
template <typename SampleT>
bool check_decorrelation(uint32_t assignment, uint32_t bps, uint32_t count) {
    const uint32_t bytes = (bps + 7) / 8;
    const uint32_t shift = bytes * 8 - bps;
    const size_t length = static_cast<size_t>(count) * 2 * bytes;
    std::vector<uint8_t> expected(GUARD_BYTES + length + GUARD_BYTES, GUARD);
    std::vector<uint8_t> actual = expected;
    std::vector<int64_t> first(count);
    std::vector<SampleT> second(count);
    for (uint32_t i = 0; i < count; i++) {
        const int64_t left = random_sample(bps);
        const int64_t right = random_sample(bps);
        const int64_t side = left - right;
        first[i] = (assignment == micro_flac::CHANNEL_LEFT_SIDE)    ? left
                   : (assignment == micro_flac::CHANNEL_RIGHT_SIDE) ? side
                                                                    : (left + right) >> 1;
        second[i] =
            static_cast<SampleT>((assignment == micro_flac::CHANNEL_RIGHT_SIDE) ? right : side);
        uint8_t* const out = &expected[GUARD_BYTES + static_cast<size_t>(i) * 2 * bytes];
        put(out, left, bps, bytes);
        put(out + bytes, right, bps, bytes);
    }
    uint8_t* const frames = actual.data() + GUARD_BYTES;
    if (bps < 32) {
        const std::vector<int32_t> narrow(first.begin(), first.end());
        micro_flac::pack_samples(frames, narrow.data(), count, 2, bytes, shift);
    } else {
        micro_flac::pack_samples(frames, first.data(), count, 2, bytes, shift);
    }
#if FLAC_LITTLE_ENDIAN
    // It reads two frames of 3-byte samples as words, the second channel's bytes among them: they
    // must not be what the allocation happened to hold
    for (size_t i = 0; bytes == 3 && i < (static_cast<size_t>(count) & ~size_t{1}); i++) {
        for (size_t byte = 0; byte < 3; byte++) {
            if (frames[i * 6 + 3 + byte] == GUARD) {
                return report("pack_samples() left bytes unwritten", bps, assignment, count);
            }
        }
    }
#endif
    micro_flac::decorrelate_packed(frames, second.data(), count, assignment, bytes, shift);
    if (actual != expected) {
        return report("decorrelate_packed()", bps, assignment, count);
    }
    return true;
}

// One sample, from its definition: `bytes` little-endian bytes, left-justified, read at `bps` bits
int32_t reference_sample(const uint8_t* p, uint32_t bytes, uint32_t bps) {
    uint32_t top = 0;
    for (uint32_t byte = 0; byte < bytes; byte++) {
        top |= static_cast<uint32_t>(p[byte]) << (32 - (8 * (bytes - byte)));
    }
    return static_cast<int32_t>(top) >> (32 - bps);
}

// The four unpack functions, from the `misalignment`-th byte of a buffer that ends with the input
bool check_unpack(uint32_t bps, uint32_t channels, size_t misalignment, uint32_t frames,
                  uint32_t wasted) {
    constexpr int32_t SENTINEL = 0x5A5A5A5A;
    const uint32_t bytes = (bps + 7) / 8;
    const size_t frame_bytes = static_cast<size_t>(channels) * bytes;
    std::vector<uint8_t> input(misalignment + (frames * frame_bytes));
    uint32_t random = bps + frames;
    for (uint8_t& byte : input) {
        random = random * 1664525U + 1013904223U;
        byte = static_cast<uint8_t>(random >> 24);
    }
    const uint8_t* const src = input.data() + misalignment;
    // One past the end shows a store too many
    std::vector<int32_t> expected(static_cast<size_t>(frames) + 1, SENTINEL);
    // Refilled before every call, or a missing store would leave the last call's sample
    const std::vector<int32_t> untouched = expected;
    std::vector<int32_t> actual;
    const auto sample = [&](uint32_t i, uint32_t ch, uint32_t depth) {
        return reference_sample(src + (i * frame_bytes) + (static_cast<size_t>(ch) * bytes), bytes,
                                depth);
    };

    bool ok = true;
    for (uint32_t ch = 0; ch < channels; ch++) {
        for (uint32_t i = 0; i < frames; i++) {
            expected[i] = sample(i, ch, bps - wasted);
        }
        actual = untouched;
        micro_flac::unpack_channel(actual.data(), src, frames, ch, channels, bps - wasted, bytes);
        ok = ok && actual == expected;
    }
    if (channels == 2) {
        std::vector<int32_t> right = untouched;
        std::vector<int32_t> expected_right = untouched;
        for (uint32_t i = 0; i < frames; i++) {
            expected[i] = sample(i, 0, bps);
            expected_right[i] = sample(i, 1, bps);
        }
        actual = untouched;
        micro_flac::unpack_stereo(actual.data(), right.data(), src, frames, bps, bytes);
        ok = ok && actual == expected && right == expected_right;
        for (uint32_t i = 0; i < frames; i++) {
            expected[i] = (sample(i, 0, bps) + sample(i, 1, bps)) >> (1 + wasted);
        }
        actual = untouched;
        micro_flac::unpack_mid(actual.data(), src, frames, bps, bytes, wasted);
        ok = ok && actual == expected;
        for (uint32_t i = 0; i < frames; i++) {
            expected[i] = (sample(i, 0, bps) - sample(i, 1, bps)) >> wasted;
        }
        actual = untouched;
        micro_flac::unpack_side(actual.data(), src, frames, bps, bytes, wasted);
        ok = ok && actual == expected;
    }
    if (!ok) {
        std::printf("FAIL: unpacking %u-bit, %u channels, %u bytes off alignment, %u frames, "
                    "%u wasted bits\n",
                    static_cast<unsigned>(bps), static_cast<unsigned>(channels),
                    static_cast<unsigned>(misalignment), static_cast<unsigned>(frames),
                    static_cast<unsigned>(wasted));
    }
    return ok;
}

}  // namespace

int main() {
    bool ok = true;
    // Both sides of the unrolled loops' tails
    for (const uint32_t count : {0U, 1U, 2U, 3U, 4U, 5U, 7U, 31U, 32U, 263U}) {
        for (uint32_t bps = 4; bps <= 32; bps++) {
            for (uint32_t channels = 1; channels <= 8; channels++) {
                ok = check_pack_and_output(bps, channels, count) && ok;
            }
            for (const uint32_t assignment :
                 {micro_flac::CHANNEL_LEFT_SIDE, micro_flac::CHANNEL_RIGHT_SIDE,
                  micro_flac::CHANNEL_MID_SIDE}) {
                ok = ((bps < 32) ? check_decorrelation<int32_t>(assignment, bps, count)
                                 : check_decorrelation<int64_t>(assignment, bps, count)) &&
                     ok;
            }
        }
    }
    // Both sides of a vector of eight frames
    const uint32_t unpack_counts[] = {1, 2, 3, 7, 8, 9, 10, 11, 16, 17, 18, 255, 256};
    for (uint32_t bps = 4; bps <= 24; bps++) {
        const size_t step = (bps > 8 && bps <= 16) ? 2 : 1;  // 2-byte samples are always aligned
        for (uint32_t channels = 1; channels <= 3; channels++) {
            for (const uint32_t frames : unpack_counts) {
                for (size_t misalignment = 0; misalignment < 4; misalignment += step) {
                    ok = check_unpack(bps, channels, misalignment, frames, 0) && ok;
                    ok = check_unpack(bps, channels, misalignment, frames, 3) && ok;
                }
            }
        }
    }
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
