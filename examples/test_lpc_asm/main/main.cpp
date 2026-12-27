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

// LPC Assembly Correctness Test
//
// Checks Xtensa LPC restoration, through restore_lpc() as the decoder calls it, on:
// - residuals of random and full-scale signals at every order, which must restore the signal
// - subframes of real FLAC files, against the C++ output recorded on a host
// It also calls directly the two loops that check each sample: when one ends early, restore_lpc()
// finishes the block another way, so its output cannot show an exit that comes too soon.
// A second task on the same core overwrites the MAC16 registers on every tick throughout, which
// shows if a loop's state does not survive being preempted.
//
// Also runs tests/regression/test_rice_window.cpp, for the Xtensa instructions in bit_reader.h.

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lpc.h"
#include "test_lpc_vectors.h"
#include "xtensa/lpc_xtensa.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(CONFIG_MICRO_FLAC_ENABLE_XTENSA_ASM) || (FLAC_LPC_XTENSA_ENABLED != 1)
// cppcheck-suppress preprocessorErrorDirective
#error "This tests the Xtensa LPC assembly, which this build leaves out"
#endif

// main() of tests/regression/test_rice_window.cpp, renamed by CMakeLists.txt
int test_rice_window();

static volatile uint32_t clobber_count = 0;

// Overwrites the accumulator and every MR register whenever it runs
static void clobber_mac16_task(void*) {
    while (true) {
        const uint32_t junk = 0xA5C35A3CU + clobber_count;
        __asm__ volatile("wsr %0, acclo\n\twsr %0, acchi\n\twsr %0, m0\n\twsr %0, m1\n\t"
                         "wsr %0, m2\n\twsr %0, m3\n\tisync"
                         :
                         : "r"(junk));
        clobber_count = clobber_count + 1;
        vTaskDelay(1);
    }
}

static uint32_t random_state = 0x2468ACE1U;
static uint32_t next_random() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static int64_t predict(const int32_t* window, const int16_t* coefs, uint32_t order, int32_t shift) {
    int64_t sum = 0;
    for (uint32_t j = 0; j < order; j++) {
        sum += static_cast<int64_t>(window[j]) * coefs[j];
    }
    return sum >> shift;
}

// Restores samples[order, count) as the decoder does: a slice at a time, each from the history
// before it. The slices end at random places, so any sample can be the first or last of one.
template <typename SampleT>
static void restore_in_slices(SampleT* samples, size_t count, uint32_t bits, const int16_t* coefs,
                              uint32_t order, int32_t shift) {
    alignas(4) int16_t padded[32] = {};
    const uint32_t history = micro_flac::lpc_history(order);
    int32_t sum = 0;
    for (uint32_t i = 0; i < order; i++) {
        padded[history - order + i] = coefs[i];
        sum += coefs[i];
    }
    const micro_flac::LpcFilter filter{
        padded, order, shift,
        sum,    bits,  micro_flac::lpc_has_small_sums<SampleT>(padded, history, shift, bits)};
    for (size_t done = order; done < count;) {
        const size_t left = count - done;
        const size_t length = (next_random() % 4 == 0) ? left : 1 + (next_random() % left);
        const uint32_t available = (done < history) ? static_cast<uint32_t>(done) : history;
        micro_flac::restore_lpc(samples + done, length, available, filter);
        done += length;
    }
}

