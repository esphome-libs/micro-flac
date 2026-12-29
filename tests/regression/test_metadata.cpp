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

// Regression tests for the metadata blocks before the first frame. Checks, native and Ogg and at
// each input chunk size for the first three:
//
//   1. A block is stored when it is no larger than its type's limit, with its type, length and
//      data, in stream order. A larger one, one of a type with no limit, and an empty one are
//      skipped. Types above 6 share a limit. The last block may be any of these.
//   2. The header ends at HEADER_READY, with every byte up to the first frame consumed.
//   3. A header the decoder rejects returns its error, then keeps returning it. In a native
//      stream, bytes_consumed ends right after the bytes that show the error.
//   4. reset(), even in the middle of a block or its header, drops the blocks and keeps the
//      limits.
//   5. A limit changed in the middle of a block doesn't apply to that block. Changed before the
//      block's header is complete, it does.
//
// Exits 0 on success; prints each failure and exits 1 otherwise.

#include "micro_flac/flac_decoder.h"
#include "stream_bytes.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

int synthetic::g_failures = 0;

namespace {

using namespace synthetic;  // NOLINT(google-build-using-namespace)
using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;
using micro_flac::FLACMetadataBlock;
using micro_flac::FLACMetadataType;

using Bytes = std::vector<uint8_t>;

constexpr Streaminfo INFO{16, 4096, 48000, 2, 16, 1000, 0xA5};
constexpr FLACMetadataType UNKNOWN_TYPE = static_cast<FLACMetadataType>(42);
constexpr FLACMetadataType OTHER_UNKNOWN_TYPE = static_cast<FLACMetadataType>(126);
constexpr size_t CHUNK_SIZES[] = {1, 2, 3, 7, 64, 100000};
constexpr size_t BLOCK_HEADER = 4;

struct Block {
    FLACMetadataType type{};
    size_t length{};
};

// A block's bytes: different in each block of a stream
Bytes payload(size_t index, size_t length) {
    Bytes data(length);
    for (size_t i = 0; i < length; ++i) {
        data[i] = static_cast<uint8_t>((index * 37) + i + (i >> 8));
    }
    return data;
}

// The metadata blocks with their headers, one entry each, the STREAMINFO first
std::vector<Bytes> header_blocks(const std::vector<Block>& blocks) {
    std::vector<Bytes> out = {streaminfo_block(INFO, blocks.empty())};
    for (size_t i = 0; i < blocks.size(); ++i) {
        const bool last = i + 1 == blocks.size();
        Bytes block = {static_cast<uint8_t>(blocks[i].type | (last ? 0x80 : 0x00))};
        append_be(block, blocks[i].length, 3);
        const Bytes data = payload(i, blocks[i].length);
        block.insert(block.end(), data.begin(), data.end());
        out.push_back(block);
    }
    return out;
}

Bytes native_header(const std::vector<Block>& blocks) {
    Bytes out = {'f', 'L', 'a', 'C'};
    for (const Bytes& block : header_blocks(blocks)) {
        out.insert(out.end(), block.begin(), block.end());
    }
    return out;
}

#ifndef MICRO_FLAC_DISABLE_OGG
// What the Ogg mapping puts before the "fLaC" marker in the first packet
const Bytes OGG_MAPPING = {0x7F, 'F', 'L', 'A', 'C', 1, 0, 0, 0};

Bytes ogg_header(const std::vector<Block>& blocks) {
    Bytes out;
    uint32_t sequence = 0;
    for (const Bytes& block : header_blocks(blocks)) {
        Bytes packet;
        if (sequence == 0) {
            packet = OGG_MAPPING;
            packet.insert(packet.end(), {'f', 'L', 'a', 'C'});
        }
        packet.insert(packet.end(), block.begin(), block.end());
        // Lacing values: 255 for each whole 255 bytes, then the rest, which ends the packet
        Bytes lacing(packet.size() / 255, 255);
        lacing.push_back(static_cast<uint8_t>(packet.size() % 255));
        append_ogg_page(out, sequence == 0 ? PAGE_BOS : 0, sequence, lacing, packet);
        ++sequence;
    }
    return out;
}
#endif

// Feed bytes [begin, end) in chunks until a result other than NEED_MORE_DATA. `consumed` is set
// to the position in `stream` after it.
FLACDecoderResult feed(FLACDecoder& decoder, const Bytes& stream, size_t begin, size_t end,
                       size_t chunk_size, size_t& consumed) {
    consumed = begin;
    while (consumed < end) {
        const size_t length = std::min(chunk_size, end - consumed);
        // An exact copy, so the sanitizers catch a read past the chunk
        const Bytes chunk(stream.begin() + static_cast<std::ptrdiff_t>(consumed),
                          stream.begin() + static_cast<std::ptrdiff_t>(consumed + length));
        size_t used = 0;
        size_t samples = 0;
        const FLACDecoderResult result = decoder.decode(
            chunk.data(), chunk.size(), static_cast<uint8_t*>(nullptr), 0, used, samples);
        EXPECT(used <= length && samples == 0, "%zu bytes of %zu, %zu samples", used, length,
               samples);
        consumed += used;
        if (result != micro_flac::FLAC_DECODER_NEED_MORE_DATA) {
            return result;
        }
        if (used != length) {
            EXPECT(false, "NEED_MORE_DATA after %zu bytes of %zu", used, length);
            return micro_flac::FLAC_DECODER_ERROR_INTERNAL;
        }
    }
    return micro_flac::FLAC_DECODER_NEED_MORE_DATA;
}

// Expect exactly the blocks of `blocks` whose indices are in `stored`
void expect_stored(const FLACDecoder& decoder, const std::vector<Block>& blocks,
                   const std::vector<size_t>& stored) {
    const std::vector<FLACMetadataBlock>& got = decoder.get_metadata_blocks();
    EXPECT(got.size() == stored.size(), "%zu blocks, expected %zu", got.size(), stored.size());
    for (size_t i = 0; i < got.size() && i < stored.size(); ++i) {
        const Block& want = blocks[stored[i]];
        const bool shape = got[i].type == want.type && got[i].length == want.length;
        EXPECT(shape, "block %zu: type %d, %u bytes", i, static_cast<int>(got[i].type),
               static_cast<unsigned>(got[i].length));
        const Bytes data = payload(stored[i], want.length);
        EXPECT(shape && std::equal(data.begin(), data.end(), got[i].data), "block %zu's data", i);
    }
}

void expect_header(FLACDecoder& decoder, const Bytes& stream, const std::vector<Block>& blocks,
                   const std::vector<size_t>& stored, size_t chunk_size) {
    size_t consumed = 0;
    const FLACDecoderResult result = feed(decoder, stream, 0, stream.size(), chunk_size, consumed);
    EXPECT(result == micro_flac::FLAC_DECODER_HEADER_READY && consumed == stream.size(),
           "result %d after %zu bytes of %zu, chunks of %zu", static_cast<int>(result), consumed,
           stream.size(), chunk_size);
    const micro_flac::FLACStreamInfo& info = decoder.get_stream_info();
    EXPECT(info.sample_rate() == INFO.sample_rate && info.num_channels() == INFO.channels &&
               info.bits_per_sample() == INFO.bits_per_sample &&
               info.max_block_size() == INFO.max_block_size &&
               info.total_samples_per_channel() == INFO.total_samples &&
               info.md5_signature()[15] == INFO.md5_byte,
           "stream info, chunks of %zu", chunk_size);
    expect_stored(decoder, blocks, stored);
}

void set_limits(FLACDecoder& decoder) {
    decoder.set_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_PADDING, 10);
    decoder.set_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_VORBIS_COMMENT, 100);
    decoder.set_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_PICTURE, 300);
    decoder.set_max_metadata_size(UNKNOWN_TYPE, 20);
}

