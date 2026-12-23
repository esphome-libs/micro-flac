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
#include "wrapping_arithmetic.h"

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

// Frames per channel that the two writers below take at a time (src/README.md, Output, says why)
static constexpr uint32_t WRITE_SLICE_FRAMES = 256;

// Call body(start, length) for each slice of `count` frames
template <typename Body>
static FLAC_ALWAYS_INLINE void for_each_slice(uint32_t count, Body body) {
    for (uint32_t start = 0; start < count; start += WRITE_SLICE_FRAMES) {
        body(start, std::min(count - start, WRITE_SLICE_FRAMES));
    }
}

// Any depth, channel count and alignment, as bytes
template <uint32_t BYTES>
static void write_samples_bytes(uint8_t* output_buffer, const int32_t* block_samples,
                                uint32_t stride, uint32_t count, uint32_t shift_amount,
                                uint32_t num_channels) {
    const size_t frame_bytes = static_cast<size_t>(BYTES) * num_channels;
    for_each_slice(count, [=](uint32_t start, uint32_t length) {
        for (uint32_t ch = 0; ch < num_channels; ch++) {
            const int32_t* samples = block_samples + (static_cast<size_t>(ch) * stride) + start;
            uint8_t* out =
                output_buffer + (start * frame_bytes) + (static_cast<size_t>(ch) * BYTES);
            with_output_shift(shift_amount, [=](auto shift) mutable {
                for (uint32_t i = 0; i < length; i++) {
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
                    out += frame_bytes;
                }
            });
        }
    });
}

// The same as native stores of T, int16_t or int32_t, to a buffer aligned for it
template <typename T>
static void write_samples_native(uint8_t* output_buffer, const int32_t* block_samples,
                                 uint32_t stride, uint32_t count, uint32_t shift_amount,
                                 uint32_t num_channels) {
    typedef T FLAC_MAY_ALIAS aliased_t;  // A template argument would drop the attribute
    for_each_slice(count, [=](uint32_t start, uint32_t length) {
        for (uint32_t ch = 0; ch < num_channels; ch++) {
            const int32_t* samples = block_samples + (static_cast<size_t>(ch) * stride) + start;
            aliased_t* out = reinterpret_cast<aliased_t*>(output_buffer) +
                             (static_cast<size_t>(start) * num_channels) + ch;
            with_output_shift(shift_amount, [=](auto shift) mutable {
                for (uint32_t i = 0; i < length; i++) {
                    *out = static_cast<T>(wshl32(samples[i], shift));
                    out += num_channels;
                }
            });
        }
    });
}

FLAC_OPTIMIZE_O3
static void write_samples_16bit_1ch(uint8_t* output_buffer, const int32_t* block_samples,
                                    uint32_t count) {
    // 16-bit mono fast path with pointer arithmetic and loop unrolling
    aliased_int16_t* output_samples = reinterpret_cast<aliased_int16_t*>(output_buffer);
    const int32_t* samples = block_samples;

    uint32_t i = 0;
    const uint32_t unroll_limit = count & ~3U;  // Round down to multiple of 4

    // All loads first: the compiler cannot move one ahead of a store that may alias it
    for (; i < unroll_limit; i += 4) {
        const int32_t s0 = samples[i];
        const int32_t s1 = samples[i + 1];
        const int32_t s2 = samples[i + 2];
        const int32_t s3 = samples[i + 3];
        output_samples[i] = static_cast<int16_t>(s0);
        output_samples[i + 1] = static_cast<int16_t>(s1);
        output_samples[i + 2] = static_cast<int16_t>(s2);
        output_samples[i + 3] = static_cast<int16_t>(s3);
    }

    for (; i < count; ++i) {
        output_samples[i] = static_cast<int16_t>(samples[i]);
    }
}

