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

#include "pcm_packing.h"

#include "compiler.h"
#include "riscv/pie_kernels.h"  // IWYU pragma: keep (contents only visible on ESP32-P4 builds)
#include "wrapping_arithmetic.h"
#include "x86/avx2_kernels.h"  // IWYU pragma: keep (contents only visible on x86-64 builds)
#include "xtensa/pie_kernels_xtensa.h"  // IWYU pragma: keep (contents only visible on ESP32-S3 builds)

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace micro_flac {

// ============================================================================
// Packing
// ============================================================================

// Call body(shift), with a compile-time 0 for depths of whole bytes, whose loops then don't shift
template <typename Body>
static FLAC_ALWAYS_INLINE void with_output_shift(uint32_t shift, Body body) {
    if (shift == 0) {
        body(std::integral_constant<uint32_t, 0>{});
    } else {
        body(shift);
    }
}

// Any stride (1 or 2 samples), as bytes
template <uint32_t BYTES, typename SampleT>
static void pack_bytes(uint8_t* out, const SampleT* samples, uint32_t count, uint32_t stride,
                       uint32_t shift) {
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t sample = u32(samples[i]) << shift;
        out[0] = static_cast<uint8_t>(sample);
        if (BYTES > 1) {
            out[1] = static_cast<uint8_t>(sample >> 8);
        }
        if (BYTES > 2) {
            out[2] = static_cast<uint8_t>(sample >> 16);
        }
        if (BYTES > 3) {
            out[3] = static_cast<uint8_t>(sample >> 24);
        }
        out += static_cast<size_t>(stride) * BYTES;
    }
}

#if FLAC_LITTLE_ENDIAN
// In the loops below, all loads of a group come first: the compiler cannot move one ahead of a
// store that may alias it

// 2- or 4-byte samples as native stores of T
template <typename T, size_t STRIDE, typename SampleT, typename Shift>
static FLAC_ALWAYS_INLINE void pack_native_loop(uint8_t* output, const SampleT* samples,
                                                uint32_t count, Shift shift) {
    typedef T FLAC_MAY_ALIAS aliased_t;  // A template argument would drop the attribute
    aliased_t* out = reinterpret_cast<aliased_t*>(output);
    for (uint32_t groups = count / 4; groups > 0; groups--) {
        const uint32_t s0 = u32(samples[0]);
        const uint32_t s1 = u32(samples[1]);
        const uint32_t s2 = u32(samples[2]);
        const uint32_t s3 = u32(samples[3]);
        samples += 4;
        out[0] = static_cast<T>(s0 << shift);
        out[STRIDE] = static_cast<T>(s1 << shift);
        out[2 * STRIDE] = static_cast<T>(s2 << shift);
        out[3 * STRIDE] = static_cast<T>(s3 << shift);
        out += 4 * STRIDE;
    }
    for (uint32_t i = 0; i < count % 4; i++) {
        out[i * STRIDE] = static_cast<T>(u32(samples[i]) << shift);
    }
}

template <typename T, typename SampleT>
static void pack_native(uint8_t* output, const SampleT* samples, uint32_t count, uint32_t stride,
                        uint32_t shift_amount) {
    with_output_shift(shift_amount, [=](auto shift) {
        if (stride == 1) {
            pack_native_loop<T, 1>(output, samples, count, shift);
        } else {
            pack_native_loop<T, 2>(output, samples, count, shift);
        }
    });
}

// NOLINTBEGIN(readability-magic-numbers) -- byte positions
// A 3-byte sample at an even address (ODD = 0) or an odd one
template <uint32_t ODD>
static FLAC_ALWAYS_INLINE void store_24bit(uint8_t* out, uint32_t sample) {
    if (ODD == 0) {
        *reinterpret_cast<aliased_int16_t*>(out) = static_cast<int16_t>(sample);
        out[2] = static_cast<uint8_t>(sample >> 16);
    } else {
        out[0] = static_cast<uint8_t>(sample);
        *reinterpret_cast<aliased_int16_t*>(out + 1) = static_cast<int16_t>(sample >> 8);
    }
}

