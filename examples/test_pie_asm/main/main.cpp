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

// PIE Assembly Correctness Test (ESP32-S3 or ESP32-P4)
//
// The encoder's PIE kernels must produce exactly the bytes the code they
// replace does. This test:
//   1. runs each kernel against a C++ reference on random data, at every
//      length from one vector up, and reports its cycles per sample;
//   2. encodes a matrix of formats, block sizes and options twice, with the
//      kernels off and on (MICRO_FLAC_PIE_TEST_SWITCH), and compares the
//      output byte for byte.
// Meanwhile a second task on the same core preempts it every tick and changes
// every PIE register, so a kernel that depends on state FreeRTOS does not
// carry across a context switch fails here.

#include "bit_writer.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "micro_flac/flac_encoder.h"
#include "micro_flac/pcm_format.h"
#include "riscv/pie_kernels.h"
#include "xtensa/pie_kernels_xtensa.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace micro_flac;

// The library's own switches are private to it, so the Kconfig options are checked here too
#if (FLAC_PIE_ENABLED == 1) && (defined(CONFIG_MICRO_FLAC_ENABLE_RISCV_PIE_ASM) || \
                                defined(CONFIG_MICRO_FLAC_ENABLE_XTENSA_PIE_ASM))

// The switch the kernel headers read in this build
extern "C" {
bool micro_flac_pie_off = false;
bool micro_flac_pie_lane_full = false;
void test_pie_clobber(const uint8_t* bytes, uint32_t value);  // pie_clobber.S
}

