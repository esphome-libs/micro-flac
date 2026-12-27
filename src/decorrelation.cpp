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

#include "decorrelation.h"

#include "compiler.h"
#include "flac_format.h"
#include "wrapping_arithmetic.h"

#include <cstddef>
#include <type_traits>

namespace micro_flac {

struct StereoPair {
    uint32_t left;
    uint32_t right;
};

// Left and right from the first channel, as packed (left-justified, any bits above it), and the
// second, not justified. Unsigned, so everything wraps, and exact in the bits that are packed.
template <uint32_t ASSIGNMENT, typename SampleT, typename Shift>
static FLAC_ALWAYS_INLINE StereoPair decorrelate(uint32_t first, SampleT second, Shift shift) {
    if (ASSIGNMENT == CHANNEL_LEFT_SIDE) {
        return {first, first - (u32(second) << shift)};
    }
    if (ASSIGNMENT == CHANNEL_RIGHT_SIDE) {
        const uint32_t right = u32(second) << shift;
        return {first + right, right};
    }
    // Mid-side: right = mid - (side >> 1), left = right + side. The shift is arithmetic, and on a
    // 33-bit side takes all of it.
    const uint32_t right = first - (u32(static_cast<SampleT>(second >> 1)) << shift);
    return {right + (u32(second) << shift), right};
}

template <uint32_t BYTES>
static FLAC_ALWAYS_INLINE uint32_t load_bytes(const uint8_t* p) {
    uint32_t value = p[0];
    if (BYTES > 1) {
        value |= static_cast<uint32_t>(p[1]) << 8;
    }
    if (BYTES > 2) {
        value |= static_cast<uint32_t>(p[2]) << 16;
    }
    if (BYTES > 3) {
        value |= static_cast<uint32_t>(p[3]) << 24;
    }
    return value;
}

template <uint32_t BYTES>
static FLAC_ALWAYS_INLINE void store_bytes(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value);
    if (BYTES > 1) {
        p[1] = static_cast<uint8_t>(value >> 8);
    }
    if (BYTES > 2) {
        p[2] = static_cast<uint8_t>(value >> 16);
    }
    if (BYTES > 3) {
        p[3] = static_cast<uint8_t>(value >> 24);
    }
}

template <uint32_t ASSIGNMENT, uint32_t BYTES, typename SampleT, typename Shift>
static FLAC_ALWAYS_INLINE void decorrelate_bytes(uint8_t* frames, const SampleT* second,
                                                 uint32_t count, Shift shift) {
    for (uint32_t i = 0; i < count; i++) {
        const StereoPair out = decorrelate<ASSIGNMENT>(load_bytes<BYTES>(frames), second[i], shift);
        store_bytes<BYTES>(frames, out.left);
        store_bytes<BYTES>(frames + BYTES, out.right);
        frames += 2 * static_cast<size_t>(BYTES);
    }
}

#if FLAC_LITTLE_ENDIAN
// NOLINTBEGIN(readability-magic-numbers) -- byte positions
// Two frames at a time, all loads first: the compiler cannot move one ahead of a store that may
// alias it
template <uint32_t ASSIGNMENT, typename SampleT, typename Shift>
static FLAC_ALWAYS_INLINE void decorrelate_16bit(uint8_t* frames, const SampleT* second,
                                                 uint32_t count, Shift shift) {
    aliased_int16_t* out = reinterpret_cast<aliased_int16_t*>(frames);
    for (uint32_t pairs = count / 2; pairs > 0; pairs--) {
        const uint32_t first0 = static_cast<uint16_t>(out[0]);
        const SampleT second0 = second[0];
        const uint32_t first1 = static_cast<uint16_t>(out[2]);
        const SampleT second1 = second[1];
        second += 2;
        const StereoPair out0 = decorrelate<ASSIGNMENT>(first0, second0, shift);
        const StereoPair out1 = decorrelate<ASSIGNMENT>(first1, second1, shift);
        out[0] = static_cast<int16_t>(out0.left);
        out[1] = static_cast<int16_t>(out0.right);
        out[2] = static_cast<int16_t>(out1.left);
        out[3] = static_cast<int16_t>(out1.right);
        out += 4;
    }
    decorrelate_bytes<ASSIGNMENT, 2>(reinterpret_cast<uint8_t*>(out), second, count % 2, shift);
}

