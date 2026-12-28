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
 * lpc_analysis_pie.S
 *
 * The FLAC encoder's LPC kernels for the ESP32-P4's PIE vector extension
 * on 16-bit samples, eight per instruction. All integer and exact,
 * so the encoder's output is the same with or without them.
 *
 * Both kernels pair a block of eight samples with the eight samples `lag`
 * before it. A lag that is not a whole number of blocks is the 32-byte
 * concatenation of two neighboring blocks shifted right 16 - 2 * lag bytes
 * (esp.src.q with SAR_BYTE), so nothing is loaded unaligned.
 *
 * Loops are pie_loop's (pie_macros.inc): the instructions up to and including
 * the one at its label repeat. maxu is Zbb (see pie_kernels.h).
 *
 * See pie_kernels.h for the interface.
 */

#include "pie_kernels.h"

#if (FLAC_PIE_ENABLED == 1)

#include "pie_macros.inc"

    .text
    .option push
#if (FLAC_PIE_EARLY_CHIP == 0)
    .option arch, +zbb
#endif

/*
 * Whole blocks go eight samples at a time when both pointers are on a vector
 * boundary, and the rest two at a time.
 */
    .global micro_flac_pie_narrow
    .type   micro_flac_pie_narrow, @function
    .align  2
micro_flac_pie_narrow:
    or      t3, a0, a1
    andi    t3, t3, 15
    srli    t4, a2, 3
    bnez    t3, 5f
    beqz    t4, 5f
    /* Unzipping two vectors' 16-bit halves leaves the eight low halves in the first */
    pie_loop    t4, 4f
    esp.vld.128.ip  q0, a1, 16
    esp.vld.128.ip  q1, a1, 16
    esp.vunzip.16   q0, q1
4:  esp.vst.128.ip  q0, a0, 16
    pie_loop_end    t4
    andi    a2, a2, 7
    beqz    a2, 3f
5:
    srli    t3, a2, 1
    beqz    t3, 2f
    pie_loop    t3, 1f
    lw      t0, 0(a1)
    lw      t1, 4(a1)
    addi    a1, a1, 8
    sh      t0, 0(a0)
    sh      t1, 2(a0)
1:  addi    a0, a0, 4
    pie_loop_end    t3
2:
    andi    a2, a2, 1
    beqz    a2, 3f
    lw      t0, 0(a1)
    sh      t0, 0(a0)
3:
    ret
    .size   micro_flac_pie_narrow, .-micro_flac_pie_narrow

/*
 * x * 32768 passes through the rounding shift exactly, so a weight less 32768
 * and the sample added afterwards give the same result as the weight itself,
 * which would need 17 bits at 1.0.
 *
 * The 16x16 multiplier shifts its products by SAR, so SAR is 0 for it and
 * 15 for the shift after the rounding add.
 *
 * Early chips have no rounding mode to name for that shift, so there SAR
 * stays 0 and w[i] is the high half of 2 * x[i] * weights[i] + (x[i] << 16) +
 * 32768, the same value. Adding the product twice, around the sample, keeps
 * every step within 32 bits.
 */
    .global micro_flac_pie_window
    .type   micro_flac_pie_window, @function
    .align  2
micro_flac_pie_window:
    addi    sp, sp, -16
    li      t0, 16384
    sw      t0, 0(sp)
    li      t0, -32767
    sh      t0, 4(sp)
    mv      t3, sp
    esp.vldbc.32.ip q6, t3, 4           /* The rounding add */
    esp.vldbc.16.ip q7, t3, 0           /* The lowest windowed sample */
#if (FLAC_PIE_EARLY_CHIP == 1)
    esp.vadd.s32    q6, q6, q6
    li      t5, 0
    pie_set_sar t5, t0
    pie_loop    a3, 1f
    esp.vld.128.ip  q0, a1, 16
    esp.vld.128.ip  q1, a1, 16
    esp.vunzip.16   q0, q1              /* The eight samples' low halves */
    esp.vld.128.ip  q2, a2, 16
    esp.vmul.s32.s16xs16    q4, q5, q0, q2
    esp.zero.q  q1
    esp.vzip.16 q1, q0                  /* The samples in the high halves of 32-bit lanes */
    esp.vadd.s32    q1, q1, q4
    esp.vadd.s32    q0, q0, q5
    esp.vadd.s32    q4, q4, q1
    esp.vadd.s32    q5, q5, q0
    esp.vadd.s32    q4, q4, q6
    esp.vadd.s32    q5, q5, q6
    esp.vunzip.16   q4, q5              /* The high halves, in q5 */
    esp.vmax.s16    q5, q5, q7