// One random case: a signal `bits` bits deep and a predictor, whose residuals must restore to that
// signal. Full scale takes only the extreme samples and coefficients. Returns whether it passed.
static bool run_random_case(uint32_t order, uint32_t bits, bool full_scale) {
    constexpr uint32_t MAX_SAMPLES = 300;
    static int32_t signal[MAX_SAMPLES];
    static int32_t buffer[MAX_SAMPLES + 2];
    int16_t coefs[32] = {};
    const int32_t shift = static_cast<int32_t>(next_random() % 16);
    const uint32_t count = order + (next_random() % (MAX_SAMPLES - order));
    const int32_t coef_range = 1 << (4 + (next_random() % 11));
    const int32_t top = static_cast<int32_t>((1U << (bits - 1)) - 1);
    for (uint32_t j = 0; j < order; j++) {
        coefs[j] = static_cast<int16_t>(
            full_scale ? ((next_random() & 1) ? 16383 : -16384)
                       : static_cast<int32_t>(next_random() % (2 * coef_range)) - coef_range);
    }
    // Half the full-scale signals follow the coefficients' signs, for the largest sums there can be
    const bool aligned = full_scale && (next_random() & 1);
    for (uint32_t i = 0; i < count; i++) {
        if (full_scale) {
            const bool positive = aligned ? coefs[i % order] > 0 : (next_random() & 1);
            signal[i] = positive ? top : -top - 1;
        } else {
            signal[i] = static_cast<int32_t>((next_random() % (2U * top + 1)) - top);
            // Once in a while a sample past 16 bits, so the narrow loop can end at any point
            if (bits > 16 && bits < 20 && next_random() % 64 != 0) {
                signal[i] = static_cast<int16_t>(signal[i]);
            }
        }
    }
    constexpr int32_t GUARD = 0x5A5A1234;
    int32_t* const samples = buffer + 1;
    samples[-1] = GUARD;
    samples[count] = GUARD;
    // A residual past 32 bits wraps, and restore_lpc()'s final add wraps it back
    for (uint32_t i = 0; i < count; i++) {
        const int64_t prediction =
            (i < order) ? 0 : predict(signal + i - order, coefs, order, shift);
        samples[i] = static_cast<int32_t>(static_cast<uint32_t>(signal[i]) -
                                          static_cast<uint32_t>(prediction));
    }
    restore_in_slices(samples, count, bits, coefs, order, shift);
    return memcmp(samples, signal, count * sizeof(int32_t)) == 0 && samples[-1] == GUARD &&
           samples[count] == GUARD;
}

// A 17-bit side channel that fits in 16 bits except for one sample, at each position in turn: in
// the warm-up the narrow loop must not start, and after it that is where the loop must end
static bool run_narrow_exit_case(uint32_t order, uint32_t count, uint32_t wide_index) {
    constexpr uint32_t MAX_SAMPLES = 64;
    int32_t signal[MAX_SAMPLES];
    int32_t buffer[MAX_SAMPLES];
    int16_t coefs[32] = {};
    const int32_t shift = 6;
    for (uint32_t j = 0; j < order; j++) {
        coefs[j] = static_cast<int16_t>(static_cast<int32_t>(next_random() % 512) - 256);
    }
    for (uint32_t i = 0; i < count; i++) {
        signal[i] = static_cast<int16_t>(next_random());
    }
    signal[wide_index] = (next_random() & 1) ? 32768 : -32769;
    for (uint32_t i = 0; i < count; i++) {
        const int64_t prediction =
            (i < order) ? 0 : predict(signal + i - order, coefs, order, shift);
        buffer[i] = static_cast<int32_t>(signal[i] - prediction);
    }
    restore_in_slices(buffer, count, 17, coefs, order, shift);
    return memcmp(buffer, signal, count * sizeof(int32_t)) == 0;
}

// run_random_case() for a 33-bit side channel. Residuals must fit in 32 bits, so a sample out of
// their reach takes the largest residual instead, and any sample may be the first to need the 33rd
// bit.
static bool run_random_side_case(uint32_t order, bool full_scale, bool& needs_33_bits) {
    constexpr uint32_t MAX_SAMPLES = 300;
    static int64_t signal[MAX_SAMPLES];
    static int64_t buffer[MAX_SAMPLES + 2];
    constexpr int64_t GUARD = 0x5A5A12345A5A1234;
    constexpr int64_t TOP = INT32_MAX;
    int16_t coefs[32] = {};
    const int32_t shift = static_cast<int32_t>(next_random() % 16);
    uint32_t count = order + (next_random() % (MAX_SAMPLES - order));
    const int32_t coef_range = 1 << (4 + (next_random() % 11));
    for (uint32_t j = 0; j < order; j++) {
        coefs[j] = static_cast<int16_t>(
            full_scale ? ((next_random() & 1) ? 16383 : -16384)
                       : static_cast<int32_t>(next_random() % (2 * coef_range)) - coef_range);
    }
    // How often a sample may use the 33rd bit: never, now and then, or always
    static constexpr uint32_t WIDE_ONE_IN[] = {0, 256, 16, 1};
    const uint32_t wide_one_in = WIDE_ONE_IN[next_random() % 4];
    int64_t* const samples = buffer + 1;
    samples[-1] = GUARD;
    for (uint32_t i = 0; i < count; i++) {
        int64_t sample = static_cast<int32_t>(next_random());
        if (full_scale) {
            sample = (sample < 0) ? -TOP - 1 : TOP;
        }
        if (wide_one_in != 0 && next_random() % wide_one_in == 0) {
            sample = 2 * sample + (next_random() & 1);
        }
        int64_t prediction = 0;
        if (i >= order) {
            for (uint32_t j = 0; j < order; j++) {
                prediction += signal[i - order + j] * coefs[j];
            }
            prediction >>= shift;
        }
        int64_t residual = sample - prediction;
        if (i >= order && (residual > TOP || residual < -TOP)) {
            residual = (residual > 0) ? TOP : -TOP;
            sample = prediction + residual;
            // Past 33 bits the stream is not valid: end the case before it
            if (sample >= (static_cast<int64_t>(1) << 32) ||
                sample < -(static_cast<int64_t>(1) << 32)) {
                count = i;
                break;
            }
        }
        signal[i] = sample;
        samples[i] = residual;
        needs_33_bits = needs_33_bits || sample != static_cast<int32_t>(sample);
    }
    samples[count] = GUARD;
    restore_in_slices(samples, count, 33, coefs, order, shift);
    return memcmp(samples, signal, count * sizeof(int64_t)) == 0 && samples[-1] == GUARD &&
           samples[count] == GUARD;
}

