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

// Regression test: random valid streams must decode to the samples they were made from, whatever
// the input chunks, output buffer sizes and output overloads. The decoder works on a slice of a
// channel at a time, so predictor history, Rice partitions and resumed calls all have to carry over
// from one slice to the next. A reset() at any byte must leave nothing behind from the frame it
// drops.
//
// A small encoder picks any legal coding at random, not only what real encoders choose: every
// stereo mode, predictor order and depth, wasted bits, escaped partitions, short and odd block
// sizes, and signals at full scale, where a side channel needs its extra bit.

#include "crc.h"
#include "flac_format.h"
#include "micro_flac/flac_decoder.h"
#include "stream_bytes.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <random>
#include <vector>

namespace {

using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;
using synthetic::BitWriter;

constexpr uint32_t STREAMS_PER_RUN = 700;
constexpr uint32_t DECODES_PER_STREAM = 4;
constexpr uint32_t MAX_BLOCK_SIZE = 4608;
constexpr int64_t MAX_RESIDUAL = INT32_MAX;

std::mt19937 rng(1);  // NOLINT(cert-msc51-cpp) -- the same streams every run

uint32_t pick(uint32_t count) {
    return static_cast<uint32_t>(rng() % count);
}

template <typename T, size_t N>
T pick_from(const T (&values)[N]) {
    return values[pick(N)];
}

int64_t random_bits(uint32_t bits) {  // Signed, 1-64 bits
    const uint64_t word = (static_cast<uint64_t>(rng()) << 32) | rng();
    return static_cast<int64_t>(word) >> (64 - bits);
}

void put_unary(BitWriter& out, uint32_t zeros) {
    for (; zeros >= 32; zeros -= 32) {
        out.put(0, 32);
    }
    out.put(1, zeros + 1);
}

using Samples = std::vector<int64_t>;

struct Predictor {
    uint32_t type = micro_flac::SUBFRAME_TYPE_VERBATIM;
    uint32_t order = 0;
    uint32_t precision = 0;
    uint32_t shift = 0;
    int64_t coefs[32] = {};  // Newest sample's first
};

Predictor random_predictor() {
    Predictor p;
    if (pick(3) == 0) {
        static const int64_t FIXED[5][4] = {
            {0, 0, 0, 0}, {1, 0, 0, 0}, {2, -1, 0, 0}, {3, -3, 1, 0}, {4, -6, 4, -1}};
        p.order = pick(5);
        p.type = micro_flac::SUBFRAME_TYPE_FIXED_MIN + p.order;
        std::copy(FIXED[p.order], FIXED[p.order] + 4, p.coefs);
        return p;
    }
    p.order = 1 + pick(pick(2) != 0 ? 12 : 32);
    p.type = micro_flac::SUBFRAME_TYPE_LPC_MIN + p.order - 1;
    if (pick(3) == 0) {  // Any coefficients: large predictions, unless the residuals get too large
        p.precision = 1 + pick(15);
        p.shift = pick(16);
        for (uint32_t i = 0; i < p.order; i++) {
            p.coefs[i] = random_bits(p.precision);
        }
        return p;
    }
    // Close to a fixed predictor of order 1 or 2, which suits smooth signals
    p.precision = 15;
    p.shift = 10 + pick(3);
    for (uint32_t i = 0; i < p.order; i++) {
        p.coefs[i] = random_bits(6);
    }
    p.coefs[0] += (p.order > 1 ? 2 : 1) * (static_cast<int64_t>(1) << p.shift);
    if (p.order > 1) {
        p.coefs[1] -= static_cast<int64_t>(1) << p.shift;
    }
    return p;
}

// The residuals of samples[order..], or false if one is too large to code
bool predict(const Samples& samples, const Predictor& p, Samples& residuals) {
    residuals.clear();
    for (size_t i = p.order; i < samples.size(); i++) {
        int64_t sum = 0;
        for (uint32_t j = 0; j < p.order; j++) {
            sum += p.coefs[j] * samples[i - 1 - j];
        }
        residuals.push_back(samples[i] - (sum >> p.shift));
        if (residuals.back() > MAX_RESIDUAL || residuals.back() < -MAX_RESIDUAL) {
            return false;
        }
    }
    return true;
}

void write_partition(BitWriter& out, const int64_t* residuals, uint32_t count, bool wide_params) {
    const uint32_t param_bits = wide_params ? 5 : 4;
    const uint32_t escape = (1U << param_bits) - 1;
    uint64_t largest = 0;
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t magnitude =
            static_cast<uint64_t>(residuals[i] < 0 ? -residuals[i] : residuals[i]);
        largest = std::max(largest, magnitude);
        total += magnitude;
    }
    uint32_t width = 0;  // Bits that hold every residual
    while (largest != 0 && (largest >> (width == 0 ? 0 : width - 1)) != 0) {
        width++;
    }
    if (width <= 31 && pick(5) == 0) {
        width += pick(32 - width);
        out.put(escape, param_bits);
        out.put(width, 5);
        for (uint32_t i = 0; i < count; i++) {
            out.put_signed(residuals[i], width);
        }
        return;
    }
    uint32_t param = pick(3);
    while (param < escape - 1 &&
           ((total >> param) > count || (2 * largest) >> param > 400 /* unary bits */)) {
        param++;
    }
    out.put(param, param_bits);
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t code = residuals[i] < 0 ? static_cast<uint64_t>(-2 * residuals[i] - 1)
                                               : static_cast<uint64_t>(2 * residuals[i]);
        put_unary(out, static_cast<uint32_t>(code >> param));
        out.put(code, param);
    }
}