void test_stored_blocks() {
    struct Case {
        std::vector<Block> blocks;
        std::vector<size_t> stored;
    };
    const std::vector<Case> cases = {
        {{}, {}},
        // At its limit, over it, no limit, empty, and a second block of one type
        {{{micro_flac::FLAC_METADATA_TYPE_VORBIS_COMMENT, 100},
          {micro_flac::FLAC_METADATA_TYPE_PICTURE, 301},
          {micro_flac::FLAC_METADATA_TYPE_APPLICATION, 5},
          {micro_flac::FLAC_METADATA_TYPE_PADDING, 0},
          {micro_flac::FLAC_METADATA_TYPE_PICTURE, 300},
          {micro_flac::FLAC_METADATA_TYPE_PICTURE, 1}},
         {0, 4, 5}},
        // Types above 6 share a limit; the last block is skipped
        {{{UNKNOWN_TYPE, 20},
          {OTHER_UNKNOWN_TYPE, 19},
          {OTHER_UNKNOWN_TYPE, 21},
          {micro_flac::FLAC_METADATA_TYPE_CUESHEET, 400}},
         {0, 1}},
        // The last block is empty
        {{{micro_flac::FLAC_METADATA_TYPE_PADDING, 10},
          {micro_flac::FLAC_METADATA_TYPE_PADDING, 0}},
         {0}},
    };
    for (const Case& test : cases) {
        std::vector<Bytes> streams = {native_header(test.blocks)};
#ifndef MICRO_FLAC_DISABLE_OGG
        streams.push_back(ogg_header(test.blocks));
#endif
        for (const Bytes& stream : streams) {
            for (size_t chunk_size : CHUNK_SIZES) {
                FLACDecoder plain;  // Stores nothing by default
                expect_header(plain, stream, test.blocks, {}, chunk_size);

                FLACDecoder decoder;
                set_limits(decoder);
                expect_header(decoder, stream, test.blocks, test.stored, chunk_size);

                const FLACMetadataBlock* picture =
                    decoder.get_metadata_block(micro_flac::FLAC_METADATA_TYPE_PICTURE);
                const FLACMetadataBlock* expected = nullptr;
                for (const FLACMetadataBlock& block : decoder.get_metadata_blocks()) {
                    if (block.type == micro_flac::FLAC_METADATA_TYPE_PICTURE) {
                        expected = &block;
                        break;
                    }
                }
                EXPECT(picture == expected, "not the first picture");

                decoder.reset();
                EXPECT(decoder.get_metadata_blocks().empty(), "blocks kept by reset()");
                expect_header(decoder, stream, test.blocks, test.stored, chunk_size);
            }
        }
    }
}

