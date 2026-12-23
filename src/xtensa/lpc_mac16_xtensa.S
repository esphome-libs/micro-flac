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
 * lpc_mac16_xtensa.S
 *
 * LPC restoration on the MAC16 unit (ESP32 and ESP32-S3), whose MULA.DA.*.LDINC multiplies two
 * 16-bit halves, adds to the 40-bit accumulator and loads the next sample, all in one instruction.
 * See lpc_xtensa.h for the interface. In the comments, s[0]..s[N-1] is a sample's window of N taps
 * and s[N] its residual.
 *
 * Coefficients sit two to a register, from a8. Only m0 and m1 can feed a MAC that also loads, so
 * they take the window's samples in turn; m2 and m3 feed MACs that do not (MUL.AD, MULA.AD), which
 * start a sum or fill a gap. Each sample ends with the next one's s[0], s[1] and s[2] in m2, m0
 * and m1.
 *
 * Narrow: samples fit in 16 bits, so one pass of low halves is the whole prediction. N + 9
 * instructions a sample. A result that does not fit ends the loop.
 *
 * Split: x = high * 2^16 + low + 2^15, with high and low the signed halves of x ^ 0x8000, which is
 * how the window holds x. This is exact for every 32-bit x. One pass up the window sums the low
 * halves and one back down it the high ones. The low sum can reach 2^34, so its shift takes ACCHI
 * too. The high sum counts 2^16-fold, the 2^15 terms' sum (`bias`, already shifted) is a multiple
 * of 2^15, and the shift is at most 15, so shifting the three apart is exact. 2N + 13 instructions
 * a sample, and more from 16 taps, where the bias is on the stack; above 16, a15 points to the
 * coefficients and the pairs after the seventh are reloaded into a3 and a5, and the seventh too,
 * since ACCHI borrows its register.
 *
 * Side: the split loop, 8 instructions longer, ending at the first sample that does not fit in 32
 * bits. Its low 32 bits are right even then, so compare the top halves:
 *   d = (residual >> 16) + (high sum >> shift) - (low 32 bits of sample >> 16)
 * leaves out only the low sum and the bias. With the coefficients' absolute values adding up to
 * less than 2^(14 + shift), those are below 2^30, so |d| stays under 2^14 + 3, unless the sample
 * wrapped, which moves d by a multiple of 2^16.
 *
 * Scheduling (measured with CCOUNT on the ESP32-S3, where the loops do not stall):
 * - a MAC with a load takes one cycle, and the loaded sample is ready two instructions later
 * - RSR.ACCLO right after the last MAC does not stall; its result is ready two instructions later
 * On the ESP32 the loaded sample takes one instruction longer, and with only m0 and m1 to take
 * turns the loops stall. Instruction counts and timings leave out STORE_BARRIER.
 */

#include "lpc_xtensa.h"
#if (FLAC_LPC_XTENSA_ENABLED == 1)

.section .text
    .global restore_lpc_mac16_narrow_asm
    .type restore_lpc_mac16_narrow_asm, @function
    .align 4
restore_lpc_mac16_narrow_asm:
    entry a1, 32
    ssr a6
    mov a6, a2                              // window
    mov a7, a3                              // count
    addi a2, a2, -4                         // LDINC steps before it loads
    addi a5, a5, -4                         // the table starts at 4 taps
    movi a8, .Lnarrow_table
    addx2 a8, a5, a8
    l32i a8, a8, 0
    jx a8
    .align 4
.Lnarrow_table:
    .word .Lnarrow_4, .Lnarrow_6, .Lnarrow_8, .Lnarrow_10, .Lnarrow_12

// 4 taps
    .align 4
.Lnarrow_4:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lnarrow_4_end
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    addi a2, a2, -12                        // back to s[0]
    mula.da.ll.ldinc m2, a2, m1, a9         // tap 2, load the next sample's s[0]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load its s[1]
    l32i a4, a2, 8                          // residual
    rsr.acclo a5
    ldinc m1, a2                            // load its s[2]
    sra a5, a5                              // prediction
    add a4, a4, a5
    clamps a5, a4, 15
    bne a5, a4, .Lnarrow_4_exit             // does not fit 16 bits
    s32i a4, a2, 4
    STORE_BARRIER
.Lnarrow_4_end:
    mov a2, a7
    retw
.Lnarrow_4_exit:
    s32i a4, a2, 4
    STORE_BARRIER
    addi a2, a2, -8                         // the next window's s[0]
    sub a2, a2, a6
    srli a2, a2, 2
    retw