void write_subframe(BitWriter& out, Samples samples, uint32_t depth) {
    const uint32_t count = static_cast<uint32_t>(samples.size());
    uint64_t any = 0;
    for (const int64_t sample : samples) {
        any |= static_cast<uint64_t>(sample);
    }
    uint32_t wasted = 0;
    while (any != 0 && ((any >> wasted) & 1) == 0 && wasted < depth - 1) {
        wasted++;
    }
    for (int64_t& sample : samples) {
        sample >>= wasted;
    }
    depth -= wasted;

    Predictor predictor;
    Samples residuals;
    const bool constant = std::all_of(samples.begin(), samples.end(),
                                      [&](int64_t sample) { return sample == samples[0]; });
    if (constant && pick(3) != 0) {
        predictor.type = micro_flac::SUBFRAME_TYPE_CONSTANT;
    } else if (pick(10) != 0) {
        for (uint32_t attempt = 0; attempt < 8; attempt++) {
            const Predictor candidate = random_predictor();
            if (candidate.order < count && predict(samples, candidate, residuals)) {
                predictor = candidate;
                break;
            }
        }
    }

    out.put(predictor.type, 7);
    out.put(wasted != 0 ? 1 : 0, 1);
    if (wasted != 0) {
        put_unary(out, wasted - 1);
    }
    if (predictor.type == micro_flac::SUBFRAME_TYPE_CONSTANT) {
        out.put_signed(samples[0], depth);
        return;
    }
    const uint32_t raw =
        predictor.type == micro_flac::SUBFRAME_TYPE_VERBATIM ? count : predictor.order;
    for (uint32_t i = 0; i < raw; i++) {
        out.put_signed(samples[i], depth);
    }
    if (predictor.type == micro_flac::SUBFRAME_TYPE_VERBATIM) {
        return;
    }
    if (predictor.type >= micro_flac::SUBFRAME_TYPE_LPC_MIN) {
        out.put(predictor.precision - 1, 4);
        out.put(predictor.shift, 5);
        for (uint32_t i = 0; i < predictor.order; i++) {
            out.put_signed(predictor.coefs[i], predictor.precision);
        }
    }
    uint32_t partition_order = 0;
    for (uint32_t tries = pick(9); tries > 0; tries--) {
        const uint32_t partitions = 2U << partition_order;
        if (count % partitions == 0 && count / partitions >= predictor.order) {
            partition_order++;
        }
    }
    const bool wide_params = pick(2) != 0 || depth > 20;
    out.put(wide_params ? 1 : 0, 2);
    out.put(partition_order, 4);
    const int64_t* next = residuals.data();
    for (uint32_t i = 0; i < (1U << partition_order); i++) {
        const uint32_t length = (count >> partition_order) - (i == 0 ? predictor.order : 0);
        write_partition(out, next, length, wide_params);
        next += length;
    }
}

