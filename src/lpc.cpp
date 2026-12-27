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

#include "lpc.h"

#include "compiler.h"
#include "flac_format.h"  // IWYU pragma: keep (used only on Xtensa builds)
#include "wrapping_arithmetic.h"
#include "xtensa/lpc_xtensa.h"  // IWYU pragma: keep (contents only visible on Xtensa builds)

#include <algorithm>  // IWYU pragma: keep (used only on Xtensa builds)
#include <cstdint>
#include <cstdlib>
#include <type_traits>

#ifdef MICRO_FLAC_DUMP_LPC_VECTORS
#include <cstdio>
#include <cstring>

static FILE* lpc_dump_file() {
    static FILE* f = std::fopen("lpc_vectors.bin", "ab");
    return f;
}

static void dump_lpc_vector(uint8_t is_64bit, uint32_t order, int32_t shift,
                            uint32_t bits_per_sample, uint32_t num_samples, const int16_t* coefs,
                            const int32_t* input_buffer, const int32_t* output_buffer) {
    const uint32_t max_dump_samples = 256;
    uint32_t dump_samples = (num_samples < max_dump_samples) ? num_samples : max_dump_samples;

    FILE* f = lpc_dump_file();
    if (!f)
        return;

    uint32_t magic = 0x4C504356;  // "LPCV"
    std::fwrite(&magic, 4, 1, f);
    std::fwrite(&is_64bit, 1, 1, f);
    std::fwrite(&order, 4, 1, f);
    std::fwrite(&shift, 4, 1, f);
    std::fwrite(&bits_per_sample, 4, 1, f);
    std::fwrite(&dump_samples, 4, 1, f);
    // Coefs are int16_t in storage; downstream parsers must read 'order' int16_t values.
    std::fwrite(coefs, sizeof(int16_t), order, f);
    std::fwrite(input_buffer, 4, dump_samples, f);
    std::fwrite(output_buffer, 4, dump_samples, f);
}
#endif  // MICRO_FLAC_DUMP_LPC_VECTORS

namespace micro_flac {

// Sum of the coefficients' magnitudes, each at most 2^14 (their precision is at most 15 bits)
static uint32_t abs_coef_sum(const int16_t* coefs, uint32_t order) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < order; i++) {
        sum += static_cast<uint32_t>(std::abs(coefs[i]));
    }
    return sum;
}

static bool can_use_lpc_32bit(uint32_t bits_per_sample, const int16_t* coefs, uint32_t order,
                              int32_t shift) {
    uint64_t max_abs_sample = static_cast<uint64_t>(1) << (bits_per_sample - 1);
    uint64_t max_pred_before_shift = max_abs_sample * abs_coef_sum(coefs, order);

    // Prediction accumulator must fit in 32-bit signed
    if (max_pred_before_shift > INT32_MAX) {
        return false;
    }

    // Residual (sample + prediction after shift) must fit in 32-bit signed
    // Arithmetic right shift of negative value gives worst-case (ceiling) magnitude.
    // Right-shifting a negative signed value is implementation-defined rather than truly
    // undefined, and every target this library builds for (GCC/Clang on Xtensa and host)
    // sign-extends; `shift` is always >= 0 (FLAC LPC quantization shift), so only the
    // left-hand side is negative here.
    uint64_t max_pred_after_shift =
        // cppcheck-suppress shiftNegativeLHS
        static_cast<uint64_t>(-((-static_cast<int64_t>(max_pred_before_shift)) >> shift));
    return (max_abs_sample + max_pred_after_shift) <= INT32_MAX;
}