// 6 taps
    .align 4
.Lnarrow_6:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lnarrow_6_end
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    addi a2, a2, -20                        // back to s[0]
    mula.da.ll.ldinc m2, a2, m1, a10        // tap 4, load the next sample's s[0]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load its s[1]
    l32i a4, a2, 16                         // residual
    rsr.acclo a5
    ldinc m1, a2                            // load its s[2]
    sra a5, a5                              // prediction
    add a4, a4, a5
    clamps a5, a4, 15
    bne a5, a4, .Lnarrow_6_exit             // does not fit 16 bits
    s32i a4, a2, 12
    STORE_BARRIER
.Lnarrow_6_end:
    mov a2, a7
    retw
.Lnarrow_6_exit:
    s32i a4, a2, 12
    STORE_BARRIER
    addi a2, a2, -8                         // the next window's s[0]
    sub a2, a2, a6
    srli a2, a2, 2
    retw

// 8 taps
    .align 4
.Lnarrow_8:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lnarrow_8_end
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    addi a2, a2, -28                        // back to s[0]
    mula.da.ll.ldinc m2, a2, m1, a11        // tap 6, load the next sample's s[0]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load its s[1]
    l32i a4, a2, 24                         // residual
    rsr.acclo a5
    ldinc m1, a2                            // load its s[2]
    sra a5, a5                              // prediction
    add a4, a4, a5
    clamps a5, a4, 15
    bne a5, a4, .Lnarrow_8_exit             // does not fit 16 bits
    s32i a4, a2, 20
    STORE_BARRIER
.Lnarrow_8_end:
    mov a2, a7
    retw
.Lnarrow_8_exit:
    s32i a4, a2, 20
    STORE_BARRIER
    addi a2, a2, -8                         // the next window's s[0]
    sub a2, a2, a6
    srli a2, a2, 2
    retw

// 10 taps
    .align 4
.Lnarrow_10:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lnarrow_10_end
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    addi a2, a2, -36                        // back to s[0]
    mula.da.ll.ldinc m2, a2, m1, a12        // tap 8, load the next sample's s[0]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load its s[1]
    l32i a4, a2, 32                         // residual
    rsr.acclo a5
    ldinc m1, a2                            // load its s[2]
    sra a5, a5                              // prediction
    add a4, a4, a5
    clamps a5, a4, 15
    bne a5, a4, .Lnarrow_10_exit            // does not fit 16 bits
    s32i a4, a2, 28
    STORE_BARRIER
.Lnarrow_10_end:
    mov a2, a7
    retw
.Lnarrow_10_exit:
    s32i a4, a2, 28
    STORE_BARRIER
    addi a2, a2, -8                         // the next window's s[0]
    sub a2, a2, a6
    srli a2, a2, 2
    retw

// 12 taps
    .align 4
.Lnarrow_12:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lnarrow_12_end
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    addi a2, a2, -44                        // back to s[0]
    mula.da.ll.ldinc m2, a2, m1, a13        // tap 10, load the next sample's s[0]
    mula.da.lh.ldinc m0, a2, m0, a13        // tap 11, load its s[1]
    l32i a4, a2, 40                         // residual
    rsr.acclo a5
    ldinc m1, a2                            // load its s[2]
    sra a5, a5                              // prediction
    add a4, a4, a5
    clamps a5, a4, 15
    bne a5, a4, .Lnarrow_12_exit            // does not fit 16 bits
    s32i a4, a2, 36
    STORE_BARRIER
.Lnarrow_12_end:
    mov a2, a7
    retw
.Lnarrow_12_exit:
    s32i a4, a2, 36
    STORE_BARRIER
    addi a2, a2, -8                         // the next window's s[0]
    sub a2, a2, a6
    srli a2, a2, 2
    retw

    .size restore_lpc_mac16_narrow_asm, . - restore_lpc_mac16_narrow_asm

    .global restore_lpc_mac16_split_asm
    .type restore_lpc_mac16_split_asm, @function
    .align 4
restore_lpc_mac16_split_asm:
    entry a1, 32
    ssr a6
    s32i a7, a1, 0                          // bias
    STORE_BARRIER
    movi a8, 1
    slli a8, a8, 16
    srl a6, a8                              // 2^(16 - shift)
    addi a2, a2, -4                         // LDINC steps before it loads
    addi a5, a5, -4                         // the table starts at 4 taps
    movi a9, .Lsplit_table
    addx2 a9, a5, a9
    mov a5, a7                              // bias
    srli a7, a8, 1                          // 0x8000
    l32i a9, a9, 0
    jx a9
    .align 4
