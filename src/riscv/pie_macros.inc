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

/*
 * pie_macros.inc
 *
 * Assembler macros shared by the ESP32-P4 PIE kernels.
 */

/*
 * Set SAR, the bit count the vector shifts and multiplies take, to \reg's
 * value, 0 to 15, using \tmp. ESP-IDF v5.5 restores a task's SAR from the
 * field it saved the FFT bit width in, and the FFT bit width from SAR's
 * (fixed in v6.1), so a kernel preempted by another task that uses PIE would
 * come back to the wrong SAR. With both registers holding the value, the
 * swap changes nothing. Interrupts are off for the two writes, or a
 * preemption between them could swap one value away again. SAR_BYTE is
 * restored correctly.
 */
.macro pie_set_sar reg, tmp
    csrrci  \tmp, mstatus, 8            /* MIE */
    esp.movx.w.sar  \reg
    esp.movx.w.fft.bit.width    \reg
    andi    \tmp, \tmp, 8
    csrs    mstatus, \tmp
.endm

/*
 * Repeat the instructions that follow, up to and including the one at \end,
 * \count >= 1 times; pie_loop_end, with the same \count, goes right after
 * that one. A hardware loop where the chip has a working one (see
 * pie_kernels.h), else a branch that counts \count down to zero. Local
 * label 9 is the macros'.
 */
.macro pie_loop count, end
#if (FLAC_PIE_EARLY_CHIP == 1)
9:
#else
    esp.lp.setup    0, \count, \end
#endif
.endm

.macro pie_loop_end count
#if (FLAC_PIE_EARLY_CHIP == 1)
    addi    \count, \count, -1
    bnez    \count, 9b
#endif
.endm
