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
 * rice_coding_pie_xtensa.S
 *
 * The FLAC encoder's Rice code writer for the ESP32-S3: riscv/rice_coding_pie.S
 * for this chip. See pie_kernels_xtensa.h for the interface.
 *
 * The accumulator is a 32-bit word filled from the top, standing for one
 * 4-byte-aligned word of the output. A code that fits is shifted into
 * place; one that does not completes the word, which is stored whole, and
 * starts the next with its remaining bits.
 *
 * micro_flac_pie_write_rice() does all of it for any run of residuals. For
 * runs on a vector boundary, micro_flac_pie_rice_codes() computes the codes
 * and their lengths four at a time, and micro_flac_pie_write_codes() only
 * places them.
 *
 * Register use in the two writers:
 *   a2  next residual or code   a8   output position (the word being filled)
 *   a5  the BitWriterLocal      a9   stop bit, 1 << k (or the first code)
 *   a6  the word                a10  low-bits mask, (1 << k) - 1
 *   a7  free bits in the word   a11  k + 1
 *   a15 32                      a12-a14  scratch
 */

#include "lpc_xtensa.h"
#include "pie_kernels_xtensa.h"

#if (FLAC_PIE_XTENSA == 1)

    .text

/* BitWriterLocal's fields (bit_writer.h); subframe_coding.cpp asserts the offsets */
#define BW_ACC      0
#define BW_NBITS    4
#define BW_POS      8

/* Reverse \reg's bytes, through \tmp */
.macro swap_bytes reg, tmp
    ssai    8
    srli    \tmp, \reg, 16
    src     \tmp, \tmp, \reg
    src     \tmp, \tmp, \tmp
    src     \reg, \reg, \tmp
.endm

/*
 * Take up the writer at a5. Mid-word, the word's bytes so far are read back
 * above the pending bits.
 */
.macro writer_enter
    l32i    a6, a5, BW_ACC
    l32i    a12, a5, BW_NBITS
    l32i    a8, a5, BW_POS
    movi    a15, 32
    extui   a13, a8, 0, 2
    beqz    a13, 11f
    sub     a8, a8, a13
    l32i    a14, a8, 0
    swap_bytes  a14, a7
    slli    a13, a13, 3
    ssr     a13
    srl     a6, a6
    add     a12, a12, a13
    sub     a7, a15, a13
    ssr     a7
    srl     a14, a14
    ssl     a7
    sll     a14, a14
    or      a6, a6, a14
11:
    sub     a7, a15, a12
.endm

/* Store the word's whole bytes and hand the writer back with the rest pending */
.macro writer_leave
    sub     a12, a15, a7                /* Pending bits */
    srli    a13, a12, 3
    loopnez a13, 13f
    extui   a14, a6, 24, 8
    s8i     a14, a8, 0
    STORE_BARRIER
    addi    a8, a8, 1
    slli    a6, a6, 8
13:
    extui   a12, a12, 0, 3
    s32i    a6, a5, BW_ACC
    STORE_BARRIER
    s32i    a12, a5, BW_NBITS
    STORE_BARRIER
    s32i    a8, a5, BW_POS
    STORE_BARRIER
.endm

/*
 * The code in a13, of a14 bits, does not fit the word's a7 free bits:
 * complete and store the word and start the next with the rest. Leaves for
 * \long, with nothing written, when the code is longer than a word.
 */
.macro complete_word long
    bltu    a15, a14, \long
    sub     a14, a14, a7                /* Bits left over */
    ssr     a14
    srl     a12, a13
    or      a6, a6, a12
    swap_bytes  a6, a12                 /* The first bit goes in the first byte */
    s32i    a6, a8, 0
    STORE_BARRIER
    addi    a8, a8, 4
    movi    a12, 31
    sub     a12, a12, a14
    ssl     a12
    slli    a6, a13, 1
    sll     a6, a6
    sub     a7, a15, a14
.endm

/* Leave a zero-overhead loop early */
.macro end_loop
    movi    a12, 0
    wsr.lcount  a12
