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

/// @file fixed_predictor_avx2.cpp
/// @brief The fixed-predictor scan in AVX2 (see avx2_kernels.h)

#include "avx2_kernels.h"

#if (FLAC_AVX2 == 1)

#include "avx2_intrinsics.h"

#ifdef MICRO_FLAC_AVX2_TEST_SWITCH
bool micro_flac_avx2_off = false;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
#endif

namespace micro_flac {

// Each difference comes from loads one sample apart rather than from running state, so
// eight samples' differences are independent of one another.
FLAC_AVX2_TARGET void avx2_scan(const int32_t* samples, uint32_t vectors, uint32_t* sums) {
    __m256i c0 = _mm256_setzero_si256();
    __m256i c1 = c0;
    __m256i c2 = c0;
    __m256i c3 = c0;
    __m256i c4 = c0;
    for (uint32_t v = 0; v < vectors; v++, samples += AVX2_VECTOR_SAMPLES) {
        const __m256i s0 = avx2_load(samples);
        const __m256i s1 = avx2_load(samples - 1);
        const __m256i s2 = avx2_load(samples - 2);
        const __m256i s3 = avx2_load(samples - 3);
        const __m256i s4 = avx2_load(samples - 4);
        // The first differences at this sample and the three before it, and so on down
        const __m256i a1 = _mm256_sub_epi32(s0, s1);
        const __m256i b1 = _mm256_sub_epi32(s1, s2);
        const __m256i d1 = _mm256_sub_epi32(s2, s3);
        const __m256i f1 = _mm256_sub_epi32(s3, s4);
        const __m256i a2 = _mm256_sub_epi32(a1, b1);
        const __m256i b2 = _mm256_sub_epi32(b1, d1);
        const __m256i d2 = _mm256_sub_epi32(d1, f1);
        const __m256i a3 = _mm256_sub_epi32(a2, b2);
        const __m256i b3 = _mm256_sub_epi32(b2, d2);
        const __m256i a4 = _mm256_sub_epi32(a3, b3);
        c0 = _mm256_add_epi32(c0, _mm256_abs_epi32(s0));
        c1 = _mm256_add_epi32(c1, _mm256_abs_epi32(a1));
        c2 = _mm256_add_epi32(c2, _mm256_abs_epi32(a2));
        c3 = _mm256_add_epi32(c3, _mm256_abs_epi32(a3));
        c4 = _mm256_add_epi32(c4, _mm256_abs_epi32(a4));
    }
    sums[0] = avx2_sum32(c0);
    sums[1] = avx2_sum32(c1);
    sums[2] = avx2_sum32(c2);
    sums[3] = avx2_sum32(c3);
    sums[4] = avx2_sum32(c4);
}

}  // namespace micro_flac

#endif  // FLAC_AVX2
