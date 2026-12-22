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

// Assert-based unit test for update_crc16(), checked against the CRC's bitwise definition. The
// decoder and encoder share the function, so round trips cannot catch a wrong one.

// assert() is the whole test, so it must survive a Release build
#undef NDEBUG

#include "crc.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using micro_flac::update_crc16;

// NOLINTBEGIN(readability-magic-numbers)

static uint16_t reference_crc16(uint16_t crc, const uint8_t* data, size_t len) {
    uint32_t state = crc;
    for (size_t i = 0; i < len; i++) {
        state ^= static_cast<uint32_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; bit++) {
            state = (state << 1) ^ ((state & 0x8000) != 0 ? 0x18005 : 0);
        }
    }
    return static_cast<uint16_t>(state);
}

int main() {  // NOLINT(bugprone-exception-escape)
    std::mt19937 rng(1);

    // Every length up to several folded blocks, at every alignment, continuing any CRC. Each buffer
    // ends with the run, so ASan sees a read past its end.
    for (size_t len = 0; len <= 600; len++) {
        for (size_t offset = 0; offset < 8; offset++) {
            std::vector<uint8_t> buffer(offset + len);
            for (uint8_t& byte : buffer) {
                byte = static_cast<uint8_t>(rng());
            }
            const uint8_t* data = buffer.data() + offset;
            const uint16_t crc = static_cast<uint16_t>(rng());
            assert(update_crc16(crc, data, len) == reference_crc16(crc, data, len));
        }
    }

    // A frame-sized run, whole and split in two
    std::vector<uint8_t> frame(20011);
    for (uint8_t& byte : frame) {
        byte = static_cast<uint8_t>(rng());
    }
    const uint16_t expected = reference_crc16(0, frame.data(), frame.size());
    assert(update_crc16(0, frame.data(), frame.size()) == expected);
    for (size_t split = 1; split < frame.size(); split += 997) {
        const uint16_t first = update_crc16(0, frame.data(), split);
        assert(update_crc16(first, frame.data() + split, frame.size() - split) == expected);
    }

    std::puts("test_crc: all tests passed");
    return 0;
}

// NOLINTEND(readability-magic-numbers)
