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

/// @file compiler.h
/// @brief Compiler hints and platform-specific macros
///
/// Provides optimization attributes, branch prediction hints, forced inlining,
/// and bit buffer constants.

#pragma once

// O3 for critical functions in GCC builds, whatever the project's level
#if defined(__GNUC__) && !defined(__clang__)
#define FLAC_OPTIMIZE_O3 __attribute__((optimize("O3")))
#else
#define FLAC_OPTIMIZE_O3
#endif

// Force inline for performance-critical functions
#if defined(__GNUC__) || defined(__clang__)
#define FLAC_ALWAYS_INLINE inline __attribute__((always_inline))
#elif defined(_MSC_VER)
#define FLAC_ALWAYS_INLINE __forceinline
#else
#define FLAC_ALWAYS_INLINE inline
#endif

// Cache line alignment for hot path functions
// Prevents performance regressions from code layout changes in preceding functions
#if defined(__GNUC__) || defined(__clang__)
#define FLAC_HOT __attribute__((hot))
#else
#define FLAC_HOT
#endif

// Code a build carries but rarely runs, kept apart from the hot functions.
// Emitted among them, the 25-32 bit path moved them into conflicting ESP32-S3
// instruction-cache sets (0.2-0.6% on 16/24-bit encodes). Unlike the cold
// attribute, a section does not also optimize for size.
// Among the decoder's per-frame code, its 33-bit path cost short blocks 40% on the ESP32, whose
// 32 KB cache holds two lines per set for code, tables and PSRAM together.
// FLAC_COLD_INSTANCE is for explicit template instantiations, which GCC won't put in one section
// with other functions.
#if defined(__XTENSA__) && defined(__GNUC__) && !defined(__clang__)
#define FLAC_COLD_SECTION __attribute__((section(".text.unlikely.micro_flac_cold")))
#define FLAC_COLD_INSTANCE __attribute__((section(".text.unlikely.micro_flac_cold_instances")))
#else
#define FLAC_COLD_SECTION
#define FLAC_COLD_INSTANCE
#endif

// Prevent inlining. Useful for extracting a tight loop into its own function
// so the compiler can allocate registers for it without pressure from a
// surrounding large switch/state machine.
#if defined(__GNUC__) || defined(__clang__)
#define FLAC_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define FLAC_NOINLINE __declspec(noinline)
#else
#define FLAC_NOINLINE
#endif

// Unroll the loop that follows up to n times. GCC and Clang both take the GCC
// spelling; other compilers get no hint.
#if defined(__GNUC__) || defined(__clang__)
#define FLAC_PRAGMA(x) _Pragma(#x)
#define FLAC_UNROLL(n) FLAC_PRAGMA(GCC unroll n)
#else
#define FLAC_UNROLL(n)
#endif

// Branch prediction hints
#if defined(__GNUC__) || defined(__clang__)
#define FLAC_LIKELY(x) __builtin_expect(!!(x), 1)
#define FLAC_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define FLAC_LIKELY(x) (x)
#define FLAC_UNLIKELY(x) (x)
#endif

// Hint to the optimizer that an expression is true. Used to prune impossible
// branches and tighten codegen on the hot path. Clang has `__builtin_assume`;
// GCC lacks a direct equivalent, so fall back to the
// `if (!x) __builtin_unreachable();` idiom (which evaluates `x`, unlike
// __builtin_assume, so keep `x` side-effect free).
#if defined(__clang__)
#define FLAC_ASSUME(x) __builtin_assume(x)
#elif defined(__GNUC__)
#define FLAC_ASSUME(x)               \
    do {                             \
        if (!(x))                    \
            __builtin_unreachable(); \
    } while (0)
#else
#define FLAC_ASSUME(x) ((void)0)
#endif

// Marks a type as able to alias any other, like char
#if defined(__GNUC__) || defined(__clang__)
#define FLAC_MAY_ALIAS __attribute__((__may_alias__))
#else
#define FLAC_MAY_ALIAS
#endif

// 1 on little-endian targets, where a native 16- or 32-bit access to packed
// PCM matches its little-endian byte order. Big-endian targets read and write
// PCM a byte at a time instead. MSVC lacks __BYTE_ORDER__, but every target it
// builds for is little-endian.
#if defined(__BYTE_ORDER__)
#define FLAC_LITTLE_ENDIAN (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#elif defined(_MSC_VER)
#define FLAC_LITTLE_ENDIAN 1
#else
#error "Cannot determine the target's byte order"
#endif

// 1 when a leading-zero count has no native instruction and __builtin_clz
// becomes an out-of-line libgcc __clzsi2 call: RISC-V builds without Zbb.
// ESP-IDF 5.x enables Zbb for no target; 6.x enables it for the ESP32-P4
// from revision 3.0, the H4 and the S31, so the C2/C3/C5/C6/C61/H2/H21 and
// earlier P4s stay without it. Rice decoding then counts leading zeros with a
// byte lookup table instead (see bit_reader.h), and clz32()/clz64()/ctz32()
// below with ALU sequences. Xtensa (NSAU), Zbb, x86 and ARM keep the
// builtins. Define FLAC_SOFT_CLZ=1 globally (every file that includes this
// header must agree) to force the soft paths, such as to test them on a host
// build.
#ifndef FLAC_SOFT_CLZ
#if defined(__riscv) && !defined(__riscv_zbb)
#define FLAC_SOFT_CLZ 1
#else
#define FLAC_SOFT_CLZ 0
#endif
#endif