FLAC_OPTIMIZE_O3
static void write_samples_16bit_2ch(uint8_t* output_buffer, const int32_t* block_samples,
                                    uint32_t stride, uint32_t count) {
    // 16-bit stereo fast path with pointer arithmetic and 4-sample unrolling
    aliased_int16_t* output_samples = reinterpret_cast<aliased_int16_t*>(output_buffer);
    const int32_t* left = block_samples;
    const int32_t* right = block_samples + stride;

    uint32_t i = 0;
    const uint32_t unroll_limit = count & ~3U;  // Round down to multiple of 4

    // All loads first, as above
    for (; i < unroll_limit; i += 4) {
        const int32_t l0 = left[i];
        const int32_t r0 = right[i];
        const int32_t l1 = left[i + 1];
        const int32_t r1 = right[i + 1];
        const int32_t l2 = left[i + 2];
        const int32_t r2 = right[i + 2];
        const int32_t l3 = left[i + 3];
        const int32_t r3 = right[i + 3];
        output_samples[0] = static_cast<int16_t>(l0);
        output_samples[1] = static_cast<int16_t>(r0);
        output_samples[2] = static_cast<int16_t>(l1);
        output_samples[3] = static_cast<int16_t>(r1);
        output_samples[4] = static_cast<int16_t>(l2);
        output_samples[5] = static_cast<int16_t>(r2);
        output_samples[6] = static_cast<int16_t>(l3);
        output_samples[7] = static_cast<int16_t>(r3);
        output_samples += 8;
    }

    for (; i < count; ++i) {
        output_samples[0] = static_cast<int16_t>(left[i]);
        output_samples[1] = static_cast<int16_t>(right[i]);
        output_samples += 2;
    }
}

FLAC_OPTIMIZE_O3
static void write_samples_24bit_2ch_aligned(uint8_t* output_buffer, const int32_t* block_samples,
                                            uint32_t stride, uint32_t count) {
    // 24-bit stereo fast path for 4-byte-aligned buffers. Packs 2 stereo
    // pairs (12 bytes) into 3 uint32_t stores per iteration instead of 12
    // byte stores. Caller has verified output_buffer alignment.
    //
    // Byte layout of 2 stereo pairs in memory (little-endian):
    //   L0[0] L0[1] L0[2] R0[0]   R0[1] R0[2] L1[0] L1[1]   L1[2] R1[0] R1[1] R1[2]
    //   \------ word0 ------/     \------ word1 ------/     \------ word2 ------/
    aliased_uint32_t* out32 = reinterpret_cast<aliased_uint32_t*>(output_buffer);
    const int32_t* left = block_samples;
    const int32_t* right = block_samples + stride;

    uint32_t i = 0;
    const uint32_t unroll_limit = count & ~1U;

    for (; i < unroll_limit; i += 2) {
        const uint32_t l0 = static_cast<uint32_t>(left[i]);
        const uint32_t r0 = static_cast<uint32_t>(right[i]);
        const uint32_t l1 = static_cast<uint32_t>(left[i + 1]);
        const uint32_t r1 = static_cast<uint32_t>(right[i + 1]);

        out32[0] = (l0 & 0xFFFFFFU) | (r0 << 24);       // NOLINT(readability-magic-numbers)
        out32[1] = ((r0 >> 8) & 0xFFFFU) | (l1 << 16);  // NOLINT(readability-magic-numbers)
        out32[2] = ((l1 >> 16) & 0xFFU) | (r1 << 8);    // NOLINT(readability-magic-numbers)
        out32 += 3;
    }

    // Odd-count tail: one stereo sample (6 bytes) remains. Fall back to byte
    // stores for the final pair to keep the 2-sample fast path simple.
    if (i < count) {
        uint8_t* tail = reinterpret_cast<uint8_t*>(out32);
        const int32_t sample_l = left[i];
        const int32_t sample_r = right[i];
        tail[0] = static_cast<uint8_t>(sample_l & 0xFF);
        tail[1] = static_cast<uint8_t>((sample_l >> 8) & 0xFF);
        tail[2] = static_cast<uint8_t>((sample_l >> 16) & 0xFF);
        tail[3] = static_cast<uint8_t>(sample_r & 0xFF);
        tail[4] = static_cast<uint8_t>((sample_r >> 8) & 0xFF);
        tail[5] = static_cast<uint8_t>((sample_r >> 16) & 0xFF);
    }
}