.Lsplit_table:                              // each even tap count from 4; 0 where there is no loop
    .word .Lsplit_4, .Lsplit_6, .Lsplit_8, .Lsplit_10, .Lsplit_12
    .word 0, .Lsplit_16, 0, .Lsplit_20, 0, .Lsplit_24, 0, .Lsplit_28, 0, .Lsplit_32

// 4 taps
    .align 4
.Lsplit_4:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_4_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a9         // tap 2, load s[1]
    mula.da.lh.lddec m3, a2, m0, a9         // tap 3, load s[0]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a8, m2                        // tap 1
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.ldinc m2, a2, m0, a9         // tap 3, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a9         // tap 2, load its s[1]
    mula.ad.lh a8, m3                       // tap 0
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 4                          // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    add a3, a3, a5
    add a3, a3, a15                         // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 4
    STORE_BARRIER
.Lsplit_4_end:
    retw

// 6 taps
    .align 4
.Lsplit_6:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_6_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a10        // tap 4, load s[3]
    mula.da.lh.lddec m3, a2, m0, a10        // tap 5, load s[2]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a9, m2                        // tap 3
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[1]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[0]
    mula.ad.lh a9, m3                       // tap 2
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 12                         // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    add a3, a3, a5
    add a3, a3, a15                         // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 12
    STORE_BARRIER
.Lsplit_6_end:
    retw

// 8 taps
    .align 4
.Lsplit_8:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_8_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a11        // tap 6, load s[5]
    mula.da.lh.lddec m3, a2, m0, a11        // tap 7, load s[4]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a10, m2                       // tap 5
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[3]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[2]
    mula.ad.lh a10, m3                      // tap 4
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 20                         // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    add a3, a3, a5
    add a3, a3, a15                         // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 20
    STORE_BARRIER
.Lsplit_8_end:
    retw

// 10 taps
    .align 4
.Lsplit_10:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_10_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a12        // tap 8, load s[7]
    mula.da.lh.lddec m3, a2, m0, a12        // tap 9, load s[6]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a11, m2                       // tap 7
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a12        // tap 9, load s[5]
    mula.da.hl.lddec m1, a2, m1, a12        // tap 8, load s[4]
    mula.ad.lh a11, m3                      // tap 6
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 28                         // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    add a3, a3, a5
    add a3, a3, a15                         // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 28
    STORE_BARRIER
.Lsplit_10_end:
    retw

// 12 taps
    .align 4
.Lsplit_12:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_12_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a13        // tap 10, load s[9]
    mula.da.lh.lddec m3, a2, m0, a13        // tap 11, load s[8]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a12, m2                       // tap 9
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a13        // tap 11, load s[7]
    mula.da.hl.lddec m1, a2, m1, a13        // tap 10, load s[6]
    mula.ad.lh a12, m3                      // tap 8
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[5]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[4]
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 36                         // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    add a3, a3, a5
    add a3, a3, a15                         // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 36
    STORE_BARRIER
.Lsplit_12_end:
    retw

// 16 taps
    .align 4
.Lsplit_16:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    l32i a14, a4, 24                        // coef[12], coef[13]
    l32i a15, a4, 28                        // coef[14], coef[15]
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_16_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    mula.da.ll.ldinc m1, a2, m1, a13        // tap 10, load s[12]
    mula.da.lh.ldinc m0, a2, m0, a13        // tap 11, load s[13]
    mula.da.ll.ldinc m1, a2, m1, a14        // tap 12, load s[14]
    mula.da.lh.ldinc m0, a2, m0, a14        // tap 13, load s[15]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a15        // tap 14, load s[13]
    mula.da.lh.lddec m3, a2, m0, a15        // tap 15, load s[12]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a14, m2                       // tap 13
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a15        // tap 15, load s[11]
    mula.da.hl.lddec m1, a2, m1, a15        // tap 14, load s[10]
    mula.ad.lh a14, m3                      // tap 12
    mula.da.hh.lddec m0, a2, m0, a13        // tap 11, load s[9]
    mula.da.hl.lddec m1, a2, m1, a13        // tap 10, load s[8]
    mula.da.hh.lddec m0, a2, m0, a12        // tap 9, load s[7]
    mula.da.hl.lddec m1, a2, m1, a12        // tap 8, load s[6]
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[5]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[4]
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 52                         // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    l32i a4, a1, 0                          // bias
    add a3, a3, a5
    add a3, a3, a4                          // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 52
    STORE_BARRIER