std::vector<Samples> random_signal(uint32_t channels, uint32_t depth, uint32_t count) {
    const int64_t top = (static_cast<int64_t>(1) << (depth - 1)) - 1;
    const uint32_t kind = pick(6);
    const uint32_t relation = pick(4);
    const uint32_t wasted = pick(4) == 0 ? pick(depth) : 0;
    const uint32_t period = 4 + pick(200);
    std::vector<Samples> signal(channels, Samples(count));
    for (uint32_t ch = 0; ch < channels; ch++) {
        const int64_t level = pick(2) != 0 ? random_bits(depth) : 0;
        for (uint32_t i = 0; i < count; i++) {
            int64_t sample = level;
            if (kind == 0) {
                sample = random_bits(depth);
            } else if (kind == 1) {
                sample = pick(2) != 0 ? top : -top - 1;
            } else if (kind == 2) {  // Mostly quiet, with samples out of the narrow loops' reach
                sample = pick(100) != 0 ? random_bits(depth) / 8 : (pick(2) != 0 ? top : -top - 1);
            } else if (kind != 3) {  // A triangle wave with a little noise; kind 3 is constant
                const int64_t phase = (i + ch * 7) % (2 * period);
                sample = (phase < period ? phase : 2 * period - phase) * (top / period) * 2 - top;
                sample += random_bits(3);
            }
            if (ch == 1 && relation == 1) {
                sample = -signal[0][i];  // The largest side channel there can be
            } else if (ch == 1 && relation == 2) {
                sample = signal[0][i] + random_bits(4);
            }
            sample = std::min(std::max(sample, -top - 1), top);
            signal[ch][i] = (sample >> wasted) * (static_cast<int64_t>(1) << wasted);
        }
    }
    return signal;
}

struct Stream {
    std::vector<uint8_t> bytes;
    std::vector<int64_t> samples;  // Interleaved
    uint32_t channels = 0;
    uint32_t depth = 0;
};

void append_frame(Stream& stream, uint32_t index, uint32_t count) {
    const std::vector<Samples> signal = random_signal(stream.channels, stream.depth, count);
    for (uint32_t i = 0; i < count; i++) {
        for (const Samples& channel : signal) {
            stream.samples.push_back(channel[i]);
        }
    }
    uint32_t assignment = stream.channels - 1;
    if (stream.channels == 2 && pick(4) != 0) {
        assignment = micro_flac::CHANNEL_LEFT_SIDE + pick(3);
    }

    BitWriter out;
    out.put(0xFFF8, 16);
    out.put(micro_flac::BLOCK_SIZE_CODE_16BIT, 4);
    out.put(9, 4);  // 44.1 kHz
    out.put(assignment, 4);
    out.put(0, 4);  // Depth from STREAMINFO
    out.put(index, 8);
    out.put(count - 1, 16);
    out.put(micro_flac::calculate_crc8(out.bytes.data(), out.bytes.size()), 8);

    if (assignment < micro_flac::CHANNEL_LEFT_SIDE) {
        for (const Samples& channel : signal) {
            write_subframe(out, channel, stream.depth);
        }
    } else {
        Samples side(count);
        Samples mid(count);
        for (uint32_t i = 0; i < count; i++) {
            side[i] = signal[0][i] - signal[1][i];
            mid[i] = (signal[0][i] + signal[1][i]) >> 1;
        }
        if (assignment == micro_flac::CHANNEL_RIGHT_SIDE) {
            write_subframe(out, side, stream.depth + 1);
            write_subframe(out, signal[1], stream.depth);
        } else {
            write_subframe(out, assignment == micro_flac::CHANNEL_LEFT_SIDE ? signal[0] : mid,
                           stream.depth);
            write_subframe(out, side, stream.depth + 1);
        }
    }
    out.align();
    out.put(micro_flac::update_crc16(0, out.bytes.data(), out.bytes.size()), 16);
    stream.bytes.insert(stream.bytes.end(), out.bytes.begin(), out.bytes.end());
}

Stream random_stream() {
    // Around the slice size and its multiples, and what encoders use
    static const uint32_t BLOCK_SIZES[] = {192,  256,  511,  512,  513,  576,           1023,
                                           1024, 1025, 1152, 1536, 4096, MAX_BLOCK_SIZE};
    static const uint32_t DEPTHS[] = {8, 12, 16, 16, 20, 24, 24, 32, 32};
    Stream stream;
    stream.channels = pick(3) != 0 ? 2 : 1 + pick(8);
    stream.depth = pick(6) == 0 ? 4 + pick(29) : pick_from(DEPTHS);

    stream.bytes.assign(std::begin(micro_flac::MAGIC_BYTES), std::end(micro_flac::MAGIC_BYTES));
    const std::vector<uint8_t> streaminfo = synthetic::streaminfo_block(
        {16, MAX_BLOCK_SIZE, 44100, stream.channels, stream.depth, 0, 0});
    stream.bytes.insert(stream.bytes.end(), streaminfo.begin(), streaminfo.end());
    const uint32_t frames = 1 + pick(2);
    for (uint32_t i = 0; i < frames; i++) {
        append_frame(stream, i, pick(3) == 0 ? 1 + pick(1200) : pick_from(BLOCK_SIZES));
    }
    return stream;
}

