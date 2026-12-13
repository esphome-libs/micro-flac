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
 * lpc_analysis_pie_xtensa.S
 *
 * The FLAC encoder's LPC kernels for the ESP32-S3's PIE vector extension, on
 * 16-bit samples, eight per instruction: riscv/lpc_analysis_pie.S for this
 * chip. See pie_kernels_xtensa.h for the interface. All integer and exact.
 *
 * A block of eight samples is paired with the eight samples `lag` before
 * it: the 32-byte concatenation of two neighboring blocks shifted right
 * 16 - 2 * lag bytes (ee.src.q with SAR_BYTE), so nothing is loaded
 * unaligned.
 *
 * QACC's eight 40-bit lanes take the products; ee.srcmb.s16.qacc shifts
 * them down, rounding toward minus infinity, and saturates to 16 bits.
 */

#include "lpc_xtensa.h"
#include "pie_kernels_xtensa.h"

#if (FLAC_PIE_XTENSA == 1)

    .text

/*
 * Whole vectors go eight samples at a time when both pointers are aligned.
 */
    .global micro_flac_pie_narrow
    .type   micro_flac_pie_narrow, @function
    .align  4
micro_flac_pie_narrow:
    entry   a1, 16
    or      a8, a2, a3
    extui   a8, a8, 0, 4
    srli    a9, a4, 3
    bnez    a8, 2f
    /* Unzipping two vectors' 16-bit halves leaves the eight low halves in the first */
    loopnez a9, 1f
    ee.vld.128.ip   q0, a3, 16
    ee.vld.128.ip   q1, a3, 16
    ee.vunzip.16    q0, q1
    ee.vst.128.ip   q0, a2, 16
1:
    extui   a4, a4, 0, 3
2:
    loopnez a4, 3f
    l32i    a8, a3, 0
    addi    a3, a3, 4
    s16i    a8, a2, 0
    STORE_BARRIER
    addi    a2, a2, 2
3:
    retw
    .size   micro_flac_pie_narrow, .-micro_flac_pie_narrow

/*
 * QACC starts at the rounding term and takes the sample times the weight and
 * twice times 16384, which the shift turns back into the sample itself.
 */
    .global micro_flac_pie_window
    .type   micro_flac_pie_window, @function
    .align  4
micro_flac_pie_window:
    entry   a1, 48
    movi    a8, 1
    slli    a8, a8, 14
    s16i    a8, a1, 0
    STORE_BARRIER
    s16i    a8, a1, 2
    STORE_BARRIER
    s16i    a8, a1, 4
    STORE_BARRIER
    s16i    a8, a1, 6
    STORE_BARRIER
    s16i    a8, a1, 8
    STORE_BARRIER
    s16i    a8, a1, 10
    STORE_BARRIER
    s16i    a8, a1, 12
    STORE_BARRIER
    s16i    a8, a1, 14
    STORE_BARRIER
    movi    a8, -32767
    s16i    a8, a1, 16
    STORE_BARRIER
    mov     a9, a1
    ee.vldbc.16.ip  q7, a9, 16          /* 16384 */
    ee.vldbc.16.ip  q5, a9, 0           /* The lowest windowed sample */
    movi    a10, 15
    loopnez a5, 1f
    ee.vld.128.ip   q0, a3, 16
    ee.vld.128.ip   q1, a3, 16
    ee.vunzip.16    q0, q1              /* The eight samples' low halves */
    ee.vld.128.ip   q2, a4, 16
    ee.ldqa.s16.128.ip  a1, 0           /* The rounding term */
    ee.vmulas.s16.qacc  q0, q2
    ee.vmulas.s16.qacc  q0, q7
    ee.vmulas.s16.qacc  q0, q7
    ee.srcmb.s16.qacc   q4, a10, 0
    ee.vmax.s16     q4, q4, q5
    ee.vst.128.ip   q4, a2, 16
1:
    retw
    .size   micro_flac_pie_window, .-micro_flac_pie_window

/*
 * 128 samples of products under 2^30 fit ACCX's 40 bits.
 */
    .global micro_flac_pie_correlate
    .type   micro_flac_pie_correlate, @function
    .align  4