.Lsplit_16_end:
    retw

// 20 taps
    .align 4
.Lsplit_20:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    l32i a14, a4, 24                        // coef[12], coef[13]
    mov a15, a4                             // the other coefficients stay in memory
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_20_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    mula.da.ll.ldinc m1, a2, m1, a13        // tap 10, load s[12]
    mula.da.lh.ldinc m0, a2, m0, a13        // tap 11, load s[13]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.da.ll.ldinc m1, a2, m1, a14        // tap 12, load s[14]
    mula.da.lh.ldinc m0, a2, m0, a14        // tap 13, load s[15]
    l32i a5, a15, 32                        // coef[16], coef[17]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 14, load s[16]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 15, load s[17]
    l32i a3, a15, 36                        // coef[18], coef[19]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 16, load s[18]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 17, load s[19]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a3         // tap 18, load s[17]
    mula.da.lh.lddec m3, a2, m0, a3         // tap 19, load s[16]
    rsr.acclo a4
    rsr.acchi a14
    // High halves, back down it
    mul.ad.hh a5, m2                        // tap 17
    src a4, a14, a4                         // low sum >> shift
    l32i a14, a15, 24                       // coef[12], coef[13]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 19, load s[15]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 18, load s[14]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.ad.lh a5, m3                       // tap 16
    mula.da.hh.lddec m0, a2, m0, a3         // tap 15, load s[13]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 14, load s[12]
    mula.da.hh.lddec m0, a2, m0, a14        // tap 13, load s[11]
    mula.da.hl.lddec m1, a2, m1, a14        // tap 12, load s[10]
    mula.da.hh.lddec m0, a2, m0, a13        // tap 11, load s[9]
    mula.da.hl.lddec m1, a2, m1, a13        // tap 10, load s[8]
    mula.da.hh.lddec m0, a2, m0, a12        // tap 9, load s[7]
    mula.da.hl.lddec m1, a2, m1, a12        // tap 8, load s[6]
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[5]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[4]
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 68                         // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    l32i a4, a1, 0                          // bias
    add a3, a3, a5
    add a3, a3, a4                          // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 68
    STORE_BARRIER
.Lsplit_20_end:
    retw

// 24 taps
    .align 4
.Lsplit_24:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    l32i a14, a4, 24                        // coef[12], coef[13]
    mov a15, a4                             // the other coefficients stay in memory
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_24_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    mula.da.ll.ldinc m1, a2, m1, a13        // tap 10, load s[12]
    mula.da.lh.ldinc m0, a2, m0, a13        // tap 11, load s[13]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.da.ll.ldinc m1, a2, m1, a14        // tap 12, load s[14]
    mula.da.lh.ldinc m0, a2, m0, a14        // tap 13, load s[15]
    l32i a5, a15, 32                        // coef[16], coef[17]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 14, load s[16]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 15, load s[17]
    l32i a3, a15, 36                        // coef[18], coef[19]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 16, load s[18]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 17, load s[19]
    l32i a5, a15, 40                        // coef[20], coef[21]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 18, load s[20]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 19, load s[21]
    l32i a3, a15, 44                        // coef[22], coef[23]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 20, load s[22]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 21, load s[23]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a3         // tap 22, load s[21]
    mula.da.lh.lddec m3, a2, m0, a3         // tap 23, load s[20]
    rsr.acclo a4
    rsr.acchi a14
    // High halves, back down it
    mul.ad.hh a5, m2                        // tap 21
    src a4, a14, a4                         // low sum >> shift
    l32i a14, a15, 24                       // coef[12], coef[13]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 23, load s[19]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 22, load s[18]
    l32i a3, a15, 36                        // coef[18], coef[19]
    mula.ad.lh a5, m3                       // tap 20
    l32i a5, a15, 32                        // coef[16], coef[17]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 19, load s[17]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 18, load s[16]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.da.hh.lddec m0, a2, m0, a5         // tap 17, load s[15]
    mula.da.hl.lddec m1, a2, m1, a5         // tap 16, load s[14]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 15, load s[13]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 14, load s[12]
    mula.da.hh.lddec m0, a2, m0, a14        // tap 13, load s[11]
    mula.da.hl.lddec m1, a2, m1, a14        // tap 12, load s[10]
    mula.da.hh.lddec m0, a2, m0, a13        // tap 11, load s[9]
    mula.da.hl.lddec m1, a2, m1, a13        // tap 10, load s[8]
    mula.da.hh.lddec m0, a2, m0, a12        // tap 9, load s[7]
    mula.da.hl.lddec m1, a2, m1, a12        // tap 8, load s[6]
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[5]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[4]
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 84                         // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    l32i a4, a1, 0                          // bias
    add a3, a3, a5
    add a3, a3, a4                          // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 84
    STORE_BARRIER