// A length that needs all 24 bits of its field
void test_long_block() {
    const std::vector<Block> blocks = {{micro_flac::FLAC_METADATA_TYPE_PICTURE, 0x10005},
                                       {micro_flac::FLAC_METADATA_TYPE_PADDING, 10}};
    FLACDecoder decoder;
    set_limits(decoder);
    expect_header(decoder, native_header(blocks), blocks, {1}, 1000);
    decoder.reset();
    decoder.set_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_PICTURE, 0x10005);
    expect_header(decoder, native_header(blocks), blocks, {0, 1}, 1000);
}

void test_limits() {
    FLACDecoder decoder;
    EXPECT(decoder.get_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_PICTURE) == 0, "default");
    set_limits(decoder);
    decoder.reset();
    EXPECT(decoder.get_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_PADDING) == 10, "padding");
    EXPECT(decoder.get_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_SEEKTABLE) == 0, "unset");
    EXPECT(decoder.get_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_PICTURE) == 300, "picture");
    EXPECT(decoder.get_max_metadata_size(OTHER_UNKNOWN_TYPE) == 20, "unknown types' limit");
}

struct RejectedHeader {
    const char* name{};
    Bytes stream;
    FLACDecoderResult error{};
    size_t consumed{};
};

std::vector<RejectedHeader> rejected_headers() {
    const Bytes magic = {'f', 'L', 'a', 'C'};
    const auto after = [](Bytes start, const Bytes& more) {
        start.insert(start.end(), more.begin(), more.end());
        start.insert(start.end(), 50, 0x00);  // Input past the error
        return start;
    };
    const auto info_with = [&](uint32_t min_size, uint32_t max_size, uint32_t rate) {
        return after(magic, streaminfo_block({min_size, max_size, rate, 2, 16, 0, 0}));
    };
    const Bytes first = native_header({{micro_flac::FLAC_METADATA_TYPE_PADDING, 3}});
    const Bytes one_block(first.begin(), first.begin() + STREAMINFO_END);
    const size_t first_header = magic.size() + BLOCK_HEADER;
    const size_t second_header = STREAMINFO_END + BLOCK_HEADER;
    const FLACDecoderResult bad_header = micro_flac::FLAC_DECODER_ERROR_BAD_HEADER;
    const FLACDecoderResult bad_size = micro_flac::FLAC_DECODER_ERROR_BAD_BLOCK_SIZE;
    return {
        {"no STREAMINFO first", after(magic, {0x01, 0, 0, 3}), bad_header, first_header},
        {"short STREAMINFO", after(magic, {0x80, 0, 0, 33}), bad_header, first_header},
        {"long STREAMINFO", after(magic, {0x80, 0, 0, 35}), bad_header, first_header},
        {"empty STREAMINFO", after(magic, {0x80, 0, 0, 0}), bad_header, first_header},
        {"second STREAMINFO", after(one_block, {0x80, 0, 0, 34}), bad_header, second_header},
        {"type 127", after(one_block, {0xFF, 0, 0, 3}), bad_header, second_header},
        {"no sample rate", info_with(4096, 4096, 0), bad_header, STREAMINFO_END},
        {"no maximum block size", info_with(0, 0, 48000), bad_header, STREAMINFO_END},
        {"minimum block size below 16", info_with(15, 4096, 48000), bad_size, STREAMINFO_END},
        {"minimum above maximum", info_with(4097, 4096, 48000), bad_size, STREAMINFO_END},
    };
}

