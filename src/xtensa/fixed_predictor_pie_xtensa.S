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
 * fixed_predictor_pie_xtensa.S
 *
 * The FLAC encoder's fixed-predictor kernels for the ESP32-S3's PIE vector
 * extension, four samples per instruction: riscv/fixed_predictor_pie.S for
 * this chip. See pie_kernels_xtensa.h for the interface.
 *
 * A difference sweep takes e[i] = x[i] - x[i - 1]. The lagged vector is the
 * 32-byte concatenation of the previous and the current vector shifted right
 * 12 bytes (ee.src.q with SAR_BYTE = 12). The two alternate between q0 and
 * q1, and each subtraction also loads the next vector into the register it
 * frees.
 *
 * This extension has no vector magnitude and its adds and subtracts
 * saturate signed: a magnitude is max(e, 0 - e), no difference of samples
 * of up to 25 bits saturates, and the caller empties the lane sums before
 * one could reach 2^31.
 */

#include "lpc_xtensa.h"
#include "pie_kernels_xtensa.h"

#if (FLAC_PIE_XTENSA == 1)

    .text

/* Add the magnitudes of the difference in \d to the lane sums in q5 and store it at a10 */
.macro sum_and_store d
    ee.vsubs.s32    q4, q7, \d
    ee.vmax.s32     q4, q4, \d
    ee.vadds.s32.st.incp    \d, a10, q5, q5, q4
.endm

/*
 * One difference sweep of a4 vectors from \src into the scratch at a3,
 * adding the magnitudes to the lane sums at 0(a6). The level's previous
 * sample is at 0(a5) and is replaced by the run's last; a5 and a6 move on to
 * the next level. \src may be a3: a vector is stored after the next is
 * loaded. q7 is zero.
 */
.macro diff_abs_sweep src
    mov     a9, \src
    mov     a10, a3
    ee.vldbc.32 q1, a5                 /* The previous sample, in every lane */
    ee.vld.128.ip   q5, a6, 0
    ee.vld.128.ip   q0, a9, 16
    addi    a11, a4, -1                 /* Vectors after the first */
    srli    a12, a11, 1
    loopnez a12, 1f
    ee.src.q    q1, q1, q0
    ee.vsubs.s32.ld.incp    q1, a9, q2, q0, q1
    sum_and_store   q2
    ee.src.q    q0, q0, q1
    ee.vsubs.s32.ld.incp    q0, a9, q2, q1, q0
    sum_and_store   q2
1:
    bbci    a11, 0, 2f
    /* Two vectors left: q0 and the one after it */
    ee.src.q    q1, q1, q0
    ee.vsubs.s32.ld.incp    q1, a9, q2, q0, q1
    sum_and_store   q2
    ee.src.q    q0, q0, q1
    ee.vsubs.s32    q2, q1, q0
    ee.movi.32.a    q1, a13, 3
    j       3f
2:  /* One vector left: q0 */
    ee.src.q    q1, q1, q0
    ee.vsubs.s32    q2, q0, q1
    ee.movi.32.a    q0, a13, 3
3:
    s32i    a13, a5, 0
    STORE_BARRIER
    addi    a5, a5, 4
    sum_and_store   q2
    ee.vst.128.ip   q5, a6, 16
.endm

    .global micro_flac_pie_scan
    .type   micro_flac_pie_scan, @function
    .align  4
micro_flac_pie_scan:
    entry   a1, 16
    movi    a8, 12
    wur.sar_byte    a8
    ee.zero.q   q7

    /* Order 0: the samples themselves */
    mov     a9, a2
    addi    a10, a6, 80
    ee.vld.128.ip   q5, a6, 0
    ee.vld.128.ip   q6, a10, 0
    loopnez a4, 1f
    ee.vld.128.ip   q0, a9, 16
    ee.vsubs.s32    q4, q7, q0
    ee.vmax.s32     q4, q4, q0
    ee.orq      q6, q6, q0
    ee.vadds.s32    q5, q5, q4
1:
    ee.vst.128.ip   q6, a10, 0
    ee.vst.128.ip   q5, a6, 16

    /* Orders 1-4: src's differences into the scratch, then the scratch's own */
    diff_abs_sweep  a2
    diff_abs_sweep  a3
    diff_abs_sweep  a3
    diff_abs_sweep  a3
    retw
    .size   micro_flac_pie_scan, .-micro_flac_pie_scan

    .global micro_flac_pie_cascade
    .type   micro_flac_pie_cascade, @function
    .align  4
micro_flac_pie_cascade:
    entry   a1, 16
    movi    a8, 12
    wur.sar_byte    a8
    addi    a11, a3, -1                 /* Vectors after the first */
    srli    a12, a11, 1
5:
    mov     a9, a2                      /* Reads run ahead of the stores at a10 */
    mov     a10, a2
    ee.vldbc.32 q1, a4
    ee.vld.128.ip   q0, a9, 16
    loopnez a12, 1f
    ee.src.q    q1, q1, q0
    ee.vsubs.s32.ld.incp    q1, a9, q2, q0, q1
    ee.vst.128.ip   q2, a10, 16
    ee.src.q    q0, q0, q1
    ee.vsubs.s32.ld.incp    q0, a9, q2, q1, q0
    ee.vst.128.ip   q2, a10, 16
1:
    bbci    a11, 0, 2f
    ee.src.q    q1, q1, q0
    ee.vsubs.s32.ld.incp    q1, a9, q2, q0, q1
    ee.vst.128.ip   q2, a10, 16
    ee.src.q    q0, q0, q1
    ee.vsubs.s32    q2, q1, q0
    ee.movi.32.a    q1, a13, 3
    j       3f
2:
    ee.src.q    q1, q1, q0
    ee.vsubs.s32    q2, q0, q1
    ee.movi.32.a    q0, a13, 3
3:
    s32i    a13, a4, 0
    STORE_BARRIER
    addi    a4, a4, 4
    ee.vst.128.ip   q2, a10, 16
    addi    a5, a5, -1
    bnez    a5, 5b
    retw
    .size   micro_flac_pie_cascade, .-micro_flac_pie_cascade

    .global micro_flac_pie_mid_side
    .type   micro_flac_pie_mid_side, @function
    .align  4
micro_flac_pie_mid_side:
    entry   a1, 16
    movi    a8, 1
    wsr.sar a8
    loopnez a4, 1f
    ee.vld.128.ip   q0, a2, 0
    ee.vld.128.ip   q1, a3, 0
    ee.vadds.s32    q2, q0, q1
    ee.vsubs.s32    q4, q0, q1
    ee.vsr.32       q2, q2
    ee.vst.128.ip   q4, a3, 16
    ee.vst.128.ip   q2, a2, 16
1:
    retw
    .size   micro_flac_pie_mid_side, .-micro_flac_pie_mid_side

#endif  /* FLAC_PIE_XTENSA */
