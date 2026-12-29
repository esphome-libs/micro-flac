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

/**
 * FLAC Encode Benchmark for ESP32
 *
 * Measures FLAC encoding performance including:
 * - Per-frame encode timing (min/max/avg/stddev)
 * - Total encode time
 * - Real-Time Factor (RTF) and realtime multiple
 * - Achieved bytes/sample and compression ratio
 *
 * Audio source: the same embedded 16-bit FLAC clip used by the
 * decode_benchmark example (public domain music from Musopen), decoded to
 * PCM once at startup so the encoder runs against real music instead of a
 * synthetic signal.
 */

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "flac_format.h"  // Channel assignment codes (src/, see main/CMakeLists.txt)
#include "micro_flac/flac_decoder.h"
#include "micro_flac/flac_encoder.h"
#include "micro_flac/pcm_format.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace micro_flac;

// decode_benchmark's 16-bit clip, linked into flash by EMBED_FILES in main/CMakeLists.txt
extern const uint8_t clip_16bit_start[] asm("_binary_clip_16bit_flac_start");
extern const uint8_t clip_16bit_end[] asm("_binary_clip_16bit_flac_end");

namespace {

// ============================================================================
// Test audio loading
// ============================================================================

// Sample rate and channel count of the decoded test clip, filled in by
// decode_test_audio() before any encode benchmark runs.
uint32_t g_sample_rate = 0;
uint32_t g_num_channels = 0;

// Decodes the embedded 16-bit FLAC test clip (shared with the
// decode_benchmark example) into an interleaved
// int16 PCM buffer in PSRAM, so the encoder benchmark below exercises real
// music instead of a synthetic signal. Returns nullptr on failure.
int16_t* decode_test_audio(uint32_t& out_sample_rate, uint32_t& out_channels,
                           uint32_t& out_samples_per_channel) {
    FLACDecoder decoder;

    const uint8_t* input_ptr = clip_16bit_start;
    // The symbols are separate objects to the compiler, so subtracting the pointers would be
    // undefined; the addresses' difference is not.
    size_t bytes_remaining =
        reinterpret_cast<uintptr_t>(clip_16bit_end) - reinterpret_cast<uintptr_t>(clip_16bit_start);

    // Scratch buffer sized for one decode() call's worth of PCM; the decoded
    // audio is copied out of it into `pcm` below.
    uint8_t* frame_buffer = nullptr;
    size_t frame_buffer_size = 0;
    int16_t* pcm = nullptr;
    uint32_t samples_written = 0;  // per channel

    while (bytes_remaining > 0) {
        size_t consumed = 0;
        size_t samples_decoded = 0;

        const FLACDecoderResult result = decoder.decode(
            input_ptr, bytes_remaining, frame_buffer, frame_buffer_size, consumed, samples_decoded);
        input_ptr += consumed;
        bytes_remaining -= consumed;

        if (result == FLAC_DECODER_HEADER_READY) {
            const FLACStreamInfo& stream_info = decoder.get_stream_info();
            out_sample_rate = stream_info.sample_rate();
            out_channels = stream_info.num_channels();
            out_samples_per_channel =
                static_cast<uint32_t>(stream_info.total_samples_per_channel());
            // `pcm` is sized from STREAMINFO and holds int16_t, so both must be known
            if (out_samples_per_channel == 0 || stream_info.bits_per_sample() != 16) {
                printf("ERROR: test audio must be 16-bit with a known sample count\n");
                return nullptr;
            }

            frame_buffer_size = static_cast<size_t>(decoder.get_output_buffer_size_samples()) *
                                stream_info.bytes_per_sample();
            frame_buffer = static_cast<uint8_t*>(malloc(frame_buffer_size));
            if (!frame_buffer) {
                printf("ERROR: failed to allocate %zu byte decode scratch buffer\n",
                       frame_buffer_size);
                return nullptr;
            }

            const size_t pcm_bytes =
                static_cast<size_t>(out_samples_per_channel) * out_channels * sizeof(int16_t);
            pcm = static_cast<int16_t*>(
                heap_caps_malloc(pcm_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!pcm) {
                pcm = static_cast<int16_t*>(heap_caps_malloc(pcm_bytes, MALLOC_CAP_8BIT));
            }
            if (!pcm) {
                printf("ERROR: failed to allocate %zu byte PCM buffer\n", pcm_bytes);
                free(frame_buffer);
                return nullptr;
            }
        } else if (result == FLAC_DECODER_SUCCESS) {
            // samples_decoded is interleaved across all channels. The decoder
            // does not stop at STREAMINFO's count, so refuse audio past it.
            if (samples_written + (samples_decoded / out_channels) > out_samples_per_channel) {
                printf("ERROR: test audio is longer than its STREAMINFO sample count\n");
                free(frame_buffer);
                heap_caps_free(pcm);
                return nullptr;
            }
            memcpy(pcm + static_cast<size_t>(samples_written) * out_channels, frame_buffer,
                   samples_decoded * sizeof(int16_t));
            samples_written += static_cast<uint32_t>(samples_decoded / out_channels);
        } else if (result == FLAC_DECODER_END_OF_STREAM) {
            break;
        } else if (result == FLAC_DECODER_NEED_MORE_DATA) {
            // Continue feeding data.
        } else {
            printf("ERROR: decode of embedded test audio failed with code %d\n",
                   static_cast<int>(result));
            free(frame_buffer);
            heap_caps_free(pcm);
            return nullptr;
        }
    }

    free(frame_buffer);
    out_samples_per_channel = samples_written;
    return pcm;
}

// ============================================================================
// Benchmark
// ============================================================================

// How many times each test case re-encodes the full decoded clip, to get
// enough frames for a stable per-frame timing distribution and to amortize
// any one-time warmup cost (cache fills, etc.) over the total.
#ifdef BENCHMARK_PASSES
constexpr uint32_t NUM_PASSES{BENCHMARK_PASSES};  // Braces reject a negative count
#else
constexpr uint32_t NUM_PASSES = 8;
#endif

struct EncodeBenchmarkStats {
    const char* label = "";
    uint32_t bits_per_sample = 16;
    uint32_t num_channels = 2;
    uint32_t block_size = 0;
    uint32_t frame_count = 0;
    int64_t total_time_us = 0;
    int64_t min_time_us = INT64_MAX;
    int64_t max_time_us = 0;
    double sum_squared = 0.0;  // For standard deviation calculation

    uint64_t samples_encoded = 0;        // Per channel, summed across all passes
    uint64_t output_bytes = 0;           // Total FLAC bytes produced (incl. stream header once)
    uint32_t output_hash = 2166136261U;  // FNV-1a of every frame's bytes, to compare builds

    uint32_t assignment_independent = 0;
    uint32_t assignment_left_side = 0;
    uint32_t assignment_right_side = 0;
    uint32_t assignment_mid_side = 0;
};

// Widens `count` samples of the 16-bit clip to packed 24-bit PCM (3 bytes
// each, little-endian): every sample shifted up 8 bits, with pseudo-random
// low bits so the extra byte carries noise the way a real 24-bit recording's
// does instead of compressing away. Fixed xorshift32 seed, so every run
// widens the clip identically.
void widen_to_24bit(uint8_t* dst, const int16_t* src, size_t count) {
    uint32_t rng = 0x2468ACE1U;
    for (size_t i = 0; i < count; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        const uint32_t v =
            (static_cast<uint32_t>(static_cast<int32_t>(src[i])) << 8) | (rng & 0xFFU);
        dst[(3 * i) + 0] = static_cast<uint8_t>(v);
        dst[(3 * i) + 1] = static_cast<uint8_t>(v >> 8);
        dst[(3 * i) + 2] = static_cast<uint8_t>(v >> 16);
    }
}

// Widens `count` samples of the 16-bit clip to packed 32-bit PCM (4 bytes
// each), as widen_to_24bit() does with 16 low bits of noise
void widen_to_32bit(uint8_t* dst, const int16_t* src, size_t count) {
    uint32_t rng = 0x2468ACE1U;
    for (size_t i = 0; i < count; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        const uint32_t v =
            (static_cast<uint32_t>(static_cast<int32_t>(src[i])) << 16) | (rng & 0xFFFFU);
        dst[(4 * i) + 0] = static_cast<uint8_t>(v);
        dst[(4 * i) + 1] = static_cast<uint8_t>(v >> 8);
        dst[(4 * i) + 2] = static_cast<uint8_t>(v >> 16);
        dst[(4 * i) + 3] = static_cast<uint8_t>(v >> 24);
    }
}

// Builds 8-channel audio from the stereo clip: frame f carries the stereo
// frames at f, f + frames, f + 2 * frames and f + 3 * frames, so every
// channel pair is a different quarter of the clip.
void interleave_to_8ch(int16_t* dst, const int16_t* src, uint32_t frames) {
    for (uint32_t f = 0; f < frames; f++) {
        for (uint32_t pair = 0; pair < 4; pair++) {
            const size_t from = (static_cast<size_t>(pair) * frames + f) * 2;
            dst[(static_cast<size_t>(f) * 8) + (pair * 2)] = src[from];
            dst[(static_cast<size_t>(f) * 8) + (pair * 2) + 1] = src[from + 1];
        }
    }
}

// Encodes NUM_PASSES passes over the clip as one stream, timing every
// encode() call. Only whole blocks are encoded, so every frame is block_size
// samples. `input` is the clip as packed PCM at `bits_per_sample` (16, 24 or
// 32).
EncodeBenchmarkStats run_encode_benchmark(const uint8_t* input, uint32_t samples_per_channel,
                                          const char* label, uint32_t bits_per_sample,
                                          uint32_t num_channels, uint32_t block_size,
                                          uint32_t lpc_order, bool lpc_stereo_search,
                                          uint32_t partition_order, uint32_t window_subdivisions) {
    EncodeBenchmarkStats stats;
    stats.label = label;
    stats.bits_per_sample = bits_per_sample;
    stats.num_channels = num_channels;
    stats.block_size = block_size;

    const PcmFormat format(g_sample_rate, num_channels, bits_per_sample);

    FLACEncoderOptions options;
    options.block_size = block_size;
    options.lpc = (lpc_order != 0);
    if (lpc_order != 0) {
        options.max_lpc_order = static_cast<uint8_t>(lpc_order);
    }
    options.lpc_stereo_search = lpc_stereo_search;
    options.max_rice_partition_order = static_cast<uint8_t>(partition_order);
    options.lpc_window_subdivisions = static_cast<uint8_t>(window_subdivisions);
    FLACEncoder encoder(format, options);

    const size_t out_capacity = encoder.get_max_output_bytes();
    uint8_t* out_buffer = static_cast<uint8_t*>(malloc(out_capacity));
    if (!out_buffer) {
        printf("  ERROR: failed to allocate %zu byte output buffer\n", out_capacity);
        return stats;
    }

    // Untimed: the header is written once per stream, not per frame. This
    // first call is also where an unsupported configuration surfaces.
    size_t bytes_written = 0;
    const FLACEncoderResult header_result =
        encoder.write_header(out_buffer, out_capacity, bytes_written);
    if (header_result != FLAC_ENCODER_SUCCESS) {
        printf("  ERROR: write_header() failed with code %d\n", static_cast<int>(header_result));
        free(out_buffer);
        return stats;
    }
    stats.output_bytes += bytes_written;

    const size_t block_bytes = encoder.get_input_block_bytes();

    const uint32_t blocks_per_pass = samples_per_channel / block_size;

    printf("\nRunning: %s (%lu-bit, block size %lu, %lu blocks/pass x %lu passes)\n", label,
           (unsigned long)bits_per_sample, (unsigned long)block_size,
           (unsigned long)blocks_per_pass, (unsigned long)NUM_PASSES);

    for (uint32_t pass = 0; pass < NUM_PASSES; pass++) {
        for (uint32_t block = 0; block < blocks_per_pass; block++) {
            const uint8_t* chunk = input + (static_cast<size_t>(block) * block_bytes);

            size_t bytes_consumed = 0;
            const int64_t start_time = esp_timer_get_time();
            const FLACEncoderResult result = encoder.encode(
                chunk, block_bytes, out_buffer, out_capacity, bytes_consumed, bytes_written);
            const int64_t elapsed = esp_timer_get_time() - start_time;

            if (result != FLAC_ENCODER_SUCCESS) {
                printf("  ERROR: encode() failed with code %d at frame %lu\n",
                       static_cast<int>(result), (unsigned long)stats.frame_count);
                free(out_buffer);
                return stats;
            }

            stats.frame_count++;
            stats.total_time_us += elapsed;
            if (elapsed < stats.min_time_us)
                stats.min_time_us = elapsed;
            if (elapsed > stats.max_time_us)
                stats.max_time_us = elapsed;
            stats.sum_squared += (double)elapsed * elapsed;

            stats.samples_encoded += block_size;
            stats.output_bytes += bytes_written;
            for (size_t b = 0; b < bytes_written; b++) {
                stats.output_hash = (stats.output_hash ^ out_buffer[b]) * 16777619U;
            }

            const uint8_t assignment_code = static_cast<uint8_t>(out_buffer[3] >> 4);
            switch (assignment_code) {
                case CHANNEL_INDEPENDENT_STEREO:
                    stats.assignment_independent++;
                    break;
                case CHANNEL_LEFT_SIDE:
                    stats.assignment_left_side++;
                    break;
                case CHANNEL_RIGHT_SIDE:
                    stats.assignment_right_side++;
                    break;
                case CHANNEL_MID_SIDE:
                    stats.assignment_mid_side++;
                    break;
                default:
                    break;
            }
        }
    }

    // Whole blocks only, so there is no remainder: this just ends the stream.
    if (encoder.finish(nullptr, 0, out_buffer, out_capacity, bytes_written) !=
        FLAC_ENCODER_SUCCESS) {
        printf("  ERROR: finish() failed\n");
    }

    free(out_buffer);
    return stats;
}

void print_benchmark_results(const EncodeBenchmarkStats& stats) {
    printf("\n--- %s ---\n", stats.label);
    printf("Frames encoded: %lu\n", (unsigned long)stats.frame_count);
    printf("Total encode time: %.2f ms\n", stats.total_time_us / 1000.0);

    if (stats.frame_count == 0)
        return;

    const double avg_time_us = (double)stats.total_time_us / stats.frame_count;
    printf("Per-frame timing:\n");
    printf("  Min: %lld us\n", (long long)stats.min_time_us);
    printf("  Max: %lld us\n", (long long)stats.max_time_us);
    printf("  Avg: %.1f us\n", avg_time_us);

    if (stats.frame_count > 1) {
        const double variance =
            (stats.sum_squared / stats.frame_count) - (avg_time_us * avg_time_us);
        if (variance > 0) {
            printf("  Std: %.1f us\n", std::sqrt(variance));
        }
    }

    // Real-Time Factor: encode wall time vs. the audio duration it covers.
    const double audio_duration_s = (double)stats.samples_encoded / g_sample_rate;
    if (audio_duration_s > 0 && stats.total_time_us > 0) {
        const double encode_duration_s = stats.total_time_us / 1000000.0;
        const double rtf = encode_duration_s / audio_duration_s;
        const double realtime_multiple = 1.0 / rtf;
        printf("RTF: %.4f (%.1fx real-time)\n", rtf, realtime_multiple);
    }

    // Achieved compression: bytes/sample and ratio vs. raw PCM. Each
    // test case is its own stream, so output_bytes includes one 42-byte
    // stream header -- negligible at these sample counts.
    const uint64_t total_samples_all_channels = stats.samples_encoded * stats.num_channels;
    const double bytes_per_sample = total_samples_all_channels > 0
                                        ? (double)stats.output_bytes / total_samples_all_channels
                                        : 0.0;
    printf("Output bytes: %llu (%.1f KB), hash %08lx\n", (unsigned long long)stats.output_bytes,
           stats.output_bytes / 1024.0, (unsigned long)stats.output_hash);
    printf("Bytes/sample: %.3f (%.3f bits/sample)\n", bytes_per_sample, bytes_per_sample * 8.0);
    const double pcm_bytes = stats.bits_per_sample / 8.0;
    printf("Compression ratio vs %lu-bit PCM: %.3f\n", (unsigned long)stats.bits_per_sample,
           bytes_per_sample > 0.0 ? pcm_bytes / bytes_per_sample : 0.0);
    if (stats.num_channels == 2) {  // Mono frames carry no stereo assignment
        printf(
            "Channel assignment counts: independent=%lu left/side=%lu right/side=%lu "
            "mid/side=%lu\n",
            (unsigned long)stats.assignment_independent, (unsigned long)stats.assignment_left_side,
            (unsigned long)stats.assignment_right_side, (unsigned long)stats.assignment_mid_side);
    }
}

void print_summary(const EncodeBenchmarkStats* stats, size_t count) {
    printf("\n");
    printf("================================================================\n");
    printf("                     Benchmark Summary\n");
    printf("================================================================\n\n");
    printf("  %-20s  %10s  %12s  %10s  %10s\n", "Test Case", "Time (ms)", "Real-time", "Bytes/smp",
           "Ratio");
    printf("  %-20s  %10s  %12s  %10s  %10s\n", "--------------------", "----------",
           "------------", "----------", "----------");

    for (size_t i = 0; i < count; i++) {
        const EncodeBenchmarkStats& s = stats[i];
        const double time_ms = s.total_time_us / 1000.0;
        const double audio_duration_s = (double)s.samples_encoded / g_sample_rate;
        double realtime_multiple = 0.0;
        if (audio_duration_s > 0 && s.total_time_us > 0) {
            realtime_multiple = audio_duration_s / (s.total_time_us / 1000000.0);
        }
        const uint64_t total_samples_all_channels = s.samples_encoded * s.num_channels;
        const double bytes_per_sample = total_samples_all_channels > 0
                                            ? (double)s.output_bytes / total_samples_all_channels
                                            : 0.0;
        const double ratio =
            bytes_per_sample > 0.0 ? (s.bits_per_sample / 8.0) / bytes_per_sample : 0.0;

        printf("  %-20s  %10.2f  %11.1fx  %10.3f  %9.3fx\n", s.label, time_ms, realtime_multiple,
               bytes_per_sample, ratio);
    }
    printf("\n");
}

}  // namespace

extern "C" void app_main(void) {
    printf("\n");
    printf("========================================\n");
    printf("   FLAC Encode Benchmark for ESP32\n");
    printf("========================================\n");

    printf("\nDecoding embedded test clip to PCM...\n");
    uint32_t sample_rate = 0;
    uint32_t channels = 0;
    uint32_t samples_per_channel = 0;
    int16_t* signal = decode_test_audio(sample_rate, channels, samples_per_channel);
    if (!signal) {
        printf("ERROR: failed to decode embedded test audio.\n");
        return;
    }
    g_sample_rate = sample_rate;
    g_num_channels = channels;

#ifdef BENCHMARK_SECONDS
    // Keep only the clip's first seconds, so that every case fits in less PSRAM
    if (samples_per_channel > BENCHMARK_SECONDS * sample_rate) {
        samples_per_channel = BENCHMARK_SECONDS * sample_rate;
        void* const shrunk = heap_caps_realloc(
            signal, static_cast<size_t>(samples_per_channel) * channels * sizeof(int16_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (shrunk != nullptr) {
            signal = static_cast<int16_t*>(shrunk);
        }
    }
#endif

    const size_t signal_bytes =
        static_cast<size_t>(samples_per_channel) * g_num_channels * sizeof(int16_t);
    printf("Decoded %lu samples/channel, %lu channel(s), %lu Hz (%.1f KB, %.2f s)\n",
           (unsigned long)samples_per_channel, (unsigned long)g_num_channels,
           (unsigned long)g_sample_rate, signal_bytes / 1024.0,
           (double)samples_per_channel / g_sample_rate);

    // Test cases: block sizes from small to large; LPC at orders 4, 8 and 12
    // and with the stereo search; "r6" cases with Rice partitioning up to
    // order 6; "w2" and "w3" cases with the LPC window search. A build
    // without a feature runs its cases without it.
    //
    // The 24-bit cases encode the clip widened into a second PSRAM buffer,
    // exercising the 3-byte unpacking. The mono case runs last: it compacts that
    // buffer's left channel in place, since PSRAM has no room for a third
    // copy. The 32-bit cases then replace it with the clip's first 20
    // seconds at 32 bits, since the whole clip does not fit.
    //
    // The 8-channel cases run last, on the clip's four quarters side by side
    // (a quarter of its duration), which replaces the stereo clip in PSRAM.
    struct TestCase {
        const char* label = "";
        uint32_t bits_per_sample = 16;
        uint32_t num_channels = 2;
        uint32_t block_size = 4096;
        uint32_t lpc_order = 0;
        bool lpc_stereo_search = false;
        uint32_t partition_order = 0;
        uint32_t window_subdivisions = 1;  // No window search
    };
    static const TestCase test_cases[] = {
        {"4096 (large)", 16, 2, 4096, 0, false, 0},
        {"1152 (typical)", 16, 2, 1152, 0, false, 0},
        {"576 (small)", 16, 2, 576, 0, false, 0},
        {"192 (tiny)", 16, 2, 192, 0, false, 0},
        {"LPC-4 4096", 16, 2, 4096, 4, false, 0},
        {"LPC-8 4096", 16, 2, 4096, 8, false, 0},
        {"LPC-8 1152", 16, 2, 1152, 8, false, 0},
        {"LPC-12 4096", 16, 2, 4096, 12, false, 0},
        {"LPC-8 search 4096", 16, 2, 4096, 8, true, 0},
        {"LPC-8 search 1152", 16, 2, 1152, 8, true, 0},
        {"4096 r6", 16, 2, 4096, 0, false, 6},
        {"1152 r6", 16, 2, 1152, 0, false, 6},
        {"LPC-8 r6 4096", 16, 2, 4096, 8, false, 6},
        {"LPC-8 search r6 4096", 16, 2, 4096, 8, true, 6},
        {"LPC-12 search r6", 16, 2, 4096, 12, true, 6},
        {"LPC-12 search r6 w2", 16, 2, 4096, 12, true, 6, 2},
        {"LPC-12 search r6 w3", 16, 2, 4096, 12, true, 6, 3},
        {"24b 4096 (large)", 24, 2, 4096, 0, false, 0},
        {"24b 1152 (typical)", 24, 2, 1152, 0, false, 0},
        {"24b 4096 r6", 24, 2, 4096, 0, false, 6},
        {"24b LPC-8 4096", 24, 2, 4096, 8, false, 0},
        {"24b mono 4096", 24, 1, 4096, 0, false, 0},
        {"32b 4096 (large)", 32, 2, 4096, 0, false, 0},
        {"32b 4096 r6", 32, 2, 4096, 0, false, 6},
        {"8ch 4096", 16, 8, 4096, 0, false, 0},
        {"8ch 1152", 16, 8, 1152, 0, false, 0},
        {"8ch 4096 r6", 16, 8, 4096, 0, false, 6},
        {"8ch LPC-8 4096", 16, 8, 4096, 8, false, 0},
        {"8ch LPC-8 1152", 16, 8, 1152, 8, false, 0},
        {"8ch 24b 4096", 24, 8, 4096, 0, false, 0},
        {"8ch 24b LPC-8 4096", 24, 8, 4096, 8, false, 0},
    };
    constexpr size_t num_tests = sizeof(test_cases) / sizeof(test_cases[0]);

    const size_t total_samples = static_cast<size_t>(samples_per_channel) * g_num_channels;
    printf("PSRAM: %zu KB total, %zu KB free\n", heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024,
           heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    uint8_t* signal24 = static_cast<uint8_t*>(
        heap_caps_malloc(total_samples * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (signal24) {
        widen_to_24bit(signal24, signal, total_samples);
    } else {
        printf("WARNING: no room for the %.1f KB 24-bit clip; skipping the 24-bit cases\n",
               total_samples * 3 / 1024.0);
    }

    static EncodeBenchmarkStats
        results[num_tests];  // Static: several KB the main task's stack need not hold
    size_t num_run = 0;
    bool mono24_ready = false;
    uint8_t* signal32 = nullptr;
    bool signal32_tried = false;
    const uint32_t samples32 =
        (samples_per_channel < g_sample_rate * 20) ? samples_per_channel : g_sample_rate * 20;
    const uint32_t frames8 = samples_per_channel / 4;
    int16_t* signal8 = nullptr;
    bool signal8_tried = false;
    uint8_t* signal8_24 = nullptr;
    bool signal8_24_tried = false;
    for (size_t i = 0; i < num_tests; i++) {
        const TestCase& tc = test_cases[i];
#ifdef BENCHMARK_FILTER
        if (strstr(tc.label, BENCHMARK_FILTER) == nullptr) {
            continue;
        }
#endif
        const uint8_t* input = reinterpret_cast<const uint8_t*>(signal);
        uint32_t case_samples = samples_per_channel;
        if (tc.num_channels == 8) {
            if (!signal8_tried) {
                signal8_tried = true;
                heap_caps_free(signal24);
                signal24 = nullptr;
                heap_caps_free(signal32);
                signal32 = nullptr;
                const size_t count = static_cast<size_t>(frames8) * 8;
                signal8 = static_cast<int16_t*>(
                    heap_caps_malloc(count * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (g_num_channels == 2 && signal8 != nullptr) {
                    interleave_to_8ch(signal8, signal, frames8);
                    // The stereo clip is done: every case left reads signal8
                    heap_caps_free(signal);
                    signal = nullptr;
                } else {
                    printf("WARNING: no room for the 8-channel clip; skipping the 8-channel "
                           "cases\n");
                    heap_caps_free(signal8);
                    signal8 = nullptr;
                }
            }
            input = reinterpret_cast<const uint8_t*>(signal8);
            case_samples = frames8;
            if (tc.bits_per_sample == 24) {
                if (!signal8_24_tried && signal8 != nullptr) {
                    signal8_24_tried = true;
                    const size_t count = static_cast<size_t>(frames8) * 8;
                    signal8_24 = static_cast<uint8_t*>(
                        heap_caps_malloc(count * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                    if (signal8_24 != nullptr) {
                        widen_to_24bit(signal8_24, signal8, count);
                    } else {
                        printf("WARNING: no room for the 24-bit 8-channel clip; skipping its "
                               "cases\n");
                    }
                }
                input = signal8_24;
            }
        } else if (signal == nullptr) {
            input = nullptr;  // A stereo case listed after the 8-channel ones
        } else if (tc.bits_per_sample == 32) {
            if (!signal32_tried) {
                signal32_tried = true;
                heap_caps_free(signal24);
                signal24 = nullptr;
                const size_t count = static_cast<size_t>(samples32) * g_num_channels;
                signal32 = static_cast<uint8_t*>(
                    heap_caps_malloc(count * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (signal32) {
                    widen_to_32bit(signal32, signal, count);
                } else {
                    printf("WARNING: no room for the %.1f KB 32-bit clip; skipping the 32-bit "
                           "cases\n",
                           count * 4 / 1024.0);
                }
            }
            input = signal32;
            case_samples = samples32;
        } else if (tc.bits_per_sample == 24) {
            input = signal24;
            if (signal24 != nullptr && tc.num_channels == 1 && !mono24_ready) {
                // Frame i's left sample moves from byte 3 * i * channels to
                // 3 * i, never forward of where it is read from.
                for (size_t f = 0; f < samples_per_channel; f++) {
                    memmove(signal24 + (3 * f), signal24 + (3 * f * g_num_channels), 3);
                }
                mono24_ready = true;
            }
        }
        if (input == nullptr) {
            continue;
        }
        results[num_run] = run_encode_benchmark(
            input, case_samples, tc.label, tc.bits_per_sample, tc.num_channels, tc.block_size,
            tc.lpc_order, tc.lpc_stereo_search, tc.partition_order, tc.window_subdivisions);
        print_benchmark_results(results[num_run]);
        num_run++;
    }

    print_summary(results, num_run);
    heap_caps_free(signal24);
    heap_caps_free(signal32);
    heap_caps_free(signal8);
    heap_caps_free(signal8_24);

    heap_caps_free(signal);
    printf("Benchmark complete.\n");
}
