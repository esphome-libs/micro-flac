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

#include "alloc.h"
#include "compiler.h"
#include "flac_format.h"
#include "micro_flac/flac_decoder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace micro_flac {

// ============================================================================
// FLACMetadataBlock
// ============================================================================

FLACMetadataBlock::~FLACMetadataBlock() {
    if (this->data) {
        FLAC_FREE(this->data);
    }
}

FLACMetadataBlock::FLACMetadataBlock(FLACMetadataBlock&& other) noexcept
    : type(other.type), length(other.length), data(other.data) {
    other.type = FLAC_METADATA_TYPE_INVALID;
    other.data = nullptr;
    other.length = 0;
}

FLACMetadataBlock& FLACMetadataBlock::operator=(FLACMetadataBlock&& other) noexcept {
    if (this != &other) {
        if (this->data) {
            FLAC_FREE(this->data);
        }
        this->type = other.type;
        this->length = other.length;
        this->data = other.data;
        other.data = nullptr;
        other.length = 0;
    }
    return *this;
}

// ============================================================================
// FLACStreamInfo
// ============================================================================

// NOLINTBEGIN(readability-magic-numbers) -- byte offsets per FLAC STREAMINFO spec
void FLACStreamInfo::set_format(uint32_t rate, uint32_t channels, uint32_t depth) {
    // Bytes 10-13: sample_rate(20) | channels-1(3) | bps-1(5) | total_samples(36), the low 4
    // bits of byte 13 starting total_samples. The total sample count and MD5 are kept: they
    // describe the whole stream, whatever its format changes.
    const uint32_t channels_code = channels - 1;
    const uint32_t bps_code = depth - 1;
    this->raw_[10] = static_cast<uint8_t>(rate >> 12);
    this->raw_[11] = static_cast<uint8_t>(rate >> 4);
    this->raw_[12] =
        static_cast<uint8_t>(((rate & 0x0F) << 4) | (channels_code << 1) | (bps_code >> 4));
    this->raw_[13] = static_cast<uint8_t>(((bps_code & 0x0F) << 4) | (this->raw_[13] & 0x0F));
}

void FLACStreamInfo::set_block_sizes(uint32_t min_size, uint32_t max_size) {
    // Bytes 0-3: min_block_size(16) | max_block_size(16)
    this->raw_[0] = static_cast<uint8_t>(min_size >> 8);
    this->raw_[1] = static_cast<uint8_t>(min_size);
    this->raw_[2] = static_cast<uint8_t>(max_size >> 8);
    this->raw_[3] = static_cast<uint8_t>(max_size);
}
// NOLINTEND(readability-magic-numbers)

// ============================================================================
// MetadataReader
// ============================================================================

FLACDecoder::MetadataReader::~MetadataReader() {
    if (this->max_sizes_) {
        FLAC_FREE(this->max_sizes_);
    }
}