// Whether `sample` fits in a signed type of `bits` bits
static bool fits(int64_t sample, uint32_t bits) {
    const int64_t limit = static_cast<int64_t>(1) << (bits - 1);
    return sample >= -limit && sample < limit;
}

// Calls the narrow (bits = 16) or side (bits = 32) loop directly on a short block. The loop must
// restore every sample up to the first that does not fit in `bits` bits, report exactly how many
// that is, and leave the later residuals alone. Most samples are aimed at the limit, one side or
// the other of it, and the coefficients often add up to all the loop accepts.
static bool run_direct_case(uint32_t taps, uint32_t bits) {
    constexpr uint32_t MAX_COUNT = 5;
    constexpr uint32_t SPLIT_BIT = 0x8000;
    constexpr int64_t TOP = INT32_MAX;
    const bool narrow = bits == 16;
    const int64_t limit = static_cast<int64_t>(1) << (bits - 1);
    const uint32_t shift = next_random() % 16;
    const uint32_t count = 1 + (next_random() % MAX_COUNT);

    // The narrow loop's predictions must fit in 32 bits before the shift, and the side loop's
    // absolute sum must stay below 2^(14 + shift)
    const uint32_t max_gain = narrow ? 65535 : (1U << (14 + shift)) - 1;
    uint32_t gain_left = (next_random() % 3 == 0) ? next_random() % (max_gain + 1) : max_gain;
    const uint32_t coef_signs = next_random() % 3;  // All positive, all negative, or mixed
    const uint32_t first_tap = next_random() % taps;
    alignas(4) int16_t coefs[12] = {};
    int32_t coef_sum = 0;
    for (uint32_t j = 0; j < taps; j++) {
        const bool negative = (coef_signs == 2) ? (next_random() & 1) != 0 : coef_signs == 1;
        uint32_t magnitude = narrow ? next_random() % 16384 : 16383U + (negative ? 1 : 0);
        if (next_random() % 2 == 0) {
            magnitude = max_gain / taps;
        }
        magnitude = (magnitude > 16383) ? 16383U + (negative ? 1 : 0) : magnitude;
        magnitude = (magnitude > gain_left) ? gain_left : magnitude;
        gain_left -= magnitude;
        const int32_t coef =
            negative ? -static_cast<int32_t>(magnitude) : static_cast<int32_t>(magnitude);
        coefs[(first_tap + j) % taps] = static_cast<int16_t>(coef);
        coef_sum += coef;
    }

    int64_t signal[12 + MAX_COUNT];
    int32_t buffer[12 + MAX_COUNT];
    // Halves at their extremes, lined up with the coefficients' signs, make the largest sums
    const uint32_t high_kind = next_random() % 4;
    const uint32_t low_kind = next_random() % 3;
    const bool flip = (next_random() & 1) != 0;
    for (uint32_t i = 0; i < taps; i++) {
        const bool toward_top = (coefs[i] < 0) == flip;
        if (narrow) {
            signal[i] = (high_kind == 0) ? (toward_top ? 32767 : -32768)
                                         : static_cast<int16_t>(next_random());
            buffer[i] = static_cast<int32_t>(signal[i]);
            continue;
        }
        int64_t high = static_cast<int16_t>(next_random());
        if (high_kind == 0) {
            high = toward_top ? 32767 : -32768;
        } else if (high_kind == 1) {
            high = static_cast<int32_t>(next_random() % 3) - 1;
        }
        int64_t low = next_random() % 65536;
        if (low_kind != 2) {
            low = ((low_kind == 0) ? toward_top : flip) ? 65535 : 0;
        }
        signal[i] = high * 65536 + low;
        buffer[i] = static_cast<int32_t>(static_cast<uint32_t>(signal[i]) ^ SPLIT_BIT);
    }

    uint32_t fitting = 0;  // Samples before the first that does not fit
    bool all_fit = true;
    for (uint32_t i = taps; i < taps + count; i++) {
        int64_t prediction = 0;
        for (uint32_t j = 0; j < taps; j++) {
            prediction += signal[i - taps + j] * coefs[j];
        }
        prediction >>= shift;
        int64_t sample =
            ((next_random() & 1) ? limit : -limit) + (static_cast<int32_t>(next_random() % 5) - 2);
        if (next_random() % 4 == 0) {
            sample = static_cast<int32_t>(next_random()) >> (32 - bits);
        }
        int64_t residual = sample - prediction;
        if (residual > TOP || residual < -TOP) {
            // Out of reach: take an extreme residual, or a random one
            residual = (residual > 0) ? TOP : -TOP;
            if (next_random() % 4 == 0) {
                residual = static_cast<int32_t>(next_random() | 1);
            }
            sample = prediction + residual;
        }
        signal[i] = all_fit ? sample : 0;
        buffer[i] = static_cast<int32_t>(residual);
        all_fit = all_fit && fits(sample, bits);
        fitting += all_fit ? 1 : 0;
    }

    int32_t expected[12 + MAX_COUNT];
    memcpy(expected, buffer, sizeof(expected));
    // The narrow loop also stores the sample that ends it
    const uint32_t restored = (narrow && fitting < count) ? fitting + 1 : fitting;
    for (uint32_t i = taps; i < taps + restored; i++) {
        const uint32_t sample = static_cast<uint32_t>(signal[i]);
        expected[i] = static_cast<int32_t>(narrow ? sample : sample ^ SPLIT_BIT);
    }
    const size_t returned =
        narrow ? restore_lpc_mac16_narrow_asm(buffer, count, coefs, taps, shift)
               : restore_lpc_mac16_side_asm(buffer, count, coefs, taps, shift,
                                            static_cast<uint32_t>(coef_sum) << (15 - shift));
    return returned == restored && memcmp(buffer, expected, (taps + count) * sizeof(int32_t)) == 0;
}

