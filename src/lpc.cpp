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

// Restore samples [begin, end) with 64-bit sums; those before `begin` are already restored. Exact
// for a 33-bit side channel (int64_t) and for any 32-bit samples (int32_t).
template <typename SampleT>
static void restore_lpc_wide(SampleT* buffer, size_t begin, size_t end, const int16_t* coefs,
                             uint32_t order, int32_t shift) {
    for (size_t i = begin; i < end; ++i) {
        const SampleT* window = buffer + (i - order);
        uint64_t sum = 0;
        for (size_t j = 0; j < order; ++j) {
            sum += static_cast<uint64_t>(static_cast<int64_t>(window[j])) *
                   static_cast<uint64_t>(static_cast<int64_t>(coefs[j]));
        }
        const uint64_t prediction = static_cast<uint64_t>(static_cast<int64_t>(sum) >> shift);
        buffer[i] = static_cast<SampleT>(static_cast<uint64_t>(buffer[i]) + prediction);
    }
}

#if (FLAC_LPC_XTENSA_ENABLED == 1)
static constexpr uint32_t MAC16_MIN_TAPS = 4;
// Up to here there is a loop for every even tap count; above, only split ones, in steps of 4
static constexpr uint32_t MAC16_FINE_TAPS = 12;
static constexpr uint32_t MAC16_MAX_TAPS = 32;
// Flipping this bit splits a sample for the split and side loops, and joins it again
static constexpr uint32_t MAC16_SPLIT_BIT = 0x8000;
// The side loop needs the coefficients' absolute sum below 2^(this + shift)
static constexpr uint32_t MAC16_SIDE_GAIN_BITS = 14;

// A predictor as the assembly takes it: there are loops for a few tap counts, so leading zero
// coefficients pad the order up to the next one
struct Mac16Predictor {
    alignas(4) int16_t coefs[MAC16_MAX_TAPS];
    uint32_t taps;
    uint32_t shift;
    // What splitting adds to every sample's prediction, for the loop to add back
    uint32_t split_bias;

    Mac16Predictor(const int16_t* source, uint32_t order, int32_t prediction_shift)
        : coefs{}, shift(static_cast<uint32_t>(prediction_shift)) {
        const uint32_t step = (order <= MAC16_FINE_TAPS) ? 2 : 4;
        this->taps = std::max(((order + step - 1) / step) * step, MAC16_MIN_TAPS);
        int32_t sum = 0;
        for (uint32_t i = 0; i < order; i++) {
            this->coefs[this->taps - order + i] = source[i];
            sum += source[i];
        }
        // sum * 2^15 >> shift, exact since the shift is at most 15
        static_assert(MAC16_SPLIT_BIT == 1U << 15 && LPC_SHIFT_MAX <= 15, "split_bias is inexact");
        this->split_bias = u32(sum) << (15 - prediction_shift);
    }
};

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
// every sample fits, then the split one, which holds each sample as two signed halves.
static void restore_lpc_mac16(int32_t* buffer, size_t num_of_samples, uint32_t bits_per_sample,
                              const int16_t* coefs, uint32_t order, int32_t shift) {
    const Mac16Predictor predictor(coefs, order, shift);
    const uint32_t taps = predictor.taps;
    // The samples before the loops' longer window is full
    const size_t head = std::min<size_t>(taps, num_of_samples);
    restore_lpc_wide(buffer, order, head, coefs, order, shift);

    size_t remaining = num_of_samples - head;
    if (remaining == 0) {
        return;
    }
    if (taps <= MAC16_FINE_TAPS && can_use_lpc_32bit(bits_per_sample, coefs, order, shift) &&
        samples_fit<int16_t>(buffer, taps)) {
        const size_t done =
            restore_lpc_mac16_narrow_asm(buffer, remaining, predictor.coefs, taps, predictor.shift);
        buffer += done;
        remaining -= done;
        if (remaining == 0) {
            return;
        }
    }

    for (uint32_t i = 0; i < taps; i++) {
        buffer[i] = static_cast<int32_t>(u32(buffer[i]) ^ MAC16_SPLIT_BIT);
    }
    restore_lpc_mac16_split_asm(buffer, remaining, predictor.coefs, taps, predictor.shift,
                                predictor.split_bias);
    const size_t count = taps + remaining;
    for (size_t i = 0; i < count; i++) {
        buffer[i] = static_cast<int32_t>(u32(buffer[i]) ^ MAC16_SPLIT_BIT);
    }
}