#if (FLAC_LPC_XTENSA_ENABLED != 1)
// The per-order loops are fully unrolled (FLAC_UNROLL): GCC at -O2 doesn't
// unroll them (RISC-V keeps them rolled; host GCC vectorizes them instead),
// and unrolled they keep the sample window and most coefficients in registers.
// Clang unrolls them on its own. The pragma gets the highest order the
// templates take, not ORDER: GCC before 14 rejects a template parameter there,
// and a loop of fewer iterations still unrolls fully.
#define FLAC_LPC_MAX_UNROLLED_ORDER 12
template <uint32_t ORDER>
static void restore_lpc_32bit_order(int32_t* sub_frame_buffer, size_t num_of_samples,
                                    const int16_t* coefs, int32_t shift) {
    static_assert(ORDER <= FLAC_LPC_MAX_UNROLLED_ORDER, "raise FLAC_LPC_MAX_UNROLLED_ORDER");
    const size_t outer_loop_bound = num_of_samples - ORDER;

    for (size_t i = 0; i < outer_loop_bound; ++i) {
        uint32_t sum = 0;
        FLAC_UNROLL(FLAC_LPC_MAX_UNROLLED_ORDER)
        for (uint32_t j = 0; j < ORDER; ++j) {
            sum += u32(sub_frame_buffer[i + j]) * static_cast<uint32_t>(coefs[j]);
        }
        sub_frame_buffer[i + ORDER] =
            wadd32(sub_frame_buffer[i + ORDER], static_cast<int32_t>(sum) >> shift);
    }
}

static void restore_lpc_32bit(int32_t* sub_frame_buffer, size_t num_of_samples,
                              const int16_t* coefs, uint32_t order, int32_t shift) {
    switch (order) {
            // clang-format off
            // NOLINTBEGIN(readability-magic-numbers) -- LPC prediction order dispatch
        case 1:  restore_lpc_32bit_order<1>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 2:  restore_lpc_32bit_order<2>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 3:  restore_lpc_32bit_order<3>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 4:  restore_lpc_32bit_order<4>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 5:  restore_lpc_32bit_order<5>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 6:  restore_lpc_32bit_order<6>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 7:  restore_lpc_32bit_order<7>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 8:  restore_lpc_32bit_order<8>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 9:  restore_lpc_32bit_order<9>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 10: restore_lpc_32bit_order<10>(sub_frame_buffer, num_of_samples, coefs, shift); break;
        case 11: restore_lpc_32bit_order<11>(sub_frame_buffer, num_of_samples, coefs, shift); break;
        case 12: restore_lpc_32bit_order<12>(sub_frame_buffer, num_of_samples, coefs, shift); break;
            // NOLINTEND(readability-magic-numbers)
        // clang-format on
        default:
            const size_t outer_loop_bound = num_of_samples - order;
            for (size_t i = 0; i < outer_loop_bound; ++i) {
                uint32_t sum = 0;
                for (size_t j = 0; j < order; ++j) {
                    sum += u32(sub_frame_buffer[i + j]) * static_cast<uint32_t>(coefs[j]);
                }
                sub_frame_buffer[i + order] =
                    wadd32(sub_frame_buffer[i + order], static_cast<int32_t>(sum) >> shift);
            }
            break;
    }
}

template <uint32_t ORDER>
static void restore_lpc_64bit_order(int32_t* sub_frame_buffer, size_t num_of_samples,
                                    const int16_t* coefs, int32_t shift) {
    static_assert(ORDER <= FLAC_LPC_MAX_UNROLLED_ORDER, "raise FLAC_LPC_MAX_UNROLLED_ORDER");
    const size_t outer_loop_bound = num_of_samples - ORDER;

    // |sample| <= 2^31 and |coef| <= 2^14, so 32 products sum exactly; only the final add can wrap
    for (size_t i = 0; i < outer_loop_bound; ++i) {
        int64_t sum = 0;
        FLAC_UNROLL(FLAC_LPC_MAX_UNROLLED_ORDER)  // as in restore_lpc_32bit_order()
        for (uint32_t j = 0; j < ORDER; ++j) {
            sum += static_cast<int64_t>(sub_frame_buffer[i + j]) * static_cast<int64_t>(coefs[j]);
        }
        sub_frame_buffer[i + ORDER] = wadd32(sum >> shift, sub_frame_buffer[i + ORDER]);
    }
}