namespace {

uint32_t g_pass = 0;
uint32_t g_fail = 0;

void check(bool ok, const char* what, uint32_t detail) {
    if (ok) {
        g_pass++;
    } else {
        g_fail++;
        printf("FAIL: %s (%lu)\n", what, (unsigned long)detail);
    }
}

uint32_t g_rng = 0x2468ACE1U;
uint32_t next_random() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

// A random sample of `bits` bits, sign-extended
int32_t random_sample(uint32_t bits) {
    return static_cast<int32_t>(next_random()) >> (32 - bits);
}

// ============================================================================
// Kernels against their references
// ============================================================================

constexpr uint32_t MAX_VECTORS = 70;
constexpr uint32_t MAX_SAMPLES = MAX_VECTORS * PIE_VECTOR_SAMPLES;

alignas(16) int32_t g_a[MAX_SAMPLES + 16];
alignas(16) int32_t g_b[MAX_SAMPLES + 16];
alignas(16) int32_t g_out[MAX_SAMPLES + 16];
int32_t g_ref_a[MAX_SAMPLES + 16];
int32_t g_ref_b[MAX_SAMPLES + 16];

uint32_t abs_u32(int32_t v) {
    return (v < 0) ? (0U - static_cast<uint32_t>(v)) : static_cast<uint32_t>(v);
}

void test_fixed_predictor_kernels() {
    // Sentinels past the end catch a kernel that stores too far
    constexpr int32_t SENTINEL = 0x5A5A5A5A;
    for (uint32_t bits = 8; bits <= 28; bits += 4) {
        for (uint32_t vectors = 1; vectors <= MAX_VECTORS; vectors++) {
            // The scan sums one magnitude per vector in each lane, and a
            // fourth difference of `bits`-bit samples is below 2^(bits + 3)
            if (vectors > (1U << (FLAC_PIE_LANE_BITS - 3 - bits))) {
                break;
            }
            const uint32_t n = vectors * PIE_VECTOR_SAMPLES;
            for (uint32_t i = 0; i < n; i++) {
                g_a[i] = random_sample(bits);
                g_b[i] = random_sample(bits);
            }
            int32_t prev0[4];
            for (int32_t& p : prev0) {
                p = random_sample(bits);
            }

            // The reference cascade: level o's value for each sample, in g_ref[o]
            static int32_t ref[5][MAX_SAMPLES];
            uint64_t ref_sums[5] = {1, 2, 3, 4, 5};
            int32_t ref_prev[4];
            memcpy(ref_prev, prev0, sizeof(ref_prev));
            for (uint32_t i = 0; i < n; i++) {
                int32_t e = g_a[i];
                for (uint32_t o = 0; o < 5; o++) {
                    ref[o][i] = e;
                    ref_sums[o] += abs_u32(e);
                    if (o < 4) {
                        const int32_t next = e - ref_prev[o];
                        ref_prev[o] = e;
                        e = next;
                    }
                }
            }

            // scan, starting from lanes that are not empty
            alignas(16) uint32_t lanes[6][4];
            for (uint32_t o = 0; o < 6; o++) {
                for (uint32_t lane = 0; lane < 4; lane++) {
                    lanes[o][lane] = (o * 4) + lane;
                }
            }
            int32_t prev[4];
            memcpy(prev, prev0, sizeof(prev));
            g_out[n] = SENTINEL;
            micro_flac_pie_scan(g_a, g_out, vectors, prev, &lanes[0][0]);
            bool scan_ok = memcmp(prev, ref_prev, sizeof(prev)) == 0 && g_out[n] == SENTINEL;
            for (uint32_t o = 0; o < 5; o++) {
                // ref_sums started at o + 1; these lanes at 16 * o + 6 in all
                const uint64_t total =
                    static_cast<uint64_t>(lanes[o][0]) + lanes[o][1] + lanes[o][2] + lanes[o][3];
                scan_ok = scan_ok && total - ((16 * o) + 6) == ref_sums[o] - (o + 1);
            }
            // The OR lanes started at 20 to 23, which only touch the low five bits
            uint32_t sample_bits = 0;
            for (uint32_t i = 0; i < n; i++) {
                sample_bits |= static_cast<uint32_t>(g_a[i]);
            }
            scan_ok = scan_ok && (lanes[5][0] | lanes[5][1] | lanes[5][2] | lanes[5][3]) ==
                                     (sample_bits | 23U);
            check(scan_ok, "scan", (bits * 1000) + vectors);

            // cascade, every order
            for (uint32_t order = 1; order <= 4; order++) {
                memcpy(g_out, g_a, n * sizeof(int32_t));
                memcpy(prev, prev0, sizeof(prev));
                micro_flac_pie_cascade(g_out, vectors, prev, order);
                check(memcmp(g_out, ref[order], n * sizeof(int32_t)) == 0 &&
                          memcmp(prev, ref_prev, order * sizeof(int32_t)) == 0 &&
                          memcmp(prev + order, prev0 + order, (4 - order) * sizeof(int32_t)) == 0 &&
                          g_out[n] == SENTINEL,
                      "cascade", (order * 1000) + vectors);
            }

            // mid_side
            for (uint32_t i = 0; i < n; i++) {
                g_ref_a[i] = (g_a[i] + g_b[i]) >> 1;
                g_ref_b[i] = g_a[i] - g_b[i];
            }
            memcpy(g_out, g_a, n * sizeof(int32_t));
            g_b[n] = SENTINEL;
            micro_flac_pie_mid_side(g_out, g_b, vectors);
            check(g_out[n] == SENTINEL && g_b[n] == SENTINEL &&
                      memcmp(g_out, g_ref_a, n * sizeof(int32_t)) == 0 &&
                      memcmp(g_b, g_ref_b, n * sizeof(int32_t)) == 0,
                  "mid_side", vectors);
        }
    }
}

// The scan's lanes at their limit: full-scale 25-bit samples (a side channel's)
// alternating in sign, whose fourth differences sum to just under 2^32 in a lane,
// or 2^31 where that is what it holds
void test_scan_lane_limit() {
    constexpr uint32_t VECTORS = 1U << (FLAC_PIE_LANE_BITS - 28);
    constexpr int32_t PEAK = (1 << 24) - 1;
    for (uint32_t i = 0; i < VECTORS * PIE_VECTOR_SAMPLES; i++) {
        g_a[i] = ((i % 2) == 0) ? PEAK : -PEAK;
    }
    int32_t prev[4];
    for (uint32_t o = 0; o < 4; o++) {
        prev[o] = -PEAK * (1 << o);
    }
    alignas(16) uint32_t lanes[6][4] = {};
    micro_flac_pie_scan(g_a, g_out, VECTORS, prev, &lanes[0][0]);
    for (uint32_t o = 0; o < 5; o++) {
        for (uint32_t lane = 0; lane < 4; lane++) {
            check(lanes[o][lane] == (static_cast<uint32_t>(PEAK) << o) * VECTORS, "scan lane limit",
                  (o * 1000) + lane);
        }
    }
}

#if (FLAC_PIE_UNPACK == 1)

// Packed input for the unpacking kernels: up to 37 frames of 8 channels
alignas(16) int16_t g_pcm[512];

void test_channel_unpack_kernel() {
    for (uint32_t stride = 2; stride <= 16; stride += 2) {
        for (uint32_t n = 1; n <= 37; n++) {
            for (uint32_t shift = 0; shift < 8; shift += 3) {
                for (uint32_t i = 0; i < n * (stride / 2); i++) {
                    g_pcm[i] = static_cast<int16_t>(random_sample(16));
                }
                constexpr int32_t SENTINEL = 0x5A5A5A5A;
                g_out[n + 1] = SENTINEL;
                // An unaligned destination, as a chunk may be
                micro_flac_pie_unpack_16bit_channel(
                    g_out + 1, reinterpret_cast<const uint8_t*>(g_pcm), n, stride, shift);
                bool ok = g_out[n + 1] == SENTINEL;
                for (uint32_t i = 0; i < n; i++) {
                    ok = ok && g_out[i + 1] == (g_pcm[i * (stride / 2)] >> shift);
                }
                check(ok, "unpack_16bit_channel", (stride * 1000) + n);
            }
        }
    }
}

void test_channel_unpack_24bit_kernel() {
    static uint8_t pcm[40 * 27 + 8];
    for (uint32_t stride = 3; stride <= 24; stride += 3) {
        for (uint32_t offset = 0; offset < 2; offset++) {
            for (uint32_t n = 1; n <= 37; n += 3) {
                for (uint32_t shift = 0; shift < 9; shift += 4) {
                    for (uint8_t& b : pcm) {
                        b = static_cast<uint8_t>(next_random());
                    }
                    constexpr int32_t SENTINEL = 0x5A5A5A5A;
                    g_out[n + 1] = SENTINEL;
                    micro_flac_pie_unpack_24bit_channel(g_out + 1, pcm + offset, n, stride, shift);
                    bool ok = g_out[n + 1] == SENTINEL;
                    for (uint32_t i = 0; i < n; i++) {
                        const uint8_t* s = pcm + offset + (i * stride);
                        const int32_t v =
                            static_cast<int32_t>((static_cast<uint32_t>(s[0]) << 8) |
                                                 (static_cast<uint32_t>(s[1]) << 16) |
                                                 (static_cast<uint32_t>(s[2]) << 24)) >>
                            8;
                        ok = ok && g_out[i + 1] == (v >> shift);
                    }
                    check(ok, "unpack_24bit_channel", (stride * 1000) + (offset * 100) + n);
                }
            }
        }
    }
}

#endif  // FLAC_PIE_UNPACK

#if (FLAC_PIE_RICE_ENABLED == 1)

// write_rice_block() through the assembly loop against its C++ loop, on
// residuals whose magnitudes range from far below 2^k to far above, so codes
// of every length occur, including ones longer than a word
void test_rice_writer() {
    constexpr uint32_t COUNT = 300;
    alignas(16) static int32_t residuals[COUNT + 4];  // Runs start up to two in
    static uint8_t out_ref[COUNT * 40];
    static uint8_t out_asm[COUNT * 40];
    for (uint32_t k = 0; k <= 30; k++) {
        for (uint32_t spread = 0; spread < 7; spread++) {
            // Mostly near 2^k, with `spread` more bits now and then
            for (uint32_t i = 0; i < COUNT + 4; i++) {
                uint32_t bits = k + 1 + (next_random() % 3);
                if ((next_random() % 16) == 0) {
                    bits += spread;
                }
                bits = (bits > 31) ? 31 : bits;
                residuals[i] = random_sample(bits + 1);
            }
            static const uint32_t COUNTS[] = {1, 2, 3, 7, 64, COUNT};
            for (uint32_t count : COUNTS) {
                for (uint32_t lead = 0; lead < 8; lead += 3) {
                    size_t size[2];
                    for (uint32_t pass = 0; pass < 2; pass++) {
                        uint8_t* const out = (pass == 0) ? out_ref : out_asm;
                        memset(out, 0xEE, COUNT * 40);
                        BitWriterLocal bw{};
                        writer_init(bw, out, COUNT * 40);
                        // Start mid-word and mid-byte, behind a few bytes as a
                        // frame's header would be
                        write_uint(bw, 0x12345678, 32);
                        write_uint(bw, 0x9ABCDEF, static_cast<uint8_t>(lead * 5));
                        write_uint(bw, 0x55, static_cast<uint8_t>(lead + (k % 8)));
                        micro_flac_pie_off = (pass == 0);
                        write_rice_block(bw, residuals + (lead / 3), count,
                                         static_cast<uint8_t>(k));
                        micro_flac_pie_off = false;
                        write_uint(bw, 0x2A, 7);
                        size[pass] = writer_flush(bw, out);
                    }
                    check(size[0] != 0 && size[0] == size[1] &&
                              memcmp(out_ref, out_asm, COUNT * 40) == 0,
                          "write_rice", (k * 1000) + (spread * 100) + lead);
                }
            }
        }
    }
}

#endif  // FLAC_PIE_RICE_ENABLED

// The LPC kernels' 16-bit input: two blocks of history, up to 16 blocks, and
// the block past the end that the kernels load
constexpr uint32_t LPC_BLOCKS = 16;
alignas(16) int16_t g_x16[16 + (LPC_BLOCKS * 8) + 8];
alignas(16) int32_t g_residuals[LPC_BLOCKS * 8 + 4];

void test_lpc_kernels() {
    int16_t* const x = g_x16 + 16;
    for (uint32_t round = 0; round < 40; round++) {
        const uint32_t bits = 4 + (round % 13);  // 4 to 16
        for (uint32_t i = 0; i < 16 + (LPC_BLOCKS * 8) + 8; i++) {
            g_x16[i] = static_cast<int16_t>(random_sample(bits));
        }
        for (uint32_t blocks = 1; blocks <= LPC_BLOCKS; blocks += (round % 3) + 1) {
            const uint32_t n = blocks * 8;

            // correlate, every lag
            for (uint32_t lag = 0; lag <= 15; lag++) {
                int64_t ref = 0;
                for (uint32_t i = 0; i < n; i++) {
                    ref += static_cast<int64_t>(x[i]) *
                           x[static_cast<int32_t>(i) - static_cast<int32_t>(lag)];
                }
                check(micro_flac_pie_correlate(x, blocks, lag) == ref, "correlate",
                      (lag * 1000) + blocks);
            }

            // Residuals, every order, with coefficients sized so residuals stay
            // small on some rounds and saturate on others
            for (uint32_t order = 1; order <= 12; order++) {
                const uint32_t shift = (round + order) % 16;
                const uint32_t terms = (order <= 4) ? 4 : ((order <= 8) ? 8 : 12);
                alignas(16) int16_t coefs[16] = {};
                int32_t c32[12] = {};
                const uint32_t coef_bits = 2 + ((round * 7 + order) % 14);  // 2 to 15
                for (uint32_t j = 0; j < order; j++) {
                    c32[j] = random_sample(coef_bits);
                    coefs[j] = static_cast<int16_t>(c32[j]);
                }
                coefs[12] = -1;
                coefs[15] = static_cast<int16_t>(-(1 << shift));
                uint32_t ref_sum = 0;
                uint32_t ref_largest = 0;
                static int32_t ref_residuals[LPC_BLOCKS * 8];
                for (uint32_t i = 0; i < n; i++) {
                    int64_t prediction = 0;
                    for (uint32_t j = 0; j < order; j++) {
                        prediction += static_cast<int64_t>(c32[j]) *
                                      x[static_cast<int32_t>(i) - 1 - static_cast<int32_t>(j)];
                    }
                    const int64_t r = x[i] - (prediction >> shift);
                    ref_residuals[i] = static_cast<int32_t>(r);
                    const uint64_t magnitude = static_cast<uint64_t>((r < 0) ? -r : r);
                    const uint32_t clamped =
                        (magnitude > 32767) ? 32767 : static_cast<uint32_t>(magnitude);
                    ref_sum += clamped;
                    ref_largest = (clamped > ref_largest) ? clamped : ref_largest;
                }
                // A saturated run's sum and residuals are not used; its largest must say so
                uint32_t largest = 0;
                const uint32_t sum =
                    micro_flac_pie_lpc_residual_sum(x, blocks, coefs, shift, terms, &largest);
                const bool saturated = ref_largest >= 32767;
                check((saturated ? largest >= 32767 : largest == ref_largest) &&
                          (saturated || sum == ref_sum),
                      "lpc_residual_sum", (order * 1000) + blocks);
                constexpr int32_t SENTINEL = 0x5A5A5A5A;
                g_residuals[n] = SENTINEL;
                const uint32_t largest2 =
                    micro_flac_pie_lpc_residuals(x, blocks, coefs, shift, terms, g_residuals);
                check(
                    (saturated ? largest2 >= 32767 : largest2 == ref_largest) &&
                        g_residuals[n] == SENTINEL &&
                        (saturated || memcmp(g_residuals, ref_residuals, n * sizeof(int32_t)) == 0),
                    "lpc_residuals", (order * 1000) + blocks);
            }
        }
    }

    // window, against its formula
    for (uint32_t round = 0; round < 60; round++) {
        alignas(16) static int16_t weights[LPC_BLOCKS * 8];
        const uint32_t blocks = 1 + (round % LPC_BLOCKS);
        for (uint32_t i = 0; i < blocks * 8; i++) {
            g_a[i] = random_sample(16);
            // Every weight, with the ends and zero (the flat run) well represented
            const uint32_t pick = next_random() % 8;
            weights[i] =
                (pick == 0)
                    ? 0
                    : ((pick == 1) ? -32768 : static_cast<int16_t>(-(next_random() % 32769)));
        }
        if (round == 0) {
            g_a[0] = -32768;
            weights[0] = 0;
            g_a[1] = -32768;
            weights[1] = -1;
            g_a[2] = 32767;
            weights[2] = 0;
            g_a[3] = -32768;  // The product alone shifts down to 32768
            weights[3] = -32768;
            g_a[4] = 32767;
            weights[4] = -32768;
        }
        g_x16[blocks * 8] = 0x5A5A;
        micro_flac_pie_window(g_x16, g_a, weights, blocks);
        bool ok = g_x16[blocks * 8] == 0x5A5A;
        for (uint32_t i = 0; i < blocks * 8; i++) {
            int32_t v = ((g_a[i] * weights[i] + 16384) >> 15) + g_a[i];
            v = (v < -32767) ? -32767 : v;
            ok = ok && g_x16[i] == v;
        }
        check(ok, "window", blocks);
    }

    // narrow, at every alignment of both ends
    for (uint32_t n = 1; n <= 45; n++) {
        for (uint32_t offset = 0; offset < 4; offset++) {
            for (uint32_t i = 0; i < n; i++) {
                g_a[offset + i] = random_sample(16);
            }
            g_x16[offset + n] = 0x5A5A;
            micro_flac_pie_narrow(g_x16 + offset, g_a + offset, n);
            bool ok = g_x16[offset + n] == 0x5A5A;
            for (uint32_t i = 0; i < n; i++) {
                ok = ok && g_x16[offset + i] == g_a[offset + i];
            }
            check(ok, "narrow", (offset * 1000) + n);
        }
    }
}

// Cycles per sample of a kernel
template <typename Body>
void time_kernel(const char* name, uint32_t samples, Body body) {
    constexpr uint32_t REPEATS = 200;
    body();
    const uint32_t start = esp_cpu_get_cycle_count();
    for (uint32_t r = 0; r < REPEATS; r++) {
        body();
    }
    const uint32_t cycles = esp_cpu_get_cycle_count() - start;
    printf("  %-24s %6.2f cycles/sample\n", name, (double)cycles / (REPEATS * (double)samples));
}

void time_kernels() {
    for (uint32_t i = 0; i < 256; i++) {
        g_a[i] = random_sample(16);
        g_b[i] = random_sample(16);
    }
    static int32_t prev[4] = {0, 0, 0, 0};
    alignas(16) static uint32_t lanes[6][4];
    printf("\nKernel timing:\n");
    time_kernel("scan (5 orders)", 256, [] {
        memset(lanes, 0, sizeof(lanes));
        micro_flac_pie_scan(g_a, g_out, 64, prev, &lanes[0][0]);
    });
    time_kernel("cascade order 1", 256, [] { micro_flac_pie_cascade(g_out, 64, prev, 1); });
    time_kernel("cascade order 2", 256, [] { micro_flac_pie_cascade(g_out, 64, prev, 2); });
    time_kernel("cascade order 4", 256, [] { micro_flac_pie_cascade(g_out, 64, prev, 4); });
    time_kernel("mid_side", 512, [] { micro_flac_pie_mid_side(g_out, g_b, 64); });
#if (FLAC_PIE_UNPACK == 1)
    time_kernel("unpack_16bit_channel", 256, [] {
        micro_flac_pie_unpack_16bit_channel(g_out, reinterpret_cast<const uint8_t*>(g_pcm), 256, 4,
                                            0);
    });
#endif
#if (FLAC_PIE_RICE_ENABLED == 1)
    {
        static int32_t residuals[256];
        static uint8_t out[2048];
        for (int32_t& r : residuals) {
            r = random_sample(8);
        }
        for (uint32_t off = 0; off < 2; off++) {
            micro_flac_pie_off = (off == 1);
            time_kernel(off ? "write_rice (C++ loop)" : "write_rice", 256, [] {
                BitWriterLocal bw{};
                writer_init(bw, out, sizeof(out));
                write_rice_block(bw, residuals, 256, 5);
            });
        }
        micro_flac_pie_off = false;
    }
#endif
    {
        for (int16_t& v : g_x16) {
            v = static_cast<int16_t>(random_sample(12));
        }
        alignas(16) static int16_t coefs[16] = {900, -700, 500, -300, 200, -100, 50, -25,
                                                12,  -6,   3,   -1,   -1,  0,    0,  -1024};
        static uint32_t largest = 0;
        time_kernel("narrow", 128, [] { micro_flac_pie_narrow(g_x16 + 16, g_a, 128); });
        time_kernel("correlate (per lag)", 128,
                    [] { micro_flac_pie_correlate(g_x16 + 16, 16, 3); });
        time_kernel("lpc_residual_sum 4", 128, [] {
            micro_flac_pie_lpc_residual_sum(g_x16 + 16, 16, coefs, 10, 4, &largest);
        });
        time_kernel("lpc_residual_sum 8", 128, [] {
            micro_flac_pie_lpc_residual_sum(g_x16 + 16, 16, coefs, 10, 8, &largest);
        });
        time_kernel("lpc_residual_sum 12", 128, [] {
            micro_flac_pie_lpc_residual_sum(g_x16 + 16, 16, coefs, 10, 12, &largest);
        });
        time_kernel("lpc_residuals 8", 128, [] {
            micro_flac_pie_lpc_residuals(g_x16 + 16, 16, coefs, 10, 8, g_residuals);
        });
    }
}

// ============================================================================
// Whole encodes, with the kernels off and on
// ============================================================================

constexpr uint32_t SIGNAL_FRAMES = 9000;

// Fill `pcm` with SIGNAL_FRAMES frames of packed PCM: per channel, a
// triangle wave of its own period and amplitude plus noise, so the
// predictors and the stereo candidates all have something to find. `kind`
// varies it: 1 leaves two low bits zero (wasted bits), 2 makes channel 0
// constant, 3 is full-scale noise, 4 alternates between the extremes, opposite
// ways in neighboring channels, for the largest differences there are.
void make_signal(uint8_t* pcm, uint32_t channels, uint32_t bps, uint32_t kind) {
    const uint32_t bytes = (bps + 7) / 8;
    const uint32_t pad = (bytes * 8) - bps;  // Odd depths are left-justified
    const int32_t full = static_cast<int32_t>((1U << (bps - 1)) - 1);
    for (uint32_t f = 0; f < SIGNAL_FRAMES; f++) {
        for (uint32_t ch = 0; ch < channels; ch++) {
            const uint32_t period = 37 + (ch * 29);
            const uint32_t phase = f % (2 * period);
            const int32_t tri =
                static_cast<int32_t>((phase < period) ? phase : (2 * period - phase));
            // Amplitude from a quarter to full scale across the channels
            const int32_t amp = full / static_cast<int32_t>(4 - (ch % 4));
            const int32_t wave =
                ((2 * tri - static_cast<int32_t>(period)) * (amp / static_cast<int32_t>(period)));
            const uint32_t noise_bits = (bps > 6) ? (bps - 6) : 1;
            // The noise can take a full-scale peak past 32 bits
            const int64_t noisy = static_cast<int64_t>(wave) + random_sample(noise_bits);
            int32_t v = (noisy > full)        ? full
                        : (noisy < -full - 1) ? (-full - 1)
                                              : static_cast<int32_t>(noisy);
            if (kind == 1) {
                v &= ~3;
            } else if (kind == 2 && ch == 0) {
                v = full / 3;
            } else if (kind == 3) {
                v = random_sample(bps);
            } else if (kind == 4) {
                v = (((f + ch) & 1) != 0) ? full : (-full - 1);
            }
            const uint32_t u = static_cast<uint32_t>(v) << pad;
            uint8_t* dst = pcm + ((static_cast<size_t>(f) * channels + ch) * bytes);
            for (uint32_t b = 0; b < bytes; b++) {
                dst[b] = static_cast<uint8_t>(u >> (8 * b));
            }
        }
    }
}

// Encode the signal, returning the FNV-1a hash of every byte written and the
// byte count, or 0 bytes on an encoder error
uint32_t encode_hash(const uint8_t* pcm, const PcmFormat& format, const FLACEncoderOptions& options,
                     uint8_t* out, size_t out_capacity, size_t& total_bytes) {
    static FLACEncoder encoder(format, options);
    encoder.reset(format, options);
    uint32_t hash = 2166136261U;
    total_bytes = 0;
    size_t written = 0;
    auto add = [&](size_t count) {
        for (size_t i = 0; i < count; i++) {
            hash = (hash ^ out[i]) * 16777619U;
        }
        total_bytes += count;
    };
    if (encoder.write_header(out, out_capacity, written) != FLAC_ENCODER_SUCCESS) {
        total_bytes = 0;
        return 0;
    }
    add(written);
    size_t remaining = static_cast<size_t>(SIGNAL_FRAMES) * format.bytes_per_frame();
    const size_t block_bytes = encoder.get_input_block_bytes();
    while (remaining >= block_bytes) {
        size_t consumed = 0;
        if (encoder.encode(pcm, remaining, out, out_capacity, consumed, written) !=
            FLAC_ENCODER_SUCCESS) {
            total_bytes = 0;
            return 0;
        }
        add(written);
        pcm += consumed;
        remaining -= consumed;
    }
    // The remainder, as a shorter last frame
    if (encoder.finish(pcm, remaining, out, out_capacity, written) != FLAC_ENCODER_SUCCESS) {
        total_bytes = 0;
        return 0;
    }
    add(written);
    return hash;
}

// Stack an encode uses, measured by painting the stack below the caller and
// finding how far down the paint was disturbed. Both helpers must be called
// from the same function, so their buffers cover the same addresses.
constexpr size_t STACK_PROBE_BYTES = 16000;

__attribute__((noinline)) void paint_stack() {
    volatile uint8_t paint[STACK_PROBE_BYTES];
    for (size_t i = 0; i < STACK_PROBE_BYTES; i++) {
        paint[i] = 0xA5;
    }
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wuninitialized"  // Reading what the stack holds is the point
__attribute__((noinline)) size_t painted_stack_used() {
    volatile uint8_t paint[STACK_PROBE_BYTES];
    size_t untouched = 0;
    while (untouched < STACK_PROBE_BYTES && paint[untouched] == 0xA5) {
        untouched++;
    }
    return STACK_PROBE_BYTES - untouched;
}
#pragma GCC diagnostic pop

void test_encodes() {
    static const uint32_t CHANNELS[] = {1, 2, 3, 6, 8};
    static const uint32_t DEPTHS[] = {8, 12, 16, 20, 24, 32};
    static const uint32_t BLOCKS[] = {16, 17, 191, 256, 1027, 4096};
    struct Options {
        const char* name;
        bool lpc;
        uint8_t lpc_order;
        bool search;
        uint8_t partition_order;
        uint8_t windows;
    };
    static const Options OPTIONS[] = {
        {"fixed", false, 0, false, 0, 1},
        {"fixed r4", false, 0, false, 4, 1},
        {"lpc8", true, 8, false, 0, 1},
        {"lpc12 r6", true, 12, false, 6, 1},
        {"lpc8 search", true, 8, true, 0, 1},
        {"lpc8 windows", true, 8, false, 0, 3},
        {"lpc8 search windows", true, 8, true, 4, 3},
    };

    const size_t pcm_capacity = static_cast<size_t>(SIGNAL_FRAMES) * 8 * 4;
    uint8_t* pcm = static_cast<uint8_t*>(heap_caps_malloc(pcm_capacity, MALLOC_CAP_8BIT));
    const size_t out_capacity = 4096 * 8 * 5 + 1024;
    uint8_t* out = static_cast<uint8_t*>(heap_caps_malloc(out_capacity, MALLOC_CAP_8BIT));
    if (pcm == nullptr || out == nullptr) {
        printf("FAIL: no memory for the encode test\n");
        g_fail++;
        return;
    }

    uint32_t cases = 0;
    uint32_t variant = 0;
    constexpr size_t NUM_OPTIONS = sizeof(OPTIONS) / sizeof(OPTIONS[0]);
    size_t stack_off[NUM_OPTIONS] = {};
    size_t stack_on[NUM_OPTIONS] = {};
    for (uint32_t channels : CHANNELS) {
        for (uint32_t bps : DEPTHS) {
            for (uint32_t kind = 0; kind < 5; kind++) {
                make_signal(pcm, channels, bps, kind);
                for (uint32_t block : BLOCKS) {
                    // Every option set on the plain signal, and one each, in turn, on its
                    // variants. The last, the stereo search, is for two channels only.
                    const size_t num_options = (channels == 2) ? NUM_OPTIONS : NUM_OPTIONS - 1;
                    const size_t turn = (kind != 0) ? variant++ % num_options : 0;
                    for (size_t option_index = 0; option_index < num_options; option_index++) {
                        if (kind != 0 && option_index != turn) {
                            continue;
                        }
                        const Options& o = OPTIONS[option_index];
                        const PcmFormat format(48000, channels, bps);
                        FLACEncoderOptions options;
                        options.block_size = block;
                        options.lpc = o.lpc;
                        if (o.lpc) {
                            options.max_lpc_order = o.lpc_order;
                        }
                        options.lpc_stereo_search = o.search;
                        options.max_rice_partition_order = o.partition_order;
                        options.lpc_window_subdivisions = o.windows;

                        size_t bytes_off = 0;
                        size_t bytes_on = 0;
                        micro_flac_pie_off = true;
                        paint_stack();
                        const uint32_t hash_off =
                            encode_hash(pcm, format, options, out, out_capacity, bytes_off);
                        size_t used = painted_stack_used();
                        stack_off[option_index] =
                            (used > stack_off[option_index]) ? used : stack_off[option_index];
                        micro_flac_pie_off = false;
                        micro_flac_pie_lane_full = false;
                        paint_stack();
                        const uint32_t hash_on =
                            encode_hash(pcm, format, options, out, out_capacity, bytes_on);
                        used = painted_stack_used();
                        stack_on[option_index] =
                            (used > stack_on[option_index]) ? used : stack_on[option_index];
                        cases++;
                        const bool ok =
                            bytes_off != 0 && bytes_off == bytes_on && hash_off == hash_on;
                        if (!ok) {
                            printf(
                                "FAIL: encode %luch %lu-bit block %lu %s kind %lu: off %zu bytes "
                                "%08lx, on %zu bytes %08lx\n",
                                (unsigned long)channels, (unsigned long)bps, (unsigned long)block,
                                o.name, (unsigned long)kind, bytes_off, (unsigned long)hash_off,
                                bytes_on, (unsigned long)hash_on);
                            g_fail++;
                        } else if (micro_flac_pie_lane_full) {
                            printf("FAIL: encode %luch %lu-bit block %lu %s kind %lu: a lane of "
                                   "the scan's sums is full\n",
                                   (unsigned long)channels, (unsigned long)bps,
                                   (unsigned long)block, o.name, (unsigned long)kind);
                            g_fail++;
                        } else {
                            g_pass++;
                        }
                    }
                }
            }
        }
        printf("  %lu channel(s) done, %lu encodes compared so far\n", (unsigned long)channels,
               (unsigned long)cases);
    }
    heap_caps_free(pcm);
    heap_caps_free(out);

    printf("\nStack used by an encode, in bytes (kernels off / on):\n");
    for (size_t i = 0; i < NUM_OPTIONS; i++) {
        printf("  %-20s %5zu / %5zu\n", OPTIONS[i].name, stack_off[i], stack_on[i]);
    }
}

// The second PIE task: see the top of the file
volatile uint32_t g_preemptions = 0;

void preempting_task(void* /*unused*/) {
    alignas(16) static uint8_t bytes[128];
    uint32_t value = 0x9E3779B9U;
    for (;;) {
        for (uint8_t& byte : bytes) {
            value = (value * 1664525U) + 1013904223U;
            byte = static_cast<uint8_t>(value >> 24);
        }
        test_pie_clobber(bytes, value >> 8);
        g_preemptions = g_preemptions + 1;
        vTaskDelay(1);
    }
}

}  // namespace

extern "C" void app_main(void) {
    // Delay to allow serial monitor to connect after upload
    vTaskDelay(pdMS_TO_TICKS(2000));

    TaskHandle_t preempting = nullptr;
    if (xTaskCreatePinnedToCore(preempting_task, "pie_preempt", 4096, nullptr,
                                uxTaskPriorityGet(nullptr) + 1, &preempting,
                                xPortGetCoreID()) != pdPASS) {
        printf("FAIL: no memory for the preempting task\n");
        printf("Benchmark complete.\n");
        return;
    }

    printf("\n========================================\n");
    printf("   PIE Assembly Correctness Test\n");
    printf("========================================\n");

    printf("\nKernels against their references...\n");
    test_fixed_predictor_kernels();
    test_scan_lane_limit();
#if (FLAC_PIE_UNPACK == 1)
    test_channel_unpack_kernel();
    test_channel_unpack_24bit_kernel();
#endif
#if (FLAC_PIE_RICE_ENABLED == 1)
    test_rice_writer();
#endif
    test_lpc_kernels();
    printf("  %lu passed, %lu failed\n", (unsigned long)g_pass, (unsigned long)g_fail);
    vTaskSuspend(preempting);  // The timings are of the kernels alone
    time_kernels();
    vTaskResume(preempting);

    printf("\nEncodes with the kernels off and on...\n");
    test_encodes();

    printf("\nPreempted %lu times by a second PIE task\n", (unsigned long)g_preemptions);
    printf("\n========================================\n");
    printf("Results: %lu passed, %lu failed\n", (unsigned long)g_pass, (unsigned long)g_fail);
    printf("========================================\n");
    printf((g_fail == 0) ? "\nALL TESTS PASSED\n" : "\nSOME TESTS FAILED\n");
    printf("Benchmark complete.\n");
}

#else  // FLAC_PIE_ENABLED

extern "C" void app_main(void) {
    printf("The PIE kernels are not part of this build: they need an ESP32-S3 or ESP32-P4 with "
           "the PIE assembly option on.\n");
    printf("Benchmark complete.\n");
}

#endif  // FLAC_PIE_ENABLED
