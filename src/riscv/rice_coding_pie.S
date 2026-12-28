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
 * rice_coding_pie.S
 *
 * The FLAC encoder's Rice code writer for the ESP32-P4. Plain RISC-V apart
 * from its hardware loop (Xesploop), one Zbb instruction, rev8 (see
 * pie_kernels.h), and the vector kernel micro_flac_pie_rice_codes().
 *
 * The accumulator is a 32-bit word filled from the top, standing for one
 * 4-byte-aligned word of the output. A code that fits is shifted into
 * place; one that does not completes the word, which is stored whole, and
 * starts the next with its remaining bits. That stores 32 bits at a time
 * where the C++ loop drains a byte at a time.
 *
 * micro_flac_pie_write_rice() does all of it for any run of residuals. For
 * runs on a vector boundary, micro_flac_pie_rice_codes() computes the codes
 * and their lengths four at a time, and micro_flac_pie_write_codes() only
 * places them.
 *
 * See pie_kernels.h for the interface.
 *
 * Register use:
 *   a0  next residual           a4  output position (the word being filled)
 *   a1  32                      a5  stop bit, 1 << k
 *   a2  k                       a6  low-bits mask, (1 << k) - 1
 *   a3  the BitWriterLocal      a7  k + 1
 *   t4  free bits in the word   t5  the word
 *   t0-t3, t6  scratch
 */

#include "pie_kernels.h"

#if (FLAC_PIE_RICE_ENABLED == 1)

#include "pie_macros.inc"

    .text
    .option push
    .option arch, +zbb

/* BitWriterLocal's fields (bit_writer.h); subframe_coding.cpp asserts the offsets */
#define BW_ACC      0
#define BW_NBITS    4
#define BW_POS      8

/*
 * One residual, in t0: its zigzag value's quotient (unary) and low k bits
 * behind a stop bit make a code of q + k + 1 bits, in t1 with its length in
 * t3. \next loads the residual after it, early enough to be ready.
 */
.macro rice_code next
    slli    t1, t0, 1
    srai    t0, t0, 31
    xor     t1, t1, t0                  /* Zigzag */
    srl     t2, t1, a2                  /* Quotient */
    and     t1, t1, a6
    add     t3, t2, a7                  /* Code length */
    or      t1, t1, a5                  /* Stop bit and low bits */
    \next
.endm

/*
 * The code in t1 fills the word or runs past it: complete the word with its
 * first bits, store it, and start the next with the rest. A code longer than
 * a word goes to \long instead. The code has t3 - t4 bits left over, 0 to
 * 31; shifting it up in two steps keeps a full-word shift out of sll, which
 * takes its amount modulo 32.
 */
.macro complete_word long
    bltu    a1, t3, \long
    sub     t3, t3, t4                  /* Bits left over */
    srl     t2, t1, t3
    or      t5, t5, t2
    rev8    t2, t5                      /* The first bit goes in the first byte */
    sw      t2, 0(a4)
    addi    a4, a4, 4
    xori    t2, t3, 31                  /* 31 - bits left over */
    slli    t5, t1, 1
    sll     t5, t5, t2
    sub     t4, a1, t3
.endm

/*
 * Take up the writer at a3: the word in t5, its free bits in t4, its position
 * in a4 and 32 in a1. Mid-word, the word's bytes so far are read back above
 * the pending bits.
 */
.macro writer_enter
    lw      t5, BW_ACC(a3)
    lw      t1, BW_NBITS(a3)
    lw      a4, BW_POS(a3)
    li      a1, 32
    andi    t2, a4, 3
    beqz    t2, 11f
    sub     a4, a4, t2
    lw      t0, 0(a4)
    rev8    t0, t0
    slli    t2, t2, 3
    srl     t5, t5, t2
    add     t1, t1, t2
    sub     t3, a1, t2
    srl     t0, t0, t3
    sll     t0, t0, t3
    or      t5, t5, t0
11:
    sub     t4, a1, t1
.endm

/* Store the word's whole bytes and hand the writer back with the rest pending */
.macro writer_leave
    sub     t1, a1, t4                  /* Pending bits */
    srli    t2, t1, 3
    beqz    t2, 13f
12:
    srli    t3, t5, 24
    sb      t3, 0(a4)
    addi    a4, a4, 1
    slli    t5, t5, 8
    addi    t2, t2, -1
    bnez    t2, 12b