static void restore_lpc_64bit(int32_t* sub_frame_buffer, size_t num_of_samples,
                              const int16_t* coefs, uint32_t order, int32_t shift) {
    switch (order) {
            // clang-format off
            // NOLINTBEGIN(readability-magic-numbers) -- LPC prediction order dispatch
        case 1:  restore_lpc_64bit_order<1>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 2:  restore_lpc_64bit_order<2>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 3:  restore_lpc_64bit_order<3>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 4:  restore_lpc_64bit_order<4>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 5:  restore_lpc_64bit_order<5>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 6:  restore_lpc_64bit_order<6>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 7:  restore_lpc_64bit_order<7>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 8:  restore_lpc_64bit_order<8>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 9:  restore_lpc_64bit_order<9>(sub_frame_buffer, num_of_samples, coefs, shift);  break;
        case 10: restore_lpc_64bit_order<10>(sub_frame_buffer, num_of_samples, coefs, shift); break;
        case 11: restore_lpc_64bit_order<11>(sub_frame_buffer, num_of_samples, coefs, shift); break;
        case 12: restore_lpc_64bit_order<12>(sub_frame_buffer, num_of_samples, coefs, shift); break;
            // NOLINTEND(readability-magic-numbers)
        // clang-format on
        default:
            const size_t outer_loop_bound = num_of_samples - order;
            for (size_t i = 0; i < outer_loop_bound; ++i) {
                int64_t sum = 0;
                for (size_t j = 0; j < order; ++j) {
                    sum += static_cast<int64_t>(sub_frame_buffer[i + j]) *
                           static_cast<int64_t>(coefs[j]);
                }
                sub_frame_buffer[i + order] = wadd32(sum >> shift, sub_frame_buffer[i + order]);
            }
            break;
    }
}

#endif  // FLAC_LPC_XTENSA_ENABLED != 1

// Restore with 64-bit sums. Exact for a 33-bit side channel (int64_t) and for any 32-bit samples
// (int32_t).
template <typename SampleT>
static void restore_lpc_wide(SampleT* samples, size_t count, const LpcFilter& filter) {
    const uint32_t order = filter.order;
    const int16_t* const coefs = filter.coefs + (lpc_history(order) - order);
    const int32_t shift = filter.shift;
    for (size_t i = 0; i < count; ++i) {
        const SampleT* window = samples + i - order;
        uint64_t sum = 0;
        for (size_t j = 0; j < order; ++j) {
            sum += static_cast<uint64_t>(static_cast<int64_t>(window[j])) *
                   static_cast<uint64_t>(static_cast<int64_t>(coefs[j]));
        }
        const uint64_t prediction = static_cast<uint64_t>(static_cast<int64_t>(sum) >> shift);
        samples[i] = static_cast<SampleT>(static_cast<uint64_t>(samples[i]) + prediction);
    }
}

#if (FLAC_LPC_XTENSA_ENABLED == 1)
// Flipping this bit splits a sample for the split and side loops, and joins it again
static constexpr uint32_t MAC16_SPLIT_BIT = 0x8000;
// The side loop needs the coefficients' absolute sum below 2^(this + shift)
static constexpr uint32_t MAC16_SIDE_GAIN_BITS = 14;

// What splitting adds to every sample's prediction, for the split and side loops to add back:
// the coefficients' sum * 2^15 >> shift, exact since the shift is at most 15
static uint32_t mac16_split_bias(const LpcFilter& filter) {
    static_assert(MAC16_SPLIT_BIT == 1U << 15 && LPC_SHIFT_MAX <= 15, "split_bias is inexact");
    return u32(filter.coef_sum) << (15 - filter.shift);
}

// Whether the first `count` samples fit in the narrower type
template <typename NarrowT, typename SampleT>
static bool samples_fit(const SampleT* samples, uint32_t count) {
    SampleT outside = 0;
    for (uint32_t i = 0; i < count; i++) {
        outside |= samples[i] ^ static_cast<NarrowT>(samples[i]);
    }
    return outside == 0;
}