// Two frames are three words
template <uint32_t ASSIGNMENT, typename SampleT, typename Shift>
static FLAC_ALWAYS_INLINE void decorrelate_24bit(uint8_t* frames, const SampleT* second,
                                                 uint32_t count, Shift shift) {
    aliased_uint32_t* words = reinterpret_cast<aliased_uint32_t*>(frames);
    const uint32_t pair_count = count & ~1U;
    for (uint32_t i = 0; i < pair_count; i += 2) {
        const uint32_t word0 = words[0];
        const uint32_t word1 = words[1];
        const uint32_t word2 = words[2];
        const SampleT second0 = second[i];
        const SampleT second1 = second[i + 1];
        const uint32_t first1 = (word1 >> 16) | (word2 << 16);
        const StereoPair out0 = decorrelate<ASSIGNMENT>(word0, second0, shift);
        const StereoPair out1 = decorrelate<ASSIGNMENT>(first1, second1, shift);
        words[0] = (out0.left & 0xFFFFFFU) | (out0.right << 24);
        words[1] = ((out0.right >> 8) & 0xFFFFU) | (out1.left << 16);
        words[2] = ((out1.left >> 16) & 0xFFU) | (out1.right << 8);
        words += 3;
    }
    decorrelate_bytes<ASSIGNMENT, 3>(reinterpret_cast<uint8_t*>(words), second + pair_count,
                                     count - pair_count, shift);
}

template <uint32_t ASSIGNMENT, typename SampleT, typename Shift>
static FLAC_ALWAYS_INLINE void decorrelate_32bit(uint8_t* frames, const SampleT* second,
                                                 uint32_t count, Shift shift) {
    aliased_uint32_t* words = reinterpret_cast<aliased_uint32_t*>(frames);
    for (uint32_t i = 0; i < count; i++) {
        const StereoPair out = decorrelate<ASSIGNMENT>(words[0], second[i], shift);
        words[0] = out.left;
        words[1] = out.right;
        words += 2;
    }
}
// NOLINTEND(readability-magic-numbers)
#else
template <uint32_t ASSIGNMENT, typename SampleT, typename Shift>
static void decorrelate_16bit(uint8_t* frames, const SampleT* second, uint32_t count, Shift shift) {
    decorrelate_bytes<ASSIGNMENT, 2>(frames, second, count, shift);
}
template <uint32_t ASSIGNMENT, typename SampleT, typename Shift>
static void decorrelate_24bit(uint8_t* frames, const SampleT* second, uint32_t count, Shift shift) {
    decorrelate_bytes<ASSIGNMENT, 3>(frames, second, count, shift);
}
template <uint32_t ASSIGNMENT, typename SampleT, typename Shift>
static void decorrelate_32bit(uint8_t* frames, const SampleT* second, uint32_t count, Shift shift) {
    decorrelate_bytes<ASSIGNMENT, 4>(frames, second, count, shift);
}
#endif  // FLAC_LITTLE_ENDIAN

// Full 16- and 24-bit depths get loops of their own, which don't shift
template <uint32_t ASSIGNMENT>
static void decorrelate_assignment(uint8_t* frames, const int32_t* second, uint32_t count,
                                   uint32_t bytes_per_sample, uint32_t shift) {
    const std::integral_constant<uint32_t, 0> no_shift{};
    if (bytes_per_sample == 1) {
        decorrelate_bytes<ASSIGNMENT, 1>(frames, second, count, shift);
    } else if (bytes_per_sample == 2 && shift == 0) {
        decorrelate_16bit<ASSIGNMENT>(frames, second, count, no_shift);
    } else if (bytes_per_sample == 2) {
        decorrelate_16bit<ASSIGNMENT>(frames, second, count, shift);
    } else if (bytes_per_sample == 3 && shift == 0) {
        decorrelate_24bit<ASSIGNMENT>(frames, second, count, no_shift);
    } else if (bytes_per_sample == 3) {
        decorrelate_24bit<ASSIGNMENT>(frames, second, count, shift);
    } else {
        decorrelate_32bit<ASSIGNMENT>(frames, second, count, shift);
    }
}

// A 33-bit side channel: 32-bit samples
template <uint32_t ASSIGNMENT>
static void decorrelate_assignment(uint8_t* frames, const int64_t* second, uint32_t count,
                                   uint32_t /*bytes_per_sample*/, uint32_t /*shift*/) {
    decorrelate_32bit<ASSIGNMENT>(frames, second, count, std::integral_constant<uint32_t, 0>{});
}

template <typename SampleT>
void decorrelate_packed(uint8_t* frames, const SampleT* second, uint32_t count,
                        uint32_t channel_assignment, uint32_t bytes_per_sample, uint32_t shift) {
    if (channel_assignment == CHANNEL_LEFT_SIDE) {
        decorrelate_assignment<CHANNEL_LEFT_SIDE>(frames, second, count, bytes_per_sample, shift);
    } else if (channel_assignment == CHANNEL_RIGHT_SIDE) {
        decorrelate_assignment<CHANNEL_RIGHT_SIDE>(frames, second, count, bytes_per_sample, shift);
    } else {
        decorrelate_assignment<CHANNEL_MID_SIDE>(frames, second, count, bytes_per_sample, shift);
    }
}

template void decorrelate_packed<int32_t>(uint8_t*, const int32_t*, uint32_t, uint32_t, uint32_t,
                                          uint32_t);
template void decorrelate_packed<int64_t>(uint8_t*, const int64_t*, uint32_t, uint32_t, uint32_t,
                                          uint32_t);

}  // namespace micro_flac