// 3-byte samples in a row: 4 samples are 3 words
static void pack_24bit_row(uint8_t* output, const int32_t* samples, uint32_t count) {
    aliased_uint32_t* out = reinterpret_cast<aliased_uint32_t*>(output);
    for (uint32_t groups = count / 4; groups > 0; groups--) {
        const uint32_t s0 = u32(samples[0]);
        const uint32_t s1 = u32(samples[1]);
        const uint32_t s2 = u32(samples[2]);
        const uint32_t s3 = u32(samples[3]);
        samples += 4;
        out[0] = (s0 & 0xFFFFFFU) | (s1 << 24);
        out[1] = ((s1 >> 8) & 0xFFFFU) | (s2 << 16);
        out[2] = ((s2 >> 16) & 0xFFU) | (s3 << 8);
        out += 3;
    }
    pack_bytes<3>(reinterpret_cast<uint8_t*>(out), samples, count % 4, 1, 0);
}

// The first channel of 3-byte stereo: 2 frames are 3 words, in which the second channel's bytes,
// written later, become zero. decorrelate_packed() reads whole words, so they must have a value.
template <typename Shift>
static FLAC_ALWAYS_INLINE void pack_24bit_left(uint8_t* output, const int32_t* samples,
                                               uint32_t count, Shift shift) {
    aliased_uint32_t* out = reinterpret_cast<aliased_uint32_t*>(output);
    for (uint32_t pairs = count / 2; pairs > 0; pairs--) {
        const uint32_t s0 = u32(samples[0]) << shift;
        const uint32_t s1 = u32(samples[1]) << shift;
        samples += 2;
        out[0] = s0 & 0xFFFFFFU;
        out[1] = s1 << 16;
        out[2] = (s1 >> 16) & 0xFFU;
        out += 3;
    }
    pack_bytes<3>(reinterpret_cast<uint8_t*>(out), samples, count % 2, 2, shift);
}

// The second one: its samples are all at odd addresses, so a 1-byte and a 2-byte store each
static void pack_24bit_right(uint8_t* out, const int32_t* samples, uint32_t count) {
    for (uint32_t pairs = count / 2; pairs > 0; pairs--) {
        const uint32_t s0 = u32(samples[0]);
        const uint32_t s1 = u32(samples[1]);
        samples += 2;
        store_24bit<1>(out, s0);
        store_24bit<1>(out + 6, s1);
        out += 12;
    }
    pack_bytes<3>(out, samples, count % 2, 2, 0);
}
// NOLINTEND(readability-magic-numbers)
#endif  // FLAC_LITTLE_ENDIAN

void pack_samples(uint8_t* output, const int32_t* samples, uint32_t count, uint32_t stride,
                  uint32_t bytes_per_sample, uint32_t shift) {
    if (bytes_per_sample == 1) {
        pack_bytes<1>(output, samples, count, stride, shift);
        return;
    }
#if FLAC_LITTLE_ENDIAN
    if (bytes_per_sample == 2) {
        pack_native<int16_t>(output, samples, count, stride, shift);
    } else if (bytes_per_sample == 4) {
        pack_native<int32_t>(output, samples, count, stride, shift);
    } else if (stride == 2 && reinterpret_cast<uintptr_t>(output) % 2 == 0) {
        with_output_shift(shift, [=](auto s) { pack_24bit_left(output, samples, count, s); });
    } else if (shift != 0) {
        pack_bytes<3>(output, samples, count, stride, shift);
    } else if (stride == 1) {
        pack_24bit_row(output, samples, count);
    } else {
        pack_24bit_right(output, samples, count);
    }
#else
    if (bytes_per_sample == 2) {
        pack_bytes<2>(output, samples, count, stride, shift);
    } else if (bytes_per_sample == 3) {
        pack_bytes<3>(output, samples, count, stride, shift);
    } else {
        pack_bytes<4>(output, samples, count, stride, shift);
    }
#endif
}

void pack_samples(uint8_t* output, const int64_t* samples, uint32_t count, uint32_t stride,
                  uint32_t /*bytes_per_sample*/, uint32_t /*shift*/) {
#if FLAC_LITTLE_ENDIAN
    pack_native<int32_t>(output, samples, count, stride, 0);
#else
    pack_bytes<4>(output, samples, count, stride, 0);
#endif
}

// Frames per channel that the functions below take at a time when a channel's output samples are
// not in a row (src/README.md, Output, says why)
static constexpr uint32_t INTERLEAVE_SLICE_FRAMES = 256;

