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

#include "micro_flac/flac_decoder.h"

#include "alloc.h"
#include "bit_reader.h"
#include "compiler.h"
#include "crc.h"
#include "decorrelation.h"
#include "flac_format.h"
#include "frame_header.h"
#include "lpc.h"
#include "pcm_packing.h"
#ifndef MICRO_FLAC_DISABLE_OGG
#include "micro_ogg/ogg_demuxer.h"
#endif

#include <algorithm>
#include <cassert>
#include <cstring>
#include <type_traits>

namespace micro_flac {

// The bit-reader primitives (BitReaderLocal, refill_bit_buffer_local,
// read_uint_local, read_rice_sint_local) live in bit_reader.h.

// ============================================================================
// FLACMetadataBlock Lifecycle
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
// HeaderParseState Lifecycle
// ============================================================================

FLACDecoder::HeaderParseState::~HeaderParseState() {
    if (this->data) {
        FLAC_FREE(this->data);
    }
}

FLACDecoder::HeaderParseState::HeaderParseState(HeaderParseState&& other) noexcept
    : data(other.data),
      length(other.length),
      bytes_read(other.bytes_read),
      type(other.type),
      block_header_len(other.block_header_len),
      in_progress(other.in_progress),
      last_block(other.last_block),
      streaminfo_seen(other.streaminfo_seen) {
    std::memcpy(this->block_header_buf, other.block_header_buf, sizeof(this->block_header_buf));
    other.data = nullptr;
}

FLACDecoder::HeaderParseState& FLACDecoder::HeaderParseState::operator=(
    HeaderParseState&& other) noexcept {
    if (this != &other) {
        if (this->data) {
            FLAC_FREE(this->data);
        }
        this->data = other.data;
        this->length = other.length;
        this->bytes_read = other.bytes_read;
        std::memcpy(this->block_header_buf, other.block_header_buf, sizeof(this->block_header_buf));
        this->type = other.type;
        this->block_header_len = other.block_header_len;
        this->in_progress = other.in_progress;
        this->last_block = other.last_block;
        this->streaminfo_seen = other.streaminfo_seen;
        other.data = nullptr;
    }
    return *this;
}

// ============================================================================
// Lifecycle
// ============================================================================

FLACDecoder::FLACDecoder() = default;

FLACDecoder::~FLACDecoder() {
    this->free_buffers();
    if (this->max_metadata_sizes_) {
        FLAC_FREE(this->max_metadata_sizes_);
        this->max_metadata_sizes_ = nullptr;
    }
}

void FLACDecoder::reset() {
    // Free dynamic allocations, keeping the working sample buffers for the next stream
    this->free_stream_buffers();

    // Reset container detection and Ogg state
    this->container_type_ = ContainerType::UNKNOWN;
    this->decode_phase_ = DecodePhase::DETECT_CONTAINER;
    this->latched_error_ = FLAC_DECODER_SUCCESS;
    this->detect_buffer_len_ = 0;
    this->detect_buffer_fed_ = false;
    std::memset(this->detect_buffer_, 0, sizeof(this->detect_buffer_));
    this->headerless_ = false;
    this->search_consumed_ = 0;
    this->candidate_bytes_left_ = 0;
    this->search_allocation_failed_ = false;
#ifndef MICRO_FLAC_DISABLE_OGG
    this->ogg_bos_processed_ = false;
    this->ogg_bos_prefix_consumed_ = 0;
    this->ogg_eos_seen_ = false;
    this->ogg_frame_done_ = false;
    this->ogg_extra_reported_ = false;
    this->ogg_unread_bytes_ = 0;
#endif

    // Reset stream info (new stream may have different parameters)
    this->stream_info_ = FLACStreamInfo{};

    // Reset current frame properties
    this->curr_frame_block_size_ = 0;
    this->curr_frame_channel_assign_ = 0;
    this->curr_frame_bits_per_sample_ = 0;
    this->pending_output_offset_ = 0;
    this->pending_output_frames_ = 0;
    this->curr_frame_sample_rate_ = 0;
    this->curr_frame_channels_ = 0;
    this->streaminfo_sample_rate_ = 0;
    this->streaminfo_bits_per_sample_ = 0;

    // Reset input buffer state (stale pointers from the previous stream are not valid)
    this->buffer_ = nullptr;
    this->buffer_index_ = 0;
    this->bytes_left_ = 0;

    // Reset bit buffer
    this->bit_buffer_ = 0;
    this->bit_buffer_length_ = 0;

    // Reset decoder flags
    this->out_of_data_ = false;

    // Reset all streaming decode state machines
    this->frame_ = FrameState{};
    this->subframe_ = SubframeState{};
    this->lpc_ = LpcState{};
    this->residual_ = ResidualState{};
    this->rice_ = RiceState{};
    this->header_parse_ = HeaderParseState{};

    // NOTE: enable_crc_check_, enable_format_change_, max_metadata_sizes_ and
    // sync_search_limit_ are intentionally NOT reset here; they represent user configuration
    // that should persist across resets.
}

// ============================================================================
// Core Decoding API
// ============================================================================

FLACDecoderResult FLACDecoder::decode(const uint8_t* input, size_t input_len, int32_t* output,
                                      size_t output_size_samples, size_t& bytes_consumed,
                                      size_t& samples_decoded) {
    return this->decode_impl(input, input_len, reinterpret_cast<uint8_t*>(output),
                             output_size_samples * sizeof(int32_t), bytes_consumed, samples_decoded,
                             true);
}

FLACDecoderResult FLACDecoder::decode(const uint8_t* input, size_t input_len, uint8_t* output,
                                      size_t output_size_bytes, size_t& bytes_consumed,
                                      size_t& samples_decoded) {
    return this->decode_impl(input, input_len, output, output_size_bytes, bytes_consumed,
                             samples_decoded, false);
}

FLACDecoderResult FLACDecoder::decode_impl(const uint8_t* input, size_t input_len, uint8_t* output,
                                           size_t output_size, size_t& bytes_consumed,
                                           size_t& samples_decoded, bool output_32bit) {
    bytes_consumed = 0;
    samples_decoded = 0;

    // A null input with zero length means "no new bytes": typically a call after the last
    // input that drains a frame's pending output. Point it at an empty buffer so the parsing
    // below never sees null; a null input with bytes is still a caller error.
    static const uint8_t NO_INPUT = 0;
    if (input == nullptr) {
        if (input_len != 0) {
            return FLAC_DECODER_ERROR_INVALID_ARGUMENT;
        }
        input = &NO_INPUT;
    }

    if (this->decode_phase_ == DecodePhase::DONE) {
        return FLAC_DECODER_END_OF_STREAM;
    }

    if (this->decode_phase_ == DecodePhase::ERROR) {
        return this->latched_error_;
    }

    // Phase 1: Detect container format from first 4 bytes
    if (this->decode_phase_ == DecodePhase::DETECT_CONTAINER) {
        while (this->detect_buffer_len_ < 4 && bytes_consumed < input_len) {
            this->detect_buffer_[this->detect_buffer_len_++] = input[bytes_consumed++];
        }

        if (this->detect_buffer_len_ < 4) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }

        if (this->detect_buffer_[0] == 'O' && this->detect_buffer_[1] == 'g' &&
            this->detect_buffer_[2] == 'g' && this->detect_buffer_[3] == 'S') {
#ifndef MICRO_FLAC_DISABLE_OGG
            this->container_type_ = ContainerType::OGG_FLAC;
            // Streaming mode: only a 282-byte header staging buffer is needed
            this->ogg_demuxer_ = std::make_unique<micro_ogg::OggDemuxer>();
#else
            return this->set_fatal_error(FLAC_DECODER_ERROR_INPUT_INVALID);
#endif
        } else if (this->detect_buffer_[0] == 'f' && this->detect_buffer_[1] == 'L' &&
                   this->detect_buffer_[2] == 'a' && this->detect_buffer_[3] == 'C') {
            this->container_type_ = ContainerType::NATIVE_FLAC;
        } else {
            // No marker: a native stream with no metadata, decoded from its first frame. A
            // stream that is neither fails the search in find_first_frame().
            this->container_type_ = ContainerType::NATIVE_FLAC;
            this->headerless_ = true;
        }

        this->decode_phase_ = DecodePhase::HEADER;
        // Fall through: remaining bytes after detection go to header parsing
    }

    // Validate the output buffer at the API boundary, before delegating: null is a caller
    // error, and a buffer that can't hold one interleaved frame a sizing error.
    if (this->decode_phase_ == DecodePhase::AUDIO) {
        if (output == nullptr) {
            return FLAC_DECODER_ERROR_INVALID_ARGUMENT;
        }
        if (output_size < this->get_output_frame_bytes(output_32bit)) {
            return FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL;
        }

        // Finish outputting the last decoded frame before touching the input or the Ogg
        // demuxer. The frame is already decoded, so this only packs the next range.
        if (this->pending_output_frames_ != 0) {
            const uint32_t frames =
                this->output_block(output, output_size, this->pending_output_offset_,
                                   this->pending_output_frames_, output_32bit);
            samples_decoded = static_cast<size_t>(frames) * this->stream_info_.num_channels();
            return FLAC_DECODER_SUCCESS;
        }
    }

    // Delegate to container-specific handler
    const uint8_t* remaining_input = input + bytes_consumed;
    size_t remaining_len = input_len - bytes_consumed;
    size_t delegate_consumed = 0;

    FLACDecoderResult result = FLAC_DECODER_ERROR_INTERNAL;
#ifndef MICRO_FLAC_DISABLE_OGG
    if (this->container_type_ == ContainerType::OGG_FLAC) {
        result = this->decode_ogg(remaining_input, remaining_len, output, output_size,
                                  delegate_consumed, samples_decoded, output_32bit);
    } else
#endif
    {
        result = this->decode_native(remaining_input, remaining_len, output, output_size,
                                     delegate_consumed, samples_decoded, output_32bit);
    }
    bytes_consumed += delegate_consumed;
    return result;
}

// ============================================================================
// Configuration Methods
// ============================================================================

void FLACDecoder::set_max_metadata_size(FLACMetadataType type, uint32_t max_size) {
    // Use array indexing for faster access (types 0-6 map directly, others use index 7)
    size_t index = (static_cast<size_t>(type) < METADATA_SIZE_LIMITS_COUNT - 1)
                       ? static_cast<size_t>(type)
                       : METADATA_SIZE_LIMITS_COUNT - 1;
    if (!this->max_metadata_sizes_) {
        if (max_size == 0) {
            return;
        }
        this->max_metadata_sizes_ =
            static_cast<uint32_t*>(FLAC_MALLOC(METADATA_SIZE_LIMITS_COUNT * sizeof(uint32_t)));
        if (!this->max_metadata_sizes_) {
            return;
        }
        std::memset(this->max_metadata_sizes_, 0, METADATA_SIZE_LIMITS_COUNT * sizeof(uint32_t));
    }
    this->max_metadata_sizes_[index] = max_size;
}

