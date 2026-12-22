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
    micro_flac::restore_lpc(samples, count, bits, coefs, order, shift);
    return memcmp(samples, signal, count * sizeof(int32_t)) == 0 && samples[-1] == GUARD &&
           samples[count] == GUARD;
}

static void run_random_tests(uint32_t& pass_count, uint32_t& fail_count) {
    for (uint32_t order = 1; order <= 32; order++) {
        uint32_t failed = 0;
        uint32_t cases = 0;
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
        pass_count += cases - failed;
        fail_count += failed;
        printf("%s random: order=%u, %u cases, %u failed\n", failed ? "FAIL" : "PASS",
               (unsigned)order, (unsigned)cases, (unsigned)failed);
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

    run_random_tests(pass_count, fail_count);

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

        micro_flac::restore_lpc(buffer, vec.num_samples, vec.bits_per_sample, vec.coefficients,
                                vec.order, vec.shift);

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
            printf("PASS [%u]: order=%u, shift=%d, bps=%u, samples=%u, %s\n", (unsigned)i,
                   (unsigned)vec.order, (int)vec.shift, (unsigned)vec.bits_per_sample,
                   (unsigned)vec.num_samples, vec.is_64bit ? "64-bit" : "32-bit");
        } else {
            fail_count++;
            printf("FAIL [%u]: order=%u, shift=%d, bps=%u, %s\n", (unsigned)i, (unsigned)vec.order,
                   (int)vec.shift, (unsigned)vec.bits_per_sample,
                   vec.is_64bit ? "64-bit" : "32-bit");
            printf("  First mismatch at sample %u: got %ld, expected %ld\n",
                   (unsigned)first_mismatch, (long)buffer[first_mismatch],
                   (long)vec.expected_output[first_mismatch]);
        }

        free(buffer);
    }

    printf("\nWindowed Rice loop:\n");
    const bool rice_window_passed = test_rice_window() == 0;

    printf("\n========================================\n");
    printf("Results: %u passed, %u failed\n", (unsigned)pass_count, (unsigned)fail_count);
    printf("========================================\n");

    if (fail_count == 0 && rice_window_passed) {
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
