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
 * pcm_unpacking_pie.S
 *
 * The FLAC encoder's unpacking kernels for the ESP32-P4: packed 16- and
 * 24-bit PCM into runs of 32-bit samples, one run per channel.
 *
 * Loops are pie_loop's (pie_macros.inc): the instructions up to and including
 * the one at its label repeat.
 *
 * See pie_kernels.h for the interface.
 */

#include "pie_kernels.h"

#if (FLAC_PIE_ENABLED == 1)

#include "pie_macros.inc"

    .text

/*
 * Plain RISC-V, two samples a pass so each load is ahead of its use.
 */
    .global micro_flac_pie_unpack_16bit_channel
    .type   micro_flac_pie_unpack_16bit_channel, @function
    .align  2
micro_flac_pie_unpack_16bit_channel:
    srli    t3, a2, 1
    beqz    t3, 2f
    beqz    a4, 4f
    pie_loop    t3, 1f
    lh      t0, 0(a1)
    add     a1, a1, a3
    lh      t1, 0(a1)
    add     a1, a1, a3
    sra     t0, t0, a4
    sw      t0, 0(a0)
    sra     t1, t1, a4
    sw      t1, 4(a0)
1:  addi    a0, a0, 8
    pie_loop_end    t3
2:
    andi    a2, a2, 1
    beqz    a2, 3f
    lh      t0, 0(a1)
    sra     t0, t0, a4
    sw      t0, 0(a0)
3:
    ret

4:  /* No shift: a full-depth channel without wasted bits */
    pie_loop    t3, 5f
    lh      t0, 0(a1)
    add     a1, a1, a3
    lh      t1, 0(a1)
    add     a1, a1, a3
    sw      t0, 0(a0)
    sw      t1, 4(a0)
5:  addi    a0, a0, 8
    pie_loop_end    t3
    j       2b
    .size   micro_flac_pie_unpack_16bit_channel, .-micro_flac_pie_unpack_16bit_channel

/*
 * Plain RISC-V. With an even stride every sample has src's alignment, and is
 * read as a 16-bit load beside an 8-bit one: the low two bytes and the signed
 * top byte from an even address, the low byte and the signed top two from an
 * odd one. An odd stride takes three byte loads.
 */
    .global micro_flac_pie_unpack_24bit_channel
    .type   micro_flac_pie_unpack_24bit_channel, @function
    .align  2
micro_flac_pie_unpack_24bit_channel:
    andi    t0, a3, 1
    bnez    t0, 5f
    andi    t0, a1, 1
    bnez    t0, 3f

    /* Even addresses */
    pie_loop    a2, 1f
    lhu     t0, 0(a1)
    lb      t1, 2(a1)
    add     a1, a1, a3
    slli    t1, t1, 16
    or      t0, t0, t1
    sra     t0, t0, a4
    sw      t0, 0(a0)
1:  addi    a0, a0, 4
    pie_loop_end    a2
    ret

3:  /* Odd addresses */
    pie_loop    a2, 4f
    lbu     t0, 0(a1)
    lh      t1, 1(a1)
    add     a1, a1, a3
    slli    t1, t1, 8
    or      t0, t0, t1
    sra     t0, t0, a4
    sw      t0, 0(a0)
4:  addi    a0, a0, 4
    pie_loop_end    a2
    ret

5:  /* An odd stride: bytes */
    pie_loop    a2, 6f
    lbu     t0, 0(a1)
    lbu     t1, 1(a1)
    lb      t2, 2(a1)
    add     a1, a1, a3
    slli    t1, t1, 8
    slli    t2, t2, 16
    or      t0, t0, t1
    or      t0, t0, t2
    sra     t0, t0, a4
    sw      t0, 0(a0)
6:  addi    a0, a0, 4
    pie_loop_end    a2
    ret
    .size   micro_flac_pie_unpack_24bit_channel, .-micro_flac_pie_unpack_24bit_channel

#endif  /* FLAC_PIE_ENABLED */
