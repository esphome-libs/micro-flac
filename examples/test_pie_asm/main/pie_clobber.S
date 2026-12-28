/*
 * Copyright 2026 Kevin Ahrendt
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * void test_pie_clobber(const uint8_t* bytes, uint32_t value);
 *
 * Leaves every PIE register a task can write changed: the eight vector
 * registers from the 128 bytes at `bytes` (16-byte aligned), the accumulators
 * zeroed, and SAR, SAR_BYTES, the FFT bit width and the ESP32-P4's CFG or the
 * ESP32-S3's UA_STATE from `value`.
 */

#include "xtensa/pie_kernels_xtensa.h"

#if defined(__riscv_xespv) || defined(__riscv_xesppie)

    .text
    .global test_pie_clobber
    .type   test_pie_clobber, @function
    .align  2
test_pie_clobber:
    esp.vld.128.ip  q0, a0, 16
    esp.vld.128.ip  q1, a0, 16
    esp.vld.128.ip  q2, a0, 16
    esp.vld.128.ip  q3, a0, 16
    esp.vld.128.ip  q4, a0, 16
    esp.vld.128.ip  q5, a0, 16
    esp.vld.128.ip  q6, a0, 16
    esp.vld.128.ip  q7, a0, 16
    esp.zero.qacc
    esp.zero.xacc
    andi    a2, a1, 63
    esp.movx.w.sar  a2
    srli    a1, a1, 6
    andi    a2, a1, 15
    esp.movx.w.sar.bytes    a2
    srli    a1, a1, 4
    andi    a2, a1, 15
    esp.movx.w.fft.bit.width    a2
    srli    a1, a1, 4
    esp.movx.w.cfg  a1
    ret
    .size   test_pie_clobber, .-test_pie_clobber

#endif  /* __riscv_xespv || __riscv_xesppie */

#if (FLAC_PIE_XTENSA == 1)

    .text
    .global test_pie_clobber
    .type   test_pie_clobber, @function
    .align  4
test_pie_clobber:
    entry   a1, 16
    ee.vld.128.ip   q0, a2, 16
    ee.vld.128.ip   q1, a2, 16
    ee.vld.128.ip   q2, a2, 16
    ee.vld.128.ip   q3, a2, 16
    ee.vld.128.ip   q4, a2, 16
    ee.vld.128.ip   q5, a2, 16
    ee.vld.128.ip   q6, a2, 16
    ee.vld.128.ip   q7, a2, 16
    ee.zero.qacc
    ee.zero.accx
    ssr     a3
    wur.sar_byte    a3
    wur.fft_bit_width   a3
    wur.ua_state_0  a3
    wur.ua_state_1  a3
    wur.ua_state_2  a3
    wur.ua_state_3  a3
    retw
    .size   test_pie_clobber, .-test_pie_clobber

#endif  /* FLAC_PIE_XTENSA */
