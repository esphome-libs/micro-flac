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

/// @file pcm_packing.h
/// @brief Interleaved PCM packing (decoder output) and unpacking (encoder input)
///
/// Packing stores decoded samples as interleaved PCM a slice of one channel at a time.
/// Unpacking reads the encoder's packed input (PcmFormat's layout) into
/// int32_t samples.

#pragma once

#include <cstddef>
#include <cstdint>

namespace micro_flac {

// ============================================================================
// Packing
// ============================================================================

// The decoder's frame buffer holds packed samples: little-endian, left-justified in the fewest
// bytes that hold them, the format of decode()'s uint8_t* output. Mono and stereo are interleaved
// like that output. More channels are in rows, one channel after the other, each 4-byte aligned: a
// channel is decoded in a pass of its own, which would go over a whole interleaved frame.

/// @brief Pack a slice of one channel into the frame buffer
///
/// Only a sample's low bits, as many as the output keeps, are stored, so one wider than the
/// stream's depth wraps. The int64_t overload takes a 33-bit side channel: 4-byte samples, no
/// shift.
///
/// @param output           Where the first sample goes. A slice starts at a multiple of 4 samples
///                         in its channel. For the first channel of 3-byte stereo, the second
///                         channel's bytes may be zeroed
/// @param samples          The channel's samples, right-justified
/// @param count            Number of samples
/// @param stride           Samples from one of the channel's samples to the next: 1, or 2 for
/// stereo
/// @param bytes_per_sample Bytes per packed sample (1-4)
/// @param shift            Left shift that justifies a sample in its bytes (0-7)
void pack_samples(uint8_t* output, const int32_t* samples, uint32_t count, uint32_t stride,
                  uint32_t bytes_per_sample, uint32_t shift);
void pack_samples(uint8_t* output, const int64_t* samples, uint32_t count, uint32_t stride,
                  uint32_t bytes_per_sample, uint32_t shift);

/// @brief Interleave channels stored in rows, as decode()'s uint8_t* output
///
/// @param output           Destination, at any alignment
/// @param rows             First sample to output of the first channel
/// @param row_bytes        Distance from one channel to the next, a multiple of 4
/// @param count            Number of samples per channel
/// @param num_channels     Number of channels
/// @param bytes_per_sample Bytes per packed sample (1-4)
void interleave_rows(uint8_t* output, const uint8_t* rows, size_t row_bytes, uint32_t count,
                     uint32_t num_channels, uint32_t bytes_per_sample);

/// @brief Widen interleaved packed samples to decode()'s int32_t* output, left-justified in 32 bits
///
/// @param output           Destination, in the target's own byte order
/// @param packed           First packed sample; 2- and 4-byte ones are aligned to their size
/// @param count            Number of samples, over all channels
/// @param bytes_per_sample Bytes per packed sample (1-4)
void widen_samples(int32_t* output, const uint8_t* packed, size_t count, uint32_t bytes_per_sample);

/// @brief interleave_rows() and widen_samples() in one
void widen_rows(int32_t* output, const uint8_t* rows, size_t row_bytes, uint32_t count,
                uint32_t num_channels, uint32_t bytes_per_sample);

// ============================================================================
// Unpacking
// ============================================================================

/// @brief Deinterleave one channel of packed PCM into int32_t samples
///
/// The input is PcmFormat's layout: interleaved, little-endian, `bytes` per
/// sample, left-justified, with 2-byte samples 2-byte aligned.
///
/// @param dst          Destination for n right-justified, sign-extended samples
/// @param src          First frame of packed input
/// @param n            Number of frames to read
/// @param ch           Channel to read
/// @param num_channels Channels per frame
/// @param bps          Bits to keep per sample; less than the stream's depth
///                     drops that many low bits
/// @param bytes        Bytes per packed sample (1, 2 or 3)
void unpack_channel(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t ch,
                    uint32_t num_channels, uint32_t bps, uint32_t bytes);

/// @brief Deinterleave packed stereo into left and right arrays
///
/// Parameters as unpack_channel().
void unpack_stereo(int32_t* left, int32_t* right, const uint8_t* src, uint32_t n, uint32_t bps,
                   uint32_t bytes);

/// @brief Derive the mid channel of packed stereo, (left + right) >> (1 + wasted)
///
/// Reads the input once, without storing left and right first.
///
/// @param dst    Destination for n samples
/// @param src    First frame of packed stereo input
/// @param n      Number of frames to read
/// @param bps    The stream's depth, which left and right are read at
/// @param bytes  Bytes per packed sample (1, 2 or 3)
/// @param wasted Low zero bits shifted out of every derived sample
void unpack_mid(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t bytes,
                uint32_t wasted);

/// @brief Derive the side channel of packed stereo, (left - right) >> wasted
///
/// Parameters as unpack_mid().
void unpack_side(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t bytes,
                 uint32_t wasted);

/// @brief unpack_channel() for 4-byte samples (25-32 bit streams), at any
/// alignment
void unpack_channel32(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t ch,
                      uint32_t num_channels, uint32_t bps);

/// @brief unpack_stereo() for 4-byte samples
void unpack_stereo32(int32_t* left, int32_t* right, const uint8_t* src, uint32_t n, uint32_t bps);

/// @brief unpack_mid() for 4-byte samples, with left + right formed in 64 bits
void unpack_mid32(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t wasted);

/// @brief unpack_side() for 4-byte samples, with left - right formed in 64 bits
///
/// A 33-bit side keeps its low 32 bits, from which FLACEncoder's wrapping
/// cascade still gets every residual that fits int32_t.
void unpack_side32(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t wasted);

/// @brief Read one packed sample
///
/// Parameters as unpack_channel(), with `bytes` 1-4.
int32_t unpack_sample(const uint8_t* p, uint32_t bps, uint32_t bytes);

}  // namespace micro_flac
