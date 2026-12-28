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

/// @file pie_kernels_xtensa.h
/// @brief The encoder's assembly kernels for the ESP32-S3's PIE vector extension
///
/// The ESP32-P4's kernels (riscv/pie_kernels.h) keep the same contracts and share the C++
/// that calls them, so a contract changes in both headers.

#pragma once

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

// This extension has every kernel but the unpacking ones. Its adds saturate
// signed, so a lane of the scan's sums holds a bit less than 32 bits.
#if defined(CONFIG_IDF_TARGET_ESP32S3) && !defined(MICRO_FLAC_DISABLE_XTENSA_PIE_ASM)
#define FLAC_PIE_XTENSA 1
#define FLAC_PIE_ENABLED 1
#define FLAC_PIE_RICE_ENABLED 1
#define FLAC_PIE_LANE_BITS 31
// Vectors scan_chunk() takes per kernel call, whose differences go on its stack. Twice the
// ESP32-P4's: 3% faster on 16-bit input.
#define FLAC_PIE_SCAN_VECTORS 32
#endif

#if (FLAC_PIE_XTENSA == 1)
// Residuals micro_flac_pie_rice_codes() prepares at a time: its lengths go this many
// entries after its codes
#define FLAC_PIE_RICE_BATCH 64
// Largest parameter micro_flac_pie_rice_codes() takes
#define FLAC_PIE_RICE_K_MAX 24
#endif

#ifndef __ASSEMBLER__

#include <cstdint>  // IWYU pragma: keep (used by declarations guarded to PIE builds)

#if (FLAC_PIE_XTENSA == 1)

#ifdef MICRO_FLAC_PIE_TEST_SWITCH
// examples/test_pie_asm builds with this switch, to encode the same input
// through the kernels and through the code they replace
extern "C" bool micro_flac_pie_off;
// Set when a lane of the scan's sums reached its ceiling, so may have lost some
extern "C" bool micro_flac_pie_lane_full;
#endif

namespace micro_flac {

struct BitWriterLocal;

/// @brief Samples in a 128-bit vector, and its size and alignment in bytes
constexpr uint32_t PIE_VECTOR_SAMPLES = 4;
constexpr uint32_t PIE_VECTOR_BYTES = 16;

/// @brief Whether the kernels are in use: always, outside the test build
inline bool pie_enabled() {
#ifdef MICRO_FLAC_PIE_TEST_SWITCH
    return !micro_flac_pie_off;
#else
    return true;
#endif
}

/// @brief How many of the n samples at p (4-byte aligned) come before the first 16-byte
/// boundary, where the vector kernels can start: 0 to 3, or all n
// cppcheck-suppress unusedFunction -- it does not analyze the callers' ESP32-S3 configuration
inline uint32_t pie_head_samples(const int32_t* p, uint32_t n) {
    // cppcheck-suppress knownConditionTrueFalse -- constant outside the test build
    if (!pie_enabled()) {
        return n;
    }
    const uint32_t to_boundary =
        static_cast<uint32_t>((0U - reinterpret_cast<uintptr_t>(p)) & (PIE_VECTOR_BYTES - 1)) /
        sizeof(int32_t);
    return (n < to_boundary) ? n : to_boundary;
}

}  // namespace micro_flac