1:  esp.vst.128.ip  q5, a0, 16
    pie_loop_end    a3
#else
    li      t4, 15
    li      t5, 0
    mv      t6, a1                      /* The samples again, as 32-bit lanes */
    pie_loop    a3, 1f
    esp.vld.128.ip  q0, a1, 16
    esp.vld.128.ip  q1, a1, 16
    esp.vunzip.16   q0, q1              /* The eight samples' low halves */
    esp.vld.128.ip  q2, a2, 16
    pie_set_sar t5, t0
    esp.vmul.s32.s16xs16    q4, q5, q0, q2, rdn
    esp.vadd.s32    q4, q4, q6
    esp.vadd.s32    q5, q5, q6
    pie_set_sar t4, t0
    esp.vsr.s32 q4, q4, rdn
    esp.vsr.s32 q5, q5, rdn
    /* The sample is added in 32 bits: the shifted product alone can reach 32768 */
    esp.vld.128.ip  q1, t6, 16
    esp.vadd.s32    q4, q4, q1
    esp.vld.128.ip  q1, t6, 16
    esp.vadd.s32    q5, q5, q1
    esp.vunzip.16   q4, q5
    esp.vmax.s16    q4, q4, q7
1:  esp.vst.128.ip  q4, a0, 16
    pie_loop_end    a3
#endif
    addi    sp, sp, 16
    ret
    .size   micro_flac_pie_window, .-micro_flac_pie_window

/*
 * 128 samples of products under 2^30 fit XACC's 40 bits.
 */
    .global micro_flac_pie_correlate
    .type   micro_flac_pie_correlate, @function
    .align  2
micro_flac_pie_correlate:
    esp.zero.xacc
    andi    t3, a2, 7                   /* Samples past a whole block of lag */
    srli    t4, a2, 3
    slli    t4, t4, 4
    sub     t5, a0, t4                  /* The partner blocks, lag / 8 blocks back */
    bnez    t3, 2f

    /* A whole block of lag: each block against an earlier one, or itself */
    pie_loop    a1, 1f
    esp.vld.128.ip  q0, a0, 16
    esp.vld.128.ip  q1, t5, 16
1:  esp.vmulas.s16.xacc q0, q1
    pie_loop_end    a1
    j       6f

2:  /* The partner straddles two blocks, the earlier one in q0 or q1 by turns */
    slli    t3, t3, 1
    li      t4, 16
    sub     t3, t4, t3
    esp.movx.w.sar.bytes    t3
    addi    t5, t5, -16
    esp.vld.128.ip  q0, t5, 16
    esp.vld.128.ip  q1, t5, 16
    esp.vld.128.ip  q4, a0, 16
    srli    t6, a1, 1
    beqz    t6, 4f
    pie_loop    t6, 3f
    esp.src.q   q0, q0, q1
    esp.vmulas.s16.xacc.ld.ip   q5, a0, 16, q4, q0
    esp.vld.128.ip  q0, t5, 16
    esp.src.q   q1, q1, q0
    esp.vmulas.s16.xacc.ld.ip   q4, a0, 16, q5, q1
3:  esp.vld.128.ip  q1, t5, 16
    pie_loop_end    t6
4:
    andi    a1, a1, 1
    beqz    a1, 6f
    esp.src.q   q0, q0, q1
    esp.vmulas.s16.xacc q4, q0
6:
    esp.movx.r.xacc.l   a0
    esp.movx.r.xacc.h   a1
    slli    a1, a1, 24                  /* XACC's top 8 bits, sign-extended */
    srai    a1, a1, 24
    ret
    .size   micro_flac_pie_correlate, .-micro_flac_pie_correlate