micro_flac_pie_correlate:
    entry   a1, 16
    ee.zero.accx
    extui   a8, a4, 0, 3                /* Samples past a whole block of lag */
    srli    a9, a4, 3
    slli    a9, a9, 4
    sub     a10, a2, a9                 /* The partner blocks, lag / 8 blocks back */
    bnez    a8, 2f

    /* A whole block of lag: each block against an earlier one, or itself */
    loopnez a3, 1f
    ee.vld.128.ip   q0, a2, 16
    ee.vld.128.ip   q1, a10, 16
    ee.vmulas.s16.accx  q0, q1
1:
    j       6f

2:  /* The partner straddles two blocks, the earlier one in q0 or q1 by turns */
    slli    a8, a8, 1
    movi    a9, 16
    sub     a8, a9, a8
    wur.sar_byte    a8
    addi    a10, a10, -16
    ee.vld.128.ip   q0, a10, 16
    ee.vld.128.ip   q1, a10, 16
    ee.vld.128.ip   q4, a2, 16
    srli    a11, a3, 1
    loopnez a11, 4f
    ee.src.q    q0, q0, q1
    ee.vmulas.s16.accx.ld.ip    q5, a2, 16, q4, q0
    ee.vld.128.ip   q0, a10, 16
    ee.src.q    q1, q1, q0
    ee.vmulas.s16.accx.ld.ip    q4, a2, 16, q5, q1
    ee.vld.128.ip   q1, a10, 16
4:
    bbci    a3, 0, 6f
    ee.src.q    q0, q0, q1
    ee.vmulas.s16.accx  q4, q0
6:
    rur.accx_0  a2
    rur.accx_1  a3
    sext    a3, a3, 7                   /* ACCX's top 8 bits, sign-extended */
    retw
    .size   micro_flac_pie_correlate, .-micro_flac_pie_correlate

/*
 * The residual kernels. For a block of eight samples, QACC sums coefficient
 * j times the block lag j + 1 before, then takes away the block's own
 * samples shifted up by the predictor's shift. Shifted back down, that is
 * the prediction minus the sample: the residual negated, saturated to 16
 * bits. A magnitude of 32767 may therefore be a larger one, and the caller
 * redoes the run in C++.
 *
 * Register use:
 *   a2  next block              q0  this block, then scratch
 *   a3  blocks                  q1  the block before
 *   a5  shift                   q2  the block before that (12 terms)
 *   a7  largest or output       q3  largest magnitudes
 *   a8-a14                      q4  scratch
 *       SAR_BYTE for lags 1-7   q5  coefficients 0-7
 *   a4, a6, a15  scratch        q6  coefficients 8-11; lane 7 is -(1 << shift)
 *                               q7  ones (sum) or scratch (residuals)
 */

/* Shared entry: a2 x, a4 coefficients */
.macro residual_entry
    entry   a1, 32
    ee.vld.128.ip   q5, a4, 16
    ee.vld.128.ip   q6, a4, 16
    addi    a15, a2, -32
    ee.vld.128.ip   q2, a15, 16
    ee.vld.128.ip   q1, a15, 16
    movi    a8, 14
    movi    a9, 12
    movi    a10, 10
    movi    a11, 8
    movi    a12, 6
    movi    a13, 4
    movi    a14, 2
    ee.zero.q   q3
.endm

/* Add coefficient \index of \coeffs times the block \bytes / 2 samples behind \cur to QACC */
.macro residual_term bytes, prev, cur, coeffs, index
    wur.sar_byte    \bytes
    ee.src.q    q4, \prev, \cur
    ee.vsmulas.s16.qacc q4, \coeffs, \index
.endm

/*
 * A loop body's first part: load the next block and leave its residuals,
 * negated and saturated, in q4, and zero in q0, for a predictor of \terms
 * coefficients
 */
