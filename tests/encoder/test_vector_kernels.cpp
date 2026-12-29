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

/// @file test_vector_kernels.cpp
/// @brief Whole encodes through the x86-64 AVX2 kernels against the code they replace
///
/// The kernels (the sample reading, the fixed-predictor scan and the LPC window, autocorrelation
/// and residual loops) must leave every encoded byte unchanged, and reject the same LPC predictors.
/// On other processors, and on an x86-64 one without AVX2, both encodes take the same code and the
/// test passes trivially.

// The checks are asserts, so they must survive a release build
#undef NDEBUG

#include "lpc_analysis.h"
#include "micro_flac/flac_encoder.h"
#include "x86/avx2_kernels.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using namespace micro_flac;

namespace {

enum class Signal : uint8_t { TONES, NOISE, FULL_SCALE_SQUARE, ALTERNATING, CUBIC, QUIET };

constexpr uint32_t SQUARE_HALF_PERIOD = 37;  // Samples
constexpr uint32_t CUBIC_PERIOD = 577;       // Samples: one of the block sizes
constexpr double CUBIC_CENTER = 288.0;

// Interleaved packed PCM as the encoder takes it: little-endian, left-justified
std::vector<uint8_t> make_pcm(Signal signal, uint32_t bps, uint32_t channels, uint32_t frames,
                              uint32_t seed) {
    const uint32_t bytes = (bps + 7) / 8;
    const double full = std::ldexp(1.0, static_cast<int>(bps) - 1) - 1.0;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> noise(-1.0, 1.0);
    std::vector<uint8_t> pcm;
    pcm.reserve(static_cast<size_t>(frames) * channels * bytes);
    for (uint32_t i = 0; i < frames; i++) {
        for (uint32_t c = 0; c < channels; c++) {
            double v = 0.0;
            switch (signal) {
                case Signal::TONES:
                    // Unlike enough between channels that every stereo assignment turns up
                    v = (0.6 * std::sin(0.031 * i * (c + 1))) + (0.3 * std::sin(0.37 * i)) +
                        (0.02 * noise(rng));
                    break;
                case Signal::NOISE:
                    v = noise(rng);
                    break;
                case Signal::FULL_SCALE_SQUARE:
                    v = (((i / SQUARE_HALF_PERIOD) + c) % 2 == 0) ? 1.0 : -1.0;
                    break;
                case Signal::ALTERNATING:
                    // The largest differences there are, which fill the scan's 32-bit sums
                    v = ((i + c) % 2 == 0) ? 1.0 : -1.0;
                    break;
                case Signal::CUBIC: {
                    // Third differences of 1 and fourth of 0, at 24 bits in blocks of a
                    // period: one wrong fourth difference in the scan changes the order chosen
                    const double t = static_cast<double>(i % CUBIC_PERIOD) - CUBIC_CENTER;
                    const double cubic = (t + 1.0) * t * (t - 1.0) / 6.0;
                    v = std::max(-1.0, std::min(1.0, ((c == 0) ? cubic : -cubic) / full));
                    break;
                }
                case Signal::QUIET:
                    v = 0.001 * std::sin(0.05 * i) + (0.0005 * noise(rng));
                    break;
            }
            int32_t sample = static_cast<int32_t>(std::lround(v * full));
            if ((signal == Signal::FULL_SCALE_SQUARE || signal == Signal::ALTERNATING) &&
                sample < 0) {
                sample -= 1;  // The most negative value, which the positive side cannot reach
            }
            const uint32_t packed = static_cast<uint32_t>(sample) << ((8 * bytes) - bps);
            for (uint32_t b = 0; b < bytes; b++) {
                pcm.push_back(static_cast<uint8_t>(packed >> (8 * b)));
            }
        }
    }
    return pcm;
}

std::vector<uint8_t> encode_stream(const PcmFormat& format, const FLACEncoderOptions& options,
                                   const std::vector<uint8_t>& pcm) {
    FLACEncoder encoder(format, options);
    std::vector<uint8_t> out(encoder.get_max_output_bytes());
    std::vector<uint8_t> stream;
    size_t written = 0;
    assert(encoder.write_header(out.data(), out.size(), written) == FLAC_ENCODER_SUCCESS);
    stream.insert(stream.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
    const uint8_t* input = pcm.data();
    size_t left = pcm.size();
    for (;;) {
        size_t consumed = 0;
        const FLACEncoderResult result =
            encoder.encode(input, left, out.data(), out.size(), consumed, written);
        if (result != FLAC_ENCODER_SUCCESS) {
            assert(result == FLAC_ENCODER_NEED_MORE_DATA);
            break;
        }
        stream.insert(stream.end(), out.begin(),
                      out.begin() + static_cast<std::ptrdiff_t>(written));
        input += consumed;
        left -= consumed;
    }
    const FLACEncoderResult last = encoder.finish(input, left, out.data(), out.size(), written);
    assert(last == FLAC_ENCODER_SUCCESS);
    stream.insert(stream.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written));
    return stream;
}

struct Settings {
    bool lpc;
    uint8_t order;
    bool stereo_search;
    uint8_t windows;
    uint8_t partition_order;
};

// Every kernel at every depth it has a path for (16 bits and under, a 16-bit stream's
// 17-bit side, and the 64-bit path from 17 bits up), over blocks that end mid-vector
uint32_t test_kernels_match() {
    const Settings settings[] = {
        {false, 0, false, 1, 0}, {true, 1, false, 1, 0}, {true, 5, false, 1, 2},
        {true, 8, true, 1, 0},   {true, 12, true, 3, 6}, {true, 12, false, 2, 0},
    };
    const uint32_t depths[] = {8, 12, 16, 17, 20, 24};
    const uint32_t block_sizes[] = {16, 100, 577, 4096};
    const Signal signals[] = {Signal::TONES,       Signal::NOISE, Signal::FULL_SCALE_SQUARE,
                              Signal::ALTERNATING, Signal::CUBIC, Signal::QUIET};
    uint32_t encodes = 0;
    uint32_t seed = 1;
    for (const uint32_t bps : depths) {
        for (uint32_t channels = 1; channels <= 2; channels++) {
            for (const uint32_t block_size : block_sizes) {
                for (const Signal signal : signals) {
                    // Three blocks and a short last one
                    const uint32_t frames = (3 * block_size) + (block_size / 3) + 5;
                    const std::vector<uint8_t> pcm =
                        make_pcm(signal, bps, channels, frames, seed++);
                    const PcmFormat format(48000, channels, bps);
                    for (const Settings& s : settings) {
                        FLACEncoderOptions options;
                        options.block_size = block_size;
                        options.lpc = s.lpc;
                        if (s.lpc) {
                            options.max_lpc_order = s.order;
                            options.lpc_stereo_search = s.stereo_search;
                            options.lpc_window_subdivisions = s.windows;
                        }
                        options.max_rice_partition_order = s.partition_order;
#if (FLAC_AVX2 == 1)
                        micro_flac_avx2_off = true;
#endif
                        const std::vector<uint8_t> reference = encode_stream(format, options, pcm);
#if (FLAC_AVX2 == 1)
                        micro_flac_avx2_off = false;
#endif
                        assert(encode_stream(format, options, pcm) == reference);
                        encodes++;
                    }
                }
            }
        }
    }
    return encodes;
}

#if (FLAC_AVX2 == 1) && !defined(MICRO_FLAC_ENCODER_DISABLE_LPC)

// The autocorrelation must be the same either way in blocks too long for the encodes above.
// At 24 bits only a taper that long rounds the lowest sample up to where the window clamps.
void test_autocorrelation() {
    std::mt19937 rng(1);
    for (const uint32_t bps : {12U, 16U, 17U, 20U, 24U, 25U}) {
        for (const uint32_t n : {100U, 577U, 4096U, 65535U}) {
            for (uint32_t kind = 0; kind < 3; kind++) {
                const int32_t lowest = -(int32_t{1} << (bps - 1));
                std::vector<int32_t> samples(n, (kind == 0) ? lowest : (-lowest - 1));
                if (kind == 2) {
                    for (int32_t& s : samples) {
                        s = static_cast<int32_t>(rng() >> (32 - bps)) + lowest;
                    }
                }
                LpcAutocorrelation ac[2];
                for (uint32_t kernels = 0; kernels < 2; kernels++) {
                    micro_flac_avx2_off = (kernels == 0);
                    FLAC_LPC_WORK_BUFFER(work);
                    lpc_autocorrelation_begin(ac[kernels], n, LPC_MAX_ORDER, bps,
                                              bps > LPC_NARROW_MAX_SUBFRAME_BPS);
                    lpc_autocorrelation_update(ac[kernels], samples.data(), n, work);
                }
                for (uint32_t l = 0; l <= LPC_MAX_ORDER; l++) {
                    assert(ac[0].sum[l] == ac[1].sum[l]);
                }
            }
        }
    }
}

// lpc_residual_sum() must reject the same predictors either way. The encoder designs none
// whose residuals pass the limit, so these are random, from good to hopeless.
void test_residual_limit() {
    std::mt19937 rng(1);
    const auto below = [&rng](uint32_t n) { return static_cast<uint32_t>(rng() % n); };
    uint32_t rejected[2] = {0, 0};  // Per path: narrow, wide
    uint32_t accepted[2] = {0, 0};
    constexpr uint32_t ROUNDS = 20000;
    constexpr uint32_t PRECISION = 15;  // Coefficient bits, the most there are
    for (uint32_t round = 0; round < ROUNDS; round++) {
        const bool wide = (round % 2) != 0;
        const uint32_t bps = wide ? (17 + below(9)) : (8 + below(10));
        LpcPredictor predictor{};
        predictor.order = 1 + below(LPC_MAX_ORDER);
        predictor.precision = PRECISION;
        predictor.shift = below(16);
        predictor.wide = wide;
        predictor.samples16 = !wide && bps <= AVX2_LPC_SAMPLE_BITS;
        // The narrow path's predictions have to fit 32 bits
        const uint32_t bits = wide ? 14 : (27 - (bps - 1));
        const int32_t largest = int32_t{1} << ((bits < 14) ? bits : 14);
        for (uint32_t j = 0; j < predictor.order; j++) {
            predictor.coefficients[j] =
                static_cast<int32_t>(below(2 * static_cast<uint32_t>(largest))) - largest;
        }
        int32_t samples[LPC_KERNEL_SAMPLES];
        const uint32_t range = 1U << (1 + below(bps));
        for (int32_t& s : samples) {
            s = static_cast<int32_t>(below(range)) - static_cast<int32_t>(range / 2);
        }
        const uint32_t m = 1 + below(LPC_KERNEL_SAMPLES);
        uint64_t sums[2] = {0, 0};
        bool in_range[2] = {false, false};
        for (uint32_t kernels = 0; kernels < 2; kernels++) {
            micro_flac_avx2_off = (kernels == 0);
            FLAC_LPC_WORK_BUFFER(work);
            LpcResidualState state{};
            lpc_residual_begin(state);
            sums[kernels] = lpc_residual_sum(predictor, state, samples, m, work);
            in_range[kernels] = state.in_range;
        }
        assert(in_range[0] == in_range[1]);
        assert(!in_range[0] || sums[0] == sums[1]);
        (in_range[0] ? accepted : rejected)[wide ? 1 : 0]++;
    }
    for (uint32_t path = 0; path < 2; path++) {
        assert(accepted[path] > 100 && rejected[path] > 100);
    }
}

#endif

}  // namespace

int main() {  // NOLINT(bugprone-exception-escape)
    const uint32_t encodes = test_kernels_match();
#if (FLAC_AVX2 == 1) && !defined(MICRO_FLAC_ENCODER_DISABLE_LPC)
    test_autocorrelation();
    test_residual_limit();
#endif
#if (FLAC_AVX2 == 1)
    const bool kernels = avx2_enabled();
#else
    const bool kernels = false;
#endif
    std::printf(
        "vector kernels: %u encodes match%s\n", encodes,
        kernels ? "" : " (no kernels in this build or on this processor: nothing compared)");
    return 0;
}