/*
 * The residual kernels. For a block of eight samples, QACC's eight 64-bit
 * lanes sum coefficient j times the block lag j + 1 before, then take away
 * the block's own samples shifted up by the predictor's shift. Shifted back
 * down, rounding toward minus infinity, that is the prediction minus the
 * sample: the residual negated, saturated to 16 bits. A magnitude of 32767
 * may therefore be a larger one, and the caller redoes the run in C++.
 *
 * Early chips have no rounding mode to name for that shift, so there the
 * bits it drops are taken away first, with coefficient 12 (-1): they are the
 * lanes' low 16 bits, read by a shift of none, under a mask of 1 << shift
 * less one.
 *
 * Register use:
 *   a0  next block              q0  this block
 *   a1  blocks, then scratch    q1  the block before
 *   a7  blocks left             q2  mask (early chips, 4 or 8 terms)
 *   a3  shift                   q2  the block before that (12 terms)
 *   a4  output (residuals)      q4  scratch
 *   t1  largest magnitude       q5  coefficients 0-7
 *   t3-t6, a2, a5, s0           q6  coefficients 8-11; lane 7 is -(1 << shift),
 *                                   lane 4 is -1 (early chips)
 *       SAR_BYTE for lags 1-7   q7  ones (sum) or scratch (residuals)
 */

/* Shared entry: a0 x, a1 blocks, a2 coefficients, a3 shift */
.macro residual_entry
    addi    sp, sp, -16
    sw      s0, 12(sp)
    mv      a7, a1
    esp.vld.128.ip  q5, a2, 16
    esp.vld.128.ip  q6, a2, 16
    addi    t3, a0, -32
    esp.vld.128.ip  q2, t3, 16
    esp.vld.128.ip  q1, t3, 16
#if (FLAC_PIE_EARLY_CHIP == 1)
    li      t0, 1
    sll     t0, t0, a3
    addi    t0, t0, -1
    sh      t0, 0(sp)                   /* The mask, for residual_shift */
#endif
    li      t3, 14
    li      t4, 12
    li      t5, 10
    li      t6, 8
    li      a2, 6
    li      a5, 4
    li      s0, 2
    li      t1, 0
.endm

/* Add coefficient \index of \coeffs times the block \bytes / 2 samples behind \cur to QACC */
.macro residual_term bytes, prev, cur, coeffs, index
    esp.movx.w.sar.bytes    \bytes
    esp.src.q   q4, \prev, \cur
    esp.vsmulas.s16.qacc    q4, \coeffs, \index
.endm

/*
 * QACC's lanes shifted down by a3, rounding toward minus infinity, and
 * saturated into q4. On early chips with 12 terms, q7 is overwritten.
 */
.macro residual_shift terms
#if (FLAC_PIE_EARLY_CHIP == 1)
    li      a1, 0
    esp.srcmb.s16.qacc  q4, a1, 0
  .if \terms > 8
    mv      a1, sp
    esp.vldbc.16.ip q7, a1, 0
    esp.andq    q4, q4, q7
  .else
    esp.andq    q4, q4, q2
  .endif
    esp.vsmulas.s16.qacc    q4, q6, 4
    esp.srcmb.s16.qacc  q4, a3, 1
#else
    esp.srcmb.s16.qacc  q4, a3, 1, rdn
#endif
.endm

/* Start a loop over the blocks, for a predictor of \terms coefficients */
.macro residual_loop terms
#if (FLAC_PIE_EARLY_CHIP == 1)
  .if \terms <= 8
    mv      a1, sp
    esp.vldbc.16.ip q2, a1, 0           /* residual_shift's mask */
  .endif
#endif
    pie_loop    a7, 1f
.endm

/* A loop body's last instruction: the largest magnitude so far */
.macro residual_largest
#if (FLAC_PIE_EARLY_CHIP == 1)
    bgeu    t1, a1, 1f
    mv      t1, a1
1:
#else
1:  maxu    t1, t1, a1
#endif
    pie_loop_end    a7
.endm

/*
 * A loop body's first part: load the next block and leave its residuals,
 * negated and saturated, in q4, for a predictor of \terms coefficients
 */