13:
    andi    t1, t1, 7
    sw      t5, BW_ACC(a3)
    sw      t1, BW_NBITS(a3)
    sw      a4, BW_POS(a3)
.endm

/*
 * The bytes already written in the output's current aligned word are read
 * back and stored again with the word.
 */
    .global micro_flac_pie_write_rice
    .type   micro_flac_pie_write_rice, @function
    .align  2
micro_flac_pie_write_rice:
    addi    t6, a1, -1                  /* All but the last load the next residual */
    writer_enter
    li      a5, 1
    sll     a5, a5, a2
    addi    a6, a5, -1
    addi    a7, a2, 1
    lw      t0, 0(a0)
    beqz    t6, 4f
    esp.lp.setup    0, t6, 3f
    rice_code   "lw t0, 4(a0)"
    bgeu    t3, t4, 5f
    sub     t4, t4, t3
    sll     t1, t1, t4
    or      t5, t5, t1
3:  addi    a0, a0, 4
4:
    /* The last residual */
    rice_code   "nop"
    bgeu    t3, t4, 6f
    sub     t4, t4, t3
    sll     t1, t1, t4
    or      t5, t5, t1
    addi    a0, a0, 4
    j       7f

5:  /* Within the loop */
    complete_word   7f
    j       3b

6:  /* The last residual */
    complete_word   7f
    addi    a0, a0, 4

7:
    writer_leave
    ret
    .size   micro_flac_pie_write_rice, .-micro_flac_pie_write_rice

/*
 * Doubling a residual saturates from a magnitude of 2^30, which only makes
 * a code that is longer than a word either way: its quotient is 2^16 - 1 or
 * more.
 */
    .global micro_flac_pie_rice_codes
    .type   micro_flac_pie_rice_codes, @function
    .align  2
micro_flac_pie_rice_codes:
    addi    sp, sp, -16
    li      t0, 1
    sll     t0, t0, a3
    sw      t0, 0(sp)                   /* Stop bit */
    addi    t0, t0, -1
    sw      t0, 4(sp)                   /* Low-bits mask */
    addi    t0, a3, 1
    sw      t0, 8(sp)                   /* k + 1 */
    mv      t3, sp
    esp.vldbc.32.ip q6, t3, 4
    esp.vldbc.32.ip q5, t3, 4
    esp.vldbc.32.ip q7, t3, 0
    esp.zero.q  q4
    pie_set_sar a3, t0
    addi    t4, a0, FLAC_PIE_RICE_BATCH * 4  /* Lengths */
    esp.lp.setup    0, a2, 1f
    esp.vld.128.ip  q0, a1, 16
    esp.vcmp.lt.s32 q1, q0, q4          /* All ones where negative */
    esp.vadd.s32    q2, q0, q0
    esp.xorq    q2, q2, q1              /* Zigzag */
    esp.vsr.u32 q1, q2, rdn             /* Quotient */
    esp.andq    q2, q2, q5
    esp.orq     q2, q2, q6
    esp.vst.128.ip  q2, a0, 16
    esp.vadd.u32    q1, q1, q7          /* Code length */
1:  esp.vst.128.ip  q1, t4, 16
    addi    sp, sp, 16
    ret
    .size   micro_flac_pie_rice_codes, .-micro_flac_pie_rice_codes

    .global micro_flac_pie_write_codes
    .type   micro_flac_pie_write_codes, @function
    .align  2
micro_flac_pie_write_codes:
    mv      a3, a2
    mv      a6, a0                      /* The first code, to count from */
    mv      t6, a1
    writer_enter
    lw      t3, FLAC_PIE_RICE_BATCH * 4(a0)
    lw      t1, 0(a0)
    esp.lp.setup    0, t6, 3f
    bgeu    t3, t4, 5f
    sub     t4, t4, t3
    sll     t1, t1, t4
    or      t5, t5, t1
4:
    lw      t3, (FLAC_PIE_RICE_BATCH * 4) + 4(a0)
    lw      t1, 4(a0)
3:  addi    a0, a0, 4
    j       7f
5:
    complete_word   7f
    j       4b
7:
    writer_leave
    sub     a0, a0, a6
    srli    a0, a0, 2
    ret
    .size   micro_flac_pie_write_codes, .-micro_flac_pie_write_codes

    .option pop

#endif  /* FLAC_PIE_RICE_ENABLED */