.Lsplit_24_end:
    retw

// 28 taps
    .align 4
.Lsplit_28:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    l32i a14, a4, 24                        // coef[12], coef[13]
    mov a15, a4                             // the other coefficients stay in memory
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_28_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    mula.da.ll.ldinc m1, a2, m1, a13        // tap 10, load s[12]
    mula.da.lh.ldinc m0, a2, m0, a13        // tap 11, load s[13]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.da.ll.ldinc m1, a2, m1, a14        // tap 12, load s[14]
    mula.da.lh.ldinc m0, a2, m0, a14        // tap 13, load s[15]
    l32i a5, a15, 32                        // coef[16], coef[17]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 14, load s[16]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 15, load s[17]
    l32i a3, a15, 36                        // coef[18], coef[19]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 16, load s[18]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 17, load s[19]
    l32i a5, a15, 40                        // coef[20], coef[21]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 18, load s[20]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 19, load s[21]
    l32i a3, a15, 44                        // coef[22], coef[23]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 20, load s[22]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 21, load s[23]
    l32i a5, a15, 48                        // coef[24], coef[25]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 22, load s[24]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 23, load s[25]
    l32i a3, a15, 52                        // coef[26], coef[27]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 24, load s[26]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 25, load s[27]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a3         // tap 26, load s[25]
    mula.da.lh.lddec m3, a2, m0, a3         // tap 27, load s[24]
    rsr.acclo a4
    rsr.acchi a14
    // High halves, back down it
    mul.ad.hh a5, m2                        // tap 25
    src a4, a14, a4                         // low sum >> shift
    l32i a14, a15, 24                       // coef[12], coef[13]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 27, load s[23]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 26, load s[22]
    l32i a3, a15, 44                        // coef[22], coef[23]
    mula.ad.lh a5, m3                       // tap 24
    l32i a5, a15, 40                        // coef[20], coef[21]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 23, load s[21]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 22, load s[20]
    l32i a3, a15, 36                        // coef[18], coef[19]
    mula.da.hh.lddec m0, a2, m0, a5         // tap 21, load s[19]
    mula.da.hl.lddec m1, a2, m1, a5         // tap 20, load s[18]
    l32i a5, a15, 32                        // coef[16], coef[17]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 19, load s[17]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 18, load s[16]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.da.hh.lddec m0, a2, m0, a5         // tap 17, load s[15]
    mula.da.hl.lddec m1, a2, m1, a5         // tap 16, load s[14]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 15, load s[13]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 14, load s[12]
    mula.da.hh.lddec m0, a2, m0, a14        // tap 13, load s[11]
    mula.da.hl.lddec m1, a2, m1, a14        // tap 12, load s[10]
    mula.da.hh.lddec m0, a2, m0, a13        // tap 11, load s[9]
    mula.da.hl.lddec m1, a2, m1, a13        // tap 10, load s[8]
    mula.da.hh.lddec m0, a2, m0, a12        // tap 9, load s[7]
    mula.da.hl.lddec m1, a2, m1, a12        // tap 8, load s[6]
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[5]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[4]
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 100                        // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    l32i a4, a1, 0                          // bias
    add a3, a3, a5
    add a3, a3, a4                          // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 100
    STORE_BARRIER
.Lsplit_28_end:
    retw

// 32 taps
    .align 4