.macro residual_negated terms
    esp.vld.128.ip  q0, a0, 16
    esp.zero.qacc
    residual_term   t3, q1, q0, q5, 0
    residual_term   t4, q1, q0, q5, 1
    residual_term   t5, q1, q0, q5, 2
    residual_term   t6, q1, q0, q5, 3
  .if \terms > 4
    residual_term   a2, q1, q0, q5, 4
    residual_term   a5, q1, q0, q5, 5
    residual_term   s0, q1, q0, q5, 6
    esp.vsmulas.s16.qacc    q1, q5, 7
  .endif
  .if \terms > 8
    residual_term   t3, q2, q1, q6, 0
    residual_term   t4, q2, q1, q6, 1
    residual_term   t5, q2, q1, q6, 2
    residual_term   t6, q2, q1, q6, 3
  .endif
    esp.vsmulas.s16.qacc    q0, q6, 7   /* -(sample << shift) */
    residual_shift  \terms
  .if \terms > 8
    esp.orq     q2, q1, q1
  .endif
    esp.orq     q1, q0, q0
.endm

/* A loop body's second part and end: add the magnitudes to XACC */
.macro residual_sum_tail terms
#if (FLAC_PIE_EARLY_CHIP == 1)
  .if \terms > 8
    esp.vldbc.16.ip q7, a4, 0           /* The ones, after residual_shift */
  .endif
#endif
    esp.vabs.16 q4, q4
    esp.vmulas.u16.xacc q4, q7
    esp.max.u16.a   q4, a1
    residual_largest
.endm

/* A loop body's second part and end: store the residuals as 32-bit samples */
.macro residual_emit_tail
    esp.vabs.16 q7, q4
    esp.max.u16.a   q7, a1
    esp.zero.q  q7
    esp.vsub.s16    q4, q7, q4
    esp.vext.s16    q7, q0, q4
    esp.vst.128.ip  q7, a4, 16
    esp.vst.128.ip  q0, a4, 16
    residual_largest
.endm

    .global micro_flac_pie_lpc_residual_sum
    .type   micro_flac_pie_lpc_residual_sum, @function
    .align  2
micro_flac_pie_lpc_residual_sum:
    mv      a6, a5                      /* largest */
    mv      t2, a4                      /* terms */
    residual_entry
    li      t0, 1
    sh      t0, 8(sp)
    addi    a4, sp, 8
    esp.vldbc.16.ip q7, a4, 0           /* Ones, for summing lanes into XACC */
    esp.zero.xacc
    li      t0, 8
    beq     t2, t0, .Lterms8_sum
    bltu    t2, t0, .Lterms4_sum
    j       .Lterms12_sum
.Lterms4_sum:
    residual_loop   4
    residual_negated    4
    residual_sum_tail   4
    j       .Ldone_sum
.Lterms8_sum:
    residual_loop   8
    residual_negated    8
    residual_sum_tail   8
    j       .Ldone_sum
.Lterms12_sum:
    residual_loop   12
    residual_negated    12
    residual_sum_tail   12
.Ldone_sum:
    sw      t1, 0(a6)
    esp.movx.r.xacc.l   a0
    lw      s0, 12(sp)
    addi    sp, sp, 16
    ret
    .size   micro_flac_pie_lpc_residual_sum, .-micro_flac_pie_lpc_residual_sum

    .global micro_flac_pie_lpc_residuals
    .type   micro_flac_pie_lpc_residuals, @function
    .align  2
micro_flac_pie_lpc_residuals:
    mv      t2, a4                      /* terms */
    mv      a4, a5                      /* out */
    residual_entry
    li      t0, 8
    beq     t2, t0, .Lterms8_emit
    bltu    t2, t0, .Lterms4_emit
    j       .Lterms12_emit
.Lterms4_emit:
    residual_loop   4
    residual_negated    4
    residual_emit_tail
    j       .Ldone_emit
.Lterms8_emit:
    residual_loop   8
    residual_negated    8
    residual_emit_tail
    j       .Ldone_emit
.Lterms12_emit:
    residual_loop   12
    residual_negated    12
    residual_emit_tail
.Ldone_emit:
    mv      a0, t1
    lw      s0, 12(sp)
    addi    sp, sp, 16
    ret
    .size   micro_flac_pie_lpc_residuals, .-micro_flac_pie_lpc_residuals

    .option pop

#endif  /* FLAC_PIE_ENABLED */
