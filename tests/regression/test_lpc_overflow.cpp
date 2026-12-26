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

// Regression test for overflow in LPC and fixed-predictor restoration.
//
// Each LPC case is a one-frame native FLAC stream whose subframe is well formed
// (valid CRCs, legal precision and shift) but whose coefficients, warm-up
// samples and residuals drive the restored signal past its bit depth, so the
// prediction overflows. Such a frame reaches restore_lpc() from any corrupt or
// hostile stream. The LPC cases cover every restore_lpc() path: the 32-bit and
// 64-bit accumulators, each through an unrolled order (<= 12) and the generic
// loop (order 32), plus the int64_t buffer of a 32-bit stream's 33-bit side
// channel.
//
// The decoder must decode each frame without undefined behavior: built with
// UBSan (the default here, -fno-sanitize-recover), a signed overflow aborts the
// test. The garbage samples themselves are not checked; only that the frame
// decodes and its warm-up samples come out unchanged.
//
// Fixed subframes overflow the same way, but restore_fixed() must also be exact
// modulo 2^32 or 2^64: a 32-bit stream's intermediate sums wrap in valid frames
// too. It is called directly and checked against the RFC's formulas, at lengths
// down to the predictor order.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "crc.h"
#include "lpc.h"
#include "micro_flac/flac_decoder.h"

#include <cstdint>
#include <cstdio>
#include <random>
#include <type_traits>
#include <vector>

using micro_flac::calculate_crc8;
using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;
using micro_flac::update_crc16;

namespace {

int g_failures = 0;

#define EXPECT(cond, ...)                                    \
    do {                                                     \
        if (!(cond)) {                                       \
            std::printf("FAIL %s:%d: ", __func__, __LINE__); \
            std::printf(__VA_ARGS__);                        \
            std::printf("\n");                               \
            ++g_failures;                                    \
        }                                                    \
    } while (0)

constexpr uint32_t BLOCK_SIZE = 64;
constexpr uint32_t SAMPLE_RATE = 44100;
constexpr uint32_t MAX_PRECISION = 15;
constexpr int32_t MAX_COEF = (1 << (MAX_PRECISION - 1)) - 1;  // 16383
constexpr int32_t MAX_ESCAPED_RESIDUAL = (1 << 30) - 1;       // 31-bit escape
constexpr uint32_t ESCAPE_BITS_MAX = 31;

class BitWriter {
public:
    void put(uint64_t value, uint32_t bits) {
        for (uint32_t i = bits; i-- > 0;) {
            this->acc_ = static_cast<uint8_t>((this->acc_ << 1) | ((value >> i) & 1));
            if (++this->num_bits_ == 8) {
                this->bytes_.push_back(this->acc_);
                this->acc_ = 0;
                this->num_bits_ = 0;
            }
        }
    }
    void put_signed(int64_t value, uint32_t bits) {
        this->put(static_cast<uint64_t>(value), bits);
    }
    void align() {
        while (this->num_bits_ != 0) {
            this->put(0, 1);
        }
    }
    std::vector<uint8_t>& bytes() {
        return this->bytes_;
    }

private:
    std::vector<uint8_t> bytes_;
    uint8_t acc_ = 0;
    uint32_t num_bits_ = 0;
};

struct LpcCase {
    const char* name = nullptr;
    uint32_t bits_per_sample = 0;
    bool wide_side = false;  // stereo left/side at 32 bits: LPC on the 33-bit side channel
    uint32_t precision = 0;
    int32_t shift = 0;
    std::vector<int32_t> coefs;   // bitstream order: coefs[0] weights the newest sample
    std::vector<int64_t> warmup;  // one per coefficient
    uint32_t residual_bits = 0;   // escape width; 0 codes all-zero residuals
    int32_t residual = 0;         // every residual's value
};

void append_be(std::vector<uint8_t>& out, uint64_t value, size_t num_bytes) {
    for (size_t i = 0; i < num_bytes; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * (num_bytes - 1 - i))));
    }
}

