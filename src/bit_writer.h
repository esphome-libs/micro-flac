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

/// @file bit_writer.h
/// @brief MSB-first bit writer for FLAC frame encoding
///
/// Mirrors bit_reader.h: stack-local state (BitWriterLocal) the compiler can
/// keep in registers across a hot loop, and FLAC_ALWAYS_INLINE functions on
/// it. CRCs are computed over the finished bytes, not here.

#pragma once

#include "compiler.h"
#include "riscv/pie_kernels.h"  // IWYU pragma: keep (contents only visible on ESP32-P4 builds)
#include "xtensa/pie_kernels_xtensa.h"  // IWYU pragma: keep (contents only visible on ESP32-S3 builds)

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace micro_flac {

// The accumulator, BIT_BUFFER_BITS wide like the decoder's bit buffer
#if BIT_BUFFER_BITS == 32
using bit_writer_acc_t = uint32_t;
#else
using bit_writer_acc_t = uint64_t;
#endif

// ============================================================================
// Local bit-writer state
// ============================================================================
//
// Between calls, `acc` holds at most one partial byte (nbits < 8) in its top
// bits, and every bit below them is zero. That lets write_zeros() store whole
// zero bytes with memset() once aligned.
struct BitWriterLocal {
    bit_writer_acc_t acc;  // Pending bits, left-justified (MSB-first) in the top `nbits` bits
    uint32_t nbits;        // Valid bits in acc
    uint8_t* pos;          // Next byte to write in the output buffer
    uint8_t* end;          // One-past-the-last valid byte in the output buffer
    bool overflow;         // Set once a write would pass `end`; later writes become no-ops
};

// The low `num_bits` bits set (up to 32). Named apart from bit_reader.h's
// uint_mask() so both headers can share a translation unit.
static FLAC_ALWAYS_INLINE uint32_t write_uint_mask(uint8_t num_bits) {
    return (num_bits >= 32) ? UINT32_MAX : ((1U << num_bits) - 1U);
}

// Initialize a writer over [buffer, buffer + capacity)
static FLAC_ALWAYS_INLINE void writer_init(BitWriterLocal& bw, uint8_t* buffer, size_t capacity) {
    bw.acc = 0;
    bw.nbits = 0;
    bw.pos = buffer;
    bw.end = buffer + capacity;
    bw.overflow = false;
}

// Store the complete bytes at the top of `acc`, setting `overflow` instead of
// writing past `end`
static FLAC_ALWAYS_INLINE void flush_full_bytes(BitWriterLocal& bw) {
    while (bw.nbits >= 8) {
        if (FLAC_UNLIKELY(bw.pos >= bw.end)) {
            bw.overflow = true;
            bw.acc = 0;
            bw.nbits = 0;
            return;
        }
        *bw.pos++ = static_cast<uint8_t>(bw.acc >> (BIT_BUFFER_BITS - 8));
        bw.acc = static_cast<bit_writer_acc_t>(bw.acc << 8);
        bw.nbits -= 8;
    }
}

// Write the low `num_bits` (0-32) bits of `value`. Splits into two pieces
// only on a 32-bit accumulator.
static FLAC_ALWAYS_INLINE void write_uint(BitWriterLocal& bw, uint32_t value, uint8_t num_bits) {
    if (FLAC_UNLIKELY(bw.overflow) || num_bits == 0) {
        return;
    }

    const uint32_t masked = value & write_uint_mask(num_bits);
    uint32_t remaining = num_bits;

    while (remaining > 0) {
        const uint32_t space = BIT_BUFFER_BITS - bw.nbits;
        const uint32_t chunk = (remaining < space) ? remaining : space;
        // The next `chunk` bits. remaining > chunk only happens with a 32-bit
        // accumulator, which cppcheck's host analysis cannot see.
        // cppcheck-suppress knownConditionTrueFalse
        const uint32_t chunk_bits = (remaining > chunk) ? (masked >> (remaining - chunk)) : masked;
        bw.acc |=
            static_cast<bit_writer_acc_t>(chunk_bits & write_uint_mask(static_cast<uint8_t>(chunk)))
            << (space - chunk);
        bw.nbits += chunk;
        remaining -= chunk;

        if (bw.nbits >= 8) {
            flush_full_bytes(bw);
            if (FLAC_UNLIKELY(bw.overflow)) {
                return;
            }
        }
    }
}

// Write `count` zero bits, as whole bytes once aligned, which keeps long Rice
// unary runs cheap
static FLAC_ALWAYS_INLINE void write_zeros(BitWriterLocal& bw, uint32_t count) {
    if (FLAC_UNLIKELY(bw.overflow) || count == 0) {
        return;
    }

    if (bw.nbits != 0) {
        const uint32_t space_in_byte = 8 - bw.nbits;
        const uint32_t chunk = (count < space_in_byte) ? count : space_in_byte;
        bw.nbits += chunk;  // acc's low bits are already zero
        count -= chunk;
        if (bw.nbits < 8) {
            // Still within the partial byte; the code below would reset nbits
            return;
        }
        flush_full_bytes(bw);
        if (FLAC_UNLIKELY(bw.overflow)) {
            return;
        }
    }

    // Byte-aligned now
    const uint32_t whole_bytes = count / 8;
    if (whole_bytes != 0) {
        const size_t available = static_cast<size_t>(bw.end - bw.pos);
        if (FLAC_UNLIKELY(whole_bytes > available)) {
            memset(bw.pos, 0, available);
            bw.pos = bw.end;
            bw.overflow = true;
            return;
        }
        memset(bw.pos, 0, whole_bytes);
        bw.pos += whole_bytes;
    }

    bw.nbits = count - (whole_bytes * 8);  // acc's low bits already zero
}

// Write one Rice code at parameter k (0-30; RFC 9639 SS9.2.7): the zigzagged
// value u as u >> k zero bits, a stop bit, then u's low k bits. When the
// whole code fits the accumulator, as it nearly always does, it is one OR
// and shift.
static FLAC_ALWAYS_INLINE void write_rice(BitWriterLocal& bw, int32_t residual, uint8_t k) {
    if (FLAC_UNLIKELY(bw.overflow)) {
        return;
    }

    // Zigzag, the inverse of read_rice_sint_local()'s mapping. The signed
    // shift is implementation-defined before C++20; every target here
    // sign-extends.
    const uint32_t u =
        // cppcheck-suppress shiftTooManyBitsSigned
        // cppcheck-suppress shiftNegativeLHS
        (static_cast<uint32_t>(residual) << 1) ^ static_cast<uint32_t>(residual >> 31);

    const uint32_t q = u >> k;
    const uint32_t space = BIT_BUFFER_BITS - bw.nbits;
    // q < space also keeps q + 1 + k from wrapping
    const uint32_t total_bits = q + 1U + k;
    // NOLINTNEXTLINE(readability-simplify-boolean-expr) -- FLAC_LIKELY's !!(x)
    if (FLAC_LIKELY(q < space && total_bits <= space)) {
        const bit_writer_acc_t code =
            (static_cast<bit_writer_acc_t>(1) << k) | (u & write_uint_mask(k));
        bw.acc |= code << (space - total_bits);
        bw.nbits += total_bits;
        if (bw.nbits >= 8) {
            flush_full_bytes(bw);
        }
        return;
    }

    write_zeros(bw, q);
    write_uint(bw, 1, 1);
    if (k > 0) {
        write_uint(bw, u & write_uint_mask(k), k);
    }
}

// Store a full accumulator, most significant byte first. By bytes: on Xtensa a byte swap and a word
// store would save only one instruction, and need the alignment.
static FLAC_ALWAYS_INLINE void store_accumulator(uint8_t* pos, bit_writer_acc_t acc) {
    FLAC_UNROLL(8)
    for (uint32_t i = 0; i < BIT_BUFFER_BYTES; i++) {
        pos[i] = static_cast<uint8_t>(acc >> (BIT_BUFFER_BITS - 8 - (8 * i)));
    }
}

// write_rice() for `count` residuals with no bounds check per code: the caller
// must have proven the output can hold them (see write_subframe()). The writer
// state lives in locals for the whole block. A code that does not fit the
// accumulator is split over it and the next one, so inside the loop only full
// accumulators are stored. A code of 32 bits or more takes the checked path.
// The bits are identical to write_rice().
static FLAC_ALWAYS_INLINE void write_rice_block_scalar(BitWriterLocal& bw, const int32_t* residuals,
                                                       uint32_t count, uint8_t k) {
    if (FLAC_UNLIKELY(bw.overflow)) {
        return;
    }

    bit_writer_acc_t acc = bw.acc;
    // Free bits, signed: negative once a code does not fit
    int32_t space = static_cast<int32_t>(BIT_BUFFER_BITS - bw.nbits);
    uint8_t* pos = bw.pos;
    const uint32_t stop_bit = 1U << k;
    const uint32_t klow_mask = stop_bit - 1U;
    const uint32_t kp1 = static_cast<uint32_t>(k) + 1U;

    // A pointer against a limit, not an index: at Xtensa's register ceiling,
    // the extra live value would spill the loop invariants.
    const int32_t* rp = residuals;
    const int32_t* const residuals_end = residuals + count;
    while (rp != residuals_end) {
        // Write codes until one needs more than an OR. Handling those outside this loop leaves it
        // one taken branch per code and keeps their registers out of it.
        bit_writer_acc_t code = 0;
        do {
            const int32_t r = *rp;
            // Zigzag, as in write_rice()
            const uint32_t u =
                // cppcheck-suppress shiftTooManyBitsSigned
                // cppcheck-suppress shiftNegativeLHS
                (static_cast<uint32_t>(r) << 1) ^ static_cast<uint32_t>(r >> 31);
            const uint32_t q = u >> k;
            const uint32_t length = q + kp1;
            // Testing q too catches the one length that wraps: INT32_MIN at k = 0
            if (FLAC_UNLIKELY((q | length) >= 32)) {
                break;
            }
            code = stop_bit | (u & klow_mask);
            space -= static_cast<int32_t>(length);
            if (space < 0) {
                break;
            }
            acc |= code << static_cast<uint32_t>(space);
        } while (++rp != residuals_end);

        if (space < 0) {
            // The code's top bits complete this accumulator, and the rest start the next
            store_accumulator(pos, acc | (code >> static_cast<uint32_t>(-space)));
            pos += BIT_BUFFER_BYTES;
            space += BIT_BUFFER_BITS;
            acc = code << static_cast<uint32_t>(space);
            ++rp;
        } else if (rp != residuals_end) {
            // A long code
            bw.acc = acc;
            bw.nbits = BIT_BUFFER_BITS - static_cast<uint32_t>(space);
            bw.pos = pos;
            flush_full_bytes(bw);
            write_rice(bw, *rp, k);
            if (FLAC_UNLIKELY(bw.overflow)) {
                return;
            }
            acc = bw.acc;
            space = static_cast<int32_t>(BIT_BUFFER_BITS - bw.nbits);
            pos = bw.pos;
            ++rp;
        }
    }

    // Back to nbits < 8
    bw.acc = acc;
    bw.nbits = BIT_BUFFER_BITS - static_cast<uint32_t>(space);
    bw.pos = pos;
    flush_full_bytes(bw);
}

// The merged path needs a 64-bit word and unaligned 8-byte stores, and is
// measured only where FLAC_FAST_UNALIGNED_LOADS holds (x86-64 and arm64)
#if BIT_BUFFER_BITS == 64 && defined(FLAC_FAST_UNALIGNED_LOADS)

// The zigzagged residual, as in write_rice()
static FLAC_ALWAYS_INLINE uint32_t rice_zigzag(int32_t residual) {
    const uint32_t u =
        // cppcheck-suppress shiftTooManyBitsSigned
        // cppcheck-suppress shiftNegativeLHS
        (static_cast<uint32_t>(residual) << 1) ^ static_cast<uint32_t>(residual >> 31);
    return u;
}

// Add the `total` bits of `merged` to a word with under a byte pending,
// store the word's eight bytes, most significant first, and keep what is left
// of a byte
static FLAC_ALWAYS_INLINE void rice_store_merged(uint64_t& acc, uint32_t& space, uint8_t*& pos,
                                                 uint64_t merged, uint32_t total) {
    space -= total;
    acc |= merged << space;
    const uint64_t big_endian = __builtin_bswap64(acc);  // These hosts are little-endian
    memcpy(pos, &big_endian, sizeof(big_endian));
    const uint32_t bytes = (BIT_BUFFER_BITS - space) >> 3;  // At most 7
    pos += bytes;
    acc <<= bytes * 8;
    space += bytes * 8;
}

// write_rice_block_scalar() on a 64-bit accumulator, with the same bits.
// Codes are merged four at a time (two for the long codes of a large k)
// before they touch the accumulator, so its chain of dependent shifts runs
// once per group, and every group ends in one 8-byte store, with no branch on
// whether the word is full. A group that does not fit the word, and the
// output's last bytes, where the 8-byte store could pass the end, go through
// write_rice_block_scalar(). A store can leave up to 8 bytes past the block's
// last one changed, always inside the buffer.
static FLAC_ALWAYS_INLINE void write_rice_block(BitWriterLocal& bw, const int32_t* residuals,
                                                uint32_t count, uint8_t k) {
    if (FLAC_UNLIKELY(bw.overflow)) {
        return;
    }
    constexpr uint32_t MERGED_MAX = 56;  // With under a byte pending, the word holds this much
    constexpr size_t STORE_BYTES = sizeof(uint64_t);  // Output a store needs before the end
    const uint32_t stop_bit = 1U << k;
    const uint32_t klow_mask = stop_bit - 1U;
    const uint32_t kp1 = static_cast<uint32_t>(k) + 1U;
    if (2U * kp1 > MERGED_MAX) {  // Not even two of the shortest codes fit the word
        write_rice_block_scalar(bw, residuals, count, k);
        return;
    }
    // Four codes while four typical ones, of about k + 2 bits, fit the word
    const bool quads = (kp1 + 1U) * 4U <= MERGED_MAX;
    const uint32_t group = quads ? 4 : 2;
    const int32_t* rp = residuals;
    const int32_t* const end = residuals + count;
    while (static_cast<uint32_t>(end - rp) >= group) {
        uint64_t acc = bw.acc;
        uint32_t space = BIT_BUFFER_BITS - bw.nbits;
        uint8_t* pos = bw.pos;
        if (quads) {
            while (end - rp >= 4 && static_cast<size_t>(bw.end - pos) >= STORE_BYTES) {
                const uint32_t u0 = rice_zigzag(rp[0]);
                const uint32_t u1 = rice_zigzag(rp[1]);
                const uint32_t u2 = rice_zigzag(rp[2]);
                const uint32_t u3 = rice_zigzag(rp[3]);
                const uint32_t q0 = u0 >> k;
                const uint32_t q1 = u1 >> k;
                const uint32_t q2 = u2 >> k;
                const uint32_t q3 = u3 >> k;
                const uint32_t len1 = q1 + kp1;
                const uint32_t len2 = q2 + kp1;
                const uint32_t len3 = q3 + kp1;
                const uint32_t total = q0 + kp1 + len1 + len2 + len3;
                // The first test keeps the total from wrapping
                if (FLAC_UNLIKELY((q0 | q1 | q2 | q3) > MERGED_MAX) ||
                    FLAC_UNLIKELY(total > MERGED_MAX)) {
                    break;
                }
                const uint64_t first =
                    (static_cast<uint64_t>(stop_bit | (u0 & klow_mask)) << len1) |
                    (stop_bit | (u1 & klow_mask));
                const uint64_t second =
                    (static_cast<uint64_t>(stop_bit | (u2 & klow_mask)) << len3) |
                    (stop_bit | (u3 & klow_mask));
                rice_store_merged(acc, space, pos, (first << (len2 + len3)) | second, total);
                rp += 4;
            }
        } else {
            while (end - rp >= 2 && static_cast<size_t>(bw.end - pos) >= STORE_BYTES) {
                const uint32_t u0 = rice_zigzag(rp[0]);
                const uint32_t u1 = rice_zigzag(rp[1]);
                const uint32_t q0 = u0 >> k;
                const uint32_t q1 = u1 >> k;
                const uint32_t len1 = q1 + kp1;
                // k >= 13 here, so a quotient is under 2^19 and the total cannot wrap
                const uint32_t total = q0 + kp1 + len1;
                if (FLAC_UNLIKELY(total > MERGED_MAX)) {
                    break;
                }
                const uint64_t merged =
                    (static_cast<uint64_t>(stop_bit | (u0 & klow_mask)) << len1) |
                    (stop_bit | (u1 & klow_mask));
                rice_store_merged(acc, space, pos, merged, total);
                rp += 2;
            }
        }
        bw.acc = acc;
        bw.nbits = BIT_BUFFER_BITS - space;
        bw.pos = pos;
        if (static_cast<uint32_t>(end - rp) >= group) {
            write_rice_block_scalar(bw, rp, group, k);
            if (FLAC_UNLIKELY(bw.overflow)) {
                return;
            }
            rp += group;
        }
    }
    write_rice_block_scalar(bw, rp, static_cast<uint32_t>(end - rp), k);
}

#else

static FLAC_ALWAYS_INLINE void write_rice_block(BitWriterLocal& bw, const int32_t* residuals,
                                                uint32_t count, uint8_t k) {
#if (FLAC_PIE_RICE_ENABLED == 1)
    // The PIE assembly loops. k = 0 stays with the scalar loop: its
    // code lengths can wrap.
    if (k != 0 && count != 0 && !bw.overflow && pie_enabled()) {
        pie_write_rice_block(bw, residuals, count, k);
        return;
    }
#endif
    write_rice_block_scalar(bw, residuals, count, k);
}

#endif  // BIT_BUFFER_BITS == 64 && FLAC_FAST_UNALIGNED_LOADS

// Pad with zero bits to the next byte boundary
static FLAC_ALWAYS_INLINE void write_align_zero(BitWriterLocal& bw) {
    if (FLAC_UNLIKELY(bw.overflow) || bw.nbits == 0) {
        return;
    }
    write_zeros(bw, 8 - bw.nbits);
}

// Store any partial byte, zero-padded, and return bw.pos - buffer_start, or 0
// on overflow. buffer_start may precede the pointer passed to writer_init():
// the encoder passes its frame's first byte, ahead of the header it writes
// directly.
static FLAC_ALWAYS_INLINE size_t writer_flush(BitWriterLocal& bw, const uint8_t* buffer_start) {
    if (bw.nbits != 0 && !bw.overflow) {
        if (FLAC_UNLIKELY(bw.pos >= bw.end)) {
            bw.overflow = true;
        } else {
            *bw.pos++ = static_cast<uint8_t>(bw.acc >> (BIT_BUFFER_BITS - 8));
        }
        bw.acc = 0;
        bw.nbits = 0;
    }

    if (FLAC_UNLIKELY(bw.overflow)) {
        return 0;
    }
    return static_cast<size_t>(bw.pos - buffer_start);
}

}  // namespace micro_flac
