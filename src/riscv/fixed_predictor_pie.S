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
 * fixed_predictor_pie.S
 *
 * The FLAC encoder's fixed-predictor kernels for the ESP32-P4's PIE vector
 * extension, four samples per instruction.
 *
 * A fixed predictor's order-o residual is the o-th difference of the signal,
 * so both passes are difference sweeps over a run of samples:
 * e[i] = x[i] - x[i - 1]. The lagged vector x[i - 1 .. i + 2] is the 32-byte
 * concatenation of the previous and the current vector shifted right 12
 * bytes (esp.src.q with SAR_BYTE = 12). The two alternate between q0 and q1,
 * so a loop body handles two vectors, and each subtraction also loads the
 * vector after next into the register it frees.
 *
 * Loops are pie_loop's (pie_macros.inc): the instructions up to and including
 * the one at its label repeat.
 *
 * Register use: a0-a5 and t3-t6 address memory, t0-t2 are scratch (see
 * pie_kernels.h for what a kernel may use).
 *
 * See pie_kernels.h for the interface.
 */

#include "pie_kernels.h"

#if (FLAC_PIE_ENABLED == 1)

#include "pie_macros.inc"

    .text

/*
 * One half of a difference sweep's loop: take the difference of the current
 * vector \cur against the one before it, \prev, into \dnew, loading the
 * vector after next into \prev, and meanwhile add the magnitudes of the
 * previous difference, \dold, to the lane sums and store it. Working a
 * vector behind keeps each result two instructions away from its first use.
 */
.macro diff_abs_half cur, prev, dnew, dold
    esp.src.q   \prev, \prev, \cur
    esp.vsub.s32.ld.incp    \prev, t3, \dnew, \cur, \prev
    esp.vabs.32 q4, \dold
    esp.vadd.u32.st.incp    \dold, t4, q5, q5, q4
.endm

/* Add the magnitudes of the difference in \d to the lane sums and store it */
.macro diff_abs_finish d
    esp.vabs.32 q4, \d
    esp.vadd.u32.st.incp    \d, t4, q5, q5, q4
.endm

/*
 * One difference sweep of a2 vectors from \src into the scratch at a1,
 * adding the magnitudes to the lane sums at 0(a4). The level's previous
 * sample is at 0(a3) and is replaced by the run's last; a3 and a4 move on to
 * the next level. \src may be a1: a vector is stored only after the next two
 * are loaded.
 */
.macro diff_abs_sweep src
    mv      t3, \src
    mv      t4, a1
    esp.vldbc.32.ip q1, a3, 4           /* The previous sample, in lane 3 */
    esp.vld.128.ip  q5, a4, 0
    esp.vld.128.ip  q0, t3, 16
    addi    t5, a2, -1                  /* Vectors after the first */
    bnez    t5, 1f
    /* A single vector */
    esp.src.q   q1, q1, q0
    esp.vsub.s32    q2, q0, q1
    esp.movi.32.a   q0, t5, 3
    j       6f
1:
    /* The first difference, into q6; then the current vector is q1 */
    esp.src.q   q1, q1, q0
    esp.vsub.s32.ld.incp    q1, t3, q6, q0, q1
    addi    t5, t5, -1                  /* Vectors between the first and the last */
    srli    t6, t5, 1
    beqz    t6, 3f
    pie_loop    t6, 2f
    diff_abs_half   q1, q0, q2, q6
    esp.src.q   q1, q1, q0
    esp.vsub.s32.ld.incp    q1, t3, q6, q0, q1
    esp.vabs.32 q4, q2
2:  esp.vadd.u32.st.incp    q2, t4, q5, q5, q4
    pie_loop_end    t6
3:
    andi    t5, t5, 1
    beqz    t5, 4f
    diff_abs_half   q1, q0, q2, q6
    /* The last vector is q0, behind q1; q2 is still to be summed */
    esp.src.q   q1, q1, q0
    esp.vsub.s32    q6, q0, q1
    diff_abs_finish q2
    esp.orq     q2, q6, q6
    esp.movi.32.a   q0, t5, 3
    j       6f
4:  /* The last vector is q1, behind q0; q6 is still to be summed */
    esp.src.q   q0, q0, q1
    esp.vsub.s32    q2, q1, q0
    diff_abs_finish q6
    esp.movi.32.a   q1, t5, 3
6:
    sw      t5, -4(a3)
    diff_abs_finish q2
    esp.vst.128.ip  q5, a4, 16