void test_rejected_headers() {
    for (const RejectedHeader& test : rejected_headers()) {
        for (size_t chunk_size : CHUNK_SIZES) {
            FLACDecoder decoder;
            set_limits(decoder);
            size_t consumed = 0;
            const FLACDecoderResult result =
                feed(decoder, test.stream, 0, test.stream.size(), chunk_size, consumed);
            EXPECT(result == test.error && consumed == test.consumed,
                   "%s: result %d after %zu bytes, chunks of %zu", test.name,
                   static_cast<int>(result), consumed, chunk_size);
            size_t again = 0;
            EXPECT(feed(decoder, test.stream, consumed, test.stream.size(), chunk_size, again) ==
                           test.error &&
                       again == consumed,
                   "%s: error not kept", test.name);
        }
    }
}

#ifndef MICRO_FLAC_DISABLE_OGG
// The same headers in an Ogg packet, and a wrong marker, which only Ogg can have: without its
// "fLaC", a native stream is one with no STREAMINFO
void test_rejected_ogg_headers() {
    struct Case {
        Bytes header;
        FLACDecoderResult error{};
    };
    std::vector<Case> cases = {
        {{'f', 'L', 'a', 'X'}, micro_flac::FLAC_DECODER_ERROR_BAD_MAGIC_NUMBER}};
    for (const RejectedHeader& test : rejected_headers()) {
        cases.push_back({test.stream, test.error});
    }
    for (const Case& test : cases) {
        Bytes packet = OGG_MAPPING;
        packet.insert(packet.end(), test.header.begin(), test.header.end());
        Bytes stream;
        append_ogg_packet(stream, PAGE_BOS, 0, packet);
        for (size_t chunk_size : CHUNK_SIZES) {
            FLACDecoder decoder;
            size_t consumed = 0;
            const FLACDecoderResult result =
                feed(decoder, stream, 0, stream.size(), chunk_size, consumed);
            EXPECT(result == test.error, "result %d, expected %d, chunks of %zu",
                   static_cast<int>(result), static_cast<int>(test.error), chunk_size);
            EXPECT(feed(decoder, stream, 0, stream.size(), chunk_size, consumed) == test.error,
                   "error %d not kept", static_cast<int>(test.error));
        }
    }
}
#endif

void test_interrupted_block() {
    const std::vector<Block> blocks = {{micro_flac::FLAC_METADATA_TYPE_VORBIS_COMMENT, 100},
                                       {micro_flac::FLAC_METADATA_TYPE_PICTURE, 300}};
    const Bytes stream = native_header(blocks);
    // Bytes of the first block read, its header included
    for (size_t part = 1; part < BLOCK_HEADER + 100; ++part) {
        const size_t middle = STREAMINFO_END + part;
        const bool in_header = part < BLOCK_HEADER;
        size_t consumed = 0;

        FLACDecoder decoder;
        set_limits(decoder);
        feed(decoder, stream, 0, middle, middle, consumed);
        decoder.reset();
        expect_header(decoder, stream, blocks, {0, 1}, 7);

        // Lowered: a block that started within its limit is still stored
        decoder.reset();
        feed(decoder, stream, 0, middle, middle, consumed);
        decoder.set_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_VORBIS_COMMENT, 0);
        EXPECT(feed(decoder, stream, middle, stream.size(), 7, consumed) ==
                   micro_flac::FLAC_DECODER_HEADER_READY,
               "limit lowered after %zu bytes", part);
        expect_stored(decoder, blocks,
                      in_header ? std::vector<size_t>{1} : std::vector<size_t>{0, 1});

        // Raised: a block whose start is gone is still skipped
        decoder.reset();
        feed(decoder, stream, 0, middle, middle, consumed);
        decoder.set_max_metadata_size(micro_flac::FLAC_METADATA_TYPE_VORBIS_COMMENT, 100);
        EXPECT(feed(decoder, stream, middle, stream.size(), 7, consumed) ==
                   micro_flac::FLAC_DECODER_HEADER_READY,
               "limit raised after %zu bytes", part);
        expect_stored(decoder, blocks,
                      in_header ? std::vector<size_t>{0, 1} : std::vector<size_t>{1});
    }
}

}  // namespace

int main() {
    test_stored_blocks();
    test_long_block();
    test_limits();
    test_rejected_headers();
#ifndef MICRO_FLAC_DISABLE_OGG
    test_rejected_ogg_headers();
#endif
    test_interrupted_block();
    if (synthetic::g_failures != 0) {
        std::printf("%d failures\n", synthetic::g_failures);
        return 1;
    }
    std::printf("All metadata tests passed\n");
    return 0;
}
