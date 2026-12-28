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

#include "subframe_coding.h"

#include "compiler.h"
#include "flac_format.h"
#include "pcm_packing.h"

#include <cstddef>
#include <cstdint>

namespace micro_flac {

namespace {

// floor(log2(sum / n)), capped at RICE_PARAMETER_MAX: the largest k with
// (n << k) <= sum, or 0. msb(sum) - msb(n) narrows it to two values and one
// comparison picks, avoiding a 64-bit divide (a libcall on Xtensa).
uint8_t estimate_rice_k(uint64_t sum, uint32_t n) {
    if (sum == 0 || n == 0) {
        return 0;
    }
    const int msb_sum = 63 - static_cast<int>(clz64(sum));
    const int msb_n = 31 - static_cast<int>(clz32(n));
    const int m = msb_sum - msb_n;  // floor(log2(sum / n)) is m or m - 1
    if (m <= 0) {
        return 0;  // sum / n < 2, so k = 0 (covers m == 0's both candidates)
    }
    if (m > RICE_PARAMETER_MAX) {
        return RICE_PARAMETER_MAX;  // even m - 1 >= the cap, no need to resolve
    }
    // m <= 30 and msb(n) + m <= msb(sum) <= 63, so the shift cannot overflow.
    return (static_cast<uint64_t>(n) << m) <= sum ? static_cast<uint8_t>(m)
                                                  : static_cast<uint8_t>(m - 1);
}

}  // namespace

uint64_t estimate_rice_bits(uint64_t abs_sum, uint32_t count, uint8_t& k_out) {
    const uint8_t k0 = estimate_rice_k(abs_sum, count);
    const uint64_t doubled = abs_sum << 1;
    const uint64_t rounding = count >> 1;
    const uint64_t bits0 = static_cast<uint64_t>(count) * (k0 + 1U) + (doubled >> k0) - rounding;
    k_out = k0;
    if (k0 < RICE_PARAMETER_MAX) {
        const uint64_t bits1 =
            static_cast<uint64_t>(count) * (k0 + 2U) + (doubled >> (k0 + 1U)) - rounding;
        if (bits1 < bits0) {
            k_out = static_cast<uint8_t>(k0 + 1U);
            return bits1;
        }
    }
    return bits0;
}

#if (FLAC_PIE_RICE_ENABLED == 1)

// rice_coding_pie.S reads the writer's fields at these offsets
static_assert(offsetof(BitWriterLocal, acc) == 0 && sizeof(bit_writer_acc_t) == 4 &&
                  offsetof(BitWriterLocal, nbits) == 4 && offsetof(BitWriterLocal, pos) == 8,
              "micro_flac_pie_write_rice() must match BitWriterLocal's layout");

namespace {

// Write `count` residuals' codes through micro_flac_pie_write_rice(), with
// any longer than a word through the checked path
void write_rice_run(BitWriterLocal& bw, const int32_t* residuals, uint32_t count, uint32_t k) {
    const int32_t* const end = residuals + count;
    while (residuals != end) {
        residuals =
            micro_flac_pie_write_rice(residuals, static_cast<uint32_t>(end - residuals), k, &bw);
        if (FLAC_LIKELY(residuals == end)) {
            return;
        }
        write_rice(bw, *residuals++, static_cast<uint8_t>(k));
        if (FLAC_UNLIKELY(bw.overflow)) {
            return;
        }
    }
}

}  // namespace

// The residuals before the first 16-byte boundary and after the last whole
// vector go one at a time. Between them, at k <= 15, the vector kernel
// computes a batch of codes and lengths, which the writer then only places.
void pie_write_rice_block(BitWriterLocal& bw, const int32_t* residuals, uint32_t count,
                          uint32_t k) {
    constexpr uint32_t VECTOR_K_MAX = 15;  // micro_flac_pie_rice_codes()'s limit
    const uint32_t head = pie_head_samples(residuals, count);
    const uint32_t vectors = (count - head) / PIE_VECTOR_SAMPLES;
    if (k > VECTOR_K_MAX || vectors == 0) {
        write_rice_run(bw, residuals, count, k);
        return;
    }
    write_rice_run(bw, residuals, head, k);
    if (FLAC_UNLIKELY(bw.overflow)) {
        return;
    }
    // Codes, then lengths, then the entry the writer loads past the last
    alignas(PIE_VECTOR_BYTES) uint32_t codes[(2 * FLAC_PIE_RICE_BATCH) + PIE_VECTOR_SAMPLES];
    const int32_t* r = residuals + head;
    uint32_t left = vectors * PIE_VECTOR_SAMPLES;
    while (left != 0) {
        const uint32_t batch = (left > FLAC_PIE_RICE_BATCH) ? FLAC_PIE_RICE_BATCH : left;
        micro_flac_pie_rice_codes(codes, r, batch / PIE_VECTOR_SAMPLES, k);
        uint32_t done = 0;
        while (done < batch) {
            done += micro_flac_pie_write_codes(codes + done, batch - done, &bw);
            if (FLAC_LIKELY(done == batch)) {
                break;
            }
            write_rice(bw, r[done++], static_cast<uint8_t>(k));
            if (FLAC_UNLIKELY(bw.overflow)) {
                return;
            }
        }
        r += batch;
        left -= batch;
    }
    write_rice_run(bw, r, count - head - (vectors * PIE_VECTOR_SAMPLES), k);
}

#endif  // FLAC_PIE_RICE_ENABLED

#if (FLAC_PIE_ENABLED == 1)

namespace {

// cascade_step() for a run-time order, on the few samples the vector sweeps
// leave over
void cascade_scalar(int32_t* samples, uint32_t m, uint32_t order, int32_t* levels) {
    for (uint32_t i = 0; i < m; i++) {
        int32_t e = samples[i];
        for (uint32_t level = 0; level < order; level++) {
            const int32_t next = wsub32(e, levels[level]);
            levels[level] = e;
            e = next;
        }
        samples[i] = e;
    }
}

}  // namespace

void pie_cascade(int32_t* samples, uint32_t m, uint32_t order, Cascade& c) {
    int32_t levels[4] = {c.prev_s, c.prev_e1, c.prev_e2, c.prev_e3};
    const uint32_t head = pie_head_samples(samples, m);
    cascade_scalar(samples, head, order, levels);
    const uint32_t vectors = (m - head) / PIE_VECTOR_SAMPLES;
    if (vectors != 0) {
        micro_flac_pie_cascade(samples + head, vectors, levels, order);
    }
    const uint32_t done = head + (vectors * PIE_VECTOR_SAMPLES);
    cascade_scalar(samples + done, m - done, order, levels);
    c.prev_s = levels[0];
    c.prev_e1 = levels[1];
    c.prev_e2 = levels[2];
    c.prev_e3 = levels[3];
}

#endif  // FLAC_PIE_ENABLED

FLAC_COLD_SECTION FLAC_NOINLINE int32_t* PackedSignal::unpack32(uint32_t start, uint32_t m) const {
    const size_t frame_bytes = static_cast<size_t>(4) * this->num_channels;
    const uint8_t* src = this->input + (start * frame_bytes);
    const uint32_t shift = this->wasted;
    if (this->num_channels != 2) {
        unpack_channel32(this->buf, src, m, this->channel, this->num_channels, this->bps - shift);
    } else if (this->sig == SignalId::MID) {
        unpack_mid32(this->buf, src, m, this->bps, shift);
    } else if (this->sig == SignalId::SIDE) {
        unpack_side32(this->buf, src, m, this->bps, shift);
    } else {
        const uint32_t ch = (this->sig == SignalId::RIGHT) ? 1 : 0;
        unpack_channel32(this->buf, src, m, ch, 2, this->bps - shift);
    }
    return this->buf;
}

FLAC_NOINLINE void write_warmup(BitWriterLocal& bw, const PackedSignal& signal, uint32_t order,
                                uint8_t bps8) {
    for (uint32_t i = 0; i < order; i++) {
        write_sample(bw, signal.warmup_sample(i), bps8);
    }
}

}  // namespace micro_flac