.Lsplit_32:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    l32i a14, a4, 24                        // coef[12], coef[13]
    mov a15, a4                             // the other coefficients stay in memory
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lsplit_32_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    mula.da.ll.ldinc m1, a2, m1, a13        // tap 10, load s[12]
    mula.da.lh.ldinc m0, a2, m0, a13        // tap 11, load s[13]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.da.ll.ldinc m1, a2, m1, a14        // tap 12, load s[14]
    mula.da.lh.ldinc m0, a2, m0, a14        // tap 13, load s[15]
    l32i a5, a15, 32                        // coef[16], coef[17]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 14, load s[16]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 15, load s[17]
    l32i a3, a15, 36                        // coef[18], coef[19]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 16, load s[18]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 17, load s[19]
    l32i a5, a15, 40                        // coef[20], coef[21]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 18, load s[20]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 19, load s[21]
    l32i a3, a15, 44                        // coef[22], coef[23]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 20, load s[22]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 21, load s[23]
    l32i a5, a15, 48                        // coef[24], coef[25]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 22, load s[24]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 23, load s[25]
    l32i a3, a15, 52                        // coef[26], coef[27]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 24, load s[26]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 25, load s[27]
    l32i a5, a15, 56                        // coef[28], coef[29]
    mula.da.ll.ldinc m1, a2, m1, a3         // tap 26, load s[28]
    mula.da.lh.ldinc m0, a2, m0, a3         // tap 27, load s[29]
    l32i a3, a15, 60                        // coef[30], coef[31]
    mula.da.ll.ldinc m1, a2, m1, a5         // tap 28, load s[30]
    mula.da.lh.ldinc m0, a2, m0, a5         // tap 29, load s[31]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a3         // tap 30, load s[29]
    mula.da.lh.lddec m3, a2, m0, a3         // tap 31, load s[28]
    rsr.acclo a4
    rsr.acchi a14
    // High halves, back down it
    mul.ad.hh a5, m2                        // tap 29
    src a4, a14, a4                         // low sum >> shift
    l32i a14, a15, 24                       // coef[12], coef[13]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 31, load s[27]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 30, load s[26]
    l32i a3, a15, 52                        // coef[26], coef[27]
    mula.ad.lh a5, m3                       // tap 28
    l32i a5, a15, 48                        // coef[24], coef[25]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 27, load s[25]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 26, load s[24]
    l32i a3, a15, 44                        // coef[22], coef[23]
    mula.da.hh.lddec m0, a2, m0, a5         // tap 25, load s[23]
    mula.da.hl.lddec m1, a2, m1, a5         // tap 24, load s[22]
    l32i a5, a15, 40                        // coef[20], coef[21]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 23, load s[21]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 22, load s[20]
    l32i a3, a15, 36                        // coef[18], coef[19]
    mula.da.hh.lddec m0, a2, m0, a5         // tap 21, load s[19]
    mula.da.hl.lddec m1, a2, m1, a5         // tap 20, load s[18]
    l32i a5, a15, 32                        // coef[16], coef[17]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 19, load s[17]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 18, load s[16]
    l32i a3, a15, 28                        // coef[14], coef[15]
    mula.da.hh.lddec m0, a2, m0, a5         // tap 17, load s[15]
    mula.da.hl.lddec m1, a2, m1, a5         // tap 16, load s[14]
    mula.da.hh.lddec m0, a2, m0, a3         // tap 15, load s[13]
    mula.da.hl.lddec m1, a2, m1, a3         // tap 14, load s[12]
    mula.da.hh.lddec m0, a2, m0, a14        // tap 13, load s[11]
    mula.da.hl.lddec m1, a2, m1, a14        // tap 12, load s[10]
    mula.da.hh.lddec m0, a2, m0, a13        // tap 11, load s[9]
    mula.da.hl.lddec m1, a2, m1, a13        // tap 10, load s[8]
    mula.da.hh.lddec m0, a2, m0, a12        // tap 9, load s[7]
    mula.da.hl.lddec m1, a2, m1, a12        // tap 8, load s[6]
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[5]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[4]
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    l32i a3, a2, 116                        // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    l32i a4, a1, 0                          // bias
    add a3, a3, a5
    add a3, a3, a4                          // + bias
    xor a3, a3, a7                          // split it
    s32i a3, a2, 116
    STORE_BARRIER
.Lsplit_32_end:
    retw

    .size restore_lpc_mac16_split_asm, . - restore_lpc_mac16_split_asm

    .global restore_lpc_mac16_side_asm
    .type restore_lpc_mac16_side_asm, @function
    .align 4
restore_lpc_mac16_side_asm:
    entry a1, 32
    ssr a6
    addx4 a8, a5, a2
    s32i a8, a1, 0                          // first residual
    STORE_BARRIER
    s32i a3, a1, 4                          // count
    STORE_BARRIER
    movi a8, 1
    slli a8, a8, 16
    srl a6, a8                              // 2^(16 - shift)
    addi a2, a2, -4                         // LDINC steps before it loads
    addi a5, a5, -4                         // the table starts at 4 taps
    movi a9, .Lside_table
    addx2 a9, a5, a9
    mov a5, a7                              // bias
    srli a7, a8, 1                          // 0x8000
    l32i a9, a9, 0
    jx a9
    .align 4
.Lside_table:
    .word .Lside_4, .Lside_6, .Lside_8, .Lside_10, .Lside_12

