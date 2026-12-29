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

/// @file pcm_packing_avx2.cpp
/// @brief AVX2 kernels for reading the encoder's packed input

#include "avx2_kernels.h"

#if (FLAC_AVX2 == 1)

#include "avx2_intrinsics.h"

namespace micro_flac {

namespace {

// NOLINTBEGIN(readability-magic-numbers) -- byte positions within the packed frames

struct StereoVectors {
    __m256i left;
    __m256i right;
};

// The 16 bytes at `low` and at `high`, as one vector's two lanes
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i load_lanes(const uint8_t* low, const uint8_t* high) {
    return _mm256_inserti128_si256(
        _mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(low))),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(high)), 1);
}

// Eight stereo frames. Each sample is brought to the top of its 32-bit lane and shifted down.
template <uint32_t BYTES>
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE StereoVectors read_stereo(const uint8_t* src, __m128i shift) {
    if (BYTES == 2) {
        // A frame is a lane: the shift, of at least 16, drops left from below right
        const __m256i frames = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
        return {_mm256_sra_epi32(_mm256_slli_epi32(frames, 16), shift),
                _mm256_sra_epi32(frames, shift)};
    }
    // Two frames are 12 bytes: L0 R0 L1 R1 become L0 L1 R0 R1. The high lanes load from four
    // bytes early, so that no load passes the last frame.
    const __m256i order = _mm256_setr_epi8(-1, 0, 1, 2, -1, 6, 7, 8, -1, 3, 4, 5, -1, 9, 10, 11, -1,
                                           4, 5, 6, -1, 10, 11, 12, -1, 7, 8, 9, -1, 13, 14, 15);
    const __m256i a = _mm256_shuffle_epi8(load_lanes(src, src + 20), order);
    const __m256i b = _mm256_shuffle_epi8(load_lanes(src + 12, src + 32), order);
    return {_mm256_sra_epi32(_mm256_unpacklo_epi64(a, b), shift),
            _mm256_sra_epi32(_mm256_unpackhi_epi64(a, b), shift)};
}

// Eight mono samples
template <uint32_t BYTES>
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i read_mono(const uint8_t* src, __m128i shift) {
    if (BYTES == 2) {
        const __m128i samples = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
        return _mm256_sra_epi32(_mm256_slli_epi32(_mm256_cvtepi16_epi32(samples), 16), shift);
    }
    // The high lane loads from four bytes early, as in read_stereo()
    const __m256i order = _mm256_setr_epi8(-1, 0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1,
                                           4, 5, 6, -1, 7, 8, 9, -1, 10, 11, 12, -1, 13, 14, 15);
    return _mm256_sra_epi32(_mm256_shuffle_epi8(load_lanes(src, src + 8), order), shift);
}

// NOLINTEND(readability-magic-numbers)

FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m128i shift_count(uint32_t shift) {
    return _mm_cvtsi32_si128(static_cast<int>(shift));
}

template <uint32_t BYTES>
FLAC_AVX2_TARGET void fill_stereo(int32_t* left, int32_t* right, const uint8_t* src,
                                  uint32_t vectors, uint32_t shift) {
    const __m128i count = shift_count(shift);
    for (uint32_t v = 0; v < vectors; v++) {
        const StereoVectors samples = read_stereo<BYTES>(src, count);
        avx2_store(left, samples.left);
        avx2_store(right, samples.right);
        left += AVX2_VECTOR_SAMPLES;
        right += AVX2_VECTOR_SAMPLES;
        src += static_cast<size_t>(2) * BYTES * AVX2_VECTOR_SAMPLES;
    }
}

template <uint32_t BYTES>
FLAC_AVX2_TARGET void fill_channel(int32_t* dst, const uint8_t* src, uint32_t vectors, uint32_t ch,
                                   uint32_t num_channels, uint32_t shift) {
    const __m128i count = shift_count(shift);
    if (num_channels == 1) {
        for (uint32_t v = 0; v < vectors; v++) {
            avx2_store(dst, read_mono<BYTES>(src, count));
            dst += AVX2_VECTOR_SAMPLES;
            src += static_cast<size_t>(BYTES) * AVX2_VECTOR_SAMPLES;
        }
        return;
    }
    for (uint32_t v = 0; v < vectors; v++) {
        const StereoVectors samples = read_stereo<BYTES>(src, count);
        avx2_store(dst, (ch == 0) ? samples.left : samples.right);
        dst += AVX2_VECTOR_SAMPLES;
        src += static_cast<size_t>(2) * BYTES * AVX2_VECTOR_SAMPLES;
    }
}

template <uint32_t BYTES>
FLAC_AVX2_TARGET void fill_mid_side(int32_t* dst, const uint8_t* src, uint32_t vectors,
                                    uint32_t shift, uint32_t wasted, bool side) {
    const __m128i count = shift_count(shift);
    const __m128i down = shift_count(side ? wasted : (wasted + 1));
    for (uint32_t v = 0; v < vectors; v++) {
        const StereoVectors samples = read_stereo<BYTES>(src, count);
        const __m256i sum = side ? _mm256_sub_epi32(samples.left, samples.right)
                                 : _mm256_add_epi32(samples.left, samples.right);
        avx2_store(dst, _mm256_sra_epi32(sum, down));
        dst += AVX2_VECTOR_SAMPLES;
        src += static_cast<size_t>(2) * BYTES * AVX2_VECTOR_SAMPLES;
    }
}

}  // namespace

void avx2_unpack_stereo(int32_t* left, int32_t* right, const uint8_t* src, uint32_t vectors,
                        uint32_t shift, uint32_t bytes) {
    if (bytes == 2) {
        fill_stereo<2>(left, right, src, vectors, shift);
    } else {
        fill_stereo<3>(left, right, src, vectors, shift);
    }
}

void avx2_unpack_channel(int32_t* dst, const uint8_t* src, uint32_t vectors, uint32_t ch,
                         uint32_t num_channels, uint32_t shift, uint32_t bytes) {
    if (bytes == 2) {
        fill_channel<2>(dst, src, vectors, ch, num_channels, shift);
    } else {
        fill_channel<3>(dst, src, vectors, ch, num_channels, shift);
    }
}

void avx2_unpack_mid_side(int32_t* dst, const uint8_t* src, uint32_t vectors, uint32_t shift,
                          uint32_t bytes, uint32_t wasted, bool side) {
    if (bytes == 2) {
        fill_mid_side<2>(dst, src, vectors, shift, wasted, side);
    } else {
        fill_mid_side<3>(dst, src, vectors, shift, wasted, side);
    }
}

}  // namespace micro_flac

#endif  // FLAC_AVX2
