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

/// @file lpc_window.h
/// @brief The LPC analysis window's tables and fixed-point formats, shared by the scalar
/// window (lpc_analysis.cpp) and the vector kernels that reproduce it

#pragma once

#include <cstdint>

namespace micro_flac {

// Tukey(0.5), libFLAC's default window: flat in the middle half, with taper
// weight sin^2(pi/2 * u / taper) at distance u from either edge, taper =
// n/4 - 1. Interpolated from this Q15 table of sin^2(pi/2 * t/64), within 5
// LSB.
constexpr uint32_t WINDOW_ONE = 32768;
constexpr uint32_t WINDOW_Q = 15;
constexpr uint32_t WINDOW_TABLE_STEPS = 64;
constexpr uint16_t WINDOW_TABLE[WINDOW_TABLE_STEPS + 1] = {
    0,     20,    79,    177,   315,   491,   705,   958,   1247,  1573,  1935,  2331,  2761,
    3224,  3719,  4244,  4799,  5381,  5990,  6624,  7282,  7961,  8661,  9379,  10114, 10864,
    11628, 12403, 13188, 13980, 14778, 15580, 16384, 17188, 17990, 18788, 19580, 20365, 21140,
    21904, 22654, 23389, 24107, 24807, 25486, 26144, 26778, 27387, 27969, 28524, 29049, 29544,
    30007, 30437, 30833, 31195, 31521, 31810, 32063, 32277, 32453, 32591, 32689, 32748, 32768,
};

// Window phase is Q24: [0, 2^24] spans the taper, and its top 6 bits index
// the table.
constexpr uint32_t PHASE_BITS = 24;
constexpr uint32_t PHASE_ONE = 1U << PHASE_BITS;
constexpr uint32_t PHASE_INDEX_SHIFT = PHASE_BITS - 6;  // log2(WINDOW_TABLE_STEPS) = 6
constexpr uint32_t PHASE_FRAC_MASK = (1U << PHASE_INDEX_SHIFT) - 1;

// The wide path keeps windowed samples within +/-(2^23 - 1): full precision
// for a 24-bit stream (its 25-bit side channel gives up one bit). A product
// is then under 2^46, and a signal of at most 65535 samples sums under 2^62
// at every lag, so each product takes a plain 64-bit multiply-add.
constexpr int32_t WIDE_WINDOWED_MAX = (int32_t{1} << 23) - 1;
constexpr uint32_t WIDE_WINDOWED_BPS = 24;

// The wide path's taper weight, Q31, within 2 LSB. Q15 weights' rounding
// puts a floor under the windowed spectrum that a deep, oversampled signal's
// prediction error sits far below. sin(z) is its Taylor series through z^11
// where z <= pi/4, and 1 - sin^2(pi/2 - z) beyond, on prescaled Q31
// coefficients so no step divides.
constexpr uint32_t WIDE_WEIGHT_Q = 31;
constexpr int64_t WIDE_WEIGHT_ONE = int64_t{1} << WIDE_WEIGHT_Q;
constexpr int64_t WIDE_WEIGHT_ROUND = int64_t{1} << (WIDE_WEIGHT_Q - 1);

// sin(z) = z + z^3 * P(z^2), with P's coefficients (-1/3!, 1/5!, -1/7!,
// 1/9!, -1/11!) in Q31, listed innermost first for Horner's rule.
constexpr int64_t WIDE_SINE_COEFFS[] = {-54, 5918, -426088, 17895697, -357913941};

}  // namespace micro_flac