// Call body(row, out, length) for each channel of each slice of `count` frames, with where the
// channel's samples of the slice start in both buffers
template <typename Body>
static FLAC_ALWAYS_INLINE void for_each_row_slice(uint8_t* output, const uint8_t* rows,
                                                  size_t row_bytes, uint32_t count,
                                                  uint32_t num_channels, uint32_t row_sample_bytes,
                                                  uint32_t output_sample_bytes, Body body) {
    const size_t frame_bytes = static_cast<size_t>(num_channels) * output_sample_bytes;
    for (uint32_t start = 0; start < count; start += INTERLEAVE_SLICE_FRAMES) {
        const uint32_t length = std::min(count - start, INTERLEAVE_SLICE_FRAMES);
        for (uint32_t ch = 0; ch < num_channels; ch++) {
            body(rows + (ch * row_bytes) + (static_cast<size_t>(start) * row_sample_bytes),
                 output + (start * frame_bytes) + (static_cast<size_t>(ch) * output_sample_bytes),
                 length);
        }
    }
}

template <uint32_t BYTES>
static void interleave_bytes(uint8_t* output, const uint8_t* rows, size_t row_bytes, uint32_t count,
                             uint32_t num_channels) {
    for_each_row_slice(output, rows, row_bytes, count, num_channels, BYTES, BYTES,
                       [=](const uint8_t* row, uint8_t* out, uint32_t length) {
                           for (uint32_t i = 0; i < length; i++) {
                               for (uint32_t byte = 0; byte < BYTES; byte++) {
                                   out[byte] = row[byte];
                               }
                               row += BYTES;
                               out += static_cast<size_t>(num_channels) * BYTES;
                           }
                       });
}

// The same as native loads and stores of T, int16_t or int32_t, whatever the byte order
template <typename T>
static void interleave_native(uint8_t* output, const uint8_t* rows, size_t row_bytes,
                              uint32_t count, uint32_t num_channels) {
    typedef T FLAC_MAY_ALIAS aliased_t;
    const size_t stride = num_channels;
    for_each_row_slice(output, rows, row_bytes, count, num_channels, sizeof(T), sizeof(T),
                       [=](const uint8_t* row, uint8_t* out, uint32_t length) {
                           const aliased_t* in = reinterpret_cast<const aliased_t*>(row);
                           aliased_t* to = reinterpret_cast<aliased_t*>(out);
                           for (uint32_t groups = length / 4; groups > 0; groups--) {
                               const T s0 = in[0];
                               const T s1 = in[1];
                               const T s2 = in[2];
                               const T s3 = in[3];
                               in += 4;
                               to[0] = s0;
                               to[stride] = s1;
                               to[2 * stride] = s2;
                               to[3 * stride] = s3;
                               to += 4 * stride;
                           }
                           for (uint32_t i = 0; i < length % 4; i++) {
                               to[i * stride] = in[i];
                           }
                       });
}

#if FLAC_LITTLE_ENDIAN
// NOLINTBEGIN(readability-magic-numbers) -- byte positions
template <uint32_t ODD>
static void interleave_24bit_row(uint8_t* out, const uint8_t* row, uint32_t length,
                                 uint32_t frame_bytes) {
    const aliased_uint32_t* words = reinterpret_cast<const aliased_uint32_t*>(row);
    for (uint32_t groups = length / 4; groups > 0; groups--) {
        const uint32_t w0 = words[0];
        const uint32_t w1 = words[1];
        const uint32_t w2 = words[2];
        words += 3;
        store_24bit<ODD>(out, w0);
        out += frame_bytes;
        store_24bit<ODD>(out, (w0 >> 24) | (w1 << 8));
        out += frame_bytes;
        store_24bit<ODD>(out, (w1 >> 16) | (w2 << 16));
        out += frame_bytes;
        store_24bit<ODD>(out, w2 >> 8);
        out += frame_bytes;
    }
    const uint8_t* rest = reinterpret_cast<const uint8_t*>(words);
    for (uint32_t i = 0; i < length % 4; i++) {
        out[0] = rest[0];
        out[1] = rest[1];
        out[2] = rest[2];
        rest += 3;
        out += frame_bytes;
    }
}

// 3-byte rows read as words, into frames of an even size at an even address: each channel's samples
// are then all at even addresses or all at odd ones
static void interleave_24bit(uint8_t* output, const uint8_t* rows, size_t row_bytes, uint32_t count,
                             uint32_t num_channels) {
    for_each_row_slice(output, rows, row_bytes, count, num_channels, 3, 3,
                       [=](const uint8_t* row, uint8_t* out, uint32_t length) {
                           if (reinterpret_cast<uintptr_t>(out) % 2 == 0) {
                               interleave_24bit_row<0>(out, row, length, num_channels * 3);
                           } else {
                               interleave_24bit_row<1>(out, row, length, num_channels * 3);
                           }
                       });
}
// NOLINTEND(readability-magic-numbers)
#endif  // FLAC_LITTLE_ENDIAN

