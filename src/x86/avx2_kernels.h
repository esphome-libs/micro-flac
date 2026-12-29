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

/// @file avx2_kernels.h
/// @brief The encoder's AVX2 kernels for x86-64 processors (src/x86/), built by GCC and
/// Clang and used where the processor has AVX2

#pragma once

#include "compiler.h"

// Not in builds that force FLAC_SPLIT_WIDE_LPC: they test the sums it adds, which these
// kernels would run in place of
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER) && \
    !FLAC_SPLIT_WIDE_LPC && !defined(MICRO_FLAC_DISABLE_X86_AVX2)
#define FLAC_AVX2 1
#endif

#if (FLAC_AVX2 == 1)

#include <cstdint>

#ifdef MICRO_FLAC_AVX2_TEST_SWITCH
// tests/encoder builds with this switch, to encode the same input through the kernels and
// through the code they replace
extern "C" bool micro_flac_avx2_off;
#endif

namespace micro_flac {

struct LpcPredictor;

/// @brief Samples in a 256-bit vector of 32-bit lanes, and of 64-bit lanes
constexpr uint32_t AVX2_VECTOR_SAMPLES = 8;
constexpr uint32_t AVX2_WIDE_VECTOR_SAMPLES = 4;

/// @brief Deepest subframe whose samples the residual kernels' 16-bit multiply-adds take
/// (LpcPredictor::samples16)
constexpr uint32_t AVX2_LPC_SAMPLE_BITS = 16;

/// @brief Whether the kernels are in use: on any processor with AVX2, outside the test build
inline bool avx2_enabled() {
#ifdef MICRO_FLAC_AVX2_TEST_SWITCH
    if (micro_flac_avx2_off) {
        return false;
    }
#endif
    return static_cast<bool>(__builtin_cpu_supports("avx2"));
}

// Every kernel takes a count of whole vectors, which may be zero, and no pointer needs any
// alignment. The callers run the scalar loops over what is left.

// fixed_predictor_avx2.cpp

/// @brief Sets sums[o] to the sum of the magnitudes of the o-th differences of
/// 8 * vectors samples, o = 0 to 4
///
/// The four samples before `samples` are read. A sum must fit 32 bits.
void avx2_scan(const int32_t* samples, uint32_t vectors, uint32_t* sums);

// lpc_analysis_avx2.cpp

/// @brief w[i] = (x[i] * weight + (1 << (shift - 1))) >> shift for 8 * vectors samples,
/// where the weight is the scalar window's taper_weight() at distance u + i * direction
/// from the edge
void avx2_taper(const int32_t* x, int32_t* w, uint32_t vectors, uint32_t u, int32_t direction,
                uint32_t step, uint32_t shift);

/// @brief avx2_taper() for the wide path's wide_taper_weight(), over 4 * vectors samples,
/// clamped as the scalar window clamps
///
/// No sample is at distance `taper` itself, where the weight would be 1.0.
void avx2_taper_wide(const int32_t* x, int32_t* w, uint32_t vectors, uint32_t u, int32_t direction,
                     uint32_t taper, uint64_t step, uint32_t shift);

/// @brief Adds the sum of w[i] * w[i - l] over `len` samples to sums[l], l = 0 to lags
///
/// For samples that fit 16 bits, with LPC_MAX_ORDER samples of history before w. This one
/// takes any len up to LPC_KERNEL_SAMPLES: it pads its own copy.
void avx2_correlate_narrow(const int32_t* w, uint32_t len, uint32_t lags, int64_t* sums);

/// @brief avx2_correlate_narrow() over 8 * vectors samples of any 32-bit values, each
/// product in 64 bits
void avx2_correlate_wide(const int32_t* w, uint32_t vectors, uint32_t lags, int64_t* sums);

/// @brief Returns the sum of the residual magnitudes of 8 * vectors samples, in wrapping
/// 32-bit arithmetic as the scalar loop, and ORs the magnitudes into *seen
///
/// The predictor's `order` samples before x are read.
uint32_t avx2_lpc_residual_sum(const LpcPredictor& predictor, const int32_t* x, uint32_t vectors,
                               uint32_t* seen);

/// @brief Replaces 8 * vectors samples with their residuals
void avx2_lpc_residuals(const LpcPredictor& predictor, int32_t* x, uint32_t vectors);

/// @brief avx2_lpc_residual_sum() on the wide path, over 4 * vectors samples
uint64_t avx2_lpc_residual_sum_wide(const LpcPredictor& predictor, const int32_t* x,
                                    uint32_t vectors, uint64_t* seen);

/// @brief avx2_lpc_residuals() on the wide path, over 4 * vectors samples
void avx2_lpc_residuals_wide(const LpcPredictor& predictor, int32_t* x, uint32_t vectors);

// pcm_packing_avx2.cpp: the encoder's packed input, of 2 or 3 `bytes` per sample. `vectors` counts
// eight frames, and `shift` is 32 less the depth to read samples at.

/// @brief unpack_stereo()
void avx2_unpack_stereo(int32_t* left, int32_t* right, const uint8_t* src, uint32_t vectors,
                        uint32_t shift, uint32_t bytes);

/// @brief unpack_channel(), for one or two channels
void avx2_unpack_channel(int32_t* dst, const uint8_t* src, uint32_t vectors, uint32_t ch,
                         uint32_t num_channels, uint32_t shift, uint32_t bytes);

/// @brief unpack_mid(), or unpack_side() if `side`
void avx2_unpack_mid_side(int32_t* dst, const uint8_t* src, uint32_t vectors, uint32_t shift,
                          uint32_t bytes, uint32_t wasted, bool side);

}  // namespace micro_flac

#endif  // FLAC_AVX2