void write_lpc_subframe(BitWriter& bw, const LpcCase& c, uint32_t subframe_bps) {
    const uint32_t order = static_cast<uint32_t>(c.coefs.size());
    bw.put(0, 1);
    bw.put(0x20 | (order - 1), 6);  // LPC subframe of this order
    bw.put(0, 1);                   // no wasted bits
    for (int64_t w : c.warmup) {
        bw.put_signed(w, subframe_bps);
    }
    bw.put(c.precision - 1, 4);
    bw.put_signed(c.shift, 5);
    for (int32_t coef : c.coefs) {
        bw.put_signed(coef, c.precision);
    }
    bw.put(0, 2);   // Rice coding, 4-bit parameters
    bw.put(0, 4);   // partition order 0
    bw.put(15, 4);  // escape: residuals stored raw
    bw.put(c.residual_bits, 5);
    if (c.residual_bits > 0) {
        for (uint32_t i = order; i < BLOCK_SIZE; ++i) {
            bw.put_signed(c.residual, c.residual_bits);
        }
    }
}

std::vector<uint8_t> build_stream(const LpcCase& c) {
    const uint32_t channels = c.wide_side ? 2 : 1;
    std::vector<uint8_t> out = {'f', 'L', 'a', 'C'};
    out.push_back(0x80);  // last metadata block | STREAMINFO
    append_be(out, 34, 3);
    append_be(out, BLOCK_SIZE, 2);  // min block size
    append_be(out, BLOCK_SIZE, 2);  // max block size
    append_be(out, 0, 6);           // min/max frame size unknown
    // sample_rate(20) | channels-1(3) | bps-1(5) | total_samples(36)
    const uint64_t packed = (static_cast<uint64_t>(SAMPLE_RATE) << 44) |
                            (static_cast<uint64_t>(channels - 1) << 41) |
                            (static_cast<uint64_t>(c.bits_per_sample - 1) << 36) | BLOCK_SIZE;
    append_be(out, packed, 8);
    out.insert(out.end(), 16, 0x00);  // MD5 unknown

    BitWriter bw;
    bw.put(0xFFF8, 16);              // sync + fixed block size strategy
    bw.put(6, 4);                    // block size: 8-bit (size - 1) after the coded number
    bw.put(9, 4);                    // 44.1 kHz
    bw.put(c.wide_side ? 8 : 0, 4);  // left/side or mono
    bw.put(0, 3);                    // bit depth from STREAMINFO
    bw.put(0, 1);
    bw.put(0, 8);               // frame number 0
    bw.put(BLOCK_SIZE - 1, 8);  // block size - 1
    bw.put(calculate_crc8(bw.bytes().data(), bw.bytes().size()), 8);

    if (c.wide_side) {
        bw.put(0, 8);                  // left: CONSTANT subframe
        bw.put(0, c.bits_per_sample);  // of value 0
        write_lpc_subframe(bw, c, c.bits_per_sample + 1);
    } else {
        write_lpc_subframe(bw, c, c.bits_per_sample);
    }
    bw.align();
    bw.put(update_crc16(0, bw.bytes().data(), bw.bytes().size()), 16);

    out.insert(out.end(), bw.bytes().begin(), bw.bytes().end());
    return out;
}

void test_case(const LpcCase& c) {
    const std::vector<uint8_t> stream = build_stream(c);
    const uint32_t channels = c.wide_side ? 2 : 1;
    std::vector<int32_t> output(BLOCK_SIZE * channels);

    FLACDecoder decoder;
    size_t pos = 0;
    bool decoded_frame = false;
    for (int calls = 0; calls < 8 && pos < stream.size(); ++calls) {
        size_t bytes_consumed = 0;
        size_t samples_decoded = 0;
        FLACDecoderResult result =
            decoder.decode(stream.data() + pos, stream.size() - pos, output.data(), output.size(),
                           bytes_consumed, samples_decoded);
        pos += bytes_consumed;
        if (result == micro_flac::FLAC_DECODER_SUCCESS) {
            EXPECT(samples_decoded == BLOCK_SIZE * channels, "%s: decoded %zu samples, expected %u",
                   c.name, samples_decoded, static_cast<unsigned>(BLOCK_SIZE * channels));
            decoded_frame = true;
            break;
        }
        EXPECT(result >= 0, "%s: decode() returned %d", c.name, static_cast<int>(result));
        if (result < 0) {
            return;
        }
    }
    EXPECT(decoded_frame, "%s: frame never decoded", c.name);
    if (!decoded_frame) {
        return;
    }

    // Warm-up samples pass through restoration unchanged. 32-bit output is left-justified; for
    // the wide case, right = left - side = -side, truncated to 32 bits.
    const uint32_t justify = 32 - c.bits_per_sample;
    for (size_t i = 0; i < c.warmup.size(); ++i) {
        const int64_t raw = c.wide_side ? output[i * 2 + 1] : output[i];
        const int32_t expected =
            c.wide_side ? static_cast<int32_t>(0U - static_cast<uint32_t>(c.warmup[i]))
                        : static_cast<int32_t>(static_cast<uint32_t>(c.warmup[i]) << justify);
        EXPECT(raw == expected, "%s: warm-up sample %zu is %lld, expected %d", c.name, i,
               static_cast<long long>(raw), static_cast<int>(expected));
    }
}