extern "C" {

// fixed_predictor_pie_xtensa.S: every pointer is 16-byte aligned and every count is
// in vectors of four samples, at least one.

/// @brief Adds the magnitudes of src's samples and of their first four differences to the
/// lane sums lanes[0..4], and ORs the samples into lanes[5]
///
/// Each of the six is four 32-bit lanes; an order's sum is its four lanes' total. prev[o]
/// is the sample before src's first at difference level o, replaced by the run's last.
/// scratch holds 4 * vectors samples. A lane gains one magnitude per vector and must stay
/// below 2^31.
void micro_flac_pie_scan(const int32_t* src, int32_t* scratch, uint32_t vectors, int32_t* prev,
                         uint32_t* lanes);

/// @brief Turns x into its order-th difference in place, order >= 1
///
/// levels[o] is as micro_flac_pie_scan()'s prev[o].
void micro_flac_pie_cascade(int32_t* x, uint32_t vectors, int32_t* levels, uint32_t order);

/// @brief mid = (left + right) >> 1 and side = left - right, in place
void micro_flac_pie_mid_side(int32_t* left_to_mid, int32_t* right_to_side, uint32_t vectors);

// rice_coding_pie_xtensa.S

/// @brief Writes Rice codes at parameter k (1-30) for `count` >= 1 residuals, unchecked
///
/// Returns residuals + count, or sooner at a residual whose code is longer than 32 bits,
/// which the caller writes itself. The writer is left with less than a byte pending.
/// Up to three bytes before bw->pos are read and stored back, so they must belong to the
/// output: a frame's header always precedes its codes.
const int32_t* micro_flac_pie_write_rice(const int32_t* residuals, uint32_t count, uint32_t k,
                                         micro_flac::BitWriterLocal* bw);

/// @brief The codes of 4 * vectors residuals at parameter k (1-24), for
/// micro_flac_pie_write_codes(): codes[i] and its length, codes[FLAC_PIE_RICE_BATCH + i]
///
/// Both pointers are 16-byte aligned, and vectors is at most FLAC_PIE_RICE_BATCH / 4.
void micro_flac_pie_rice_codes(uint32_t* codes, const int32_t* residuals, uint32_t vectors,
                               uint32_t k);

/// @brief Writes `count` >= 1 codes from micro_flac_pie_rice_codes(), unchecked, returning
/// how many: fewer than count when the next is longer than 32 bits
uint32_t micro_flac_pie_write_codes(const uint32_t* codes, uint32_t count,
                                    micro_flac::BitWriterLocal* bw);

// lpc_analysis_pie_xtensa.S: every pointer is 16-byte aligned and every count is in
// blocks of eight 16-bit samples, at least one.

/// @brief dst[i] = src[i] for n >= 1 samples that fit 16 bits; no alignment needed
void micro_flac_pie_narrow(int16_t* dst, const int32_t* src, uint32_t n);

/// @brief w[i] = max(-32767, ((x[i] * weights[i] + 16384) >> 15) + x[i]) for 8 * blocks
/// samples that fit 16 bits
///
/// weights[i] is the Q15 window weight minus 32768, -32768 to 0.
void micro_flac_pie_window(int16_t* w, const int32_t* x, const int16_t* weights, uint32_t blocks);

/// @brief Returns the sum of w[i] * w[i - lag] over 8 * blocks samples, lag 0-15
///
/// The 16 samples before w are read, and one block past the end, whose values do not
/// matter. The sum must fit 40 bits.
int64_t micro_flac_pie_correlate(const int16_t* w, uint32_t blocks, uint32_t lag);

/// @brief Returns the sum of the residual magnitudes of 8 * blocks samples
///
/// coefficients holds 16: the predictor's twelve (zero past its order), -1, which these
/// kernels do not use, two zeros and -(1 << shift). terms is 4, 8 or 12, at least the order.
/// *largest receives the largest magnitude, where 32767 means "or more". The 16 samples before x
/// are read.
uint32_t micro_flac_pie_lpc_residual_sum(const int16_t* x, uint32_t blocks,
                                         const int16_t* coefficients, uint32_t shift,
                                         uint32_t terms, uint32_t* largest);

/// @brief Stores the residuals of 8 * blocks samples in out and returns the largest
/// magnitude, as micro_flac_pie_lpc_residual_sum() does
uint32_t micro_flac_pie_lpc_residuals(const int16_t* x, uint32_t blocks,
                                      const int16_t* coefficients, uint32_t shift, uint32_t terms,
                                      int32_t* out);

}  // extern "C"

namespace micro_flac {

/// @brief write_rice_block() over the assembly loops, for k >= 1 (subframe_coding.cpp)
void pie_write_rice_block(BitWriterLocal& bw, const int32_t* residuals, uint32_t count, uint32_t k);

}  // namespace micro_flac

#endif  // FLAC_PIE_XTENSA

#endif  // __ASSEMBLER__