FLAC_OPTIMIZE_O3
static void write_samples_24bit_1ch_aligned(uint8_t* output_buffer, const int32_t* block_samples,
                                            uint32_t count) {
    // As the stereo path above: 4 samples are 3 words
    aliased_uint32_t* out32 = reinterpret_cast<aliased_uint32_t*>(output_buffer);
    const uint32_t unroll_limit = count & ~3U;

    for (uint32_t i = 0; i < unroll_limit; i += 4) {
        const uint32_t s0 = u32(block_samples[i]);
        const uint32_t s1 = u32(block_samples[i + 1]);
        const uint32_t s2 = u32(block_samples[i + 2]);
        const uint32_t s3 = u32(block_samples[i + 3]);

        out32[0] = (s0 & 0xFFFFFFU) | (s1 << 24);       // NOLINT(readability-magic-numbers)
        out32[1] = ((s1 >> 8) & 0xFFFFU) | (s2 << 16);  // NOLINT(readability-magic-numbers)
        out32[2] = ((s2 >> 16) & 0xFFU) | (s3 << 8);    // NOLINT(readability-magic-numbers)
        out32 += 3;
    }
    write_samples_bytes<3>(reinterpret_cast<uint8_t*>(out32), block_samples + unroll_limit, 0,
                           count - unroll_limit, 0, 1);
}

FLAC_OPTIMIZE_O3
static void write_samples_32bit_1ch(uint8_t* output_buffer, const int32_t* block_samples,
                                    uint32_t count, uint32_t shift_amount) {
    // 32-bit mono fast path with pointer arithmetic and loop unrolling
    aliased_int32_t* output_samples = reinterpret_cast<aliased_int32_t*>(output_buffer);
    const int32_t* samples = block_samples;

    uint32_t i = 0;
    const uint32_t unroll_limit = count & ~3U;  // Round down to multiple of 4

    for (; i < unroll_limit; i += 4) {
        output_samples[i] = wshl32(samples[i], shift_amount);
        output_samples[i + 1] = wshl32(samples[i + 1], shift_amount);
        output_samples[i + 2] = wshl32(samples[i + 2], shift_amount);
        output_samples[i + 3] = wshl32(samples[i + 3], shift_amount);
    }

    for (; i < count; ++i) {
        output_samples[i] = wshl32(samples[i], shift_amount);
    }
}

FLAC_OPTIMIZE_O3
static void write_samples_32bit_2ch(uint8_t* output_buffer, const int32_t* block_samples,
                                    uint32_t stride, uint32_t count, uint32_t shift_amount) {
    // 32-bit stereo fast path with pointer arithmetic and 4-sample unrolling
    aliased_int32_t* output_samples = reinterpret_cast<aliased_int32_t*>(output_buffer);
    const int32_t* left = block_samples;
    const int32_t* right = block_samples + stride;

    uint32_t i = 0;
    const uint32_t unroll_limit = count & ~3U;  // Round down to multiple of 4

    for (; i < unroll_limit; i += 4) {
        output_samples[0] = wshl32(left[i], shift_amount);
        output_samples[1] = wshl32(right[i], shift_amount);
        output_samples[2] = wshl32(left[i + 1], shift_amount);
        output_samples[3] = wshl32(right[i + 1], shift_amount);
        output_samples[4] = wshl32(left[i + 2], shift_amount);
        output_samples[5] = wshl32(right[i + 2], shift_amount);
        output_samples[6] = wshl32(left[i + 3], shift_amount);
        output_samples[7] = wshl32(right[i + 3], shift_amount);
        output_samples += 8;
    }

    for (; i < count; ++i) {
        output_samples[0] = wshl32(left[i], shift_amount);
        output_samples[1] = wshl32(right[i], shift_amount);
        output_samples += 2;
    }
}

