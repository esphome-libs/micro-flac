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

/// @file lpc.h
/// @brief Restoration of FLAC's LPC and fixed-predictor subframes
///
/// See "LPC Restoration" and "Fixed-Predictor Restoration" in src/README.md for the
/// loops behind these functions.

#pragma once

#include "xtensa/lpc_xtensa.h"  // IWYU pragma: keep (contents only visible on Xtensa builds)

#include <cstddef>
#include <cstdint>

namespace micro_flac {

#if (FLAC_LPC_XTENSA_ENABLED == 1)
// The MAC16 loops' tap counts: every even one up to MAC16_FINE_TAPS, and above that, for the split
// loop only, multiples of 4
static constexpr uint32_t MAC16_MIN_TAPS = 4;
static constexpr uint32_t MAC16_FINE_TAPS = 12;
#endif

/// @brief A subframe's LPC predictor, as restore_lpc() takes it
struct LpcFilter {
    /// lpc_history(order) coefficients, oldest sample's first, 4-byte aligned: the subframe's
    /// `order`, after zeros. They have at most 15 bits (RFC 9639 §9.2.6)
    const int16_t* coefs;
    uint32_t order;            ///< Number of the subframe's coefficients (1-32)
    int32_t shift;             ///< Right shift of a prediction (0-15)
    int32_t coef_sum;          ///< Sum of the coefficients
    uint32_t bits_per_sample;  ///< Depth of the subframe's samples
    bool small_sums;           ///< lpc_has_small_sums()
};

/// @brief Samples before the one to predict that restore_lpc()'s fastest loops read: the order, or
///        on Xtensa the next tap count there is a loop for
inline uint32_t lpc_history(uint32_t order) {
#if (FLAC_LPC_XTENSA_ENABLED == 1)
    // Leading zero coefficients pad the order
    if (order <= MAC16_FINE_TAPS) {
        return (order <= MAC16_MIN_TAPS) ? MAC16_MIN_TAPS : (order + 1) & ~1U;
    }
    return (order + 3) & ~3U;
#else
    return order;
#endif
}

/// @brief Whether every prediction for samples of a subframe's depth takes the narrower sums
///
/// For int32_t samples, whether they stay exact in 32 bits. For a 33-bit side channel, whether the
/// Xtensa side loop takes the predictor, at any depth: wasted bits can leave the subframe 32 or
/// fewer.
///
/// @tparam SampleT  The type restore_lpc() will restore
template <typename SampleT>
bool lpc_has_small_sums(const int16_t* coefs, uint32_t order, int32_t shift,
                        uint32_t bits_per_sample);

/// @brief Restore the next samples of an LPC subframe, exact for every valid stream
///
/// A subframe may be restored in pieces of any length: the result does not depend on how it was
/// cut. Runs the fastest loop that stays exact for the given parameters and samples.
///
/// @tparam SampleT  int32_t, or int64_t for the 33-bit side channel of 32-bit joint stereo
/// @param samples   `count` residuals, replaced by the samples. The restored samples before them
///                  come right before, at full precision; they are unchanged on return
/// @param count     Number of residuals
/// @param history   How many restored samples come before `samples`: at least the order, and
///                  lpc_history(order) for speed
/// @param filter    The subframe's predictor
void restore_lpc(int32_t* samples, size_t count, uint32_t history, const LpcFilter& filter);
void restore_lpc(int64_t* samples, size_t count, uint32_t history, const LpcFilter& filter);

/// @brief Restore the next samples of a fixed predictor's subframe (RFC 9639 §9.2.5) without
///        multiplying
///
/// @tparam SampleT int32_t, or int64_t for a 33-bit side channel
/// @param samples  `count` residuals, replaced by the samples; the `order` restored samples before
///                 them come right before
/// @param count    Number of residuals
/// @param order    Predictor order (0-4)
template <typename SampleT>
void restore_fixed(SampleT* samples, size_t count, uint32_t order);

}  // namespace micro_flac
