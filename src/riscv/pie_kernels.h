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

/// @file pie_kernels.h
/// @brief The encoder's assembly kernels for the ESP32-P4's PIE vector extension
/// (src/riscv/)
///
/// The ESP32-S3's kernels (xtensa/pie_kernels_xtensa.h) keep the same contracts and share
/// the C++ that calls them, so a contract changes in both headers.

#pragma once

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

// ESP32-P4 chips from revision 3.0 and the early ones before it encode the
// same mnemonics differently, so an image runs on one kind only. ESP-IDF v5.x
// calls the early encoding Xesppie, the only one before v5.5.2. v6.1 calls it
// an older version of Xespv, whose macro does not tell the two apart: the
// Kconfig option does.
//
// What a kernel may use:
// - x8-x15 and x24-x31 only, as the address and scalar operands of PIE
//   instructions.
// - Loops through pie_loop (pie_macros.inc), a hardware loop (Xesploop) only
//   from revision 3.0. On an early chip, a hardware loop that has run with a
//   count of 1 can stop after one pass the next time, whatever its count
//   (measured on revision 1.3).
// - From revision 3.0, Zbb through `.option arch, +zbb`: the
//   chip implements it, though ESP-IDF v5.5's -march omits it.
// - Not q3: ESP-IDF v5.5's context switch does not save it (v6.1 does).
// - No rounding mode from the CFG register, which is not saved per task
//   either: an instruction that takes a rounding mode names one (rdn). On an
//   early chip none can, and CFG always decides, so there a kernel only
//   shifts out bits it has cleared, which is exact in every mode.
// - SAR only through pie_set_sar (pie_macros.inc): v5.5 restores it from the
//   FFT bit width's field.
// The plain add, subtract and shift mnemonics saturate.
#if (defined(__riscv_xespv) || defined(__riscv_xesppie)) && \
    !defined(MICRO_FLAC_DISABLE_RISCV_PIE_ASM)
#define FLAC_PIE_RISCV 1
#define FLAC_PIE_ENABLED 1
#define FLAC_PIE_UNPACK 1  // The unpacking kernels
// Bits a lane of the scan's sums holds
#define FLAC_PIE_LANE_BITS 32
// Vectors scan_chunk() takes per kernel call, whose differences go on its stack
#define FLAC_PIE_SCAN_VECTORS 16
#if defined(__riscv_xesppie) || defined(CONFIG_ESP32P4_SELECTS_REV_LESS_V3)
#define FLAC_PIE_EARLY_CHIP 1
#else
#define FLAC_PIE_EARLY_CHIP 0
// The Rice writer leans on the hardware loop and on Zbb's rev8. Without them
// it measured no faster than the C++ loop.
#define FLAC_PIE_RICE_ENABLED 1
#endif
#endif

#if (FLAC_PIE_RISCV == 1)
// Residuals micro_flac_pie_rice_codes() prepares at a time: its lengths go this many
// entries after its codes
#define FLAC_PIE_RICE_BATCH 32
// Largest parameter micro_flac_pie_rice_codes() takes
#define FLAC_PIE_RICE_K_MAX 15
#endif

#ifndef __ASSEMBLER__

#include <cstdint>  // IWYU pragma: keep (used by declarations guarded to PIE builds)

#if (FLAC_PIE_RISCV == 1)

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
// cppcheck-suppress unusedFunction -- it does not analyze the callers' ESP32-P4 configuration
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

// fixed_predictor_pie.S: every pointer is 16-byte aligned and every count is
// in vectors of four samples, at least one.

/// @brief Adds the magnitudes of src's samples and of their first four differences to the
/// lane sums lanes[0..4], and ORs the samples into lanes[5]
///
/// Each of the six is four 32-bit lanes; an order's sum is its four lanes' total. prev[o]
/// is the sample before src's first at difference level o, replaced by the run's last.
/// scratch holds 4 * vectors samples. A lane gains one magnitude per vector and must stay
/// below 2^32.
void micro_flac_pie_scan(const int32_t* src, int32_t* scratch, uint32_t vectors, int32_t* prev,
                         uint32_t* lanes);

