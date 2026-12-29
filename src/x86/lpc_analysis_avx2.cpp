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

/// @file lpc_analysis_avx2.cpp
/// @brief The LPC window, autocorrelation and residual loops in AVX2 (see avx2_kernels.h)
///
/// Every kernel computes exactly what the scalar loop in lpc_analysis.cpp does: the encoded
/// bytes must not depend on the processor.

#include "avx2_kernels.h"

#if (FLAC_AVX2 == 1) && !defined(MICRO_FLAC_ENCODER_DISABLE_LPC)

#include "avx2_intrinsics.h"
#include "lpc_analysis.h"
#include "lpc_window.h"

#include <cstddef>
#include <cstdint>

namespace micro_flac {

// ============================================================================
// Window
// ============================================================================

FLAC_AVX2_TARGET void avx2_taper(const int32_t* x, int32_t* w, uint32_t vectors, uint32_t u,
                                 int32_t direction, uint32_t step, uint32_t shift) {
    const __m256i ramp =
        _mm256_mullo_epi32(_mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7), _mm256_set1_epi32(direction));
    const __m256i step_v = _mm256_set1_epi32(static_cast<int32_t>(step));
    const __m256i round = _mm256_set1_epi32(int32_t{1} << (shift - 1));
    const __m128i shift_v = _mm_cvtsi32_si128(static_cast<int>(shift));
    const __m256i last = _mm256_set1_epi32(WINDOW_TABLE_STEPS - 1);
    const __m256i low16 = _mm256_set1_epi32(UINT16_MAX);
    const __m256i frac_mask = _mm256_set1_epi32(PHASE_FRAC_MASK);
    const __m256i capped = _mm256_set1_epi32(WINDOW_ONE - 1);
    const uint32_t advance =
        static_cast<uint32_t>(static_cast<int32_t>(AVX2_VECTOR_SAMPLES) * direction);
    for (uint32_t v = 0; v < vectors; v++) {
        const __m256i uv = _mm256_add_epi32(_mm256_set1_epi32(static_cast<int32_t>(u)), ramp);
        const __m256i phase = _mm256_mullo_epi32(uv, step_v);
        const __m256i index = _mm256_srli_epi32(phase, PHASE_INDEX_SHIFT);
        const __m256i past = _mm256_cmpgt_epi32(index, last);
        // One gather reads a table entry and the next: they are 16 bits each
        const __m256i pair = _mm256_i32gather_epi32(reinterpret_cast<const int*>(WINDOW_TABLE),
                                                    _mm256_min_epi32(index, last), 2);
        const __m256i lo = _mm256_and_si256(pair, low16);
        const __m256i hi = _mm256_srli_epi32(pair, 16);
        const __m256i frac = _mm256_and_si256(phase, frac_mask);
        const __m256i interpolated = _mm256_add_epi32(
            lo, _mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(hi, lo), frac),
                                  PHASE_INDEX_SHIFT));
        const __m256i weight = _mm256_blendv_epi8(interpolated, capped, past);
        avx2_store(
            w, _mm256_sra_epi32(_mm256_add_epi32(_mm256_mullo_epi32(avx2_load(x), weight), round),
                                shift_v));
        x += AVX2_VECTOR_SAMPLES;
        w += AVX2_VECTOR_SAMPLES;
        u += advance;
    }
}

namespace {

// (v + WIDE_WEIGHT_ROUND) >> WIDE_WEIGHT_Q, right in each lane's low half, which is all the
// next multiply reads
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i q31(__m256i v) {
    return _mm256_srli_epi64(_mm256_add_epi64(v, _mm256_set1_epi64x(WIDE_WEIGHT_ROUND)),
                             WIDE_WEIGHT_Q);
}

}  // namespace