void interleave_rows(uint8_t* output, const uint8_t* rows, size_t row_bytes, uint32_t count,
                     uint32_t num_channels, uint32_t bytes_per_sample) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(output);
    if (bytes_per_sample == 1) {
        interleave_bytes<1>(output, rows, row_bytes, count, num_channels);
    } else if (bytes_per_sample == 2 && address % 2 == 0) {
        interleave_native<int16_t>(output, rows, row_bytes, count, num_channels);
    } else if (bytes_per_sample == 2) {
        interleave_bytes<2>(output, rows, row_bytes, count, num_channels);
#if FLAC_LITTLE_ENDIAN
    } else if (bytes_per_sample == 3 && address % 2 == 0 && num_channels % 2 == 0 &&
               reinterpret_cast<uintptr_t>(rows) % 4 == 0) {
        interleave_24bit(output, rows, row_bytes, count, num_channels);
#endif
    } else if (bytes_per_sample == 3) {
        interleave_bytes<3>(output, rows, row_bytes, count, num_channels);
    } else if (address % 4 == 0) {
        interleave_native<int32_t>(output, rows, row_bytes, count, num_channels);
    } else {
        interleave_bytes<4>(output, rows, row_bytes, count, num_channels);
    }
}

// Packed samples of any size at the top of a word each, `stride` words apart
template <uint32_t BYTES>
static void widen_bytes(int32_t* output, uint32_t stride, const uint8_t* packed, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint32_t word = 0;
        for (uint32_t byte = 0; byte < BYTES; byte++) {
            word = (word >> 8) | (static_cast<uint32_t>(packed[byte]) << 24);
        }
        *output = static_cast<int32_t>(word);
        output += stride;
        packed += BYTES;
    }
}

template <typename Stride>
static FLAC_ALWAYS_INLINE void widen(int32_t* output, Stride stride, const uint8_t* packed,
                                     size_t count, uint32_t bytes_per_sample) {
    if (bytes_per_sample == 1) {
        widen_bytes<1>(output, stride, packed, count);
        return;
    }
#if FLAC_LITTLE_ENDIAN
    if (bytes_per_sample == 2) {
        const aliased_int16_t* samples = reinterpret_cast<const aliased_int16_t*>(packed);
        for (size_t i = 0; i < count; i++) {
            *output = wshl32(samples[i], 16);
            output += stride;
        }
    } else if (bytes_per_sample == 3) {
        // Up to 3 samples to a word boundary, then 4 samples from every 3 words
        const size_t head = std::min<size_t>(reinterpret_cast<uintptr_t>(packed) % 4, count);
        widen_bytes<3>(output, stride, packed, head);
        output += head * stride;
        count -= head;
        const aliased_uint32_t* words =
            reinterpret_cast<const aliased_uint32_t*>(packed + (3 * head));
        // NOLINTBEGIN(readability-magic-numbers) -- byte positions
        for (size_t groups = count / 4; groups > 0; groups--) {
            const uint32_t w0 = words[0];
            const uint32_t w1 = words[1];
            const uint32_t w2 = words[2];
            words += 3;
            output[0] = static_cast<int32_t>(w0 << 8);
            output[stride] = static_cast<int32_t>(((w0 >> 16) & 0xFF00U) | (w1 << 16));
            output[2 * stride] = static_cast<int32_t>(((w1 >> 8) & 0xFFFF00U) | (w2 << 24));
            output[3 * stride] = static_cast<int32_t>(w2 & 0xFFFFFF00U);
            output += static_cast<size_t>(4) * stride;
        }
        // NOLINTEND(readability-magic-numbers)
        widen_bytes<3>(output, stride, reinterpret_cast<const uint8_t*>(words), count % 4);
    } else {
        const aliased_int32_t* samples = reinterpret_cast<const aliased_int32_t*>(packed);
        for (size_t i = 0; i < count; i++) {
            *output = samples[i];
            output += stride;
        }
    }
#else
    if (bytes_per_sample == 2) {
        widen_bytes<2>(output, stride, packed, count);
    } else if (bytes_per_sample == 3) {
        widen_bytes<3>(output, stride, packed, count);
    } else {
        widen_bytes<4>(output, stride, packed, count);
    }
#endif
}

void widen_samples(int32_t* output, const uint8_t* packed, size_t count,
                   uint32_t bytes_per_sample) {
    widen(output, std::integral_constant<uint32_t, 1>{}, packed, count, bytes_per_sample);
}

