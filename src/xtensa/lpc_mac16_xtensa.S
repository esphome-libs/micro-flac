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
 *
 * The loops are macros, fully unrolled for each tap count. To read one in full, disassemble the
 * object file.
 */

#include "lpc_xtensa.h"
#if (FLAC_LPC_XTENSA_ENABLED == 1)

.section .text
.altmacro                                   // for %(expression) arguments

// ------------------------------------------------------------------------------------------------
// Steps the loops share
// ------------------------------------------------------------------------------------------------
//
// Coefficient pair p is taps 2p and 2p + 1. A loop sets PAIRS, and IN_REGS, how many of them stay
// in registers, from a8 up. The rest are in memory at a15 and take turns in a3 (odd) and a5 (even).

// Refuse to assemble a loop for a tap count its registers do not allow
.macro CHECK_TAPS taps, most
    .if (\taps) < 4 || (\taps) > \most || (\taps) % 2
    .error "no loop for this tap count"
    .endif
.endm

.macro LOAD_WORD reg, base, offset
    l32i a\reg, a\base, \offset
.endm

// Load the coefficients that stay in registers
.macro LOAD_COEFFICIENTS
    .set pair, 0
    .rept IN_REGS
    LOAD_WORD %(8 + pair), 4, %(4 * pair)
    .set pair, pair + 1
    .endr
.endm

// Load a pair that does not stay in a register; nothing for one that does
.macro RELOAD pair
    .if \pair >= IN_REGS
    .if (\pair) % 2
    l32i a3, a15, 4 * (\pair)
    .else
    l32i a5, a15, 4 * (\pair)
    .endif
    .endif
.endm

// Run the macro `step` with the number of the register that holds `pair`
.macro WITH_PAIR step, pair
    .if \pair < IN_REGS
    \step %(8 + \pair)
    .elseif (\pair) % 2
    \step 3
    .else
    \step 5
    .endif
.endm

.macro LOAD_FIRST_SAMPLES
    ldinc m2, a2                            // s[0]
    ldinc m0, a2                            // s[1]
    ldinc m1, a2                            // s[2]
.endm

// Low halves of a pair, up the window. Each tap loads the sample two taps on.
.macro LOW_PAIR reg
    mula.da.ll.ldinc m1, a2, m1, a\reg
    mula.da.lh.ldinc m0, a2, m0, a\reg
.endm

// Low halves of every pair but the last. That one's MACs load differently in each loop.
.macro LOW_PAIRS
    mul.ad.ll a8, m2                        // tap 0
    mula.da.lh.ldinc m0, a2, m0, a8         // tap 1, load s[3]
    .set pair, 1
    .rept PAIRS - 2
    RELOAD %(pair + 1)
    WITH_PAIR LOW_PAIR, %(pair)
    .set pair, pair + 1
    .endr
.endm

// ------------------------------------------------------------------------------------------------
// Narrow loop
// ------------------------------------------------------------------------------------------------

.macro NARROW_LAST_PAIR reg
    mula.da.ll.ldinc m2, a2, m1, a\reg      // load the next sample's s[0]
    mula.da.lh.ldinc m0, a2, m0, a\reg      // load its s[1]
.endm

.macro NARROW_LOOP taps
    CHECK_TAPS \taps, 12
    .set PAIRS, \taps / 2
    .set IN_REGS, PAIRS
    .align 4
.Lnarrow_\taps:
    LOAD_COEFFICIENTS
    LOAD_FIRST_SAMPLES
    loop a3, .Lnarrow_\taps\()_end
    LOW_PAIRS
    addi a2, a2, 4 - 4 * \taps              // back to s[0]
    WITH_PAIR NARROW_LAST_PAIR, %(PAIRS - 1)
    l32i a4, a2, 4 * \taps - 8              // residual
    rsr.acclo a5
    ldinc m1, a2                            // load the next sample's s[2]
    sra a5, a5                              // prediction
    add a4, a4, a5
    clamps a5, a4, 15
    bne a5, a4, .Lnarrow_\taps\()_exit      // does not fit 16 bits
    s32i a4, a2, 4 * \taps - 12
    STORE_BARRIER
.Lnarrow_\taps\()_end:
    mov a2, a7
    retw
.Lnarrow_\taps\()_exit:
    s32i a4, a2, 4 * \taps - 12
    STORE_BARRIER
    addi a2, a2, -8                         // the next window's s[0]
    sub a2, a2, a6
    srli a2, a2, 2
    retw
.endm

// ------------------------------------------------------------------------------------------------
// Split and side loops
// ------------------------------------------------------------------------------------------------

// Low halves of the last pair, turning around: skip the sample already in m1, then load downwards
.macro LOW_LAST_PAIR reg
    addi a2, a2, -4
    mula.da.ll.lddec m2, a2, m1, a\reg
    mula.da.lh.lddec m3, a2, m0, a\reg
.endm

// High halves of a pair, back down the window. Each tap loads the next sample down.
.macro HIGH_PAIR reg
    mula.da.hh.lddec m0, a2, m0, a\reg
    mula.da.hl.lddec m1, a2, m1, a\reg
.endm