// Restoration on the MAC16 unit, whose multiplier takes 16-bit operands: the narrow loop while
// every sample fits, then the split one, which holds each sample as two signed halves. Each call
// tries the narrow loop again, so one wide sample costs it only the rest of a slice.
static void restore_lpc_mac16(int32_t* samples, size_t count, uint32_t taps,
                              const LpcFilter& filter) {
    const uint32_t shift = static_cast<uint32_t>(filter.shift);
    int32_t* window = samples - taps;
    if (taps <= MAC16_FINE_TAPS && filter.small_sums && samples_fit<int16_t>(window, taps)) {
        const size_t done = restore_lpc_mac16_narrow_asm(window, count, filter.coefs, taps, shift);
        window += done;
        count -= done;
        if (count == 0) {
            return;
        }
    }

    for (uint32_t i = 0; i < taps; i++) {
        window[i] = static_cast<int32_t>(u32(window[i]) ^ MAC16_SPLIT_BIT);
    }
    restore_lpc_mac16_split_asm(window, count, filter.coefs, taps, shift, mac16_split_bias(filter));
    const size_t split = taps + count;
    for (size_t i = 0; i < split; i++) {
        window[i] = static_cast<int32_t>(u32(window[i]) ^ MAC16_SPLIT_BIT);
    }
}

// Restore a 33-bit side channel on the MAC16 unit for as long as its samples fit in 32 bits.
// Returns how many samples are restored.
static size_t restore_lpc_mac16_side(int64_t* samples, size_t count, uint32_t taps,
                                     const LpcFilter& filter) {
    int64_t* const window = samples - taps;
    if (taps > MAC16_FINE_TAPS || !filter.small_sums || !samples_fit<int32_t>(window, taps)) {
        return 0;
    }

    // The loop takes 32-bit samples: pack them into the front half of the buffer, and widen them
    // back from the end. Residuals always fit (decode_residuals() decodes them as int32_t).
    const size_t total = taps + count;
    aliased_uint32_t* packed = reinterpret_cast<aliased_uint32_t*>(window);
    for (size_t i = 0; i < taps; i++) {
        packed[i] = static_cast<uint32_t>(window[i]) ^ MAC16_SPLIT_BIT;
    }
    for (size_t i = taps; i < total; i++) {
        packed[i] = static_cast<uint32_t>(window[i]);
    }
    const size_t restored =
        taps + restore_lpc_mac16_side_asm(reinterpret_cast<int32_t*>(window), count, filter.coefs,
                                          taps, static_cast<uint32_t>(filter.shift),
                                          mac16_split_bias(filter));
    for (size_t i = total; i-- > restored;) {
        window[i] = static_cast<int32_t>(packed[i]);
    }
    for (size_t i = restored; i-- > 0;) {
        window[i] = static_cast<int32_t>(packed[i] ^ MAC16_SPLIT_BIT);
    }
    return restored - taps;
}
#endif  // FLAC_LPC_XTENSA_ENABLED

template <typename SampleT>
bool lpc_has_small_sums(const int16_t* coefs, uint32_t order, int32_t shift,
                        uint32_t bits_per_sample) {
    if (std::is_same<SampleT, int32_t>::value) {
        return can_use_lpc_32bit(bits_per_sample, coefs, order, shift);
    }
#if (FLAC_LPC_XTENSA_ENABLED == 1)
    return (abs_coef_sum(coefs, order) >> shift) < (1U << MAC16_SIDE_GAIN_BITS);
#else
    return false;
#endif
}

template bool lpc_has_small_sums<int32_t>(const int16_t*, uint32_t, int32_t, uint32_t);
template bool lpc_has_small_sums<int64_t>(const int16_t*, uint32_t, int32_t, uint32_t);