void widen_rows(int32_t* output, const uint8_t* rows, size_t row_bytes, uint32_t count,
                uint32_t num_channels, uint32_t bytes_per_sample) {
    for_each_row_slice(
        reinterpret_cast<uint8_t*>(output), rows, row_bytes, count, num_channels, bytes_per_sample,
        sizeof(int32_t), [=](const uint8_t* row, uint8_t* out, uint32_t length) {
            widen(reinterpret_cast<int32_t*>(out), num_channels, row, length, bytes_per_sample);
        });
}

// ============================================================================
// Unpacking
// ============================================================================

namespace {

// Call body(shift) with shift = 32 - bps, the arithmetic shift that turns a
// sample at the top of a word into its value. Full-width depths get a
// compile-time constant, which Xtensa shifts by in one instruction.
template <uint32_t BYTES, typename Body>
FLAC_ALWAYS_INLINE void with_sample_shift(uint32_t bps, Body body) {
    if (bps == 8 * BYTES) {
        body(std::integral_constant<uint32_t, 32 - (8 * BYTES)>{});
    } else {
        body(32 - bps);
    }
}

// One packed sample, placed at the top of a word and shifted down. 2-byte
// samples are one aligned 16-bit load on little-endian targets; everything
// else is byte loads.
template <uint32_t BYTES, typename Shift>
FLAC_ALWAYS_INLINE int32_t read_packed_sample(const uint8_t* p, Shift shift) {
    uint32_t top = 0;
    if (BYTES == 2) {
#if FLAC_LITTLE_ENDIAN
        top = static_cast<uint32_t>(
                  static_cast<uint16_t>(*reinterpret_cast<const aliased_int16_t*>(p)))
              << 16;
#else
        top = (static_cast<uint32_t>(p[1]) << 24) | (static_cast<uint32_t>(p[0]) << 16);
#endif
    } else {
        top = static_cast<uint32_t>(p[BYTES - 1]) << 24;
        if (BYTES == 3) {
            top |= (static_cast<uint32_t>(p[0]) << 8) | (static_cast<uint32_t>(p[1]) << 16);
        }
    }
    return static_cast<int32_t>(top) >> shift;
}

// One 4-byte sample, shifted down from the top of the word. ALIGNED promises p is 4-byte aligned.
// No memcpy: ESP-IDF's Xtensa builds would call the ROM's for every sample.
template <bool ALIGNED>
FLAC_ALWAYS_INLINE int32_t read_sample32(const uint8_t* p, uint32_t shift) {
    uint32_t word = 0;
    if (ALIGNED && FLAC_LITTLE_ENDIAN != 0) {
        word = *reinterpret_cast<const aliased_uint32_t*>(p);
    } else {
        word = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }
    return static_cast<int32_t>(word) >> shift;
}

#ifdef FLAC_FAST_UNALIGNED_LOADS
// read_packed_sample<3>() as one unaligned 32-bit load, on hosts where that
// is cheap. The fourth byte, the next one in the input, must be readable, so
// callers leave each run's last frame to the byte loads.
template <typename Shift>
FLAC_ALWAYS_INLINE int32_t read_packed_sample_24_load(const uint8_t* p, Shift shift) {
    uint32_t word = 0;
    std::memcpy(&word, p, sizeof(word));
    return static_cast<int32_t>(word << 8) >> shift;
}
#endif

// Deinterleave channel `ch` of `n` frames into `dst`. On little-endian
// targets, aligned 24-bit mono and stereo input is read three words per 12
// bytes, as read_stereo() diagrams, at about half the instructions of byte
// loads.
template <uint32_t BYTES>
void fill_channel(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t ch, uint32_t num_channels,
                  uint32_t bps) {
    const size_t frame_bytes = static_cast<size_t>(BYTES) * num_channels;
    const uint8_t* p = src + (static_cast<size_t>(BYTES) * ch);
    with_sample_shift<BYTES>(bps, [&](auto shift) {
        uint32_t i = 0;
#if FLAC_LITTLE_ENDIAN
        if (BYTES == 3 && num_channels <= 2 && (reinterpret_cast<uintptr_t>(src) & 3U) == 0) {
            // NOLINTBEGIN(readability-magic-numbers) -- byte lanes per read_stereo()'s layout
            const aliased_uint32_t* w = reinterpret_cast<const aliased_uint32_t*>(src);
            if (num_channels == 1) {
                const uint32_t quad_end = n & ~3U;
                for (; i < quad_end; i += 4) {
                    const uint32_t w0 = w[0];
                    const uint32_t w1 = w[1];
                    const uint32_t w2 = w[2];
                    w += 3;
                    dst[i] = static_cast<int32_t>(w0 << 8) >> shift;
                    dst[i + 1] = static_cast<int32_t>((w1 << 16) | ((w0 >> 16) & 0xFF00U)) >> shift;
                    dst[i + 2] =
                        static_cast<int32_t>((w2 << 24) | ((w1 >> 8) & 0xFFFF00U)) >> shift;
                    dst[i + 3] = static_cast<int32_t>(w2 & 0xFFFFFF00U) >> shift;
                }
            } else if (ch == 0) {
                const uint32_t pair_end = n & ~1U;
                for (; i < pair_end; i += 2) {
                    const uint32_t w0 = w[0];
                    const uint32_t w1 = w[1];
                    const uint32_t w2 = w[2];
                    w += 3;
                    dst[i] = static_cast<int32_t>(w0 << 8) >> shift;
                    dst[i + 1] =
                        static_cast<int32_t>((w2 << 24) | ((w1 >> 8) & 0xFFFF00U)) >> shift;
                }
            } else {
                const uint32_t pair_end = n & ~1U;
                for (; i < pair_end; i += 2) {
                    const uint32_t w0 = w[0];
                    const uint32_t w1 = w[1];
                    const uint32_t w2 = w[2];
                    w += 3;
                    dst[i] = static_cast<int32_t>((w1 << 16) | ((w0 >> 16) & 0xFF00U)) >> shift;
                    dst[i + 1] = static_cast<int32_t>(w2 & 0xFFFFFF00U) >> shift;
                }
            }
            // NOLINTEND(readability-magic-numbers)
        }
#endif
#ifdef FLAC_FAST_UNALIGNED_LOADS
        if (BYTES == 3) {
            for (; i + 1 < n; i++) {  // Frame i + 1 follows the sample's fourth byte
                dst[i] =
                    read_packed_sample_24_load(p + (static_cast<size_t>(i) * frame_bytes), shift);
            }
        }
#endif
        for (; i < n; i++) {
            dst[i] = read_packed_sample<BYTES>(p + (static_cast<size_t>(i) * frame_bytes), shift);
        }
    });
}

// Read both channels of `n` stereo frames in one pass, handing each frame's
// samples to store(i, left, right). On little-endian targets, aligned 24-bit
// input is read a word at a time: two frames are exactly three words,
//
//   L0[0] L0[1] L0[2] R0[0]   R0[1] R0[2] L1[0] L1[1]   L1[2] R1[0] R1[1] R1[2]
//   \------ word0 ------/     \------ word1 ------/     \------ word2 ------/
//
// and each sample is reassembled at the top of a word from them. An odd
// final frame takes byte loads.
template <uint32_t BYTES, typename Store>
FLAC_ALWAYS_INLINE void read_stereo(const uint8_t* src, uint32_t n, uint32_t bps, Store store) {
    with_sample_shift<BYTES>(bps, [&](auto shift) {
        uint32_t i = 0;
#if FLAC_LITTLE_ENDIAN
        if (BYTES == 3 && (reinterpret_cast<uintptr_t>(src) & 3U) == 0) {
            // NOLINTBEGIN(readability-magic-numbers) -- byte lanes per the layout above
            const aliased_uint32_t* w = reinterpret_cast<const aliased_uint32_t*>(src);
            const uint32_t pair_end = n & ~1U;
            for (; i < pair_end; i += 2) {
                const uint32_t w0 = w[0];
                const uint32_t w1 = w[1];
                const uint32_t w2 = w[2];
                w += 3;
                store(i, static_cast<int32_t>(w0 << 8) >> shift,
                      static_cast<int32_t>((w1 << 16) | ((w0 >> 16) & 0xFF00U)) >> shift);
                store(i + 1, static_cast<int32_t>((w2 << 24) | ((w1 >> 8) & 0xFFFF00U)) >> shift,
                      static_cast<int32_t>(w2 & 0xFFFFFF00U) >> shift);
            }
            // NOLINTEND(readability-magic-numbers)
        }
#endif
#ifdef FLAC_FAST_UNALIGNED_LOADS
        if (BYTES == 3) {
            for (; i + 1 < n; i++) {  // Frame i + 1 follows both samples
                const uint8_t* p = src + (static_cast<size_t>(i) * 2 * BYTES);
                store(i, read_packed_sample_24_load(p, shift),
                      read_packed_sample_24_load(p + BYTES, shift));
            }
        }
#endif
        for (; i < n; i++) {
            const uint8_t* p = src + (static_cast<size_t>(i) * 2 * BYTES);
            store(i, read_packed_sample<BYTES>(p, shift),
                  read_packed_sample<BYTES>(p + BYTES, shift));
        }
    });
}

template <uint32_t BYTES>
void fill_stereo(int32_t* left, int32_t* right, const uint8_t* src, uint32_t n, uint32_t bps) {
    read_stereo<BYTES>(src, n, bps, [=](uint32_t i, int32_t l, int32_t r) {
        left[i] = l;
        right[i] = r;
    });
}

// Derive mid (SIDE false) or side straight from packed stereo, without
// storing left and right first. No wasted bits gets a constant shift.
template <uint32_t BYTES, bool SIDE>
void fill_mid_side(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t wasted) {
    const auto derive = [&](auto down) {
        read_stereo<BYTES>(src, n, bps, [=](uint32_t i, int32_t l, int32_t r) {
            dst[i] = SIDE ? ((l - r) >> down) : ((l + r) >> (down + 1));
        });
    };
    if (wasted == 0) {
        derive(std::integral_constant<uint32_t, 0>{});
    } else {
        derive(wasted);
    }
}

template <bool SIDE>
void dispatch_mid_side(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t bytes,
                       uint32_t wasted) {
#if (FLAC_AVX2 == 1)
    if (bytes != 1 && avx2_enabled()) {
        const uint32_t vectors = n / AVX2_VECTOR_SAMPLES;
        avx2_unpack_mid_side(dst, src, vectors, 32 - bps, bytes, wasted, SIDE);
        const uint32_t done = vectors * AVX2_VECTOR_SAMPLES;
        dst += done;
        src += static_cast<size_t>(2) * bytes * done;
        n -= done;
    }
#endif
    switch (bytes) {
        case 1:
            fill_mid_side<1, SIDE>(dst, src, n, bps, wasted);
            break;
        case 2:
            fill_mid_side<2, SIDE>(dst, src, n, bps, wasted);
            break;
        default:  // 3
            fill_mid_side<3, SIDE>(dst, src, n, bps, wasted);
            break;
    }
}

}  // namespace