void write_samples(uint8_t* output_buffer, const int32_t* block_samples, uint32_t stride,
                   uint32_t count, uint32_t bits_per_sample, uint32_t num_channels,
                   bool output_32bit) {
    // Samples are left-justified in 4 bytes (output_32bit, set only by the int32_t* decode()
    // overload), or in as few bytes as hold them
    const uint32_t bytes_per_sample = output_32bit ? 4 : (bits_per_sample + 7) / 8;
    const uint32_t shift_amount = (bytes_per_sample * 8) - bits_per_sample;

    // Native stores need an aligned buffer. Packed samples are little-endian, so they also need a
    // little-endian target; int32_t output is in the target's own order, and its buffer always
    // aligned.
    const uintptr_t address = reinterpret_cast<uintptr_t>(output_buffer);
    const bool native_order = output_32bit || FLAC_LITTLE_ENDIAN != 0;
    const bool native_4 = native_order && (address % 4) == 0;
    const bool native_2 = native_order && (address % 2) == 0;

    if (bytes_per_sample == 2 && native_2) {
        if (bits_per_sample == 16 && num_channels == 1) {
            write_samples_16bit_1ch(output_buffer, block_samples, count);
        } else if (bits_per_sample == 16 && num_channels == 2) {
            write_samples_16bit_2ch(output_buffer, block_samples, stride, count);
        } else {
            write_samples_native<int16_t>(output_buffer, block_samples, stride, count, shift_amount,
                                          num_channels);
        }
    } else if (!output_32bit && bits_per_sample == 24 && native_4 && num_channels == 1) {
        write_samples_24bit_1ch_aligned(output_buffer, block_samples, count);
    } else if (!output_32bit && bits_per_sample == 24 && native_4 && num_channels == 2) {
        write_samples_24bit_2ch_aligned(output_buffer, block_samples, stride, count);
    } else if (bytes_per_sample == 4 && native_4) {
        if (num_channels == 1) {
            write_samples_32bit_1ch(output_buffer, block_samples, count, shift_amount);
        } else if (num_channels == 2) {
            write_samples_32bit_2ch(output_buffer, block_samples, stride, count, shift_amount);
        } else {
            write_samples_native<int32_t>(output_buffer, block_samples, stride, count, shift_amount,
                                          num_channels);
        }
    } else if (bytes_per_sample == 1) {
        write_samples_bytes<1>(output_buffer, block_samples, stride, count, shift_amount,
                               num_channels);
    } else if (bytes_per_sample == 2) {
        write_samples_bytes<2>(output_buffer, block_samples, stride, count, shift_amount,
                               num_channels);
    } else if (bytes_per_sample == 3) {
        write_samples_bytes<3>(output_buffer, block_samples, stride, count, shift_amount,
                               num_channels);
    } else {
        write_samples_bytes<4>(output_buffer, block_samples, stride, count, shift_amount,
                               num_channels);
    }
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
// input is read a word at a time, the reverse of
// write_samples_24bit_2ch_aligned(): two frames are exactly three words,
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
    switch (bytes) {
        case 1:
            fill_channel<1>(dst, src, n, ch, num_channels, bps);
            break;
        case 2:
            fill_channel<2>(dst, src, n, ch, num_channels, bps);
            break;
        default:  // 3
            fill_channel<3>(dst, src, n, ch, num_channels, bps);
            break;
    }
}

void unpack_stereo(int32_t* left, int32_t* right, const uint8_t* src, uint32_t n, uint32_t bps,
                   uint32_t bytes) {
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