void FLACDecoder::MetadataReader::reset() {
    this->block_ = FLACMetadataBlock{};
    this->block_bytes_read_ = 0;
    this->block_header_length_ = 0;
    this->marker_length_ = 0;
    this->last_block_ = false;
    this->streaminfo_seen_ = false;
    this->blocks_.reset();
}

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::MetadataReader::read(const uint8_t* buffer,
                                                                      size_t buffer_length,
                                                                      size_t& consumed,
                                                                      FLACStreamInfo& stream_info) {
    static_assert(FLACStreamInfo::RAW_SIZE == STREAMINFO_SIZE, "STREAMINFO size mismatch");
    static_assert(MARKER_SIZE == sizeof(MAGIC_BYTES), "marker size mismatch");
    consumed = 0;

    while (this->marker_length_ < MARKER_SIZE) {
        if (consumed == buffer_length) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        if (buffer[consumed++] != MAGIC_BYTES[this->marker_length_++]) {
            return FLAC_DECODER_ERROR_BAD_MAGIC_NUMBER;
        }
    }

    while (!this->last_block_ || this->block_.length != 0) {
        if (consumed == buffer_length) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }

        if (this->block_.length == 0) {
            this->block_header_[this->block_header_length_++] = buffer[consumed++];
            if (this->block_header_length_ == BLOCK_HEADER_SIZE) {
                this->block_header_length_ = 0;
                const FLACDecoderResult result = this->start_block();
                if (result != FLAC_DECODER_SUCCESS) {
                    return result;
                }
            }
            continue;
        }

        const size_t count = std::min<size_t>(this->block_.length - this->block_bytes_read_,
                                              buffer_length - consumed);
        if (this->block_.type == FLAC_METADATA_TYPE_STREAMINFO) {
            std::memcpy(stream_info.raw_ + this->block_bytes_read_, buffer + consumed, count);
        } else if (this->block_.data != nullptr) {
            std::memcpy(this->block_.data + this->block_bytes_read_, buffer + consumed, count);
        }
        consumed += count;
        this->block_bytes_read_ += static_cast<uint32_t>(count);

        if (this->block_bytes_read_ == this->block_.length) {
            if (this->block_.data != nullptr) {
                if (!this->blocks_) {
                    this->blocks_ = std::make_unique<std::vector<FLACMetadataBlock>>();
                }
                this->blocks_->push_back(std::move(this->block_));
            }
            this->block_.length = 0;
            this->block_bytes_read_ = 0;
        }
    }

    if (stream_info.sample_rate() == 0 || stream_info.max_block_size() == 0) {
        return FLAC_DECODER_ERROR_BAD_HEADER;
    }
    if (stream_info.min_block_size() < 16 ||
        stream_info.min_block_size() > stream_info.max_block_size()) {
        return FLAC_DECODER_ERROR_BAD_BLOCK_SIZE;
    }
    return FLAC_DECODER_SUCCESS;
}

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::MetadataReader::start_block() {
    // last-block flag (1 bit) | type (7) | length (24)
    const uint8_t* const header = this->block_header_;
    this->last_block_ = (header[0] & 0x80) != 0;
    // NOLINTNEXTLINE(readability-magic-numbers)
    this->block_.type = static_cast<FLACMetadataType>(header[0] & 0x7F);
    this->block_.length = (static_cast<uint32_t>(header[1]) << 16) |
                          (static_cast<uint32_t>(header[2]) << 8) | header[3];

    // RFC 9639 forbids type 127, whose header byte is 0xFF with the last-block flag set:
    // reading audio as a block header (after a wrong block length) typically lands here, and
    // skipping its length would swallow the stream
    if (this->block_.type == FLAC_METADATA_TYPE_INVALID) {
        return FLAC_DECODER_ERROR_BAD_HEADER;
    }

    // RFC 9639 §8.2: STREAMINFO is the first metadata block, appears only once, and has one size
    const bool is_streaminfo = this->block_.type == FLAC_METADATA_TYPE_STREAMINFO;
    if (is_streaminfo == this->streaminfo_seen_) {
        return FLAC_DECODER_ERROR_BAD_HEADER;
    }
    this->streaminfo_seen_ = true;
    if (is_streaminfo) {
        return (this->block_.length == FLACStreamInfo::RAW_SIZE) ? FLAC_DECODER_SUCCESS
                                                                 : FLAC_DECODER_ERROR_BAD_HEADER;
    }

    // Decided once, here: a limit that changes during the block must not leave a buffer that
    // holds only part of it. An empty block has nothing to store.
    if (this->block_.length != 0 && this->block_.length <= this->get_max_size(this->block_.type)) {
        this->block_.data = static_cast<uint8_t*>(FLAC_MALLOC(this->block_.length));
        if (this->block_.data == nullptr) {
            return FLAC_DECODER_ERROR_MEMORY_ALLOCATION;
        }
    }
    return FLAC_DECODER_SUCCESS;
}

void FLACDecoder::MetadataReader::set_max_size(FLACMetadataType type, uint32_t max_size) {
    if (!this->max_sizes_) {
        if (max_size == 0) {
            return;
        }
        this->max_sizes_ = static_cast<uint32_t*>(FLAC_MALLOC(LIMITS_COUNT * sizeof(uint32_t)));
        if (!this->max_sizes_) {
            return;
        }
        std::memset(this->max_sizes_, 0, LIMITS_COUNT * sizeof(uint32_t));
    }
    this->max_sizes_[std::min<size_t>(type, LIMITS_COUNT - 1)] = max_size;
}

uint32_t FLACDecoder::MetadataReader::get_max_size(FLACMetadataType type) const {
    return this->max_sizes_ ? this->max_sizes_[std::min<size_t>(type, LIMITS_COUNT - 1)] : 0;
}

const std::vector<FLACMetadataBlock>& FLACDecoder::MetadataReader::get_blocks() const {
    static const std::vector<FLACMetadataBlock> EMPTY_BLOCKS;
    return this->blocks_ ? *this->blocks_ : EMPTY_BLOCKS;
}

}  // namespace micro_flac