// Decodes the stream up to a random byte, then resets the decoder there
bool drop_midway(FLACDecoder& decoder, const Stream& stream, std::vector<int32_t>& output) {
    const std::vector<uint8_t> start(
        stream.bytes.begin(),
        stream.bytes.begin() + pick(static_cast<uint32_t>(stream.bytes.size())));
    size_t position = 0;
    while (position < start.size()) {
        size_t consumed = 0;
        size_t decoded = 0;
        if (decoder.decode(start.data() + position, start.size() - position, output.data(),
                           output.size(), consumed, decoded) < 0) {
            return false;
        }
        position += consumed;
    }
    decoder.reset();
    return true;
}

// Decodes with random chunks and output buffers, a random overload for every call, and compares
// with the samples the stream was made from
bool decodes_exactly(const Stream& stream, uint32_t number) {
    static const size_t CHUNKS[] = {1, 7, 300, 5000, SIZE_MAX};
    static const uint32_t OUTPUT_FRAMES[] = {1, 5, 511, 700, MAX_BLOCK_SIZE};
    const size_t max_chunk = pick_from(CHUNKS);
    const uint32_t max_frames = pick_from(OUTPUT_FRAMES);
    const uint32_t bytes = (stream.depth + 7) / 8;
    FLACDecoder decoder;
    std::vector<int32_t> output(static_cast<size_t>(MAX_BLOCK_SIZE) * stream.channels + 1);
    if (pick(2) != 0 && !drop_midway(decoder, stream, output)) {
        std::printf("FAIL: stream %u: error before the reset\n", static_cast<unsigned>(number));
        return false;
    }
    size_t position = 0;
    size_t checked = 0;
    while (position < stream.bytes.size() || decoder.get_pending_samples() != 0) {
        size_t length = stream.bytes.size() - position;
        if (max_chunk < length) {
            length = 1 + pick(static_cast<uint32_t>(max_chunk));
            length = std::min(length, stream.bytes.size() - position);
        }
        // Its own heap block, so that ASan sees a read past it
        const std::unique_ptr<uint8_t[]> chunk(new uint8_t[length]);
        std::memcpy(chunk.get(), stream.bytes.data() + position, length);

        const size_t frames = 1 + pick(max_frames);
        const size_t capacity = frames * stream.channels;
        const bool wide = pick(2) != 0;
        size_t consumed = 0;
        size_t decoded = 0;
        const FLACDecoderResult result =
            wide ? decoder.decode(chunk.get(), length, output.data(), capacity, consumed, decoded)
                 : decoder.decode(chunk.get(), length, reinterpret_cast<uint8_t*>(output.data()),
                                  capacity * bytes, consumed, decoded);
        position += consumed;
        if (result < 0 || decoded > capacity || checked + decoded > stream.samples.size()) {
            std::printf("FAIL: stream %u: result %d\n", static_cast<unsigned>(number),
                        static_cast<int>(result));
            return false;
        }
        const uint8_t* packed = reinterpret_cast<const uint8_t*>(output.data());
        for (size_t i = 0; i < decoded; i++) {
            uint32_t word = 0;
            if (wide) {
                word = static_cast<uint32_t>(output[i]);
            } else {
                for (uint32_t byte = 0; byte < bytes; byte++) {
                    word |= static_cast<uint32_t>(packed[i * bytes + byte])
                            << (8 * (byte + 4 - bytes));
                }
            }
            const int32_t sample = static_cast<int32_t>(word) >> (32 - stream.depth);
            if (sample != stream.samples[checked + i]) {
                std::printf("FAIL: stream %u: sample %zu is %d, not %lld (%u channels, %u bits)\n",
                            static_cast<unsigned>(number), checked + i, static_cast<int>(sample),
                            static_cast<long long>(stream.samples[checked + i]),
                            static_cast<unsigned>(stream.channels),
                            static_cast<unsigned>(stream.depth));
                return false;
            }
        }
        checked += decoded;
    }
    if (checked != stream.samples.size()) {
        std::printf("FAIL: stream %u: %zu of %zu samples\n", static_cast<unsigned>(number), checked,
                    stream.samples.size());
        return false;
    }
    return true;
}

}  // namespace

int main() {
    for (uint32_t i = 0; i < STREAMS_PER_RUN; i++) {
        const Stream stream = random_stream();
        for (uint32_t j = 0; j < DECODES_PER_STREAM; j++) {
            if (!decodes_exactly(stream, i)) {
                return 1;
            }
        }
    }
    std::printf("PASS\n");
    return 0;
}