void unpack_channel(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t ch,
                    uint32_t num_channels, uint32_t bps, uint32_t bytes) {
#if (FLAC_AVX2 == 1)
    if (bytes != 1 && num_channels <= 2 && avx2_enabled()) {
        const uint32_t vectors = n / AVX2_VECTOR_SAMPLES;
        avx2_unpack_channel(dst, src, vectors, ch, num_channels, 32 - bps, bytes);
        const uint32_t done = vectors * AVX2_VECTOR_SAMPLES;
        dst += done;
        src += static_cast<size_t>(num_channels) * bytes * done;
        n -= done;
        if (n == 0) {
            return;  // fill_channel() would point the second channel past the input's end
        }
    }
#endif
    switch (bytes) {
        case 1:
            fill_channel<1>(dst, src, n, ch, num_channels, bps);
            break;
        case 2:
#if (FLAC_PIE_UNPACK == 1)
            if (pie_enabled() && n != 0) {
                // 16 - bps is fill_channel()'s shift, from the top of 16 bits
                micro_flac_pie_unpack_16bit_channel(dst, src + (static_cast<size_t>(2) * ch), n,
                                                    2 * num_channels, 16 - bps);
                break;
            }
#endif
            fill_channel<2>(dst, src, n, ch, num_channels, bps);
            break;
        default:  // 3
#if (FLAC_PIE_UNPACK == 1)
            if (pie_enabled() && n != 0 && num_channels > 2) {
                // Mono and stereo keep fill_channel()'s word-at-a-time reads
                micro_flac_pie_unpack_24bit_channel(dst, src + (static_cast<size_t>(3) * ch), n,
                                                    3 * num_channels, 24 - bps);
                break;
            }
#endif
            fill_channel<3>(dst, src, n, ch, num_channels, bps);
            break;
    }
}