.endm

    .global micro_flac_pie_write_rice
    .type   micro_flac_pie_write_rice, @function
    .align  4
micro_flac_pie_write_rice:
    entry   a1, 16
    writer_enter
    movi    a9, 1
    ssl     a4
    sll     a9, a9
    addi    a10, a9, -1
    addi    a11, a4, 1
    loopnez a3, 3f
    l32i    a12, a2, 0
    ssr     a4
    slli    a13, a12, 1
    srai    a12, a12, 31
    xor     a13, a13, a12               /* Zigzag */
    srl     a14, a13                    /* Quotient */
    and     a13, a13, a10
    add     a14, a14, a11               /* Code length */
    or      a13, a13, a9                /* Stop bit and low bits */
    bgeu    a14, a7, 5f
    sub     a7, a7, a14
    ssl     a7
    sll     a13, a13
    or      a6, a6, a13
2:
    addi    a2, a2, 4
3:
4:
    writer_leave
    retw

5:
    complete_word   6f
    j       2b
6:
    end_loop
    j       4b
    .size   micro_flac_pie_write_rice, .-micro_flac_pie_write_rice

/*
 * Doubling a residual saturates from a magnitude of 2^30, to a zigzag value
 * of 2^31 - 1: a code that is longer than a word either way. No zigzag
 * value has its top bit set, so the arithmetic shift is a logical one.
 */
    .global micro_flac_pie_rice_codes
    .type   micro_flac_pie_rice_codes, @function
    .align  4
micro_flac_pie_rice_codes:
    entry   a1, 32
    movi    a8, 1
    ssl     a5
    sll     a8, a8
    s32i    a8, a1, 0                   /* Stop bit */
    STORE_BARRIER
    addi    a8, a8, -1
    s32i    a8, a1, 4                   /* Low-bits mask */
    STORE_BARRIER
    addi    a8, a5, 1
    s32i    a8, a1, 8                   /* k + 1 */
    STORE_BARRIER
    mov     a9, a1
    ee.vldbc.32.ip  q6, a9, 4
    ee.vldbc.32.ip  q5, a9, 4
    ee.vldbc.32.ip  q7, a9, 0
    ee.zero.q   q4
    wsr.sar a5
    addmi   a8, a2, FLAC_PIE_RICE_BATCH * 4  /* Lengths */
    loopnez a4, 1f
    ee.vld.128.ip   q0, a3, 16
    ee.vcmp.lt.s32  q1, q0, q4          /* All ones where negative */
    ee.vadds.s32    q2, q0, q0
    ee.xorq     q2, q2, q1              /* Zigzag */
    ee.vsr.32   q1, q2                  /* Quotient */
    ee.andq     q2, q2, q5
    ee.orq      q2, q2, q6
    ee.vst.128.ip   q2, a2, 16
    ee.vadds.s32    q1, q1, q7          /* Code length */
    ee.vst.128.ip   q1, a8, 16
1:
    retw
    .size   micro_flac_pie_rice_codes, .-micro_flac_pie_rice_codes

    .global micro_flac_pie_write_codes
    .type   micro_flac_pie_write_codes, @function
    .align  4
micro_flac_pie_write_codes:
    entry   a1, 16
    mov     a5, a4
    mov     a9, a2                      /* The first code, to count from */
    writer_enter
    loopnez a3, 3f
    l32i    a14, a2, FLAC_PIE_RICE_BATCH * 4
    l32i    a13, a2, 0
    bgeu    a14, a7, 5f
    sub     a7, a7, a14
    ssl     a7
    sll     a13, a13
    or      a6, a6, a13
2:
    addi    a2, a2, 4
3:
4:
    writer_leave
    sub     a2, a2, a9
    srli    a2, a2, 2
    retw

5:
    complete_word   6f
    j       2b
6:
    end_loop
    j       4b
    .size   micro_flac_pie_write_codes, .-micro_flac_pie_write_codes

#endif  /* FLAC_PIE_XTENSA */