.macro residual_negated terms
    ee.vld.128.ip   q0, a2, 16
    ee.zero.qacc
    residual_term   a8, q1, q0, q5, 0
    residual_term   a9, q1, q0, q5, 1
    residual_term   a10, q1, q0, q5, 2
    residual_term   a11, q1, q0, q5, 3
  .if \terms > 4
    residual_term   a12, q1, q0, q5, 4
    residual_term   a13, q1, q0, q5, 5
    residual_term   a14, q1, q0, q5, 6
    ee.vsmulas.s16.qacc q1, q5, 7
  .endif
  .if \terms > 8
    residual_term   a8, q2, q1, q6, 0
    residual_term   a9, q2, q1, q6, 1
    residual_term   a10, q2, q1, q6, 2
    residual_term   a11, q2, q1, q6, 3
  .endif
    ee.vsmulas.s16.qacc q0, q6, 7       /* -(sample << shift) */
    ee.srcmb.s16.qacc   q4, a5, 0
  .if \terms > 8
    ee.orq      q2, q1, q1
  .endif
    ee.orq      q1, q0, q0
    ee.zero.q   q0
.endm

/* A loop body's second part: add the magnitudes to ACCX */
.macro residual_sum_tail
    ee.vsubs.s16    q0, q0, q4
    ee.vmax.s16     q4, q4, q0          /* Magnitude */
    ee.vmulas.s16.accx  q4, q7
    ee.vmax.s16     q3, q3, q4
.endm

/* A loop body's second part: store the residuals as 32-bit samples */
.macro residual_emit_tail
    ee.vsubs.s16    q7, q0, q4          /* The residual */
    ee.vmax.s16     q4, q4, q7          /* Magnitude */
    ee.vmax.s16     q3, q3, q4
    ee.vcmp.lt.s16  q4, q7, q0          /* Its sign, as the upper halves */
    ee.vzip.16      q7, q4
    ee.vst.128.ip   q7, a7, 16
    ee.vst.128.ip   q4, a7, 16
.endm

/* a4 = the largest of q3's eight magnitudes */
.macro residual_largest
    ee.vst.128.ip   q3, a1, 0
    l16ui   a4, a1, 0
  .irp offset, 2, 4, 6, 8, 10, 12, 14
    l16ui   a6, a1, \offset
    maxu    a4, a4, a6
  .endr
.endm

    .global micro_flac_pie_lpc_residual_sum
    .type   micro_flac_pie_lpc_residual_sum, @function
    .align  4
micro_flac_pie_lpc_residual_sum:
    residual_entry
    movi    a15, 1
    s16i    a15, a1, 0
    STORE_BARRIER
    ee.vldbc.16 q7, a1                  /* Ones, for summing lanes into ACCX */
    ee.zero.accx
    beqi    a6, 8, .Lterms8_sum
    bltui   a6, 8, .Lterms4_sum
    j       .Lterms12_sum
.Lterms4_sum:
    loopnez a3, 1f
    residual_negated    4
    residual_sum_tail
1:
    j       .Ldone_sum
.Lterms8_sum:
    loopnez a3, 1f
    residual_negated    8
    residual_sum_tail
1:
    j       .Ldone_sum
.Lterms12_sum:
    loopnez a3, 1f
    residual_negated    12
    residual_sum_tail
1:
.Ldone_sum:
    residual_largest
    s32i    a4, a7, 0
    STORE_BARRIER
    rur.accx_0  a2
    retw
    .size   micro_flac_pie_lpc_residual_sum, .-micro_flac_pie_lpc_residual_sum

    .global micro_flac_pie_lpc_residuals
    .type   micro_flac_pie_lpc_residuals, @function
    .align  4
micro_flac_pie_lpc_residuals:
    residual_entry
    beqi    a6, 8, .Lterms8_emit
    bltui   a6, 8, .Lterms4_emit
    j       .Lterms12_emit
.Lterms4_emit:
    loopnez a3, 1f
    residual_negated    4
    residual_emit_tail
1:
    j       .Ldone_emit
.Lterms8_emit:
    loopnez a3, 1f
    residual_negated    8
    residual_emit_tail
1:
    j       .Ldone_emit
.Lterms12_emit:
    loopnez a3, 1f
    residual_negated    12
    residual_emit_tail
1:
.Ldone_emit:
    residual_largest
    mov     a2, a4
    retw
    .size   micro_flac_pie_lpc_residuals, .-micro_flac_pie_lpc_residuals

#endif  /* FLAC_PIE_XTENSA */