.endm

    .global micro_flac_pie_scan
    .type   micro_flac_pie_scan, @function
    .align  2
micro_flac_pie_scan:
    li      t3, 12
    esp.movx.w.sar.bytes    t3

    /* Order 0: the samples themselves */
    mv      t3, a0
    addi    t4, a4, 80
    esp.vld.128.ip  q5, a4, 0
    esp.vld.128.ip  q6, t4, 0
    esp.vld.128.ip  q0, t3, 16
    addi    t5, a2, -1
    beqz    t5, 2f
    pie_loop    t5, 1f
    esp.vabs.32 q4, q0
    esp.orq     q6, q6, q0
1:  esp.vadd.u32.ld.incp    q0, t3, q5, q5, q4
    pie_loop_end    t5
2:
    esp.vabs.32 q4, q0
    esp.orq     q6, q6, q0
    esp.vadd.u32    q5, q5, q4
    esp.vst.128.ip  q6, t4, 0
    esp.vst.128.ip  q5, a4, 16

    /* Orders 1-4: src's differences into the scratch, then the scratch's own */
    diff_abs_sweep  a0
    diff_abs_sweep  a1
    diff_abs_sweep  a1
    diff_abs_sweep  a1
    ret
    .size   micro_flac_pie_scan, .-micro_flac_pie_scan

/*
 * One sweep per order.
 */
    .global micro_flac_pie_cascade
    .type   micro_flac_pie_cascade, @function
    .align  2
micro_flac_pie_cascade:
    li      t3, 12
    esp.movx.w.sar.bytes    t3
5:
    mv      t3, a0                      /* Reads run ahead of the stores at t4 */
    mv      t4, a0
    esp.vldbc.32.ip q1, a2, 4
    esp.vld.128.ip  q0, t3, 16
    addi    t5, a1, -1
    srli    t6, t5, 1
    beqz    t6, 2f
    pie_loop    t6, 1f
    esp.src.q   q1, q1, q0
    esp.vsub.s32.ld.incp    q1, t3, q2, q0, q1
    esp.vst.128.ip  q2, t4, 16
    esp.src.q   q0, q0, q1
    esp.vsub.s32.ld.incp    q0, t3, q2, q1, q0
1:  esp.vst.128.ip  q2, t4, 16
    pie_loop_end    t6
2:
    andi    t5, t5, 1
    beqz    t5, 3f
    esp.src.q   q1, q1, q0
    esp.vsub.s32.ld.incp    q1, t3, q2, q0, q1
    esp.vst.128.ip  q2, t4, 16
    esp.src.q   q0, q0, q1
    esp.vsub.s32    q2, q1, q0
    esp.movi.32.a   q1, t5, 3
    j       4f
3:
    esp.src.q   q1, q1, q0
    esp.vsub.s32    q2, q0, q1
    esp.movi.32.a   q0, t5, 3
4:
    sw      t5, -4(a2)
    esp.vst.128.ip  q2, t4, 16
    addi    a3, a3, -1
    bnez    a3, 5b
    ret
    .size   micro_flac_pie_cascade, .-micro_flac_pie_cascade

    .global micro_flac_pie_mid_side
    .type   micro_flac_pie_mid_side, @function
    .align  2
micro_flac_pie_mid_side:
    li      t3, 1
    pie_set_sar t3, t0
#if (FLAC_PIE_EARLY_CHIP == 1)
    addi    sp, sp, -16
    li      t0, -2
    sw      t0, 0(sp)
    mv      t3, sp
    esp.vldbc.32.ip q5, t3, 0           /* All but the bit the shift drops */
    addi    sp, sp, 16
#endif
    pie_loop    a2, 1f
    esp.vld.128.ip  q0, a0, 0
    esp.vld.128.ip  q1, a1, 0
    esp.vadd.s32    q2, q0, q1
    esp.vsub.s32    q4, q0, q1
#if (FLAC_PIE_EARLY_CHIP == 1)
    esp.andq        q2, q2, q5
    esp.vsr.s32     q2, q2
#else
    esp.vsr.s32     q2, q2, rdn
#endif
    esp.vst.128.ip  q4, a1, 16
1:  esp.vst.128.ip  q2, a0, 16
    pie_loop_end    a2
    ret
    .size   micro_flac_pie_mid_side, .-micro_flac_pie_mid_side

#endif  /* FLAC_PIE_ENABLED */