void unpack_stereo(int32_t* left, int32_t* right, const uint8_t* src, uint32_t n, uint32_t bps,
                   uint32_t bytes) {
#if (FLAC_AVX2 == 1)
    if (bytes != 1 && avx2_enabled()) {
        const uint32_t vectors = n / AVX2_VECTOR_SAMPLES;
        avx2_unpack_stereo(left, right, src, vectors, 32 - bps, bytes);
        const uint32_t done = vectors * AVX2_VECTOR_SAMPLES;
        left += done;
        right += done;
        src += static_cast<size_t>(2) * bytes * done;
        n -= done;
    }
#endif
    switch (bytes) {
        case 1:
            fill_stereo<1>(left, right, src, n, bps);
            break;
        case 2:
            fill_stereo<2>(left, right, src, n, bps);
            break;
        default:  // 3
            fill_stereo<3>(left, right, src, n, bps);
            break;
    }
}

void unpack_mid(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t bytes,
                uint32_t wasted) {
    dispatch_mid_side<false>(dst, src, n, bps, bytes, wasted);
}

void unpack_side(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps, uint32_t bytes,
                 uint32_t wasted) {
    dispatch_mid_side<true>(dst, src, n, bps, bytes, wasted);
}

int32_t unpack_sample(const uint8_t* p, uint32_t bps, uint32_t bytes) {
    const uint32_t shift = 32 - bps;
    switch (bytes) {
        case 1:
            return read_packed_sample<1>(p, shift);
        case 2:
            return read_packed_sample<2>(p, shift);
        case 3:
            return read_packed_sample<3>(p, shift);
        default:  // 4
            return read_sample32<false>(p, shift);
    }
}

