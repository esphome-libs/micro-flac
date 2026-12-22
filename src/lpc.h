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

#include <cstddef>
#include <cstdint>

namespace micro_flac {

/// @brief Restore an LPC subframe, exact for every valid stream
///
/// Runs the fastest loop that stays exact for the given parameters.
///
/// @param sub_frame_buffer Buffer containing warm-up samples followed by residuals (modified
/// in-place)
/// @param num_of_samples Total number of samples in the buffer
/// @param bits_per_sample Bit depth of the audio samples
/// @param coefs Pointer to array of LPC coefficients. Stored as int16_t because the FLAC
///        spec bounds precision to <= 15 bits (RFC 9639 §9.2.6, values in [-16384, 16383]).
/// @param order Number of LPC coefficients (predictor order)
/// @param shift Right shift to apply after prediction (0-15)
void restore_lpc(int32_t* sub_frame_buffer, size_t num_of_samples, uint32_t bits_per_sample,
                 const int16_t* coefs, uint32_t order, int32_t shift);

/// @brief Restore an LPC subframe of a 33-bit side channel (32-bit joint stereo)
///
/// Overload for int64_t buffers where samples may be up to 33 bits wide. Exact for every valid
/// stream, like the int32_t overload.
/// The bits_per_sample parameter is accepted for API symmetry but not used.
///
/// @param sub_frame_buffer Buffer containing int64_t warm-up samples followed by int64_t residuals
/// @param num_of_samples Total number of samples in the buffer
/// @param bits_per_sample Accepted for API symmetry with int32_t overload (unused)
/// @param coefs Pointer to array of LPC coefficients (see int32_t overload for type rationale)
/// @param order Number of LPC coefficients (predictor order)
/// @param shift Right shift to apply after prediction (0-15)
void restore_lpc(int64_t* sub_frame_buffer, size_t num_of_samples, uint32_t bits_per_sample,
                 const int16_t* coefs, uint32_t order, int32_t shift);

/// @brief Restore a fixed predictor's subframe (RFC 9639 §9.2.5) without multiplying
///
/// @tparam SampleT int32_t, or int64_t for a 33-bit side channel
/// @param buffer Warm-up samples followed by residuals (modified in-place)
/// @param num_of_samples Total number of samples in the buffer, at least `order`
/// @param order Predictor order (0-4)
template <typename SampleT>
void restore_fixed(SampleT* buffer, size_t num_of_samples, uint32_t order);

}  // namespace micro_flac
