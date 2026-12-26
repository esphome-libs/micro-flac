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

/// @file decorrelation.h
/// @brief Stereo channel decorrelation for FLAC joint stereo modes
///
/// Turns left-side, right-side, and mid-side channel pairs back into left and right as the
/// second channel is decoded.

#pragma once

#include <cstdint>

namespace micro_flac {

/// @brief Decorrelate a slice of joint stereo into packed left and right samples
///
/// The first channel waits in the output, packed by pack_samples(). It has lost the bits above the
/// output's depth, a right-side pair's side channel its top one, but left and right are only wanted
/// modulo those bits. Mid-side also needs side >> 1, so there the side must be at full width: it is
/// always the second channel.
///
/// @tparam SampleT  int32_t, or int64_t for a 33-bit side channel
/// @param frames    The slice's interleaved frames, 4-byte aligned; the first channel on entry,
/// left
///                  and right on return
/// @param second    The second channel's samples, right-justified
/// @param count     Number of samples
/// @param channel_assignment FLAC channel assignment code (8, 9, or 10)
/// @param bytes_per_sample   Bytes per packed sample (1-4)
/// @param shift     Left shift that justifies a sample in its bytes (0-7)
template <typename SampleT>
void decorrelate_packed(uint8_t* frames, const SampleT* second, uint32_t count,
                        uint32_t channel_assignment, uint32_t bytes_per_sample, uint32_t shift);

}  // namespace micro_flac