// Public API accessor mirroring set_max_metadata_size(); no in-tree caller needs to read
// the limit back, but library consumers do.
// cppcheck-suppress unusedFunction
uint32_t FLACDecoder::get_max_metadata_size(FLACMetadataType type) const {
    // Use array indexing for faster access (types 0-6 map directly, others use index 7)
    size_t index = (static_cast<size_t>(type) < METADATA_SIZE_LIMITS_COUNT - 1)
                       ? static_cast<size_t>(type)
                       : METADATA_SIZE_LIMITS_COUNT - 1;
    return this->max_metadata_sizes_ ? this->max_metadata_sizes_[index] : 0;
}

const std::vector<FLACMetadataBlock>& FLACDecoder::get_metadata_blocks() const {
    static const std::vector<FLACMetadataBlock> EMPTY_METADATA_BLOCKS;
    return this->metadata_blocks_ ? *this->metadata_blocks_ : EMPTY_METADATA_BLOCKS;
}

// Public API convenience accessor (single-match lookup by type) alongside
// get_metadata_blocks(); no in-tree caller needs a single-type lookup, but library
// consumers do (e.g. fetching FLAC_METADATA_TYPE_PICTURE).
// cppcheck-suppress unusedFunction
const FLACMetadataBlock* FLACDecoder::get_metadata_block(FLACMetadataType type) const {
    for (const auto& block : this->get_metadata_blocks()) {
        if (block.type == type) {
            return &block;
        }
    }
    return nullptr;
}

// ============================================================================
// Decode Pipeline
// ============================================================================

FLACDecoderResult FLACDecoder::decode_native(const uint8_t* input, size_t input_len,
                                             uint8_t* output, size_t output_size,
                                             size_t& bytes_consumed, size_t& samples_decoded,
                                             bool output_32bit) {
    bytes_consumed = 0;
    samples_decoded = 0;

    if (this->decode_phase_ == DecodePhase::HEADER) {
        if (this->headerless_) {
            return this->find_first_frame(input, input_len, output, output_size, bytes_consumed,
                                          output_32bit);
        }

        // First call for native FLAC: feed detect_buffer_ (4 "fLaC" magic bytes) to read_header.
        // For Ogg FLAC, detect_buffer_len_ is 0 (magic comes from packet body), so skip this.
        // read_header accumulates STREAMINFO bytes incrementally, so no pre-buffering needed.
        if (!this->detect_buffer_fed_) {
            this->detect_buffer_fed_ = true;

            if (this->detect_buffer_len_ > 0) {
                size_t header_consumed = 0;
                auto result = this->read_header(this->detect_buffer_, this->detect_buffer_len_,
                                                header_consumed);

                if (result == FLAC_DECODER_SUCCESS) {
                    this->decode_phase_ = DecodePhase::AUDIO;
                    return FLAC_DECODER_HEADER_READY;
                }
                if (result < 0) {
                    return this->set_fatal_error(result);
                }
                // NEED_MORE_DATA: fall through to process user input
                if (bytes_consumed >= input_len) {
                    return FLAC_DECODER_NEED_MORE_DATA;
                }
            }
        }

        // Feed remaining input to read_header for additional metadata blocks
        size_t header_consumed = 0;
        auto result =
            this->read_header(input + bytes_consumed, input_len - bytes_consumed, header_consumed);
        bytes_consumed += header_consumed;

        if (result == FLAC_DECODER_NEED_MORE_DATA) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        if (result == FLAC_DECODER_SUCCESS) {
            this->decode_phase_ = DecodePhase::AUDIO;
            return FLAC_DECODER_HEADER_READY;
        }
        // Header parse error: transition to ERROR so subsequent calls return the
        // same error. The caller must use reset() before retrying.
        return this->set_fatal_error(result);
    }

    if (this->decode_phase_ == DecodePhase::AUDIO) {
        // Output buffer is validated at the API boundary (decode_impl) before delegation.
        uint32_t num_samples = 0;
        auto result =
            this->decode_frame(input, input_len, output, output_size, &num_samples, output_32bit);
        bytes_consumed = this->get_bytes_index();

        if (result == FLAC_DECODER_NEED_MORE_DATA) {
            bytes_consumed = input_len;  // decode_frame consumed all input
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        if (result == FLAC_DECODER_SUCCESS) {
            samples_decoded = num_samples;
            return FLAC_DECODER_SUCCESS;
        }
        if (result == FLAC_DECODER_END_OF_STREAM) {
            this->decode_phase_ = DecodePhase::DONE;
            return FLAC_DECODER_END_OF_STREAM;
        }
        return result;  // Error
    }

    return FLAC_DECODER_END_OF_STREAM;
}

// The largest a frame described by `header` can be, in bytes: its samples stored uncompressed
// (one extra bit per sample covers a stereo side channel), plus the subframe headers, wasted
// bits and CRC. Encoders store a subframe uncompressed rather than let it grow past that.
static size_t max_frame_bytes(const FrameHeaderInfo& header, size_t header_bytes) {
    const size_t sample_bits =
        static_cast<size_t>(header.block_size) * header.num_channels * (header.bits_per_sample + 1);
    // Per channel: subframe header (8 bits) and wasted-bits count (at most the depth)
    const size_t subframe_bits =
        static_cast<size_t>(header.num_channels) * (8 + header.bits_per_sample);
    return header_bytes + (sample_bits + subframe_bits + 7) / 8 + 2;
}

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::find_first_frame(const uint8_t* input,
                                                                  size_t input_len, uint8_t* output,
                                                                  size_t output_size,
                                                                  size_t& bytes_consumed,
                                                                  bool output_32bit) {
    bytes_consumed = 0;

    // The 4 bytes read for container detection start the search. A frame header is at least
    // 6 bytes, so they can't complete one on their own.
    if (!this->detect_buffer_fed_) {
        this->detect_buffer_fed_ = true;
        size_t detect_consumed = 0;
        this->scan_frame_header(this->detect_buffer_, this->detect_buffer_len_, detect_consumed);
        // All of them were taken from the input; a scan that stopped early passed the limit
        this->search_consumed_ = this->detect_buffer_len_;
    }

    for (;;) {
        if (this->frame_.stage == FrameDecodeStage::IDLE) {
            if (this->search_consumed_ - this->frame_.header_buffer_len >
                this->sync_search_limit_) {
                // The detection bytes alone passed it (no candidate in them, limit < 4)
                return this->fail_search();
            }
            // The scan stops as soon as the bytes it skips pass the limit
            size_t scanned = 0;
            const bool found = this->scan_frame_header(input + bytes_consumed,
                                                       input_len - bytes_consumed, scanned);
            bytes_consumed += scanned;
            this->search_consumed_ += scanned;
            // Bytes still in the header buffer may yet start the first frame
            if (this->search_consumed_ - this->frame_.header_buffer_len >
                this->sync_search_limit_) {
                return this->fail_search();
            }
            if (!found) {
                return FLAC_DECODER_NEED_MORE_DATA;
            }

            // Decode the candidate with its CRC-16 checked, whatever the user's setting: it
            // is what tells a frame from data that happens to look like a frame header. It may
            // read no further than the largest frame its header describes, so data that keeps
            // a residual's unary run going can't hold the search past the limit.
            this->frame_.stage = FrameDecodeStage::FRAME_HEADER;
            this->frame_.footer_pending = false;
            this->frame_.running_crc16 = 0;
            this->frame_.check_crc = true;
            FrameHeaderInfo header{};
            parse_frame_header(this->frame_.header_buffer, this->frame_.header_buffer_len, 0, 0,
                               false, header);  // Already validated by the scan
            this->candidate_bytes_left_ = max_frame_bytes(header, this->frame_.header_buffer_len) -
                                          this->frame_.header_buffer_len;
        }

        uint32_t num_samples = 0;
        const size_t remaining = std::min(input_len - bytes_consumed, this->candidate_bytes_left_);
        FLACDecoderResult result = this->decode_frame(input + bytes_consumed, remaining, output,
                                                      output_size, &num_samples, output_32bit);
        const size_t used =
            (result == FLAC_DECODER_NEED_MORE_DATA) ? remaining : this->get_bytes_index();
        bytes_consumed += used;
        this->search_consumed_ += used;
        this->candidate_bytes_left_ -= used;

        if (result == FLAC_DECODER_NEED_MORE_DATA) {
            if (this->candidate_bytes_left_ != 0) {
                return FLAC_DECODER_NEED_MORE_DATA;
            }
            // Longer than any frame its header describes: not a frame
            this->reset_frame_state();
        }
        if (result == FLAC_DECODER_STREAM_INFO_CHANGED) {
            // stream_info_ starts empty, so the first frame always reports a change: it
            // passed its CRC-16, and decode_frame() adopted its format and left it pending.
            // The output phase raised only the maximum block size; set the minimum too.
            this->stream_info_.set_block_sizes(this->curr_frame_block_size_,
                                               this->curr_frame_block_size_);
            this->decode_phase_ = DecodePhase::AUDIO;
            return FLAC_DECODER_HEADER_READY;
        }
        if (result == FLAC_DECODER_ERROR_MEMORY_ALLOCATION) {
            this->search_allocation_failed_ = true;
        }

        // The candidate wasn't a frame (or didn't fit in memory): everything consumed so far
        // precedes the first frame, and the search resumes where its decode stopped. Its
        // header may have claimed a long block in many channels: free the sample buffers it
        // sized rather than keep them for the stream's life.
        this->free_sample_buffers();
        if (this->search_consumed_ > this->sync_search_limit_) {
            return this->fail_search();
        }
    }
}

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::fail_search() {
    // A candidate too large for memory may have been the first frame: say so rather than
    // report data that isn't FLAC
    return this->set_fatal_error(this->search_allocation_failed_
                                     ? FLAC_DECODER_ERROR_MEMORY_ALLOCATION
                                     : FLAC_DECODER_ERROR_INPUT_INVALID);
}

FLAC_COLD_SECTION bool FLACDecoder::scan_frame_header(const uint8_t* buffer, size_t buffer_length,
                                                      size_t& consumed) {
    uint8_t* header = this->frame_.header_buffer;
    uint8_t& len = this->frame_.header_buffer_len;
    // Bytes the search consumed before this buffer. Skipped so far: base + pos - len, the
    // buffered bytes not yet skipped. The caller checked it starts within the limit.
    const size_t base = this->search_consumed_;
    const size_t limit = this->sync_search_limit_;
    size_t pos = 0;

    for (;;) {
        // Whether the buffered bytes can start a frame header: the sync code, then a header
        // that parses and passes its CRC-8. No STREAMINFO backs fields coded as "see
        // STREAMINFO", so a header using one fails.
        bool valid = true;
        bool complete = false;
        // NOLINTBEGIN(readability-magic-numbers) -- sync code bytes and the 5 bytes
        // compute_frame_header_length() reads
        if ((len >= 1 && header[0] != 0xFF) || (len >= 2 && (header[1] & 0xFE) != 0xF8)) {
            valid = false;  // Not a sync code
        } else if (len >= 5) {
            const uint8_t target = compute_frame_header_length(header);
            if (target < FRAME_HEADER_MIN_LENGTH || len > target) {
                // len > target: after a drop, the buffer holds bytes past this header that
                // are gone from the input. Drop it too; the next frame's header is found.
                valid = false;
            } else if (len == target) {
                FrameHeaderInfo info{};
                valid = parse_frame_header(header, len, 0, 0, true, info) == FLAC_DECODER_SUCCESS;
                complete = valid;
            }
        }
        // NOLINTEND(readability-magic-numbers)

        if (complete) {
            consumed = pos;
            return true;
        }
        if (!valid) {
            // Drop the first byte; a header may start at any later one
            len--;
            std::memmove(header, header + 1, len);
            if (base + pos - len > limit) {
                consumed = pos;  // Passed the limit: stop here, whatever the input chunking
                return false;
            }
            continue;
        }
        if (pos == buffer_length) {
            consumed = pos;
            return false;
        }
        if (len == 0) {
            // Nothing buffered: skip straight to the next possible sync byte, looking no
            // further than one byte past the limit
            const size_t allowed = limit - (base + pos);
            const size_t span =
                (allowed >= buffer_length - pos) ? buffer_length - pos : allowed + 1;
            const void* sync = std::memchr(buffer + pos, 0xFF, span);
            if (sync == nullptr) {
                consumed = pos + span;  // The end of the buffer, or one byte past the limit
                return false;
            }
            pos = static_cast<size_t>(static_cast<const uint8_t*>(sync) - buffer);
        }
        header[len++] = buffer[pos++];
    }
}

#ifndef MICRO_FLAC_DISABLE_OGG
FLACDecoderResult FLACDecoder::decode_ogg(const uint8_t* input, size_t input_len, uint8_t* output,
                                          size_t output_size, size_t& bytes_consumed,
                                          size_t& samples_decoded, bool output_32bit) {
    bytes_consumed = 0;
    samples_decoded = 0;

    // Extra bytes after the last frame, handed back below: the demuxer is already past them
    if (this->ogg_unread_bytes_ != 0) {
        bytes_consumed = std::min(this->ogg_unread_bytes_, input_len);
        this->ogg_unread_bytes_ -= bytes_consumed;
        if (bytes_consumed != 0 && !this->ogg_extra_reported_) {
            this->ogg_extra_reported_ = true;
            return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
        }
        if (this->ogg_unread_bytes_ != 0) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }
    }

    // Step 1: Feed initial "OggS" detect_buffer to demuxer (once)
    if (this->ogg_bos_prefix_consumed_ == 0 && !this->ogg_bos_processed_) {
        auto state =
            this->ogg_demuxer_->get_next_data(this->detect_buffer_, this->detect_buffer_len_);
        this->detect_buffer_len_ = 0;
        // detect_buffer_fed_ stays false for decode_native reuse

        if (state.result != micro_ogg::OGG_NEED_MORE_DATA && state.result != micro_ogg::OGG_OK) {
            return this->set_fatal_error(FLAC_DECODER_ERROR_OGG_DEMUX);
        }
    }

    // This loop is bounded by input_len: it goes on only while input is left or the demuxer has
    // just made progress, by consuming bytes or by ending a packet with an empty segment.
    // Malformed files with many tiny Ogg pages may cause many iterations per call, but
    // the count is proportional to input size.
    while (true) {
        size_t remaining = input_len - bytes_consumed;
        auto state = this->ogg_demuxer_->get_next_data(input + bytes_consumed, remaining);
        bytes_consumed += state.bytes_consumed;

        if (state.result == micro_ogg::OGG_NEED_MORE_DATA) {
            if (this->ogg_eos_seen_) {
                return FLAC_DECODER_END_OF_STREAM;
            }
            // More input available (e.g., the next page's header), or a page header that used up
            // the input: its page may hold only the empty segment that ends a packet
            if (bytes_consumed < input_len || state.bytes_consumed != 0) {
                continue;
            }
            return FLAC_DECODER_NEED_MORE_DATA;
        }

        if (state.result != micro_ogg::OGG_OK) {
            return this->set_fatal_error(FLAC_DECODER_ERROR_OGG_DEMUX);
        }

        if (state.packet.is_eos && state.packet.is_last_on_page) {
            this->ogg_eos_seen_ = true;
        }

        const uint8_t* body = state.packet.data;
        size_t body_len = state.packet.length;

        if (body_len == 0) {
            // The empty segment that ends a packet continued from the last page
            if (state.packet.is_end_of_packet) {
                this->ogg_frame_done_ = false;
                if (this->drop_unfinished_frame()) {
                    return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
                }
            }
            continue;
        }

        // More of a packet whose frame is done: skip it, reporting it unless an error already has
        if (this->ogg_frame_done_) {
            this->ogg_frame_done_ = !state.packet.is_end_of_packet;
            if (!this->ogg_extra_reported_) {
                this->ogg_extra_reported_ = true;
                return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
            }
            continue;
        }

        // Step 2: Strip 9-byte BOS prefix byte-by-byte (streaming safe)
        if (!this->ogg_bos_processed_) {
            while (this->ogg_bos_prefix_consumed_ < OGG_BOS_HEADER_LENGTH && body_len > 0) {
                uint8_t idx = this->ogg_bos_prefix_consumed_;
                if (idx < sizeof(OGG_BOS_PREFIX) && body[0] != OGG_BOS_PREFIX[idx]) {
                    return this->set_fatal_error(FLAC_DECODER_ERROR_OGG_BAD_HEADER);
                }
                this->ogg_bos_prefix_consumed_++;
                body++;
                body_len--;
            }

            if (this->ogg_bos_prefix_consumed_ < OGG_BOS_HEADER_LENGTH) {
                continue;
            }
            this->ogg_bos_processed_ = true;

            if (body_len == 0) {
                continue;
            }
        }

        // Step 3: Delegate body bytes to decode_native for header/frame decoding
        size_t native_consumed = 0;
        size_t native_samples = 0;
        auto result = this->decode_native(body, body_len, output, output_size, native_consumed,
                                          native_samples, output_32bit);
        samples_decoded = native_samples;

        // A fatal error decode_native latched (a bad header) stops mid-packet; keep its code
        if (this->decode_phase_ == DecodePhase::ERROR) {
            return result;
        }
        // A rejected format change ends the stream, unlike the frame errors below
        if (result == FLAC_DECODER_ERROR_FRAME_MISMATCH) {
            return this->set_fatal_error(result);
        }

        // Each Ogg FLAC packet contains exactly one FLAC frame, so a packet with bytes after its
        // frame is malformed. The frame is good: return it alone, leaving the extra bytes in this
        // call's input for the next call to report. bytes_consumed then ends at the frame however
        // the input is chunked, so a caller at the end of its input still makes that call.
        if (result == FLAC_DECODER_SUCCESS || result == FLAC_DECODER_STREAM_INFO_CHANGED) {
            this->ogg_unread_bytes_ = body_len - native_consumed;
            bytes_consumed -= this->ogg_unread_bytes_;
            this->ogg_frame_done_ = !state.packet.is_end_of_packet;
            this->ogg_extra_reported_ = false;
            return result;
        }
        // A frame error costs only its packet: skip the rest and resume at the next one
        if (result < 0) {
            this->ogg_frame_done_ = !state.packet.is_end_of_packet;
            this->ogg_extra_reported_ = true;
            return result;
        }

        // The demuxer assumes all offered data is consumed (it auto-advances), so any other
        // result that leaves bytes behind (HEADER_READY) loses them
        if (native_consumed != body_len) {
            return this->set_fatal_error(FLAC_DECODER_ERROR_OGG_DEMUX);
        }

        if (result == FLAC_DECODER_NEED_MORE_DATA) {
            // A packet that ends before its frame does: the next packet is not the rest of it
            if (state.packet.is_end_of_packet && this->drop_unfinished_frame()) {
                return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
            }
            continue;
        }
        return result;  // HEADER_READY or END_OF_STREAM
    }
}

