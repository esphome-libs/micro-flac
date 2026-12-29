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

/// @file avx2_intrinsics.h
/// @brief Helpers shared by the AVX2 kernels' sources (src/x86/)

#pragma once

#include "compiler.h"
#include <immintrin.h>

#include <cstdint>

// A kernel is compiled for AVX2 on its own, whatever the build's -march, and called only
// where avx2_enabled()
#define FLAC_AVX2_TARGET __attribute__((target("avx2")))

namespace micro_flac {

FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i avx2_load(const int32_t* p) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
}

FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE void avx2_store(int32_t* p, __m256i v) {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), v);
}

/// @brief Four samples, each sign-extended into a 64-bit lane
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i avx2_load_wide(const int32_t* p) {
    return _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
}

/// @brief The low halves of four 64-bit lanes
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m128i avx2_low_halves(__m256i v) {
    return _mm256_castsi256_si128(
        _mm256_permutevar8x32_epi32(v, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
}

/// @brief The wrapping sum of eight 32-bit lanes
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE uint32_t avx2_sum32(__m256i v) {
    __m128i s = _mm_add_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
    return static_cast<uint32_t>(_mm_cvtsi128_si32(s));
}

/// @brief The OR of eight 32-bit lanes
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE uint32_t avx2_or32(__m256i v) {
    __m128i s = _mm_or_si128(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    s = _mm_or_si128(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
    s = _mm_or_si128(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
    return static_cast<uint32_t>(_mm_cvtsi128_si32(s));
}

/// @brief The wrapping sum of four 64-bit lanes
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE uint64_t avx2_sum64(__m256i v) {
    const __m128i s = _mm_add_epi64(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    return static_cast<uint64_t>(_mm_cvtsi128_si64(s)) +
           static_cast<uint64_t>(_mm_extract_epi64(s, 1));
}

/// @brief The OR of four 64-bit lanes
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE uint64_t avx2_or64(__m256i v) {
    const __m128i s = _mm_or_si128(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    return static_cast<uint64_t>(_mm_cvtsi128_si64(s)) |
           static_cast<uint64_t>(_mm_extract_epi64(s, 1));
}

/// @brief v >> count, arithmetic, in 64-bit lanes: AVX2 has only the logical shift, so the
/// value is shifted biased to unsigned and then unbiased
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i avx2_sra64(__m256i v, __m128i count) {
    const __m256i bias = _mm256_set1_epi64x(INT64_MIN);
    return _mm256_sub_epi64(_mm256_srl_epi64(_mm256_xor_si256(v, bias), count),
                            _mm256_srl_epi64(bias, count));
}

}  // namespace micro_flac