// 4 taps
    .align 4
.Lside_4:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lside_4_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a9         // tap 2, load s[1]
    mula.da.lh.lddec m3, a2, m0, a9         // tap 3, load s[0]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a8, m2                        // tap 1
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.ldinc m2, a2, m0, a9         // tap 3, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a9         // tap 2, load its s[1]
    mula.ad.lh a8, m3                       // tap 0
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    rsr.acchi a14
    l32i a3, a2, 4                          // residual
    src a14, a14, a5                        // high sum >> shift
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a4, a4, a15                         // + bias
    add a4, a4, a5                          // prediction, low 32 bits
    srai a5, a3, 16
    add a14, a14, a5
    add a3, a3, a4                          // sample, low 32 bits
    srai a5, a3, 16
    sub a14, a14, a5                        // near 0, unless the sample wrapped
    abs a14, a14
    bgeui a14, 32768, .Lside_4_exit         // needs 33 bits
    xor a3, a3, a7                          // split it
    s32i a3, a2, 4
    STORE_BARRIER
.Lside_4_end:
    l32i a2, a1, 4                          // count
    retw
.Lside_4_exit:
    addi a2, a2, 4                          // the sample that does not fit
    l32i a3, a1, 0                          // first residual
    sub a2, a2, a3
    srli a2, a2, 2
    retw

// 6 taps
    .align 4
.Lside_6:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lside_6_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a10        // tap 4, load s[3]
    mula.da.lh.lddec m3, a2, m0, a10        // tap 5, load s[2]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a9, m2                        // tap 3
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[1]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[0]
    mula.ad.lh a9, m3                       // tap 2
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    rsr.acchi a14
    l32i a3, a2, 12                         // residual
    src a14, a14, a5                        // high sum >> shift
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a4, a4, a15                         // + bias
    add a4, a4, a5                          // prediction, low 32 bits
    srai a5, a3, 16
    add a14, a14, a5
    add a3, a3, a4                          // sample, low 32 bits
    srai a5, a3, 16
    sub a14, a14, a5                        // near 0, unless the sample wrapped
    abs a14, a14
    bgeui a14, 32768, .Lside_6_exit         // needs 33 bits
    xor a3, a3, a7                          // split it
    s32i a3, a2, 12
    STORE_BARRIER
.Lside_6_end:
    l32i a2, a1, 4                          // count
    retw
.Lside_6_exit:
    addi a2, a2, 12                         // the sample that does not fit
    l32i a3, a1, 0                          // first residual
    sub a2, a2, a3
    srli a2, a2, 2
    retw

// 8 taps
    .align 4
.Lside_8:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lside_8_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a11        // tap 6, load s[5]
    mula.da.lh.lddec m3, a2, m0, a11        // tap 7, load s[4]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a10, m2                       // tap 5
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[3]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[2]
    mula.ad.lh a10, m3                      // tap 4
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    rsr.acchi a14
    l32i a3, a2, 20                         // residual
    src a14, a14, a5                        // high sum >> shift
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a4, a4, a15                         // + bias
    add a4, a4, a5                          // prediction, low 32 bits
    srai a5, a3, 16
    add a14, a14, a5
    add a3, a3, a4                          // sample, low 32 bits
    srai a5, a3, 16
    sub a14, a14, a5                        // near 0, unless the sample wrapped
    abs a14, a14
    bgeui a14, 32768, .Lside_8_exit         // needs 33 bits
    xor a3, a3, a7                          // split it
    s32i a3, a2, 20
    STORE_BARRIER
.Lside_8_end:
    l32i a2, a1, 4                          // count
    retw
.Lside_8_exit:
    addi a2, a2, 20                         // the sample that does not fit
    l32i a3, a1, 0                          // first residual
    sub a2, a2, a3
    srli a2, a2, 2
    retw

// 10 taps
    .align 4
.Lside_10:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lside_10_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a12        // tap 8, load s[7]
    mula.da.lh.lddec m3, a2, m0, a12        // tap 9, load s[6]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a11, m2                       // tap 7
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a12        // tap 9, load s[5]
    mula.da.hl.lddec m1, a2, m1, a12        // tap 8, load s[4]
    mula.ad.lh a11, m3                      // tap 6
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    rsr.acchi a14
    l32i a3, a2, 28                         // residual
    src a14, a14, a5                        // high sum >> shift
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a4, a4, a15                         // + bias
    add a4, a4, a5                          // prediction, low 32 bits
    srai a5, a3, 16
    add a14, a14, a5
    add a3, a3, a4                          // sample, low 32 bits
    srai a5, a3, 16
    sub a14, a14, a5                        // near 0, unless the sample wrapped
    abs a14, a14
    bgeui a14, 32768, .Lside_10_exit        // needs 33 bits
    xor a3, a3, a7                          // split it
    s32i a3, a2, 28
    STORE_BARRIER