// High halves of the pass's last pair, loading the next sample's s[0] and s[1]
.macro HIGH_LAST_PAIR reg
    mula.da.hh.ldinc m2, a2, m0, a\reg
    mula.da.hl.ldinc m0, a2, m1, a\reg
.endm

// High halves of the pair before the window's last, whose samples LOW_LAST_PAIR left in m2 and m3.
// Its two taps go around the last pair's, which need the time to load.
.macro HIGH_ODD_TAP reg
    mul.ad.hh a\reg, m2
.endm
.macro HIGH_EVEN_TAP reg
    mula.ad.lh a\reg, m3
.endm

// Both sums of a prediction: the low halves' >> shift in a4, the high halves' in the accumulator
// and its low word in a5
.macro SPLIT_SUMS
    LOW_PAIRS
    WITH_PAIR LOW_LAST_PAIR, %(PAIRS - 1)
    rsr.acclo a4
    .if PAIRS > IN_REGS                     // a5 holds a coefficient pair: borrow the seventh's
    rsr.acchi a14
    WITH_PAIR HIGH_ODD_TAP, %(PAIRS - 2)
    src a4, a14, a4                         // low sum >> shift
    l32i a14, a15, 24
    .else
    rsr.acchi a5
    WITH_PAIR HIGH_ODD_TAP, %(PAIRS - 2)
    src a4, a5, a4                          // low sum >> shift
    .endif
    .if PAIRS == 2
    WITH_PAIR HIGH_LAST_PAIR, 1
    WITH_PAIR HIGH_EVEN_TAP, 0
    .else
    WITH_PAIR HIGH_PAIR, %(PAIRS - 1)
    RELOAD %(PAIRS - 3)
    WITH_PAIR HIGH_EVEN_TAP, %(PAIRS - 2)
    .set pair, PAIRS - 3
    .rept PAIRS - 3
    RELOAD %(pair - 1)
    WITH_PAIR HIGH_PAIR, %(pair)
    .set pair, pair - 1
    .endr
    WITH_PAIR HIGH_LAST_PAIR, 0
    .endif
    ldinc m1, a2                            // load the next sample's s[2]
    rsr.acclo a5
.endm

.macro SPLIT_LOOP taps
    CHECK_TAPS \taps, 32
    .if \taps > 12 && \taps % 4            // above 16 taps, the last pair must be in a3
    .error "no loop for this tap count"
    .endif
    .set PAIRS, \taps / 2
    .align 4
.Lsplit_\taps:
    .if \taps > 16
    .set IN_REGS, 7
    LOAD_COEFFICIENTS
    mov a15, a4                             // the other coefficients stay in memory
    .else
    .set IN_REGS, PAIRS
    LOAD_COEFFICIENTS
    .if \taps < 16
    mov a15, a5                             // bias
    .endif
    .endif
    LOAD_FIRST_SAMPLES
    loop a3, .Lsplit_\taps\()_end
    SPLIT_SUMS
    l32i a3, a2, 4 * \taps - 12             // residual
    mull a5, a5, a6                         // high sum << (16 - shift)
    add a3, a3, a4
    .if \taps < 16
    add a3, a3, a5
    add a3, a3, a15                         // + bias
    .else
    l32i a4, a1, 0                          // bias
    add a3, a3, a5
    add a3, a3, a4                          // + bias
    .endif
    xor a3, a3, a7                          // split it
    s32i a3, a2, 4 * \taps - 12
    STORE_BARRIER
.Lsplit_\taps\()_end:
    retw
.endm

.macro SIDE_LOOP taps
    CHECK_TAPS \taps, 12
    .set PAIRS, \taps / 2
    .set IN_REGS, PAIRS
    .align 4
.Lside_\taps:
    LOAD_COEFFICIENTS
    mov a15, a5                             // bias
    LOAD_FIRST_SAMPLES
    loop a3, .Lside_\taps\()_end
    SPLIT_SUMS
    rsr.acchi a14
    l32i a3, a2, 4 * \taps - 12             // residual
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
    bgeui a14, 32768, .Lside_\taps\()_exit  // needs 33 bits
    xor a3, a3, a7                          // split it
    s32i a3, a2, 4 * \taps - 12
    STORE_BARRIER
.Lside_\taps\()_end:
    l32i a2, a1, 4                          // count
    retw
.Lside_\taps\()_exit:
    addi a2, a2, 4 * \taps - 12             // the sample that does not fit
    l32i a3, a1, 0                          // first residual
    sub a2, a2, a3
    srli a2, a2, 2
    retw
.endm

// ------------------------------------------------------------------------------------------------
// Functions
// ------------------------------------------------------------------------------------------------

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

    .irp taps, 4, 6, 8, 10, 12
    NARROW_LOOP \taps
    .endr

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

    .irp taps, 4, 6, 8, 10, 12, 16, 20, 24, 28, 32
    SPLIT_LOOP \taps
    .endr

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

    .irp taps, 4, 6, 8, 10, 12
    SIDE_LOOP \taps
    .endr

    .size restore_lpc_mac16_side_asm, . - restore_lpc_mac16_side_asm

#endif  // FLAC_LPC_XTENSA_ENABLED