// Coefficients that add up to four times what the side loop accepts, on samples whose low halves
// hide the overflow from its check: restore_lpc() must not run it. Wasted bits must not change
// which predictors it takes: 24-bit audio in 32-bit stereo leaves its side channel 25 bits.
static bool run_side_gain_case() {
    const int16_t coefs[4] = {16383, 16383, 16383, 16383};
    int64_t buffer[5] = {65535, -1, -1, -1, INT32_MAX};
    restore_in_slices(buffer, 5, 33, coefs, 4, 0);
    return buffer[4] == 3221094403 &&  // 65532 * 16383 + INT32_MAX
           !micro_flac::lpc_has_small_sums<int64_t>(coefs, 4, 0, 5) &&
           micro_flac::lpc_has_small_sums<int64_t>(coefs, 4, 3, 25);
}

static void run_direct_tests(uint32_t& pass_count, uint32_t& fail_count) {
    for (uint32_t bits = 16; bits <= 32; bits += 16) {
        for (uint32_t taps = 4; taps <= 12; taps += 2) {
            constexpr uint32_t CASES = 20000;
            uint32_t failed = 0;
            for (uint32_t i = 0; i < CASES; i++) {
                failed += run_direct_case(taps, bits) ? 0 : 1;
            }
            pass_count += CASES - failed;
            fail_count += failed;
            printf("%s direct: %s loop, taps=%u, %u cases, %u failed\n", failed ? "FAIL" : "PASS",
                   (bits == 16) ? "narrow" : "side", (unsigned)taps, (unsigned)CASES,
                   (unsigned)failed);
        }
    }
}