.Lside_10_end:
    l32i a2, a1, 4                          // count
    retw
.Lside_10_exit:
    addi a2, a2, 28                         // the sample that does not fit
    l32i a3, a1, 0                          // first residual
    sub a2, a2, a3
    srli a2, a2, 2
    retw

// 12 taps
    .align 4
.Lside_12:
    l32i a8, a4, 0                          // coef[0], coef[1]
    l32i a9, a4, 4                          // coef[2], coef[3]
    l32i a10, a4, 8                         // coef[4], coef[5]
    l32i a11, a4, 12                        // coef[6], coef[7]
    l32i a12, a4, 16                        // coef[8], coef[9]
    l32i a13, a4, 20                        // coef[10], coef[11]
    mov a15, a5                             // bias
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
    loop a3, .Lside_12_end
    // Low halves, up the window
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    mula.da.ll.ldinc m1, a2, m1, a9         // tap 2, load s[4]
    mula.da.lh.ldinc m0, a2, m0, a9         // tap 3, load s[5]
    mula.da.ll.ldinc m1, a2, m1, a10        // tap 4, load s[6]
    mula.da.lh.ldinc m0, a2, m0, a10        // tap 5, load s[7]
    mula.da.ll.ldinc m1, a2, m1, a11        // tap 6, load s[8]
    mula.da.lh.ldinc m0, a2, m0, a11        // tap 7, load s[9]
    mula.da.ll.ldinc m1, a2, m1, a12        // tap 8, load s[10]
    mula.da.lh.ldinc m0, a2, m0, a12        // tap 9, load s[11]
    addi a2, a2, -4                         // skip the sample already in m1
    mula.da.ll.lddec m2, a2, m1, a13        // tap 10, load s[9]
    mula.da.lh.lddec m3, a2, m0, a13        // tap 11, load s[8]
    rsr.acclo a4
    rsr.acchi a5
    // High halves, back down it
    mul.ad.hh a12, m2                       // tap 9
    src a4, a5, a4                          // low sum >> shift
    mula.da.hh.lddec m0, a2, m0, a13        // tap 11, load s[7]
    mula.da.hl.lddec m1, a2, m1, a13        // tap 10, load s[6]
    mula.ad.lh a12, m3                      // tap 8
    mula.da.hh.lddec m0, a2, m0, a11        // tap 7, load s[5]
    mula.da.hl.lddec m1, a2, m1, a11        // tap 6, load s[4]
    mula.da.hh.lddec m0, a2, m0, a10        // tap 5, load s[3]
    mula.da.hl.lddec m1, a2, m1, a10        // tap 4, load s[2]
    mula.da.hh.lddec m0, a2, m0, a9         // tap 3, load s[1]
    mula.da.hl.lddec m1, a2, m1, a9         // tap 2, load s[0]
    mula.da.hh.ldinc m2, a2, m0, a8         // tap 1, load the next sample's s[0]
    mula.da.hl.ldinc m0, a2, m1, a8         // tap 0, load its s[1]
    ldinc m1, a2                            // load its s[2]
    rsr.acclo a5
    rsr.acchi a14
    l32i a3, a2, 36                         // residual
    src a14, a14, a5                        // high sum >> shift
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a4, a4, a15                         // + bias
    add a4, a4, a5                          // prediction, low 32 bits
    srai a5, a3, 16
    add a14, a14, a5
    add a3, a3, a4                          // sample, low 32 bits
    srai a5, a3, 16
    sub a14, a14, a5                        // near 0, unless the sample wrapped
    abs a14, a14
    bgeui a14, 32768, .Lside_12_exit        // needs 33 bits
    xor a3, a3, a7                          // split it
    s32i a3, a2, 36
    STORE_BARRIER
.Lside_12_end:
    l32i a2, a1, 4                          // count
    retw
.Lside_12_exit:
    addi a2, a2, 36                         // the sample that does not fit
    l32i a3, a1, 0                          // first residual
    sub a2, a2, a3
    srli a2, a2, 2
    retw

    .size restore_lpc_mac16_side_asm, . - restore_lpc_mac16_side_asm

#endif  // FLAC_LPC_XTENSA_ENABLED