std::vector<int32_t> repeat(int32_t value, size_t count) {
    return std::vector<int32_t>(count, value);
}

std::vector<int64_t> repeat64(int64_t value, size_t count) {
    return std::vector<int64_t>(count, value);
}

std::vector<int32_t> newest_only(int32_t value, size_t order) {
    std::vector<int32_t> coefs(order, 0);
    coefs[0] = value;
    return coefs;
}

// Random samples and residuals over the whole range of SampleT: they wrap at every order above 0,
// and with int64_t the differences do not fit in 32 bits, as a 33-bit side channel's may not
template <typename SampleT>
void test_fixed(const char* name) {
    using Unsigned = typename std::make_unsigned<SampleT>::type;
    // RFC 9639 Section 9.2.5, newest sample first
    static const int32_t COEFS[5][4] = {
        {0, 0, 0, 0}, {1, 0, 0, 0}, {2, -1, 0, 0}, {3, -3, 1, 0}, {4, -6, 4, -1}};

    std::mt19937_64 rng(1);
    for (uint32_t order = 0; order <= 4; ++order) {
        for (size_t length = order > 0 ? order : 1; length <= BLOCK_SIZE; ++length) {
            std::vector<SampleT> buffer(length);
            for (SampleT& value : buffer) {
                value = static_cast<SampleT>(rng());
            }
            std::vector<SampleT> expected = buffer;
            for (size_t i = order; i < length; ++i) {
                Unsigned sum = static_cast<Unsigned>(expected[i]);
                for (uint32_t k = 0; k < order; ++k) {
                    sum += static_cast<Unsigned>(COEFS[order][k]) *
                           static_cast<Unsigned>(expected[i - 1 - k]);
                }
                expected[i] = static_cast<SampleT>(sum);
            }
            // In two pieces, as from one slice to the next
            const size_t first = (length - order) / 2;
            micro_flac::restore_fixed(buffer.data() + order, first, order);
            micro_flac::restore_fixed(buffer.data() + order + first, length - order - first, order);
            EXPECT(buffer == expected, "%s: order %u, %zu samples", name,
                   static_cast<unsigned>(order), length);
        }
    }
}

}  // namespace

int main() {
    const int32_t max16 = INT16_MAX;
    const int64_t max33 = (static_cast<int64_t>(1) << 32) - 1;
    // 131000 * 16383 lands just under INT32_MAX, so a 2^30 residual overflows the final add
    const int64_t near_overflow_24 = 131000;

    const LpcCase cases[] = {
        // 32-bit accumulator: the coefficient sum keeps |prediction| < 2^31 for 16-bit samples,
        // but the zero residuals let the restored signal outgrow 16 bits on the next step.
        {"32bit_order2", 16, false, MAX_PRECISION, 0, repeat(MAX_COEF, 2), repeat64(max16, 2), 0,
         0},
        {"32bit_order32", 16, false, 12, 0, repeat(2047, 32), repeat64(max16, 32), 0, 0},
        // 64-bit accumulator: the prediction fits, the final residual add does not.
        {"64bit_order1", 24, false, MAX_PRECISION, 0, newest_only(MAX_COEF, 1),
         repeat64(near_overflow_24, 1), ESCAPE_BITS_MAX, MAX_ESCAPED_RESIDUAL},
        {"64bit_order32", 24, false, MAX_PRECISION, 0, newest_only(MAX_COEF, 32),
         repeat64(near_overflow_24, 32), ESCAPE_BITS_MAX, MAX_ESCAPED_RESIDUAL},
        // int64_t buffer (33-bit side): the signal grows ~2^15 per sample until the
        // products overflow 64 bits.
        {"wide_side_order2", 32, true, MAX_PRECISION, 0, repeat(MAX_COEF, 2), repeat64(max33, 2), 0,
         0},
    };

    for (const LpcCase& c : cases) {
        test_case(c);
    }
    test_fixed<int32_t>("fixed_32bit");
    test_fixed<int64_t>("fixed_wide_side");

    if (g_failures == 0) {
        std::printf("All LPC and fixed-predictor overflow regression tests passed\n");
        return 0;
    }
    std::printf("%d failure(s)\n", g_failures);
    return 1;
}