bool FLACDecoder::drop_unfinished_frame() {
    if (this->frame_.stage == FrameDecodeStage::IDLE) {
        return false;
    }
    this->reset_frame_state();
    return true;
}
#endif  // MICRO_FLAC_DISABLE_OGG

// ============================================================================
// Header Parsing
// ============================================================================

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::read_header(const uint8_t* buffer,
                                                             size_t buffer_length,
                                                             size_t& bytes_consumed) {
    static_assert(FLACStreamInfo::RAW_SIZE == STREAMINFO_SIZE, "STREAMINFO size mismatch");

    size_t pos = 0;
    size_t remaining = buffer_length;
    bytes_consumed = 0;

    if (!this->header_parse_.in_progress) {
        if (this->metadata_blocks_) {
            this->metadata_blocks_->clear();
        }
        if (this->header_parse_.data) {
            FLAC_FREE(this->header_parse_.data);
            this->header_parse_.data = nullptr;
        }

        // Accumulate 'fLaC' magic bytes (streaming-safe).
        // block_header_buf/block_header_len track progress across calls.
        // in_progress stays false until magic is complete, so re-entry
        // continues accumulation (the clear/free above are harmless no-ops).
        while (this->header_parse_.block_header_len < sizeof(MAGIC_BYTES) && remaining > 0) {
            if (buffer[pos] != MAGIC_BYTES[this->header_parse_.block_header_len]) {
                this->header_parse_.block_header_len = 0;
                return FLAC_DECODER_ERROR_BAD_MAGIC_NUMBER;
            }
            this->header_parse_.block_header_len++;
            pos++;
            remaining--;
        }
        if (this->header_parse_.block_header_len < sizeof(MAGIC_BYTES)) {
            bytes_consumed = pos;
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        // Magic complete; reset block_header_len for metadata block header use
        this->header_parse_.block_header_len = 0;
        this->header_parse_.in_progress = true;
    }

    while (!this->header_parse_.last_block || (this->header_parse_.length > 0)) {
        if (remaining == 0) {
            this->header_parse_.in_progress = true;
            bytes_consumed = pos;
            return FLAC_DECODER_NEED_MORE_DATA;
        }

        if (this->header_parse_.length == 0) {
            // Accumulate metadata block header bytes (4 bytes: 1-bit last + 7-bit type + 24-bit
            // length). This allows byte-by-byte streaming without requiring 4 bytes at once.
            while (this->header_parse_.block_header_len < 4 && remaining > 0) {
                this->header_parse_.block_header_buf[this->header_parse_.block_header_len++] =
                    buffer[pos++];
                remaining--;
            }
            if (this->header_parse_.block_header_len < 4) {
                this->header_parse_.in_progress = true;
                bytes_consumed = pos;
                return FLAC_DECODER_NEED_MORE_DATA;
            }

            const uint8_t* bh = this->header_parse_.block_header_buf;
            this->header_parse_.last_block = (bh[0] & 0x80) != 0;
            this->header_parse_.type = bh[0] & 0x7F;  // NOLINT(readability-magic-numbers)
            this->header_parse_.length =
                (static_cast<uint32_t>(bh[1]) << 16) | (static_cast<uint32_t>(bh[2]) << 8) | bh[3];
            this->header_parse_.block_header_len = 0;
            this->header_parse_.bytes_read = 0;

            // RFC 9639 forbids type 127, whose header byte is 0xFF with the last-block flag set:
            // reading audio as a block header (after a wrong block length) typically lands
            // here, and skipping its length would swallow the stream
            if (this->header_parse_.type == FLAC_METADATA_TYPE_INVALID) {
                bytes_consumed = pos;
                return FLAC_DECODER_ERROR_BAD_HEADER;
            }

            // RFC 9639 §8.2: STREAMINFO is the first metadata block and appears only once
            const bool is_streaminfo = this->header_parse_.type == FLAC_METADATA_TYPE_STREAMINFO;
            if (is_streaminfo == this->header_parse_.streaminfo_seen) {
                bytes_consumed = pos;
                return FLAC_DECODER_ERROR_BAD_HEADER;
            }
            this->header_parse_.streaminfo_seen = true;
        }

        // Determine if we should skip this metadata block due to size limits
        // Use array indexing for faster lookup (types 0-6 map directly, others use index 7)
        bool should_skip = false;
        if (this->header_parse_.type != FLAC_METADATA_TYPE_STREAMINFO) {
            size_t size_index = (this->header_parse_.type < METADATA_SIZE_LIMITS_COUNT - 1)
                                    ? this->header_parse_.type
                                    : METADATA_SIZE_LIMITS_COUNT - 1;
            uint32_t max_size =
                this->max_metadata_sizes_ ? this->max_metadata_sizes_[size_index] : 0;

            // Skip blocks that exceed the caller's size limit. Also skip zero-length
            // blocks: they carry no payload, so storing one would push a
            // FLACMetadataBlock whose data pointer is null (and reach a
            // memcpy(nullptr, _, 0) below). The skip branch resets the parse state
            // without allocating or storing anything.
            if (this->header_parse_.length == 0 || this->header_parse_.length > max_size) {
                should_skip = true;
            }
        }

        if (this->header_parse_.type == FLAC_METADATA_TYPE_STREAMINFO) {
            // FLAC spec mandates STREAMINFO is exactly 34 bytes
            if (this->header_parse_.length != FLACStreamInfo::RAW_SIZE) {
                bytes_consumed = pos;
                return FLAC_DECODER_ERROR_BAD_HEADER;
            }

            // Copy STREAMINFO bytes into stream_info_.raw_, streaming-safe.
            uint32_t needed = FLACStreamInfo::RAW_SIZE - this->header_parse_.bytes_read;
            uint32_t avail = (remaining < needed) ? static_cast<uint32_t>(remaining) : needed;
            std::memcpy(this->stream_info_.raw_ + this->header_parse_.bytes_read, buffer + pos,
                        avail);
            this->header_parse_.bytes_read += avail;
            pos += avail;
            remaining -= avail;

            if (this->header_parse_.bytes_read < FLACStreamInfo::RAW_SIZE) {
                this->header_parse_.in_progress = true;
                bytes_consumed = pos;
                return FLAC_DECODER_NEED_MORE_DATA;
            }

            this->header_parse_.length = 0;
            this->header_parse_.bytes_read = 0;
        } else if (should_skip) {
            uint32_t bytes_to_skip =
                std::min(this->header_parse_.length - this->header_parse_.bytes_read,
                         static_cast<uint32_t>(remaining));

            // Skip bytes in batch by advancing buffer position directly
            pos += bytes_to_skip;
            remaining -= bytes_to_skip;
            this->header_parse_.bytes_read += bytes_to_skip;

            if (this->header_parse_.bytes_read == this->header_parse_.length) {
                this->header_parse_.length = 0;
                this->header_parse_.bytes_read = 0;
            }
        } else {
            // Allocate data buffer once when block parsing starts
            if (!this->header_parse_.data && this->header_parse_.length > 0) {
                this->header_parse_.data =
                    static_cast<uint8_t*>(FLAC_MALLOC(this->header_parse_.length));
                if (!this->header_parse_.data) {
                    bytes_consumed = pos;
                    return FLAC_DECODER_ERROR_MEMORY_ALLOCATION;
                }
            }

            uint32_t bytes_to_read =
                std::min(this->header_parse_.length - this->header_parse_.bytes_read,
                         static_cast<uint32_t>(remaining));

            // Use batch memcpy into the pre-allocated buffer
            std::memcpy(this->header_parse_.data + this->header_parse_.bytes_read, buffer + pos,
                        bytes_to_read);
            pos += bytes_to_read;
            remaining -= bytes_to_read;
            this->header_parse_.bytes_read += bytes_to_read;

            if (this->header_parse_.bytes_read == this->header_parse_.length) {
                if (!this->metadata_blocks_) {
                    this->metadata_blocks_ = std::make_unique<std::vector<FLACMetadataBlock>>();
                }
                // Grow vector before transferring ownership so that if emplace_back
                // fails, header_parse_ still owns the data and its destructor cleans up.
                this->metadata_blocks_->emplace_back();
                auto& block = this->metadata_blocks_->back();
                block.type = static_cast<FLACMetadataType>(this->header_parse_.type);
                block.length = this->header_parse_.length;
                block.data = this->header_parse_.data;  // Transfer ownership
                this->header_parse_.data = nullptr;

                this->header_parse_.length = 0;
                this->header_parse_.bytes_read = 0;
            }
        }
    }

    if ((this->stream_info_.sample_rate() == 0) || (this->stream_info_.max_block_size() == 0)) {
        bytes_consumed = pos;
        return FLAC_DECODER_ERROR_BAD_HEADER;
    }

    if ((this->stream_info_.min_block_size() < 16) ||
        (this->stream_info_.min_block_size() > this->stream_info_.max_block_size()) ||
        (this->stream_info_.max_block_size() > UINT16_MAX)) {
        bytes_consumed = pos;
        return FLAC_DECODER_ERROR_BAD_BLOCK_SIZE;
    }

    // Header fields coded as "see STREAMINFO" refer to these, whatever format changes follow
    this->streaminfo_sample_rate_ = this->stream_info_.sample_rate();
    this->streaminfo_bits_per_sample_ = this->stream_info_.bits_per_sample();

    bytes_consumed = pos;
    return FLAC_DECODER_SUCCESS;
}

FLAC_HOT FLACDecoderResult FLACDecoder::decode_frame(const uint8_t* buffer, size_t buffer_length,
                                                     uint8_t* output_buffer, size_t output_size,
                                                     uint32_t* num_samples, bool output_32bit) {
    *num_samples = 0;

    // If idle, start a new frame
    if (this->frame_.stage == FrameDecodeStage::IDLE) {
        this->frame_.stage = FrameDecodeStage::FRAME_HEADER;
        this->frame_.header_buffer_len = 0;
        this->frame_.footer_pending = false;
        // CRC-16 covers all frame bytes from sync code through the last byte before the 2-byte
        // CRC field. Accumulated incrementally across three phases:
        //   1. header_buffer after header parse (decode_frame_header_phase)
        //   2. full user buffer on subframe NEED_MORE_DATA (decode_frame_subframe_phase)
        //   3. current buffer up to CRC field on footer entry (decode_frame_footer_phase)
        // Each phase CRCs exactly the bytes it consumed.
        this->frame_.running_crc16 = 0;
        this->frame_.check_crc = this->enable_crc_check_;
    }

    size_t consumed = 0;

    if (this->frame_.stage == FrameDecodeStage::FRAME_HEADER) {
        FLACDecoderResult ret = this->decode_frame_header_phase(buffer, buffer_length);
        if (ret != FLAC_DECODER_SUCCESS) {
            return ret;
        }
        consumed = this->buffer_index_;
    }

    // Remaining user buffer bytes after header consumption
    const uint8_t* data = buffer + consumed;
    size_t data_len = buffer_length - consumed;

    if (this->frame_.stage == FrameDecodeStage::SUBFRAME) {
        FLACDecoderResult ret = this->decode_frame_subframe_phase(data, data_len);
        if (ret == FLAC_DECODER_NEED_MORE_DATA) {
            this->buffer_index_ = buffer_length;
            return ret;
        }
        if (ret != FLAC_DECODER_SUCCESS) {
            if (FLAC_UNLIKELY(this->decode_phase_ == DecodePhase::HEADER)) {
                // A failed candidate in the first-frame search: resume right after the byte
                // where it failed, not after the read-ahead that the chunking decided
                this->unread_lookahead();
            }
            // buffer_index_ is relative to the sub-buffer (data); re-base it to the
            // caller's buffer so the bytes_consumed reported for this error is usable.
            this->buffer_index_ += consumed;
            this->reset_frame_state();
            return ret;
        }

        this->frame_.stage = FrameDecodeStage::FRAME_FOOTER;
        this->frame_.footer_pending = false;
    }

    if (this->frame_.stage == FrameDecodeStage::FRAME_FOOTER) {
        FLACDecoderResult ret = this->decode_frame_footer_phase(data, data_len);

        if (ret == FLAC_DECODER_NEED_MORE_DATA) {
            this->buffer_index_ = buffer_length;
            return ret;
        }
        if (ret != FLAC_DECODER_SUCCESS) {
            // Same re-basing as the success path below: without it, bytes_consumed
            // omits the header bytes and callers can never resync after a CRC error.
            this->buffer_index_ += consumed;
            this->reset_frame_state();
            return ret;
        }

        // Footer used the user sub-buffer (data), so add the header offset.
        this->buffer_index_ += consumed;
        this->buffer_ = buffer;
        this->bytes_left_ = buffer_length - this->buffer_index_;
        this->frame_.stage = FrameDecodeStage::IDLE;
    }

    // Output phase: output what fits; decode_impl() drains the rest on later calls
    if (this->frame_.stage == FrameDecodeStage::IDLE) {
        if (FLAC_UNLIKELY(this->frame_.longer_block)) {
            // A stream with no STREAMINFO: the longest block that decoded is the maximum
            this->stream_info_.set_block_sizes(this->stream_info_.min_block_size(),
                                               this->curr_frame_block_size_);
        }
        // A frame in a new format is adopted only once it has decoded and passed its CRC, so a
        // corrupt header can't change the stream's format. The whole frame is left pending:
        // decode_impl() outputs it once the caller has reconfigured and calls again.
        if (FLAC_UNLIKELY(this->frame_.format_changed)) {
            this->frame_.format_changed = false;
            this->stream_info_.set_format(this->curr_frame_sample_rate_, this->curr_frame_channels_,
                                          this->curr_frame_bits_per_sample_);
            this->pending_output_offset_ = 0;
            this->pending_output_frames_ = this->curr_frame_block_size_;
            return FLAC_DECODER_STREAM_INFO_CHANGED;
        }
        const uint32_t frames = this->output_block(output_buffer, output_size, 0,
                                                   this->curr_frame_block_size_, output_32bit);
        *num_samples = frames * this->stream_info_.num_channels();
        return FLAC_DECODER_SUCCESS;
    }

    // Should not reach here
    this->reset_frame_state();
    return FLAC_DECODER_ERROR_INTERNAL;
}

// Bytes from one channel to the next in frame_buffer_, where more than two channels are in rows
static size_t packed_row_bytes(size_t block_size, uint32_t bytes_per_sample) {
    return (block_size * bytes_per_sample + 3) & ~static_cast<size_t>(3);
}

uint8_t* FLACDecoder::get_packed(uint32_t channel, uint32_t index) const {
    const uint32_t bytes_per_sample = (this->curr_frame_bits_per_sample_ + 7) / 8;
    const uint32_t num_channels = this->curr_frame_channels_;
    if (num_channels <= 2) {
        return this->frame_buffer_ +
               (((static_cast<size_t>(index) * num_channels) + channel) * bytes_per_sample);
    }
    return this->frame_buffer_ +
           (channel * packed_row_bytes(this->curr_frame_block_size_, bytes_per_sample)) +
           (static_cast<size_t>(index) * bytes_per_sample);
}

uint32_t FLACDecoder::output_block(uint8_t* output, size_t output_size, uint32_t first,
                                   uint32_t count, bool output_32bit) {
    // The caller has checked that output_size holds at least one interleaved frame
    uint32_t frames = count;
    const size_t frame_bytes = this->get_output_frame_bytes(output_32bit);
    if (static_cast<size_t>(count) * frame_bytes > output_size) {
        frames = static_cast<uint32_t>(output_size / frame_bytes);
    }

    const uint32_t num_channels = this->curr_frame_channels_;
    const uint32_t bytes_per_sample = this->stream_info_.bytes_per_sample();
    const uint8_t* const packed = this->get_packed(0, first);
    if (num_channels <= 2) {
        const size_t samples = static_cast<size_t>(frames) * num_channels;
        if (output_32bit) {
            widen_samples(reinterpret_cast<int32_t*>(output), packed, samples, bytes_per_sample);
        } else {
            std::memcpy(output, packed, samples * bytes_per_sample);
        }
    } else {
        const size_t row_bytes = packed_row_bytes(this->curr_frame_block_size_, bytes_per_sample);
        if (output_32bit) {
            widen_rows(reinterpret_cast<int32_t*>(output), packed, row_bytes, frames, num_channels,
                       bytes_per_sample);
        } else {
            interleave_rows(output, packed, row_bytes, frames, num_channels, bytes_per_sample);
        }
    }

    this->pending_output_offset_ = first + frames;
    this->pending_output_frames_ = count - frames;
    return frames;
}

void FLACDecoder::reset_frame_state() {
    this->pending_output_offset_ = 0;
    this->pending_output_frames_ = 0;
    this->frame_ = FrameState{};
    this->subframe_ = SubframeState{};
    this->residual_ = ResidualState{};
    this->rice_ = RiceState{};
    this->bit_buffer_ = 0;
    this->bit_buffer_length_ = 0;
    this->out_of_data_ = false;
}

// ============================================================================
// Streaming State Machine
// ============================================================================

FLAC_HOT FLACDecoderResult FLACDecoder::decode_frame_header_phase(const uint8_t* buffer,
                                                                  size_t buffer_length) {
    size_t buf_offset = 0;

    // Phase 1: Accumulate first 5 bytes
    while (buf_offset < buffer_length && this->frame_.header_buffer_len < 5) {
        this->frame_.header_buffer[this->frame_.header_buffer_len++] = buffer[buf_offset++];
    }
    if (this->frame_.header_buffer_len < 5) {
        this->buffer_index_ = buffer_length;
        return FLAC_DECODER_NEED_MORE_DATA;
    }

    // Sync validation: quick-reject before computing target length
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (this->frame_.header_buffer[0] != 0xFF || (this->frame_.header_buffer[1] & 0xFE) != 0xF8) {
        // decode_native returns buffer_index_ as bytes_consumed; record this call's
        // consumed count so a stale value can't exceed buffer_length on error.
        this->buffer_index_ = buf_offset;
        if (this->frame_.header_buffer_len <= 1 && buf_offset >= buffer_length) {
            this->reset_frame_state();
            return FLAC_DECODER_END_OF_STREAM;
        }
        this->reset_frame_state();
        return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
    }

    // Phase 2: Compute exact target length, accumulate remaining bytes
    uint8_t target = compute_frame_header_length(this->frame_.header_buffer);
    if (target < FRAME_HEADER_MIN_LENGTH) {
        // Minimum valid frame header is 6 bytes; 0 indicates an invalid UTF-8 coded number
        this->buffer_index_ = buf_offset;  // this call's consumed count
        this->reset_frame_state();
        return FLAC_DECODER_ERROR_BAD_HEADER;
    }
    while (buf_offset < buffer_length && this->frame_.header_buffer_len < target) {
        this->frame_.header_buffer[this->frame_.header_buffer_len++] = buffer[buf_offset++];
    }
    if (this->frame_.header_buffer_len < target) {
        this->buffer_index_ = buffer_length;
        return FLAC_DECODER_NEED_MORE_DATA;
    }

    // Fields coded as "see STREAMINFO" mean the STREAMINFO block's values, not stream_info_'s
    // after a format change; with no STREAMINFO, they are invalid
    FrameHeaderInfo header_info{};
    FLACDecoderResult ret = parse_frame_header(
        this->frame_.header_buffer, this->frame_.header_buffer_len, this->streaminfo_sample_rate_,
        this->streaminfo_bits_per_sample_, this->frame_.check_crc, header_info);

    if (ret != FLAC_DECODER_SUCCESS) {
        this->buffer_index_ = buf_offset;  // this call's consumed count
        this->reset_frame_state();
        return ret;
    }

    this->curr_frame_block_size_ = header_info.block_size;
    this->curr_frame_channel_assign_ = header_info.channel_assignment;
    this->curr_frame_bits_per_sample_ = header_info.bits_per_sample;
    this->curr_frame_sample_rate_ = header_info.sample_rate;
    this->curr_frame_channels_ = header_info.num_channels;

    // No STREAMINFO bounds a headerless stream's blocks: a longer one raises max_block_size()
    // once it has decoded (decode_frame's output phase), up to the 16 bits the field holds
    const bool longer_block = this->curr_frame_block_size_ > this->stream_info_.max_block_size();
    if (FLAC_UNLIKELY(longer_block) &&
        (!this->headerless_ || this->curr_frame_block_size_ > UINT16_MAX)) {
        this->buffer_index_ = buf_offset;  // this call's consumed count
        this->reset_frame_state();
        return FLAC_DECODER_ERROR_BAD_BLOCK_SIZE;
    }
    this->frame_.longer_block = longer_block;

    // A format change is reported once the frame has decoded (see decode_frame's output phase)
    this->frame_.format_changed =
        header_info.sample_rate != this->stream_info_.sample_rate() ||
        header_info.num_channels != this->stream_info_.num_channels() ||
        header_info.bits_per_sample != this->stream_info_.bits_per_sample();

    // With CRC checking off, still require the header's CRC-8 for a change or a longer block:
    // it covers those fields, so a corrupt header can't reconfigure the caller's pipeline
    if (FLAC_UNLIKELY(this->frame_.format_changed || longer_block) && !this->frame_.check_crc) {
        const uint8_t crc_len = static_cast<uint8_t>(this->frame_.header_buffer_len - 1);
        if (calculate_crc8(this->frame_.header_buffer, crc_len) !=
            this->frame_.header_buffer[crc_len]) {
            this->buffer_index_ = buf_offset;  // this call's consumed count
            this->reset_frame_state();
            return FLAC_DECODER_ERROR_CRC_MISMATCH;
        }
    }

    // With format changes disabled (the default), reject the frame before sizing a buffer for
    // it. The first
    // frame of a stream with no STREAMINFO (the HEADER phase's search) sets the format.
    if (FLAC_UNLIKELY(this->frame_.format_changed) && !this->enable_format_change_ &&
        this->decode_phase_ == DecodePhase::AUDIO) {
        this->buffer_index_ = buf_offset;  // this call's consumed count
        this->reset_frame_state();
        return FLAC_DECODER_ERROR_FRAME_MISMATCH;
    }

    if (!this->reserve_sample_buffers()) {
        this->buffer_index_ = buf_offset;  // this call's consumed count
        this->reset_frame_state();
        return FLAC_DECODER_ERROR_MEMORY_ALLOCATION;
    }

    // CRC the frame header bytes
    if (this->frame_.check_crc) {
        this->frame_.running_crc16 = update_crc16(
            this->frame_.running_crc16, this->frame_.header_buffer, this->frame_.header_buffer_len);
    }

    this->frame_.header_buffer_len = 0;

    this->frame_.stage = FrameDecodeStage::SUBFRAME;
    this->frame_.resuming = false;
    this->frame_.channel_idx = 0;
    this->subframe_.slice_start = 0;

    this->buffer_index_ = buf_offset;

    return FLAC_DECODER_SUCCESS;
}

FLAC_HOT FLACDecoderResult FLACDecoder::decode_frame_subframe_phase(const uint8_t* buffer,
                                                                    size_t buffer_length) {
    bool resuming = this->frame_.resuming;
    this->set_buffer(buffer, buffer_length, !resuming);

    FLACDecoderResult sf_ret = this->decode_subframes();

    if (sf_ret == FLAC_DECODER_NEED_MORE_DATA) {
        this->drain_remaining_to_bit_buffer();
        this->frame_.resuming = true;
        this->buffer_index_ = buffer_length;
        this->bytes_left_ = 0;
        if (this->frame_.check_crc) {
            this->frame_.running_crc16 =
                update_crc16(this->frame_.running_crc16, buffer, buffer_length);
        }
    }

    return sf_ret;
}

FLAC_HOT FLACDecoderResult FLACDecoder::decode_frame_footer_phase(const uint8_t* buffer,
                                                                  size_t buffer_length) {
    // Phase 3: Frame Footer - consume alignment padding + 2 CRC-16 bytes via bit reader
    // We use read_uint to properly consume padding bits and CRC bytes from the bit stream,
    // since bit_buffer_ may contain bits from previous drains that can't be pushed back.
    if (!this->frame_.footer_pending) {
        // First entry (from Phase 2): consume byte-alignment padding (0-7 bits)
        if (this->bit_buffer_length_ % 8 != 0) {
            this->bit_buffer_length_ = static_cast<uint8_t>(this->bit_buffer_length_ & ~7U);
        }
        // CRC the frame data bytes from the current buffer
        if (this->frame_.check_crc) {
            size_t remaining_bytes = this->bit_buffer_length_ / 8;
            size_t frame_data_end = (this->buffer_index_ > remaining_bytes)
                                        ? (this->buffer_index_ - remaining_bytes)
                                        : 0;
            this->frame_.running_crc16 =
                update_crc16(this->frame_.running_crc16, this->buffer_, frame_data_end);
        }
    } else {
        // Resuming CRC read from a previous decode_frame call.
        this->set_buffer(buffer, buffer_length, false);
    }

    // Read 16 bits (2 bytes) of CRC-16 via the bit reader
    uint16_t crc_read = static_cast<uint16_t>(this->read_uint(16));
    if (FLAC_UNLIKELY(this->out_of_data_)) {
        this->drain_remaining_to_bit_buffer();
        this->frame_.footer_pending = true;
        this->buffer_index_ = buffer_length;
        this->bytes_left_ = 0;
        return FLAC_DECODER_NEED_MORE_DATA;
    }

    if (this->frame_.check_crc && crc_read != this->frame_.running_crc16) {
        // Push back over-read bytes just like the success path: the full frame
        // (through its CRC field) is consumed, so bytes_consumed lands exactly on
        // the next frame's sync code and callers can resume decoding there.
        this->reset_bit_buffer();
        return FLAC_DECODER_ERROR_CRC_MISMATCH;
    }

    // Push back any remaining whole bytes so buffer_index_ reflects
    // the true consumed position (start of next frame)
    this->reset_bit_buffer();
    return FLAC_DECODER_SUCCESS;
}

bool FLACDecoder::is_wide_side(uint32_t channel) const {
    // With 32-bit audio, all three joint stereo modes produce a 33-bit side channel: the first
    // channel in right-side, the second in the others. Its warm-up samples and predictions need
    // the full 33 bits.
    const uint32_t assignment = this->curr_frame_channel_assign_;
    return assignment >= CHANNEL_LEFT_SIDE && this->curr_frame_bits_per_sample_ == 32 &&
           channel == ((assignment == CHANNEL_RIGHT_SIDE) ? 0U : 1U);
}

bool FLACDecoder::reserve_sample_buffers() {
    // The frame can have more channels or bytes per sample than the stream after a format change,
    // and a longer block than max_block_size() in a stream with no STREAMINFO
    const size_t block_capacity =
        std::max(this->curr_frame_block_size_, this->stream_info_.max_block_size());
    const size_t frame_bytes =
        packed_row_bytes(block_capacity, (this->curr_frame_bits_per_sample_ + 7) / 8) *
        this->curr_frame_channels_;
    if (this->frame_buffer_capacity_ < frame_bytes) {
        this->free_frame_buffer();
        this->frame_buffer_ = static_cast<uint8_t*>(FLAC_MALLOC(frame_bytes));
        this->frame_buffer_capacity_ = (this->frame_buffer_ != nullptr) ? frame_bytes : 0;
    }

    const bool wide = this->is_wide_side(0) || this->is_wide_side(1);
    const size_t slice_bytes = (SLICE_HISTORY + std::min(block_capacity, size_t{SLICE_SAMPLES})) *
                               (wide ? sizeof(int64_t) : sizeof(int32_t));
    if (this->slice_buffer_capacity_ < slice_bytes) {
        this->free_slice_buffer();
        this->slice_buffer_ = FLAC_MALLOC_SLICE(slice_bytes);
        this->slice_buffer_capacity_ = (this->slice_buffer_ != nullptr) ? slice_bytes : 0;
    }
    return this->frame_buffer_ != nullptr && this->slice_buffer_ != nullptr;
}

FLAC_HOT FLACDecoderResult FLACDecoder::decode_subframes() {
    while (this->frame_.channel_idx < this->curr_frame_channels_) {
        const uint32_t channel = this->frame_.channel_idx;
        const uint32_t assignment = this->curr_frame_channel_assign_;
        uint32_t depth = this->curr_frame_bits_per_sample_;
        // A side channel has one more bit
        if (assignment >= CHANNEL_LEFT_SIDE &&
            channel == ((assignment == CHANNEL_RIGHT_SIDE) ? 0U : 1U)) {
            depth++;
        }
        const FLACDecoderResult result = FLAC_UNLIKELY(depth > 32)
                                             ? this->decode_subframe_impl<int64_t>(channel, depth)
                                             : this->decode_subframe_impl<int32_t>(channel, depth);
        if (result != FLAC_DECODER_SUCCESS) {
            return result;
        }
        this->subframe_.stage = SubframeDecodeStage::SUBFRAME_HEADER;
        this->subframe_.slice_start = 0;
        this->frame_.channel_idx++;
    }
    return FLAC_DECODER_SUCCESS;
}

template <typename SampleT>
FLAC_HOT FLACDecoderResult FLACDecoder::decode_subframe_impl(uint32_t channel,
                                                             uint32_t bits_per_sample) {
    using UnsignedT = typename std::make_unsigned<SampleT>::type;
    const uint32_t block_size = this->curr_frame_block_size_;
    SampleT* const slice = this->get_slice<SampleT>();

    while (true) {
        switch (this->subframe_.stage) {
            case SubframeDecodeStage::SUBFRAME_HEADER: {
                // If resuming mid-wasted-bits-loop, skip header byte read
                if (!this->subframe_.wasted_pending) {
                    // Read subframe header atomically: 1 (padding) + 6 (type) + 1 (shift flag) = 8
                    // bits
                    uint32_t header_byte = this->read_uint(8);
                    if (FLAC_UNLIKELY(this->out_of_data_)) {
                        return FLAC_DECODER_NEED_MORE_DATA;
                    }

                    // Parse: bit 7 = padding (ignored), bits 6-1 = type, bit 0 = shift flag
                    this->subframe_.type =
                        (header_byte >> 1) & 0x3F;  // NOLINT(readability-magic-numbers)
                    this->subframe_.shift = header_byte & 1;
                    this->subframe_.slice_pos = 0;
                }

                // Handle wasted bits: each read_uint(1) is atomic.
                // Bound `shift` inside the loop so pathological input (an unbounded run
                // of zero bits) is rejected immediately rather than wasting CPU until the
                // post-loop validator below fires.
                if (this->subframe_.shift >= 1) {
                    while (true) {
                        uint32_t bit = this->read_uint(1);
                        if (FLAC_UNLIKELY(this->out_of_data_)) {
                            this->subframe_.wasted_pending = true;
                            return FLAC_DECODER_NEED_MORE_DATA;
                        }
                        if (bit == 1) {
                            break;
                        }
                        if (FLAC_UNLIKELY(this->subframe_.shift >= bits_per_sample)) {
                            return FLAC_DECODER_ERROR_BAD_SAMPLE_DEPTH;
                        }
                        this->subframe_.shift++;
                    }
                }
                this->subframe_.wasted_pending = false;

                if (this->subframe_.shift >= bits_per_sample) {
                    return FLAC_DECODER_ERROR_BAD_SAMPLE_DEPTH;
                }
                this->subframe_.bits_per_sample = bits_per_sample - this->subframe_.shift;

                if (this->subframe_.type == SUBFRAME_TYPE_CONSTANT) {
                    this->subframe_.stage = SubframeDecodeStage::SUBFRAME_CONSTANT;
                } else if (this->subframe_.type == SUBFRAME_TYPE_VERBATIM) {
                    this->subframe_.stage = SubframeDecodeStage::SUBFRAME_VERBATIM;
                } else if (this->subframe_.type >= SUBFRAME_TYPE_FIXED_MIN &&
                           this->subframe_.type <= SUBFRAME_TYPE_FIXED_MAX) {
                    this->lpc_.order = this->subframe_.type - SUBFRAME_TYPE_FIXED_MIN;
                    if (this->lpc_.order >= block_size) {
                        return FLAC_DECODER_ERROR_BAD_LPC_PARAMS;
                    }
                    this->subframe_.stage = SubframeDecodeStage::SUBFRAME_WARMUP;
                } else if (this->subframe_.type >= SUBFRAME_TYPE_LPC_MIN &&
                           this->subframe_.type <= SUBFRAME_TYPE_LPC_MAX) {
                    this->lpc_.order = this->subframe_.type - (SUBFRAME_TYPE_LPC_MIN - 1);
                    if (this->lpc_.order >= block_size) {
                        return FLAC_DECODER_ERROR_BAD_LPC_PARAMS;
                    }
                    this->subframe_.stage = SubframeDecodeStage::SUBFRAME_WARMUP;
                } else {
                    return FLAC_DECODER_ERROR_RESERVED_SUBFRAME_TYPE;
                }
                continue;
            }

            case SubframeDecodeStage::SUBFRAME_CONSTANT: {
                SampleT value = this->read_sint_t<SampleT>(
                    static_cast<uint8_t>(this->subframe_.bits_per_sample));
                if (FLAC_UNLIKELY(this->out_of_data_)) {
                    return FLAC_DECODER_NEED_MORE_DATA;
                }
                value =
                    static_cast<SampleT>(static_cast<UnsignedT>(value) << this->subframe_.shift);
                std::fill(slice, slice + this->get_slice_length(), value);
                while (const uint32_t length = this->get_slice_length()) {
                    this->store_slice(slice, channel, length);
                }
                return FLAC_DECODER_SUCCESS;
            }

            case SubframeDecodeStage::SUBFRAME_VERBATIM: {
                while (const uint32_t length = this->get_slice_length()) {
                    for (uint32_t i = this->subframe_.slice_pos; i < length; i++) {
                        SampleT val = this->read_sint_t<SampleT>(
                            static_cast<uint8_t>(this->subframe_.bits_per_sample));
                        if (FLAC_UNLIKELY(this->out_of_data_)) {
                            this->subframe_.slice_pos = i;
                            return FLAC_DECODER_NEED_MORE_DATA;
                        }
                        slice[i] = static_cast<SampleT>(static_cast<UnsignedT>(val)
                                                        << this->subframe_.shift);
                    }
                    this->store_slice(slice, channel, length);
                }
                return FLAC_DECODER_SUCCESS;
            }

            case SubframeDecodeStage::SUBFRAME_WARMUP: {
                // All in the first slice: the order is below the block size, and at most 32
                for (uint32_t i = this->subframe_.slice_pos; i < this->lpc_.order; i++) {
                    SampleT val = this->read_sint_t<SampleT>(
                        static_cast<uint8_t>(this->subframe_.bits_per_sample));
                    if (FLAC_UNLIKELY(this->out_of_data_)) {
                        this->subframe_.slice_pos = i;
                        return FLAC_DECODER_NEED_MORE_DATA;
                    }
                    slice[i] = val;
                }
                this->subframe_.slice_pos = this->lpc_.order;

                if (this->subframe_.type >= SUBFRAME_TYPE_LPC_MIN) {
                    this->lpc_.precision = 0;
                    this->subframe_.stage = SubframeDecodeStage::LPC_PARAMS;
                } else {
                    this->subframe_.stage = SubframeDecodeStage::RESIDUAL_HEADER;
                }
                continue;
            }

            case SubframeDecodeStage::LPC_PARAMS: {
                if (this->lpc_.precision == 0) {
                    // NOLINTNEXTLINE(readability-magic-numbers) -- LPC precision (4b) + shift (5b)
                    uint32_t precision_and_shift = this->read_uint(9);
                    if (FLAC_UNLIKELY(this->out_of_data_)) {
                        this->lpc_.precision = 0;  // sentinel: precision not read yet
                        this->lpc_.coef_idx = 0;
                        return FLAC_DECODER_NEED_MORE_DATA;
                    }

                    this->lpc_.precision = (precision_and_shift >> 5) + 1;

                    // Precision of 16 (0b1111 + 1) is reserved per RFC 9639
                    if (FLAC_UNLIKELY(this->lpc_.precision == 16)) {
                        return FLAC_DECODER_ERROR_BAD_LPC_PARAMS;
                    }

                    // Sign-extend bottom 5 bits
                    int32_t raw_shift =
                        precision_and_shift & 0x1F;  // NOLINT(readability-magic-numbers)
                    this->lpc_.shift = (raw_shift >= 16) ? (raw_shift - 32) : raw_shift;

                    // Negative shift is forbidden per RFC 9639 Appendix B.4
                    if (FLAC_UNLIKELY(this->lpc_.shift < 0)) {
                        return FLAC_DECODER_ERROR_BAD_LPC_PARAMS;
                    }

                    this->lpc_.coef_idx = 0;
                }

                // The bitstream has the newest sample's coefficient first
                const uint32_t history = lpc_history(this->lpc_.order);
                uint32_t i = this->lpc_.coef_idx;
                for (; i < this->lpc_.order; i++) {
                    // LPC coefficients are always <=15 bits, use int32_t path
                    int32_t coef =
                        this->read_sint_t<int32_t>(static_cast<uint8_t>(this->lpc_.precision));
                    if (FLAC_UNLIKELY(this->out_of_data_)) {
                        this->lpc_.coef_idx = i;
                        return FLAC_DECODER_NEED_MORE_DATA;
                    }
                    // coef value range [-16384, 16383] (precision <= 15 bits) fits int16_t.
                    this->lpc_.coefs[history - 1 - i] = static_cast<int16_t>(coef);
                }
                std::fill(this->lpc_.coefs, this->lpc_.coefs + history - this->lpc_.order,
                          static_cast<int16_t>(0));
                this->lpc_.coef_sum = 0;
                for (uint32_t j = 0; j < history; j++) {
                    this->lpc_.coef_sum += this->lpc_.coefs[j];
                }
                this->lpc_.small_sums = lpc_has_small_sums<SampleT>(
                    this->lpc_.coefs, history, this->lpc_.shift, this->subframe_.bits_per_sample);

                this->subframe_.stage = SubframeDecodeStage::RESIDUAL_HEADER;
                continue;
            }

            case SubframeDecodeStage::RESIDUAL_HEADER:
            case SubframeDecodeStage::RESIDUAL_PARTITION_PARAM:
            case SubframeDecodeStage::RESIDUAL_ESCAPE_BITS:
            case SubframeDecodeStage::RESIDUAL_SAMPLES: {
                while (const uint32_t length = this->get_slice_length()) {
                    const FLACDecoderResult result = this->decode_residuals(slice, length);
                    if (result != FLAC_DECODER_SUCCESS) {
                        return result;
                    }
                    this->restore_slice(slice, length);
                    this->store_slice(slice, channel, length);
                }
                return FLAC_DECODER_SUCCESS;
            }
        }
    }
}

template FLACDecoderResult FLACDecoder::decode_subframe_impl<int32_t>(uint32_t, uint32_t);
template FLAC_COLD_INSTANCE FLACDecoderResult FLACDecoder::decode_subframe_impl<int64_t>(uint32_t,
                                                                                         uint32_t);

template <typename SampleT>
void FLACDecoder::restore_slice(SampleT* slice, uint32_t length) {
    // A subframe's first slice starts with its warm-up samples, a later one right after the history
    // the last one left
    const bool first = this->subframe_.slice_start == 0;
    const uint32_t order = this->lpc_.order;
    const uint32_t begin = first ? order : 0;
    uint32_t history = order;
    if (this->subframe_.type >= SUBFRAME_TYPE_LPC_MIN) {
        history = lpc_history(order);
        const LpcFilter filter{this->lpc_.coefs,
                               order,
                               this->lpc_.shift,
                               this->lpc_.coef_sum,
                               this->subframe_.bits_per_sample,
                               this->lpc_.small_sums};
        restore_lpc(slice + begin, length - begin, first ? order : history, filter);
    } else {
        restore_fixed(slice + begin, length - begin, order);
    }

    // The history is at full precision and before the wasted bits come back. No slice but the last
    // is shorter than it.
    static_assert(SLICE_SAMPLES >= SLICE_HISTORY && SLICE_SAMPLES % 4 == 0, "unusable slice size");
    if (length == SLICE_SAMPLES) {
        std::memcpy(slice - history, slice + length - history, history * sizeof(SampleT));
    }

    if (this->subframe_.shift > 0) {
        using UnsignedT = typename std::make_unsigned<SampleT>::type;
        for (uint32_t i = 0; i < length; i++) {
            slice[i] =
                static_cast<SampleT>(static_cast<UnsignedT>(slice[i]) << this->subframe_.shift);
        }
    }
}

template <typename SampleT>
void FLACDecoder::store_slice(const SampleT* slice, uint32_t channel, uint32_t length) {
    const uint32_t bits_per_sample = this->curr_frame_bits_per_sample_;
    const uint32_t bytes_per_sample = (bits_per_sample + 7) / 8;
    const uint32_t shift = (bytes_per_sample * 8) - bits_per_sample;
    const uint32_t start = this->subframe_.slice_start;
    if (channel == 1 && this->curr_frame_channel_assign_ >= CHANNEL_LEFT_SIDE) {
        decorrelate_packed(this->get_packed(0, start), slice, length,
                           this->curr_frame_channel_assign_, bytes_per_sample, shift);
    } else {
        pack_samples(this->get_packed(channel, start), slice, length,
                     (this->curr_frame_channels_ == 2) ? 2 : 1, bytes_per_sample, shift);
    }
    this->subframe_.slice_start += length;
    this->subframe_.slice_pos = 0;
}

// Only the 33-bit side channel of 32-bit stereo runs the int64_t instances: out of the hot code
template FLAC_COLD_INSTANCE void FLACDecoder::restore_slice<int64_t>(int64_t*, uint32_t);
template FLAC_COLD_INSTANCE void FLACDecoder::store_slice<int64_t>(const int64_t*, uint32_t,
                                                                   uint32_t);

template <typename SampleT>
FLAC_OPTIMIZE_O3 FLACDecoderResult FLACDecoder::decode_residuals(SampleT* slice, uint32_t length) {
    while (true) {
        switch (this->subframe_.stage) {
            case SubframeDecodeStage::RESIDUAL_HEADER: {
                // Read method (2 bits) + partition_order (4 bits) = 6 bits atomically
                uint32_t method_and_order = this->read_uint(6);
                if (FLAC_UNLIKELY(this->out_of_data_)) {
                    return FLAC_DECODER_NEED_MORE_DATA;
                }

                uint32_t method = method_and_order >> 4;
                if (method >= 2) {
                    return FLAC_DECODER_ERROR_RESERVED_RESIDUAL_CODING_METHOD;
                }

                this->residual_.param_bits = (method == 1) ? 5 : 4;
                // NOLINTNEXTLINE(readability-magic-numbers) -- Rice escape: 5-bit or 4-bit param
                this->residual_.escape_param = (method == 1) ? 0x1F : 0xF;
                this->residual_.partition_order =
                    method_and_order & 0xF;  // NOLINT(readability-magic-numbers)

                const uint32_t num_partitions = 1U << this->residual_.partition_order;
                if ((this->curr_frame_block_size_ % num_partitions) != 0) {
                    return FLAC_DECODER_ERROR_BLOCK_SIZE_NOT_DIVISIBLE_RICE;
                }

                this->residual_.partition_idx = 0;
                this->residual_.partition_left = 0;
                this->residual_.is_escape = false;
                this->rice_.pending = false;

                this->subframe_.stage = SubframeDecodeStage::RESIDUAL_PARTITION_PARAM;
                continue;
            }

            case SubframeDecodeStage::RESIDUAL_PARTITION_PARAM:
            case SubframeDecodeStage::RESIDUAL_ESCAPE_BITS: {
                FLACDecoderResult param_ret = this->read_partition_param();
                if (param_ret != FLAC_DECODER_SUCCESS) {
                    return param_ret;
                }
                continue;
            }

            case SubframeDecodeStage::RESIDUAL_SAMPLES: {
                // As much of the partition as the slice takes
                const uint32_t slice_pos = this->subframe_.slice_pos;
                const uint32_t count = std::min(this->residual_.partition_left, length - slice_pos);
                FLACDecoderResult ret = FLAC_DECODER_SUCCESS;
                if (this->residual_.is_escape) {
                    ret = this->decode_escaped_samples(slice + slice_pos, count);
                } else {
                    ret = this->decode_rice_samples(
                        slice + slice_pos, static_cast<uint8_t>(this->residual_.param), count);
                }
                if (ret != FLAC_DECODER_SUCCESS) {
                    return ret;
                }

                // The next parameter is read when its samples are wanted: there is none after the
                // block's last partition
                if (this->residual_.partition_left == 0) {
                    this->subframe_.stage = SubframeDecodeStage::RESIDUAL_PARTITION_PARAM;
                }
                if (this->subframe_.slice_pos == length) {
                    return FLAC_DECODER_SUCCESS;
                }
                continue;
            }

            default:
                // Should not reach here: called with non-residual stage
                return FLAC_DECODER_ERROR_RESERVED_SUBFRAME_TYPE;
        }
    }
}

template FLACDecoderResult FLACDecoder::decode_residuals<int32_t>(int32_t*, uint32_t);
template FLAC_COLD_INSTANCE FLACDecoderResult FLACDecoder::decode_residuals<int64_t>(int64_t*,
                                                                                     uint32_t);

template <typename SampleT>
FLACDecoderResult FLACDecoder::decode_escaped_samples(SampleT* out_ptr, uint32_t count) {
    FLACDecoderResult result = FLAC_DECODER_SUCCESS;
    uint32_t sample_idx = 0;
    if (this->residual_.escape_bits == 0) {
        std::memset(out_ptr, 0, count * sizeof(SampleT));
        sample_idx = count;
    }
    const uint8_t escape_bits = static_cast<uint8_t>(this->residual_.escape_bits);
    for (; sample_idx < count; sample_idx++) {
        const int32_t val = this->read_sint_t<int32_t>(escape_bits);
        if (FLAC_UNLIKELY(this->out_of_data_)) {
            result = FLAC_DECODER_NEED_MORE_DATA;
            break;
        }
        out_ptr[sample_idx] = val;
    }
    this->subframe_.slice_pos += sample_idx;
    this->residual_.partition_left -= sample_idx;
    return result;
}

// Non-inline so the hot Rice sample loop gets a fresh register file. The
// surrounding subframe state machine holds many live values; isolating this
// loop in its own function lets the compiler allocate registers just for
// bit-reader state + partition locals.
template <typename SampleT>
FLAC_HOT FLAC_NOINLINE FLACDecoderResult FLACDecoder::decode_rice_samples(SampleT* out_ptr,
                                                                          uint8_t rice_param,
                                                                          uint32_t count) {
    // Residuals are always decoded as int32_t even on the int64_t (wide-side) path.
    // Per RFC 9639 §9.2.7.3, Rice-coded residuals must fit in a signed 32-bit two's
    // complement integer (excluding INT32_MIN), so int32_t is sufficient regardless
    // of the output sample type.
    uint32_t sample_idx = 0;

    // Hoist bit-reader state into a stack-local struct so the compiler can
    // keep it in registers across the loop instead of reloading through this->
    // on every iteration. Shared between the resume prefix and the hot loop
    // so we don't pay an extra store/load around the resume.
    BitReaderLocal st{};
    st.bit_buffer = this->bit_buffer_;
    st.bit_buffer_length = this->bit_buffer_length_;
    st.buffer = this->buffer_;
    st.buffer_index = this->buffer_index_;
    st.bytes_left = this->bytes_left_;

    bool oo_d = false;
    uint32_t unary_pending = 0;
    bool binary_pending = false;

    const uint32_t rice_mask = (static_cast<uint32_t>(1) << rice_param) - 1;
    const uint8_t* clz_table = rice_clz_table();

    // If resuming mid-rice-read, finish that one sample on the resume path
    // before entering the non-resuming hot loop. Rice parameter is < 32
    // (see note inside read_rice_sint_local); the assert here guards that
    // invariant locally.
    if (FLAC_UNLIKELY(this->rice_.pending)) {
        assert(rice_param < 32);
        int32_t val = read_rice_sint_local<true>(
            st, rice_param, rice_mask, clz_table, &oo_d, &unary_pending, &binary_pending,
            this->rice_.unary_count, this->rice_.binary_pending);
        if (FLAC_UNLIKELY(oo_d)) {
            this->bit_buffer_ = st.bit_buffer;
            this->bit_buffer_length_ = static_cast<uint8_t>(st.bit_buffer_length);
            this->buffer_index_ = st.buffer_index;
            this->bytes_left_ = st.bytes_left;
            this->out_of_data_ = true;
            this->rice_.unary_count = unary_pending;
            this->rice_.binary_pending = binary_pending;
            this->subframe_.slice_pos += sample_idx;
            this->residual_.partition_left -= sample_idx;
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        out_ptr[sample_idx] = val;
        sample_idx++;
        this->rice_.pending = false;
    }

    for (; sample_idx < count; sample_idx++) {
#if FLAC_RICE_WINDOW
        if (FLAC_LIKELY(rice_param <= RICE_WINDOW_MAX_PARAM) &&
            FLAC_LIKELY(st.bytes_left >= RICE_WINDOW_MARGIN) &&
            FLAC_LIKELY(st.buffer_index >= RICE_WINDOW_MARGIN)) {
            sample_idx = static_cast<uint32_t>(
                decode_rice_window(st, out_ptr + sample_idx, out_ptr + count, rice_param) -
                out_ptr);
            if (sample_idx == count) {
                break;
            }
        }
#endif
        int32_t val = read_rice_sint_local(st, rice_param, rice_mask, clz_table, &oo_d,
                                           &unary_pending, &binary_pending);
        if (FLAC_UNLIKELY(oo_d)) {
            this->bit_buffer_ = st.bit_buffer;
            this->bit_buffer_length_ = static_cast<uint8_t>(st.bit_buffer_length);
            this->buffer_index_ = st.buffer_index;
            this->bytes_left_ = st.bytes_left;
            this->out_of_data_ = true;
            this->rice_.unary_count = unary_pending;
            this->rice_.binary_pending = binary_pending;
            this->rice_.pending = true;
            this->subframe_.slice_pos += sample_idx;
            this->residual_.partition_left -= sample_idx;
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        out_ptr[sample_idx] = val;
    }

    this->bit_buffer_ = st.bit_buffer;
    this->bit_buffer_length_ = static_cast<uint8_t>(st.bit_buffer_length);
    this->buffer_index_ = st.buffer_index;
    this->bytes_left_ = st.bytes_left;
    this->subframe_.slice_pos += sample_idx;
    this->residual_.partition_left -= sample_idx;
    return FLAC_DECODER_SUCCESS;
}

template FLACDecoderResult FLACDecoder::decode_rice_samples<int32_t>(int32_t*, uint8_t, uint32_t);
template FLAC_COLD_INSTANCE FLACDecoderResult FLACDecoder::decode_rice_samples<int64_t>(int64_t*,
                                                                                        uint8_t,
                                                                                        uint32_t);

FLAC_HOT FLACDecoderResult FLACDecoder::read_partition_param() {
    if (this->subframe_.stage == SubframeDecodeStage::RESIDUAL_PARTITION_PARAM) {
        this->residual_.param = this->read_uint(this->residual_.param_bits);
        if (FLAC_UNLIKELY(this->out_of_data_)) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }

        uint32_t partition_count = this->curr_frame_block_size_ >> this->residual_.partition_order;
        if (this->residual_.partition_idx == 0) {
            // The first partition's count includes the warm-up samples
            if (partition_count < this->lpc_.order) {
                return FLAC_DECODER_ERROR_BAD_RICE_PARTITION;
            }
            partition_count -= this->lpc_.order;
        }
        this->residual_.partition_left = partition_count;
        this->residual_.partition_idx++;

        if (this->residual_.param < this->residual_.escape_param) {
            this->residual_.is_escape = false;
            this->subframe_.stage = SubframeDecodeStage::RESIDUAL_SAMPLES;
            return FLAC_DECODER_SUCCESS;
        }

        this->residual_.is_escape = true;
        this->subframe_.stage = SubframeDecodeStage::RESIDUAL_ESCAPE_BITS;
        // Intentional fall-through: escape partition needs the 5-bit escape sample size next
    }

    // RESIDUAL_ESCAPE_BITS
    this->residual_.escape_bits = this->read_uint(5);
    if (FLAC_UNLIKELY(this->out_of_data_)) {
        return FLAC_DECODER_NEED_MORE_DATA;
    }

    this->subframe_.stage = SubframeDecodeStage::RESIDUAL_SAMPLES;
    return FLAC_DECODER_SUCCESS;
}

void FLACDecoder::drain_remaining_to_bit_buffer() {
    // Drain unconsumed bytes from user's buffer into bit_buffer_.
    // Safe because: when read_uint fails, bit_buffer_length_ + 8*bytes_left_ < BIT_BUFFER_BITS
    while (this->bytes_left_ > 0) {
        this->bit_buffer_ = (this->bit_buffer_ << 8) |
                            static_cast<bit_buffer_t>(this->buffer_[this->buffer_index_++]);
        this->bit_buffer_length_ += 8;
        this->bytes_left_--;
    }
}

// ============================================================================
// Bit Stream Reading
// ============================================================================

FLAC_ALWAYS_INLINE uint32_t FLACDecoder::read_uint(uint8_t num_bits) {
    BitReaderLocal s{};
    s.bit_buffer = this->bit_buffer_;
    s.bit_buffer_length = this->bit_buffer_length_;
    s.buffer = this->buffer_;
    s.buffer_index = this->buffer_index_;
    s.bytes_left = this->bytes_left_;

    bool oo_d = false;
    const uint32_t result = read_uint_local(s, num_bits, oo_d);

    this->bit_buffer_ = s.bit_buffer;
    this->bit_buffer_length_ = static_cast<uint8_t>(s.bit_buffer_length);
    this->buffer_index_ = s.buffer_index;
    this->bytes_left_ = s.bytes_left;
    if (FLAC_UNLIKELY(oo_d)) {
        this->out_of_data_ = true;
    }
    return result;
}

template <typename SampleT>
FLAC_ALWAYS_INLINE SampleT FLACDecoder::read_sint_t(uint8_t num_bits) {
    if (FLAC_LIKELY(num_bits < 32)) {
        uint32_t next_int = this->read_uint(num_bits);
        uint32_t sign_bit = uint32_t(1) << (num_bits - 1);
        return static_cast<SampleT>(static_cast<int32_t>((next_int ^ sign_bit) - sign_bit));
    }
    if (num_bits == 32) {
        uint32_t next_int = this->read_uint(num_bits);
        return static_cast<SampleT>(static_cast<int32_t>(next_int));
    }
    // Handle 33-bit reads for side channel in 32-bit stereo

    // Pre-check: ensure enough data for the full read before consuming anything.
    // Without this, the first read_uint could succeed and consume bits, then
    // the second could fail, leaving the stream in a corrupt state on resume.
    size_t total_bits_available = this->bit_buffer_length_ + 8 * this->bytes_left_;
    if (total_bits_available < num_bits) {
        this->out_of_data_ = true;
        return 0;
    }
    // Both reads are now guaranteed to succeed
    uint32_t upper_bits = this->read_uint(num_bits - 32);
    uint32_t lower_bits = this->read_uint(32);

    int64_t value = (static_cast<int64_t>(upper_bits) << 32) | lower_bits;
    // Only 33-bit reads reach this branch (side channel in 32-bit stereo),
    // so the shifts of 32 and 33 on int64_t are well within the 63-bit limit.
    assert(num_bits > 32 && num_bits < 64);
    int64_t sign_bit = static_cast<int64_t>(1) << (num_bits - 1);
    if (value & sign_bit) {
        value |= ~((static_cast<int64_t>(1) << num_bits) - 1);
    }
    // Preserve the full 33-bit value; only int64_t reaches this branch.
    return static_cast<SampleT>(value);
}

template int32_t FLACDecoder::read_sint_t<int32_t>(uint8_t num_bits);
template FLAC_COLD_INSTANCE int64_t FLACDecoder::read_sint_t<int64_t>(uint8_t num_bits);

FLAC_COLD_SECTION void FLACDecoder::unread_lookahead() {
    // Whole bytes still in the bit buffer were loaded from this call's buffer: a read that
    // drained an earlier call's last bytes needed more bits than they held, so a read that
    // later succeeded used them all
    const size_t bytes =
        std::min(static_cast<size_t>(this->bit_buffer_length_ / 8), this->buffer_index_);
    this->buffer_index_ -= bytes;
    this->bytes_left_ += bytes;
    this->bit_buffer_length_ = 0;
    this->bit_buffer_ = 0;
}

void FLACDecoder::reset_bit_buffer() {
    assert(this->bit_buffer_length_ % 8 == 0);

    this->buffer_index_ -= static_cast<size_t>(this->bit_buffer_length_ / 8);
    this->bytes_left_ += static_cast<size_t>(this->bit_buffer_length_ / 8);
    this->bit_buffer_length_ = 0;
    this->bit_buffer_ = 0;
}

// ============================================================================
// Internal Utilities
// ============================================================================

void FLACDecoder::set_buffer(const uint8_t* buf, size_t len, bool reset_bits) {
    this->buffer_ = buf;
    this->buffer_index_ = 0;
    this->bytes_left_ = len;
    this->out_of_data_ = false;
    if (reset_bits) {
        this->bit_buffer_ = 0;
        this->bit_buffer_length_ = 0;
    }
}

void FLACDecoder::free_buffers() {
    this->free_sample_buffers();
    this->free_stream_buffers();
}

void FLACDecoder::free_sample_buffers() {
    this->free_frame_buffer();
    this->free_slice_buffer();
}

void FLACDecoder::free_frame_buffer() {
    if (this->frame_buffer_) {
        FLAC_FREE(this->frame_buffer_);
        this->frame_buffer_ = nullptr;
    }
    this->frame_buffer_capacity_ = 0;
}

void FLACDecoder::free_slice_buffer() {
    if (this->slice_buffer_) {
        FLAC_FREE(this->slice_buffer_);
        this->slice_buffer_ = nullptr;
    }
    this->slice_buffer_capacity_ = 0;
}

void FLACDecoder::free_stream_buffers() {
#ifndef MICRO_FLAC_DISABLE_OGG
    // Clean up Ogg demuxer
    this->ogg_demuxer_.reset();
#endif

    // Clear metadata blocks (destructors free each block's data via FLAC_FREE)
    this->metadata_blocks_.reset();

    // Free header parse buffer
    if (this->header_parse_.data) {
        FLAC_FREE(this->header_parse_.data);
        this->header_parse_.data = nullptr;
    }
}

}  // namespace micro_flac