// wide_taper_weight()'s polynomial in 64-bit lanes: every operand fits 32 bits, so each
// product is one signed multiply of the lanes' low halves.
FLAC_AVX2_TARGET void avx2_taper_wide(const int32_t* x, int32_t* w, uint32_t vectors, uint32_t u,
                                      int32_t direction, uint32_t taper, uint64_t step,
                                      uint32_t shift) {
    const __m256i ramp =
        _mm256_mul_epi32(_mm256_setr_epi64x(0, 1, 2, 3), _mm256_set1_epi64x(direction));
    const __m256i taper_v = _mm256_set1_epi64x(taper);
    const __m256i step_lo = _mm256_set1_epi64x(static_cast<int64_t>(step & UINT32_MAX));
    const __m256i step_hi = _mm256_set1_epi64x(static_cast<int64_t>(step >> 32));
    const __m256i z_round = _mm256_set1_epi64x(int64_t{1} << 15);
    const __m256i round = _mm256_set1_epi64x(int64_t{1} << (shift - 1));
    const __m128i shift_v = _mm_cvtsi32_si128(static_cast<int>(shift));
    const __m128i most = _mm_set1_epi32(WIDE_WINDOWED_MAX);
    const __m128i least = _mm_set1_epi32(-WIDE_WINDOWED_MAX);
    const uint32_t advance =
        static_cast<uint32_t>(static_cast<int32_t>(AVX2_WIDE_VECTOR_SAMPLES) * direction);
    for (uint32_t n = 0; n < vectors; n++) {
        const __m256i uv = _mm256_add_epi64(_mm256_set1_epi64x(u), ramp);
        const __m256i upper = _mm256_cmpgt_epi64(_mm256_add_epi64(uv, uv), taper_v);
        const __m256i v = _mm256_blendv_epi8(uv, _mm256_sub_epi64(taper_v, uv), upper);
        // v * step, a 16-bit by 48-bit product, from step's halves
        const __m256i product = _mm256_add_epi64(
            _mm256_mul_epu32(v, step_lo), _mm256_slli_epi64(_mm256_mul_epu32(v, step_hi), 32));
        const __m256i z = _mm256_srli_epi64(_mm256_add_epi64(product, z_round), 16);
        const __m256i z2 = q31(_mm256_mul_epi32(z, z));
        __m256i poly = _mm256_set1_epi64x(WIDE_SINE_COEFFS[0]);
        for (uint32_t k = 1; k < 5; k++) {
            poly = _mm256_add_epi64(_mm256_set1_epi64x(WIDE_SINE_COEFFS[k]),
                                    q31(_mm256_mul_epi32(z2, poly)));
        }
        const __m256i z3 = q31(_mm256_mul_epi32(z, z2));
        const __m256i sine = _mm256_add_epi64(z, q31(_mm256_mul_epi32(z3, poly)));
        const __m256i square = q31(_mm256_mul_epi32(sine, sine));
        const __m256i weight = _mm256_blendv_epi8(
            square, _mm256_sub_epi64(_mm256_set1_epi64x(WIDE_WEIGHT_ONE), square), upper);
        const __m256i scaled = _mm256_add_epi64(_mm256_mul_epi32(avx2_load_wide(x), weight), round);
        const __m128i windowed = avx2_low_halves(avx2_sra64(scaled, shift_v));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(w),
                         _mm_max_epi32(_mm_min_epi32(windowed, most), least));
        x += AVX2_WIDE_VECTOR_SAMPLES;
        w += AVX2_WIDE_VECTOR_SAMPLES;
        u += advance;
    }
}

// ============================================================================
// Autocorrelation
// ============================================================================

// Samples in a vector of 16-bit lanes
constexpr uint32_t NARROW_VECTOR_SAMPLES = 16;