/// @brief Turns x into its order-th difference in place, order >= 1
///
/// levels[o] is as micro_flac_pie_scan()'s prev[o].
void micro_flac_pie_cascade(int32_t* x, uint32_t vectors, int32_t* levels, uint32_t order);

/// @brief mid = (left + right) >> 1 and side = left - right, in place
void micro_flac_pie_mid_side(int32_t* left_to_mid, int32_t* right_to_side, uint32_t vectors);

// pcm_unpacking_pie.S

/// @brief dst[i] = the 16-bit sample at src + i * stride, shifted right by `shift`, n >= 1
///
/// src is 2-byte aligned and stride is even. dst needs no alignment.
void micro_flac_pie_unpack_16bit_channel(int32_t* dst, const uint8_t* src, uint32_t n,
                                         uint32_t stride, uint32_t shift);

/// @brief dst[i] = the 24-bit sample at src + i * stride, shifted right by `shift`, n >= 1
///
/// Neither pointer needs any alignment.
void micro_flac_pie_unpack_24bit_channel(int32_t* dst, const uint8_t* src, uint32_t n,
                                         uint32_t stride, uint32_t shift);

#if (FLAC_PIE_RICE_ENABLED == 1)

// rice_coding_pie.S

/// @brief Writes Rice codes at parameter k (1-30) for `count` >= 1 residuals, unchecked
///
/// Returns residuals + count, or sooner at a residual whose code is longer than 32 bits,
/// which the caller writes itself. The writer is left with less than a byte pending.
/// Up to three bytes before bw->pos are read and stored back, so they must belong to the
/// output: a frame's header always precedes its codes.
const int32_t* micro_flac_pie_write_rice(const int32_t* residuals, uint32_t count, uint32_t k,
                                         micro_flac::BitWriterLocal* bw);

/// @brief The codes of 4 * vectors residuals at parameter k (1-15), for
/// micro_flac_pie_write_codes(): codes[i] and its length, codes[FLAC_PIE_RICE_BATCH + i]
///
/// Both pointers are 16-byte aligned, and vectors is at most FLAC_PIE_RICE_BATCH / 4.
void micro_flac_pie_rice_codes(uint32_t* codes, const int32_t* residuals, uint32_t vectors,
                               uint32_t k);

/// @brief Writes `count` >= 1 codes from micro_flac_pie_rice_codes(), unchecked, returning
/// how many: fewer than count when the next is longer than 32 bits
///
/// The entry after the last is loaded, so `codes` holds one more than it uses.
uint32_t micro_flac_pie_write_codes(const uint32_t* codes, uint32_t count,
                                    micro_flac::BitWriterLocal* bw);

#endif  // FLAC_PIE_RICE_ENABLED

// lpc_analysis_pie.S: every pointer is 16-byte aligned and every count is in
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
/// coefficients holds 16: the predictor's twelve (zero past its order), -1, two zeros and
/// -(1 << shift). terms is 4, 8 or 12, at least the order. *largest receives the largest
/// magnitude, where 32767 means "or more". The 16 samples before x are read.
uint32_t micro_flac_pie_lpc_residual_sum(const int16_t* x, uint32_t blocks,
                                         const int16_t* coefficients, uint32_t shift,
                                         uint32_t terms, uint32_t* largest);

/// @brief Stores the residuals of 8 * blocks samples in out and returns the largest
/// magnitude, as micro_flac_pie_lpc_residual_sum() does
uint32_t micro_flac_pie_lpc_residuals(const int16_t* x, uint32_t blocks,
                                      const int16_t* coefficients, uint32_t shift, uint32_t terms,
                                      int32_t* out);

}  // extern "C"

#if (FLAC_PIE_RICE_ENABLED == 1)

namespace micro_flac {

/// @brief write_rice_block() over the assembly loops, for k >= 1 (subframe_coding.cpp)
void pie_write_rice_block(BitWriterLocal& bw, const int32_t* residuals, uint32_t count, uint32_t k);

}  // namespace micro_flac

#endif  // FLAC_PIE_RICE_ENABLED

#endif  // FLAC_PIE_RISCV

#endif  // __ASSEMBLER__
