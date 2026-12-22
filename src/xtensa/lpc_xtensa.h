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

/// @file lpc_xtensa.h
/// @brief Xtensa assembly LPC platform detection and function declarations
///
/// Detects Xtensa hardware features (MAC16, MULL, CLAMPS, hardware loops) and declares the LPC
/// restoration assembly functions for ESP32/ESP32-S3.
/// Also defines STORE_BARRIER, which the assembly puts after every store.

#pragma once

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#ifdef __XTENSA__
#include <xtensa/config/core-isa.h>

// Enable assembly optimization if we have the required Xtensa features
// (the ESP32 and ESP32-S3; the ESP32-S2 has neither hardware loops nor MAC16)
#if ((XCHAL_HAVE_LOOPS == 1) && (XCHAL_HAVE_MUL32 == 1) && (XCHAL_HAVE_MAC16 == 1) && \
     (XCHAL_HAVE_CLAMPS == 1) && !defined(MICRO_FLAC_DISABLE_XTENSA_ASM))
#define FLAC_LPC_XTENSA_ENABLED 1
#endif

#ifdef __ASSEMBLER__
// Goes after every store. ESP32s before revision 3.0 can lose a 32-bit store to PSRAM if an
// interrupt comes in before the same address is loaded (erratum CPU-3.9). ESP-IDF's workaround is a
// compiler flag, which leaves assembly unchanged. The erratum's other remedy, four nops, is not
// enough: if the store misses the cache, a load hundreds of cycles later can still lose it.
#ifdef CONFIG_SPIRAM_CACHE_WORKAROUND
#define STORE_BARRIER memw
#else
#define STORE_BARRIER
#endif
#endif  // __ASSEMBLER__

#endif  // __XTENSA__

// C/C++ declarations - not visible to the assembler
#ifndef __ASSEMBLER__

#include <cstddef>  // IWYU pragma: keep (used by declarations guarded to Xtensa builds)
#include <cstdint>  // IWYU pragma: keep (used by declarations guarded to Xtensa builds)

#ifdef __cplusplus
extern "C" {
#endif

#if (FLAC_LPC_XTENSA_ENABLED == 1)

/// @brief LPC restoration on the MAC16 unit, for samples that fit in 16 bits
///
/// @param window The first `taps` samples, restored, followed by `count` residuals (restored
/// in-place)
/// @param count Residuals to restore (at least 1)
/// @param coefficients `taps` coefficients, oldest sample's first; 4-byte aligned
/// @param taps 4, 6, 8, 10 or 12
/// @param shift Prediction shift (0-15)
/// @return How many residuals were restored: `count`, or up to and including the first sample that
/// does not fit in 16 bits
/// @note The first `taps` samples must fit in 16 bits, and every prediction before the shift in 32.
size_t restore_lpc_mac16_narrow_asm(int32_t* window, size_t count, const int16_t* coefficients,
                                    uint32_t taps, uint32_t shift);

/// @brief LPC restoration on the MAC16 unit, for any 32-bit samples
///
/// Takes and leaves restored samples split into two signed 16-bit halves: x ^ 0x8000.
///
/// @param window The first `taps` samples, split, followed by `count` residuals (not split),
/// restored in-place as split samples
/// @param count Residuals to restore (at least 1)
/// @param coefficients `taps` coefficients, oldest sample's first; 4-byte aligned
/// @param taps 4, 6, 8, 10, 12, 16, 20, 24, 28 or 32
/// @param shift Prediction shift (0-15)
/// @param bias The coefficients' sum times 2^(15 - shift), modulo 2^32
void restore_lpc_mac16_split_asm(int32_t* window, size_t count, const int16_t* coefficients,
                                 uint32_t taps, uint32_t shift, uint32_t bias);

/// @brief restore_lpc_mac16_split_asm() for a side channel whose samples may need 33 bits
///
/// @param window As for restore_lpc_mac16_split_asm(): the first `taps` samples must fit in 32 bits
/// @param count Residuals to restore (at least 1)
/// @param coefficients `taps` coefficients, oldest sample's first; 4-byte aligned. Their absolute
/// values must add up to less than 2^(14 + shift)
/// @param taps 4, 6, 8, 10 or 12
/// @param shift Prediction shift (0-15)
/// @param bias The coefficients' sum times 2^(15 - shift), modulo 2^32
/// @return How many residuals were restored: `count`, or those before the first sample that needs
/// 33 bits, whose residual and all later ones are left alone
size_t restore_lpc_mac16_side_asm(int32_t* window, size_t count, const int16_t* coefficients,
                                  uint32_t taps, uint32_t shift, uint32_t bias);

#endif  // FLAC_LPC_XTENSA_ENABLED

#ifdef __cplusplus
}
#endif

#endif  // __ASSEMBLER__