// 1 to run the encoder's wide (17-24 bit) LPC sums in pairs of 32-bit sums instead of 64-bit ones
// (see lpc_analysis.cpp). The output is identical. Only Xtensa has been measured to gain from it.
// Define it to 1 globally (every file must agree: it adds a field to LpcPredictor) to test it on a
// host.
#ifndef FLAC_SPLIT_WIDE_LPC
#if defined(__XTENSA__)
#define FLAC_SPLIT_WIDE_LPC 1
#else
#define FLAC_SPLIT_WIDE_LPC 0
#endif
#endif

// 64-bit little-endian hosts with cheap unaligned loads and stores. Xtensa
// faults on them and RISC-V may trap, so embedded targets leave this undefined.
#if (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)) && \
    FLAC_LITTLE_ENDIAN
#define FLAC_FAST_UNALIGNED_LOADS 1
#endif

#include <cassert>
#include <cstdint>

namespace micro_flac {

// Types for accessing memory whose real type is another, so they must be allowed to alias it: a
// caller's bytes, or the halves of lpc_analysis.cpp's split samples.
typedef int16_t FLAC_MAY_ALIAS aliased_int16_t;
typedef int32_t FLAC_MAY_ALIAS aliased_int32_t;
typedef uint32_t FLAC_MAY_ALIAS aliased_uint32_t;

// ============================================================================
// Bit Buffer Constants (implementation-only)
// ============================================================================

// bit_buffer_t (flac_decoder.h) and bit_writer.h's accumulator are this wide.
// Use a 32-bit bit buffer on 32-bit platforms (Xtensa, ARM32, etc.) and a 64-bit
// bit buffer on 64-bit platforms to reduce refill frequency. Define
// MICRO_FLAC_FORCE_32BIT_BUFFER globally to test the 32-bit one on a host.
#if UINTPTR_MAX == 0xFFFFFFFF || defined(MICRO_FLAC_FORCE_32BIT_BUFFER)
#define BIT_BUFFER_BITS 32
#else
#define BIT_BUFFER_BITS 64
#endif

// Number of bytes that fill the bit buffer completely
#define BIT_BUFFER_BYTES (BIT_BUFFER_BITS / 8)

// Leading zeros of a nonzero value. Use these, never __builtin_clz: with
// FLAC_SOFT_CLZ, a branchless binary search (sltu/sll/add on RV32) replaces
// the libgcc __clzsi2 call, and clz64() branches on the high word instead of
// calling __clzdi2. The argument must be nonzero, as for the builtins; the
// asserts check it on hosts and compile out on ESP-IDF, which builds the
// library with NDEBUG (cmake/esp-idf.cmake).
static FLAC_ALWAYS_INLINE uint32_t clz32(uint32_t x) {
    assert(x != 0);
#if FLAC_SOFT_CLZ
    uint32_t n = static_cast<uint32_t>(x < (1U << 16)) << 4;
    x <<= n;
    uint32_t t = static_cast<uint32_t>(x < (1U << 24)) << 3;
    x <<= t;
    n += t;
    t = static_cast<uint32_t>(x < (1U << 28)) << 2;  // NOLINT(readability-magic-numbers)
    x <<= t;
    n += t;
    t = static_cast<uint32_t>(x < (1U << 30)) << 1;  // NOLINT(readability-magic-numbers)
    x <<= t;
    n += t;
    return n + static_cast<uint32_t>(x < (1U << 31));  // NOLINT(readability-magic-numbers)
#else
    return static_cast<uint32_t>(__builtin_clz(x));
#endif
}

static FLAC_ALWAYS_INLINE uint32_t clz64(uint64_t x) {
    assert(x != 0);
#if FLAC_SOFT_CLZ
    const uint32_t hi = static_cast<uint32_t>(x >> 32);
    return (hi != 0) ? clz32(hi) : 32U + clz32(static_cast<uint32_t>(x));
#else
    return static_cast<uint32_t>(__builtin_clzll(x));
#endif
}

// Trailing zeros of a nonzero value: 31 - clz32() of its lowest set bit
// instead of a __ctzsi2 call with FLAC_SOFT_CLZ.
static FLAC_ALWAYS_INLINE uint32_t ctz32(uint32_t x) {
    assert(x != 0);
#if FLAC_SOFT_CLZ
    return 31U - clz32(x & (0U - x));  // NOLINT(readability-magic-numbers)
#else
    return static_cast<uint32_t>(__builtin_ctz(x));
#endif
}

}  // namespace micro_flac