// Sixteen products per multiply-add, over a 16-bit copy of the piece and its history,
// zero-padded to whole vectors.
FLAC_AVX2_TARGET void avx2_correlate_narrow(const int32_t* w, uint32_t len, uint32_t lags,
                                            int64_t* sums) {
    alignas(32) int16_t buffer[NARROW_VECTOR_SAMPLES + LPC_KERNEL_SAMPLES];
    int16_t* const p = buffer + NARROW_VECTOR_SAMPLES;
    for (uint32_t i = 1; i <= LPC_MAX_ORDER; i++) {
        p[-static_cast<int32_t>(i)] = static_cast<int16_t>(w[-static_cast<int32_t>(i)]);
    }
    const uint32_t whole = len & ~(NARROW_VECTOR_SAMPLES - 1);
    const uint32_t padded = (len + NARROW_VECTOR_SAMPLES - 1) & ~(NARROW_VECTOR_SAMPLES - 1);
    for (uint32_t i = 0; i < whole; i += NARROW_VECTOR_SAMPLES) {
        // The pack works within each 128-bit half, so its quarters come out interleaved
        const __m256i packed =
            _mm256_packs_epi32(avx2_load(w + i), avx2_load(w + i + AVX2_VECTOR_SAMPLES));
        _mm256_store_si256(reinterpret_cast<__m256i*>(p + i),
                           _mm256_permute4x64_epi64(packed, _MM_SHUFFLE(3, 1, 2, 0)));
    }
    for (uint32_t i = whole; i < padded; i++) {
        p[i] = (i < len) ? static_cast<int16_t>(w[i]) : int16_t{0};
    }
    for (uint32_t l = 0; l <= lags; l++) {
        __m256i acc = _mm256_setzero_si256();
        for (uint32_t i = 0; i < padded; i += NARROW_VECTOR_SAMPLES) {
            const __m256i a = _mm256_load_si256(reinterpret_cast<const __m256i*>(p + i));
            const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i - l));
            // A pair of products reaches almost 2^31, so each lane is widened before it is added
            const __m256i pairs = _mm256_madd_epi16(a, b);
            acc = _mm256_add_epi64(acc, _mm256_cvtepi32_epi64(_mm256_castsi256_si128(pairs)));
            acc = _mm256_add_epi64(acc, _mm256_cvtepi32_epi64(_mm256_extracti128_si256(pairs, 1)));
        }
        sums[l] += static_cast<int64_t>(avx2_sum64(acc));
    }
}

FLAC_AVX2_TARGET void avx2_correlate_wide(const int32_t* w, uint32_t vectors, uint32_t lags,
                                          int64_t* sums) {
    for (uint32_t l = 0; l <= lags; l++) {
        const int32_t* const partner = w - l;
        __m256i acc = _mm256_setzero_si256();
        for (uint32_t i = 0; i < vectors * AVX2_VECTOR_SAMPLES; i += AVX2_VECTOR_SAMPLES) {
            // The multiply takes each 64-bit lane's low half: the even samples, then the odd
            const __m256i a = avx2_load(w + i);
            const __m256i b = avx2_load(partner + i);
            acc = _mm256_add_epi64(acc, _mm256_mul_epi32(a, b));
            acc = _mm256_add_epi64(
                acc, _mm256_mul_epi32(_mm256_srli_epi64(a, 32), _mm256_srli_epi64(b, 32)));
        }
        sums[l] += static_cast<int64_t>(avx2_sum64(acc));
    }
}

// ============================================================================
// Residuals
// ============================================================================

namespace {

// Each coefficient in every 32-bit lane. With SAMPLES16 only the lane's low half holds it:
// the samples fit 16 bits, so a multiply-add of 16-bit halves is then the whole product.
template <bool SAMPLES16>
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE void coefficient_vectors(const LpcPredictor& predictor,
                                                             __m256i* cv) {
    for (uint32_t j = 0; j < predictor.order; j++) {
        const int32_t c = predictor.coefficients[j];
        const int32_t low_half = c & UINT16_MAX;
        cv[j] = _mm256_set1_epi32(SAMPLES16 ? low_half : c);
    }
}

// The residuals of the eight samples at `at`
template <bool SAMPLES16>
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i residuals(const __m256i* cv, uint32_t order,
                                                      __m128i shift, const int32_t* at) {
    __m256i prediction = _mm256_setzero_si256();
    for (uint32_t j = 0; j < order; j++) {
        const __m256i history = avx2_load(at - 1 - j);
        prediction = _mm256_add_epi32(prediction, SAMPLES16 ? _mm256_madd_epi16(history, cv[j])
                                                            : _mm256_mullo_epi32(history, cv[j]));
    }
    return _mm256_sub_epi32(avx2_load(at), _mm256_sra_epi32(prediction, shift));
}

template <bool SAMPLES16>
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE uint32_t residual_sum(const LpcPredictor& predictor,
                                                          const int32_t* x, uint32_t vectors,
                                                          uint32_t* seen) {
    __m256i cv[LPC_MAX_ORDER];
    coefficient_vectors<SAMPLES16>(predictor, cv);
    const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(predictor.shift));
    __m256i total = _mm256_setzero_si256();
    __m256i any = _mm256_setzero_si256();
    for (uint32_t v = 0; v < vectors; v++, x += AVX2_VECTOR_SAMPLES) {
        const __m256i magnitude =
            _mm256_abs_epi32(residuals<SAMPLES16>(cv, predictor.order, shift, x));
        total = _mm256_add_epi32(total, magnitude);
        any = _mm256_or_si256(any, magnitude);
    }
    *seen |= avx2_or32(any);
    return avx2_sum32(total);
}