static void run_random_tests(uint32_t& pass_count, uint32_t& fail_count) {
    for (uint32_t order = 1; order <= 32; order++) {
        uint32_t failed = 0;
        uint32_t cases = 0;
        uint32_t wide_cases = 0;
        for (uint32_t bits = 4; bits <= 32; bits++) {
            for (uint32_t i = 0; i < 40; i++) {
                const bool full_scale = i % 4 == 0;
                if (!run_random_case(order, bits, full_scale)) {
                    if (failed == 0) {
                        printf("  First failure: order=%u, bps=%u%s\n", (unsigned)order,
                               (unsigned)bits, full_scale ? ", full scale" : "");
                    }
                    failed++;
                }
                cases++;
            }
        }
        for (uint32_t count = order + 1; order <= 12 && count <= order + 20; count++) {
            for (uint32_t wide_index = 0; wide_index < count; wide_index++) {
                failed += run_narrow_exit_case(order, count, wide_index) ? 0 : 1;
                cases++;
            }
        }
        for (uint32_t i = 0; i < 1000; i++) {
            bool needs_33_bits = false;
            failed += run_random_side_case(order, i % 4 == 0, needs_33_bits) ? 0 : 1;
            wide_cases += needs_33_bits ? 1 : 0;
            cases++;
        }
        pass_count += cases - failed;
        fail_count += failed;
        printf("%s random: order=%u, %u cases (%u using the 33rd bit), %u failed\n",
               failed ? "FAIL" : "PASS", (unsigned)order, (unsigned)cases, (unsigned)wide_cases,
               (unsigned)failed);
    }
}

extern "C" void app_main(void) {
    // Delay to allow serial monitor to connect after upload
    vTaskDelay(pdMS_TO_TICKS(2000));

    printf("\n========================================\n");
    printf("   LPC Assembly Correctness Test\n");
    printf("========================================\n");
    printf("Recorded vectors: %u\n\n", (unsigned)lpc_test_vector_count);

    uint32_t pass_count = 0;
    uint32_t fail_count = 0;

    xTaskCreatePinnedToCore(clobber_mac16_task, "clobber", 2048, nullptr,
                            uxTaskPriorityGet(nullptr) + 5, nullptr, xPortGetCoreID());
    run_random_tests(pass_count, fail_count);
    run_direct_tests(pass_count, fail_count);
    const bool gain_passed = run_side_gain_case();
    (gain_passed ? pass_count : fail_count)++;
    printf("%s side loop: coefficients too large for it\n", gain_passed ? "PASS" : "FAIL");

    for (size_t i = 0; i < lpc_test_vector_count; i++) {
        const LpcTestVector& vec = lpc_test_vectors[i];

        // Allocate and copy input buffer (assembly modifies in-place)
        int32_t* buffer = static_cast<int32_t*>(malloc(vec.num_samples * sizeof(int32_t)));
        if (!buffer) {
            printf("FAIL [%u]: malloc failed\n", (unsigned)i);
            fail_count++;
            continue;
        }
        memcpy(buffer, vec.input_buffer, vec.num_samples * sizeof(int32_t));

        restore_in_slices(buffer, vec.num_samples, vec.bits_per_sample, vec.coefficients, vec.order,
                          vec.shift);

        // Compare output to expected
        bool match = true;
        uint32_t first_mismatch = 0;
        for (uint32_t j = 0; j < vec.num_samples; j++) {
            if (buffer[j] != vec.expected_output[j]) {
                match = false;
                first_mismatch = j;
                break;
            }
        }

        if (match) {
            pass_count++;
            printf("PASS [%u]: order=%u, shift=%d, bps=%u, samples=%u\n", (unsigned)i,
                   (unsigned)vec.order, (int)vec.shift, (unsigned)vec.bits_per_sample,
                   (unsigned)vec.num_samples);
        } else {
            fail_count++;
            printf("FAIL [%u]: order=%u, shift=%d, bps=%u\n", (unsigned)i, (unsigned)vec.order,
                   (int)vec.shift, (unsigned)vec.bits_per_sample);
            printf("  First mismatch at sample %u: got %ld, expected %ld\n",
                   (unsigned)first_mismatch, (long)buffer[first_mismatch],
                   (long)vec.expected_output[first_mismatch]);
        }

        free(buffer);
    }

    printf("\nWindowed Rice loop:\n");
    (test_rice_window() == 0 ? pass_count : fail_count)++;

    printf("\n========================================\n");
    printf("Results: %u passed, %u failed\n", (unsigned)pass_count, (unsigned)fail_count);
    printf("MAC16 registers overwritten %u times\n", (unsigned)clobber_count);
    printf("========================================\n");

    // One is the task's first run, before the tests start
    if (fail_count == 0 && clobber_count > 1) {
        printf("\nALL TESTS PASSED\n");
    } else {
        printf("\nSOME TESTS FAILED\n");
    }

    // Repeat summary periodically so it's visible if monitor connects late
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        printf("\nResults: %u passed, %u failed\n", (unsigned)pass_count, (unsigned)fail_count);
    }
}