// Restore a 33-bit side channel on the MAC16 unit for as long as its samples fit in 32 bits.
// Returns how many samples are restored, warm-up included.
static size_t restore_lpc_mac16_side(int64_t* buffer, size_t num_of_samples, const int16_t* coefs,
                                     uint32_t order, int32_t shift) {
    if (order > MAC16_FINE_TAPS ||
        (abs_coef_sum(coefs, order) >> shift) >= (1U << MAC16_SIDE_GAIN_BITS)) {
        return order;
    }
    const Mac16Predictor predictor(coefs, order, shift);
    const uint32_t taps = predictor.taps;
    if (num_of_samples <= taps) {
        return order;
    }
    restore_lpc_wide(buffer, order, taps, coefs, order, shift);
    if (!samples_fit<int32_t>(buffer, taps)) {
        return taps;
    }

    // The loop takes 32-bit samples: pack them into the front half of the buffer, and widen them
    // back from the end. Residuals always fit (decode_residuals() decodes them as int32_t).
    aliased_uint32_t* packed = reinterpret_cast<aliased_uint32_t*>(buffer);
    for (size_t i = 0; i < taps; i++) {
        packed[i] = static_cast<uint32_t>(buffer[i]) ^ MAC16_SPLIT_BIT;
    }
    for (size_t i = taps; i < num_of_samples; i++) {
        packed[i] = static_cast<uint32_t>(buffer[i]);
    }
    const size_t restored =
        taps + restore_lpc_mac16_side_asm(reinterpret_cast<int32_t*>(buffer), num_of_samples - taps,
                                          predictor.coefs, taps, predictor.shift,
                                          predictor.split_bias);
    for (size_t i = num_of_samples; i-- > restored;) {
        buffer[i] = static_cast<int32_t>(packed[i]);
    }
    for (size_t i = restored; i-- > 0;) {
        buffer[i] = static_cast<int32_t>(packed[i] ^ MAC16_SPLIT_BIT);
    }
    return restored;
}
#endif  // FLAC_LPC_XTENSA_ENABLED

// One running sum per order (see "Fixed-Predictor Restoration" in src/README.md)
template <uint32_t ORDER, typename SampleT>
static void restore_fixed_order(SampleT* buffer, size_t num_of_samples) {
    using Unsigned = typename std::make_unsigned<SampleT>::type;
    // The last warm-up sample and its first three differences; those ORDER does not use are dead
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
    for (size_t i = ORDER; i < num_of_samples; i++) {
        Unsigned sum = static_cast<Unsigned>(buffer[i]);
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
        buffer[i] = static_cast<SampleT>(sample);
    }
}

template <typename SampleT>
void restore_fixed(SampleT* buffer, size_t num_of_samples, uint32_t order) {
    switch (order) {
        case 1:
            restore_fixed_order<1>(buffer, num_of_samples);
            break;
        case 2:
            restore_fixed_order<2>(buffer, num_of_samples);
            break;
        case 3:
            restore_fixed_order<3>(buffer, num_of_samples);
            break;
        case 4:
            restore_fixed_order<4>(buffer, num_of_samples);
            break;
        default:  // Order 0: the residuals are the samples
            break;
    }
}

template void restore_fixed<int32_t>(int32_t*, size_t, uint32_t);
template void restore_fixed<int64_t>(int64_t*, size_t, uint32_t);

void restore_lpc(int32_t* sub_frame_buffer, size_t num_of_samples, uint32_t bits_per_sample,
                 const int16_t* coefs, uint32_t order, int32_t shift) {
#ifdef MICRO_FLAC_DUMP_LPC_VECTORS
    const uint32_t max_dump = 256;
    uint32_t save_count = (static_cast<uint32_t>(num_of_samples) < max_dump)
                              ? static_cast<uint32_t>(num_of_samples)
                              : max_dump;
    int32_t input_copy[256];
    std::memcpy(input_copy, sub_frame_buffer, save_count * sizeof(int32_t));
    uint8_t is_64bit = can_use_lpc_32bit(bits_per_sample, coefs, order, shift) ? 0 : 1;
#endif

#if (FLAC_LPC_XTENSA_ENABLED == 1)
    restore_lpc_mac16(sub_frame_buffer, num_of_samples, bits_per_sample, coefs, order, shift);
#else
    // Choose between 32-bit and 64-bit LPC path based on coefficient range
    if (can_use_lpc_32bit(bits_per_sample, coefs, order, shift)) {
        restore_lpc_32bit(sub_frame_buffer, num_of_samples, coefs, order, shift);
    } else {
        restore_lpc_64bit(sub_frame_buffer, num_of_samples, coefs, order, shift);
    }
#endif

#ifdef MICRO_FLAC_DUMP_LPC_VECTORS
    dump_lpc_vector(is_64bit, order, shift, bits_per_sample, static_cast<uint32_t>(num_of_samples),
                    coefs, input_copy, sub_frame_buffer);
#endif
}

void restore_lpc(int64_t* sub_frame_buffer, size_t num_of_samples, uint32_t /*bits_per_sample*/,
                 const int16_t* coefs, uint32_t order, int32_t shift) {
    size_t restored = order;
#if (FLAC_LPC_XTENSA_ENABLED == 1)
    restored = restore_lpc_mac16_side(sub_frame_buffer, num_of_samples, coefs, order, shift);
#endif
    restore_lpc_wide(sub_frame_buffer, restored, num_of_samples, coefs, order, shift);
}

}  // namespace micro_flac