// Last vector first, as the scalar loop goes last sample first: a residual reads only
// samples below it
template <bool SAMPLES16>
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE void residuals_in_place(const LpcPredictor& predictor,
                                                            int32_t* x, uint32_t vectors) {
    __m256i cv[LPC_MAX_ORDER];
    coefficient_vectors<SAMPLES16>(predictor, cv);
    const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(predictor.shift));
    for (uint32_t v = vectors; v-- > 0;) {
        int32_t* const at = x + (static_cast<size_t>(v) * AVX2_VECTOR_SAMPLES);
        avx2_store(at, residuals<SAMPLES16>(cv, predictor.order, shift, at));
    }
}

FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE void coefficient_vectors_wide(const LpcPredictor& predictor,
                                                                  __m256i* cv) {
    for (uint32_t j = 0; j < predictor.order; j++) {
        cv[j] = _mm256_set1_epi64x(predictor.coefficients[j]);
    }
}

// The residuals of the four samples at `at`, in 64-bit lanes
FLAC_AVX2_TARGET FLAC_ALWAYS_INLINE __m256i residuals_wide(const __m256i* cv, uint32_t order,
                                                           __m128i shift, const int32_t* at) {
    __m256i prediction = _mm256_setzero_si256();
    for (uint32_t j = 0; j < order; j++) {
        prediction =
            _mm256_add_epi64(prediction, _mm256_mul_epi32(avx2_load_wide(at - 1 - j), cv[j]));
    }
    return _mm256_sub_epi64(avx2_load_wide(at), avx2_sra64(prediction, shift));
}

}  // namespace

FLAC_AVX2_TARGET uint32_t avx2_lpc_residual_sum(const LpcPredictor& predictor, const int32_t* x,
                                                uint32_t vectors, uint32_t* seen) {
    return predictor.samples16 ? residual_sum<true>(predictor, x, vectors, seen)
                               : residual_sum<false>(predictor, x, vectors, seen);
}

FLAC_AVX2_TARGET void avx2_lpc_residuals(const LpcPredictor& predictor, int32_t* x,
                                         uint32_t vectors) {
    if (predictor.samples16) {
        residuals_in_place<true>(predictor, x, vectors);
    } else {
        residuals_in_place<false>(predictor, x, vectors);
    }
}

FLAC_AVX2_TARGET uint64_t avx2_lpc_residual_sum_wide(const LpcPredictor& predictor,
                                                     const int32_t* x, uint32_t vectors,
                                                     uint64_t* seen) {
    __m256i cv[LPC_MAX_ORDER];
    coefficient_vectors_wide(predictor, cv);
    const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(predictor.shift));
    __m256i total = _mm256_setzero_si256();
    __m256i any = _mm256_setzero_si256();
    for (uint32_t v = 0; v < vectors; v++, x += AVX2_WIDE_VECTOR_SAMPLES) {
        const __m256i r = residuals_wide(cv, predictor.order, shift, x);
        const __m256i sign = _mm256_cmpgt_epi64(_mm256_setzero_si256(), r);
        const __m256i magnitude = _mm256_sub_epi64(_mm256_xor_si256(r, sign), sign);
        total = _mm256_add_epi64(total, magnitude);
        any = _mm256_or_si256(any, magnitude);
    }
    *seen |= avx2_or64(any);
    return avx2_sum64(total);
}

FLAC_AVX2_TARGET void avx2_lpc_residuals_wide(const LpcPredictor& predictor, int32_t* x,
                                              uint32_t vectors) {
    __m256i cv[LPC_MAX_ORDER];
    coefficient_vectors_wide(predictor, cv);
    const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(predictor.shift));
    for (uint32_t v = vectors; v-- > 0;) {
        int32_t* const at = x + (static_cast<size_t>(v) * AVX2_WIDE_VECTOR_SAMPLES);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(at),
                         avx2_low_halves(residuals_wide(cv, predictor.order, shift, at)));
    }
}

}  // namespace micro_flac

#endif  // FLAC_AVX2