// ----------------------------------------------------------------------------
// 4-byte samples
// ----------------------------------------------------------------------------
//
// Apart from the 1-3 byte templates: even a compile-time-dead 4-byte branch
// reschedules their loops. Mid and side are formed in 64 bits. Only 25-32 bit
// streams run these, so they sit in FLAC_COLD_SECTION (compiler.h).

namespace {

// Call store(i, sample) for n samples, the first at p and each `step` bytes after the last
template <bool ALIGNED, typename Store>
FLAC_ALWAYS_INLINE void for_each_sample32(const uint8_t* p, uint32_t n, size_t step, uint32_t shift,
                                          Store store) {
    for (uint32_t i = 0; i < n; i++) {
        store(i, read_sample32<ALIGNED>(p, shift));
        p += step;
    }
}

// Call store(i, left, right) for n stereo frames from p on
template <bool ALIGNED, typename Store>
FLAC_ALWAYS_INLINE void for_each_pair32(const uint8_t* p, uint32_t n, uint32_t shift, Store store) {
    for (uint32_t i = 0; i < n; i++) {
        store(i, read_sample32<ALIGNED>(p, shift), read_sample32<ALIGNED>(p + 4, shift));
        p += 8;
    }
}

FLAC_ALWAYS_INLINE bool is_word_aligned(const uint8_t* p) {
    return (reinterpret_cast<uintptr_t>(p) & 3U) == 0;
}

template <typename Store>
FLAC_ALWAYS_INLINE void for_each_pair32(const uint8_t* p, uint32_t n, uint32_t shift, Store store) {
    if (is_word_aligned(p)) {
        for_each_pair32<true>(p, n, shift, store);
    } else {
        for_each_pair32<false>(p, n, shift, store);
    }
}

}  // namespace

FLAC_COLD_SECTION void unpack_channel32(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t ch,
                                        uint32_t num_channels, uint32_t bps) {
    const size_t frame_bytes = static_cast<size_t>(4) * num_channels;
    const uint8_t* p = src + (static_cast<size_t>(4) * ch);
    const auto store = [=](uint32_t i, int32_t sample) { dst[i] = sample; };
    if (is_word_aligned(p)) {
        for_each_sample32<true>(p, n, frame_bytes, 32 - bps, store);
    } else {
        for_each_sample32<false>(p, n, frame_bytes, 32 - bps, store);
    }
}

FLAC_COLD_SECTION void unpack_stereo32(int32_t* left, int32_t* right, const uint8_t* src,
                                       uint32_t n, uint32_t bps) {
    for_each_pair32(src, n, 32 - bps, [=](uint32_t i, int32_t l, int32_t r) {
        left[i] = l;
        right[i] = r;
    });
}

FLAC_COLD_SECTION void unpack_mid32(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps,
                                    uint32_t wasted) {
    for_each_pair32(src, n, 32 - bps, [=](uint32_t i, int32_t l, int32_t r) {
        dst[i] = static_cast<int32_t>(
            static_cast<uint32_t>((static_cast<int64_t>(l) + r) >> (wasted + 1)));
    });
}

FLAC_COLD_SECTION void unpack_side32(int32_t* dst, const uint8_t* src, uint32_t n, uint32_t bps,
                                     uint32_t wasted) {
    for_each_pair32(src, n, 32 - bps, [=](uint32_t i, int32_t l, int32_t r) {
        dst[i] =
            static_cast<int32_t>(static_cast<uint32_t>((static_cast<int64_t>(l) - r) >> wasted));
    });
}

}  // namespace micro_flac