// One running sum per order (see "Fixed-Predictor Restoration" in src/README.md)
template <uint32_t ORDER, typename SampleT>
static void restore_fixed_order(SampleT* samples, size_t count) {
    using Unsigned = typename std::make_unsigned<SampleT>::type;
    SampleT* const buffer = samples - ORDER;
    // The last restored sample and its first three differences; those ORDER does not use are dead
    Unsigned sample = static_cast<Unsigned>(buffer[ORDER - 1]);
    Unsigned d1 = 0;
    Unsigned d2 = 0;
    Unsigned d3 = 0;
    if (ORDER >= 2) {
        d1 = sample - static_cast<Unsigned>(buffer[ORDER - 2]);
    }
    if (ORDER >= 3) {
        const Unsigned prev_d1 =
            static_cast<Unsigned>(buffer[ORDER - 2]) - static_cast<Unsigned>(buffer[ORDER - 3]);
        d2 = d1 - prev_d1;
        if (ORDER >= 4) {
            const Unsigned prev_prev_d1 =
                static_cast<Unsigned>(buffer[ORDER - 3]) - static_cast<Unsigned>(buffer[ORDER - 4]);
            const Unsigned prev_d2 = prev_d1 - prev_prev_d1;
            d3 = d2 - prev_d2;
        }
    }
    for (size_t i = 0; i < count; i++) {
        Unsigned sum = static_cast<Unsigned>(samples[i]);
        if (ORDER >= 4) {
            d3 += sum;
            sum = d3;
        }
        if (ORDER >= 3) {
            d2 += sum;
            sum = d2;
        }
        if (ORDER >= 2) {
            d1 += sum;
            sum = d1;
        }
        sample += sum;
        samples[i] = static_cast<SampleT>(sample);
    }
}

template <typename SampleT>
void restore_fixed(SampleT* samples, size_t count, uint32_t order) {
    switch (order) {
        case 1:
            restore_fixed_order<1>(samples, count);
            break;
        case 2:
            restore_fixed_order<2>(samples, count);
            break;
        case 3:
            restore_fixed_order<3>(samples, count);
            break;
        case 4:
            restore_fixed_order<4>(samples, count);
            break;
        default:  // Order 0: the residuals are the samples
            break;
    }
}

template void restore_fixed<int32_t>(int32_t*, size_t, uint32_t);
template FLAC_COLD_INSTANCE void restore_fixed<int64_t>(int64_t*, size_t, uint32_t);

// cppcheck-suppress constParameterPointer -- the C loops write through `window`
void restore_lpc(int32_t* samples, size_t count, uint32_t history, const LpcFilter& filter) {
#ifdef MICRO_FLAC_DUMP_LPC_VECTORS
    // From the order's worth of samples before the residuals on, as the test vectors have them
    const uint32_t max_dump = 256;
    const size_t total = filter.order + count;
    const uint32_t save_count = (total < max_dump) ? static_cast<uint32_t>(total) : max_dump;
    int32_t input_copy[256];
    std::memcpy(input_copy, samples - filter.order, save_count * sizeof(int32_t));
#endif

#if (FLAC_LPC_XTENSA_ENABLED == 1)
    // The samples before the loops' longer window is full: at a subframe's start only
    const uint32_t taps = lpc_history(filter.order);
    const size_t head = (history < taps) ? std::min<size_t>(taps - history, count) : 0;
    if (head != 0) {
        restore_lpc_wide(samples, head, filter);
    }
    if (count > head) {
        restore_lpc_mac16(samples + head, count - head, taps, filter);
    }
#else
    // The loops take the window's first sample and the number of samples from there
    static_cast<void>(history);
    int32_t* const window = samples - filter.order;
    const size_t window_count = filter.order + count;
    if (filter.small_sums) {
        restore_lpc_32bit(window, window_count, filter.coefs, filter.order, filter.shift);
    } else {
        restore_lpc_64bit(window, window_count, filter.coefs, filter.order, filter.shift);
    }
#endif

#ifdef MICRO_FLAC_DUMP_LPC_VECTORS
    dump_lpc_vector(filter.small_sums ? 0 : 1, filter.order, filter.shift, filter.bits_per_sample,
                    static_cast<uint32_t>(total), filter.coefs, input_copy, samples - filter.order);
#endif
}

FLAC_COLD_SECTION void restore_lpc(int64_t* samples, size_t count, uint32_t history,
                                   const LpcFilter& filter) {
    size_t restored = 0;
#if (FLAC_LPC_XTENSA_ENABLED == 1)
    const uint32_t taps = lpc_history(filter.order);
    if (history < taps) {
        restored = std::min<size_t>(taps - history, count);
        restore_lpc_wide(samples, restored, filter);
    }
    if (count > restored) {
        restored += restore_lpc_mac16_side(samples + restored, count - restored, taps, filter);
    }
#else
    static_cast<void>(history);
#endif
    restore_lpc_wide(samples + restored, count - restored, filter);
}

}  // namespace micro_flac
