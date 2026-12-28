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

// The bytes of FLAC and Ogg streams, for the regression tests that build their own, and a check
// that counts failures.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace synthetic {

// Failures counted by EXPECT and append_ogg_packet(). A program that uses either defines it, and
// exits nonzero unless it is 0.
extern int g_failures;

#define EXPECT(cond, ...)                                    \
    do {                                                     \
        if (!(cond)) {                                       \
            std::printf("FAIL %s:%d: ", __func__, __LINE__); \
            std::printf(__VA_ARGS__);                        \
            std::printf("\n");                               \
            ++synthetic::g_failures;                         \
        }                                                    \
    } while (0)

inline void append_be(std::vector<uint8_t>& out, uint64_t value, size_t num_bytes) {
    for (size_t i = 0; i < num_bytes; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * (num_bytes - 1 - i))));
    }
}

// Appends fields of any width to `bytes`, most significant bit first
class BitWriter {
public:
    void put(uint64_t value, uint32_t bits) {
        for (uint32_t i = bits; i-- > 0;) {
            this->byte_ = static_cast<uint8_t>((this->byte_ << 1) | ((value >> i) & 1));
            if (++this->bits_ == 8) {
                this->bytes.push_back(this->byte_);
                this->bits_ = 0;
            }
        }
    }
    void put_signed(int64_t value, uint32_t bits) {
        this->put(static_cast<uint64_t>(value), bits);
    }
    void align() {
        while (this->bits_ != 0) {
            this->put(0, 1);
        }
    }

    std::vector<uint8_t> bytes;  // The whole bytes so far

private:
    uint8_t byte_ = 0;
    uint32_t bits_ = 0;
};

// Where a stream's "fLaC", STREAMINFO block header and STREAMINFO end
constexpr size_t STREAMINFO_END = 4 + 4 + 34;

struct Streaminfo {
    uint32_t min_block_size;
    uint32_t max_block_size;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits_per_sample;
    uint64_t total_samples;
    uint8_t md5_byte;  // All 16 bytes of the MD5
};

// A STREAMINFO metadata block with its header, the frame sizes unknown
inline std::vector<uint8_t> streaminfo_block(const Streaminfo& info, bool last = true) {
    std::vector<uint8_t> out;
    out.push_back(last ? 0x80 : 0x00);  // last-block flag | type 0 (STREAMINFO)
    append_be(out, 34, 3);
    append_be(out, info.min_block_size, 2);
    append_be(out, info.max_block_size, 2);
    append_be(out, 0, 6);  // min/max frame size
    // sample_rate(20) | channels-1(3) | bps-1(5) | total_samples(36)
    append_be(out,
              (static_cast<uint64_t>(info.sample_rate) << 44) |
                  (static_cast<uint64_t>(info.channels - 1) << 41) |
                  (static_cast<uint64_t>(info.bits_per_sample - 1) << 36) | info.total_samples,
              8);
    out.insert(out.end(), 16, info.md5_byte);
    return out;
}

#ifndef MICRO_FLAC_DISABLE_OGG
// Ogg page CRC-32: polynomial 0x04C11DB7, no reflection, zero init, computed with the
// CRC field zeroed
inline uint32_t ogg_crc(const std::vector<uint8_t>& data) {
    uint32_t crc = 0;
    for (uint8_t byte : data) {
        crc ^= static_cast<uint32_t>(byte) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80000000U) ? (crc << 1) ^ 0x04C11DB7U : crc << 1;
        }
    }
    return crc;
}

constexpr uint8_t PAGE_CONTINUED = 0x01;  // The page starts inside a packet
constexpr uint8_t PAGE_BOS = 0x02;        // The stream's first page
constexpr uint8_t PAGE_EOS = 0x04;        // The stream's last page

// A page with the given flags and lacing values, granule position 0
inline void append_ogg_page(std::vector<uint8_t>& out, uint8_t flags, uint32_t sequence,
                            const std::vector<uint8_t>& lacing, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> page = {'O', 'g', 'g', 'S', 0x00, flags};
    page.insert(page.end(), 8, 0x00);                 // granule position
    for (uint32_t field : {0x1234U, sequence, 0U}) {  // serial, sequence, CRC placeholder
        for (int i = 0; i < 4; ++i) {
            page.push_back(static_cast<uint8_t>(field >> (8 * i)));
        }
    }
    page.push_back(static_cast<uint8_t>(lacing.size()));
    page.insert(page.end(), lacing.begin(), lacing.end());
    page.insert(page.end(), body.begin(), body.end());

    const uint32_t crc = ogg_crc(page);
    for (int i = 0; i < 4; ++i) {
        page[22 + i] = static_cast<uint8_t>(crc >> (8 * i));
    }
    out.insert(out.end(), page.begin(), page.end());
}

// A page of one packet (under 255 bytes: one lacing value)
inline void append_ogg_packet(std::vector<uint8_t>& out, uint8_t flags, uint32_t sequence,
                              const std::vector<uint8_t>& packet) {
    if (packet.size() >= 255) {
        std::printf("FAIL: a %zu-byte Ogg packet needs more than one lacing value\n",
                    packet.size());
        ++g_failures;
        return;
    }
    append_ogg_page(out, flags, sequence, {static_cast<uint8_t>(packet.size())}, packet);
}
#endif  // MICRO_FLAC_DISABLE_OGG

}  // namespace synthetic
