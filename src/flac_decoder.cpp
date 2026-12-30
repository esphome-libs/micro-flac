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

#include "compiler.h"
#include "crc.h"
#include "flac_format.h"
#include "frame_header.h"
#include "ogg_reader.h"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace micro_flac {

static_assert(alignof(FLACDecoder) <= alignof(void*), "Callers may place it in a plain heap block");

// ============================================================================
// Lifecycle
// ============================================================================

FLACDecoder::FLACDecoder() = default;

FLACDecoder::~FLACDecoder() = default;

void FLACDecoder::reset() {
    // The working sample buffers are kept for the next stream

    // Reset container detection
    this->decode_phase_ = DecodePhase::DETECT_CONTAINER;
    this->latched_error_ = FLAC_DECODER_SUCCESS;
    this->detect_buffer_len_ = 0;
    std::memset(this->detect_buffer_, 0, sizeof(this->detect_buffer_));
    this->headerless_ = false;
    this->search_.reset();
#ifndef MICRO_FLAC_DISABLE_OGG
    this->ogg_reader_.reset();
#endif

    // Reset stream info (new stream may have different parameters)
    this->stream_info_ = FLACStreamInfo{};
    this->metadata_.reset();

    this->streaminfo_sample_rate_ = 0;
    this->streaminfo_bits_per_sample_ = 0;

    // Reset the current frame and its pending output
    this->reset_frame_state();
    this->position_ = Position{};

    // NOTE: enable_crc_check_, enable_format_change_, the sync search limit and the metadata
    // size limits are intentionally NOT reset here; they represent user configuration that should
    // persist across resets.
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
            this->ogg_reader_ = std::make_unique<OggReader>();
#else
            return this->set_fatal_error(FLAC_DECODER_ERROR_INPUT_INVALID);
#endif
        } else if (this->detect_buffer_[0] == 'f' && this->detect_buffer_[1] == 'L' &&
                   this->detect_buffer_[2] == 'a' && this->detect_buffer_[3] == 'C') {
            this->metadata_.skip_marker();
        } else {
            // No marker: a native stream with no metadata, decoded from its first frame. A
            // stream that is neither fails the search in find_first_frame().
            this->headerless_ = true;
            // The search starts in these bytes: too few for a whole header, and if they pass its
            // limit, find_first_frame() finds out
            size_t consumed = 0;
            (void)this->search_.find_header(this->detect_buffer_, this->detect_buffer_len_,
                                            consumed, this->frame_.header_buffer,
                                            this->frame_.header_buffer_len);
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
    if (this->ogg_reader_) {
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
// Metadata Access
// ============================================================================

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

        const FLACDecoderResult result =
            this->metadata_.read(input, input_len, bytes_consumed, this->stream_info_);
        if (result == FLAC_DECODER_NEED_MORE_DATA) {
            return result;
        }
        if (result == FLAC_DECODER_SUCCESS) {
            // Header fields coded as "see STREAMINFO" refer to these, whatever format changes
            // follow
            this->streaminfo_sample_rate_ = this->stream_info_.sample_rate();
            this->streaminfo_bits_per_sample_ = this->stream_info_.bits_per_sample();
            this->decode_phase_ = DecodePhase::AUDIO;
            return FLAC_DECODER_HEADER_READY;
        }
        // Header parse error: transition to ERROR so subsequent calls return the
        // same error. The caller must use reset() before retrying.
        return this->set_fatal_error(result);
    }

    // Output buffer is validated at the API boundary (decode_impl) before delegation.
    return this->decode_frame(input, input_len, output, output_size, bytes_consumed,
                              samples_decoded, output_32bit);
}

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::find_first_frame(const uint8_t* input,
                                                                  size_t input_len, uint8_t* output,
                                                                  size_t output_size,
                                                                  size_t& bytes_consumed,
                                                                  bool output_32bit) {
    bytes_consumed = 0;

    for (;;) {
        if (this->frame_.stage == FrameDecodeStage::IDLE) {
            const FLACDecoderResult found = this->search_.find_header(
                input, input_len, bytes_consumed, this->frame_.header_buffer,
                this->frame_.header_buffer_len);
            if (found == FLAC_DECODER_NEED_MORE_DATA) {
                return found;
            }
            if (found != FLAC_DECODER_SUCCESS) {
                return this->set_fatal_error(found);
            }

            // Decode the candidate with its CRC-16 checked, whatever the user's setting: it
            // is what tells a frame from data that happens to look like a frame header
            this->frame_.stage = FrameDecodeStage::FRAME_HEADER;
            this->frame_.footer_pending = false;
            this->frame_.running_crc16 = 0;
            this->frame_.check_crc = true;
        }

        const size_t available =
            std::min(input_len - bytes_consumed, this->search_.candidate_bytes_left());
        size_t used = 0;
        size_t samples = 0;  // None: the first frame is left pending
        const FLACDecoderResult result = this->decode_frame(
            input + bytes_consumed, available, output, output_size, used, samples, output_32bit);
        bytes_consumed += used;
        this->search_.consume_candidate(used);

        if (result == FLAC_DECODER_NEED_MORE_DATA) {
            if (this->search_.candidate_bytes_left() != 0) {
                return FLAC_DECODER_NEED_MORE_DATA;
            }
            // Longer than any frame its header describes: not a frame
            this->reset_frame_state();
        }
        if (result == FLAC_DECODER_STREAM_INFO_CHANGED) {
            // stream_info_ starts empty, so the first frame always reports a change: it
            // passed its CRC-16, and decode_frame() adopted its format and left it pending.
            // The output phase raised only the maximum block size; set the minimum too.
            const uint32_t block_size = this->subframes_.get_block().size;
            this->stream_info_.set_block_sizes(block_size, block_size);
            this->decode_phase_ = DecodePhase::AUDIO;
            return FLAC_DECODER_HEADER_READY;
        }
        if (result == FLAC_DECODER_ERROR_MEMORY_ALLOCATION) {
            this->search_.set_allocation_failed();
        }

        // The candidate wasn't a frame (or didn't fit in memory): everything consumed so far
        // precedes the first frame, and the search resumes where its decode stopped. Its
        // header may have claimed a long block in many channels: free the sample buffers it
        // sized rather than keep them for the stream's life.
        this->subframes_.free_buffers();
    }
}

#ifndef MICRO_FLAC_DISABLE_OGG
FLACDecoderResult FLACDecoder::decode_ogg(const uint8_t* input, size_t input_len, uint8_t* output,
                                          size_t output_size, size_t& bytes_consumed,
                                          size_t& samples_decoded, bool output_32bit) {
    bytes_consumed = 0;
    samples_decoded = 0;

    while (true) {
        OggReader::Chunk chunk{};
        FLACDecoderResult result = this->ogg_reader_->read(input, input_len, bytes_consumed, chunk);
        if (result == FLAC_DECODER_ERROR_OGG_DEMUX || result == FLAC_DECODER_ERROR_OGG_BAD_HEADER) {
            return this->set_fatal_error(result);
        }
        if (result != FLAC_DECODER_SUCCESS) {
            return result;  // No more data, the stream's end, or skipped bytes
        }

        size_t used = 0;
        result = FLAC_DECODER_NEED_MORE_DATA;
        if (chunk.length != 0) {
            result = this->decode_native(chunk.data, chunk.length, output, output_size, used,
                                         samples_decoded, output_32bit);
        }

        // A fatal error decode_native latched (a bad header) stops mid-packet; keep its code
        if (this->decode_phase_ == DecodePhase::ERROR) {
            return result;
        }
        // A rejected format change ends the stream, unlike the frame errors below
        if (result == FLAC_DECODER_ERROR_FRAME_MISMATCH) {
            return this->set_fatal_error(result);
        }

        // Return a good frame, or the end of the metadata, alone, leaving any bytes after it in
        // this call's input for the next call to report. bytes_consumed then ends there however
        // the input is chunked, so a caller at the end of its input still makes that call.
        if (result == FLAC_DECODER_SUCCESS || result == FLAC_DECODER_STREAM_INFO_CHANGED ||
            result == FLAC_DECODER_HEADER_READY) {
            const size_t unread = chunk.length - used;
            bytes_consumed -= unread;
            this->ogg_reader_->skip_packet(chunk, unread, false);
            return result;
        }
        // A frame error costs only its packet
        if (result < 0) {
            this->frame_.header_buffer_len = 0;  // Kept by reject_header(), but it can't start one
            this->ogg_reader_->skip_packet(chunk, 0, true);
            return result;
        }

        assert(result == FLAC_DECODER_NEED_MORE_DATA && used == chunk.length);
        // A packet that ends before its frame does: the next packet is not the rest of it
        if (chunk.ends_packet && this->frame_.stage != FrameDecodeStage::IDLE) {
            this->reset_frame_state();
            return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
        }
    }
}
#endif  // MICRO_FLAC_DISABLE_OGG

FLAC_HOT FLACDecoderResult FLACDecoder::decode_frame(const uint8_t* buffer, size_t buffer_length,
                                                     uint8_t* output_buffer, size_t output_size,
                                                     size_t& bytes_consumed,
                                                     size_t& samples_decoded, bool output_32bit) {
    bytes_consumed = 0;
    samples_decoded = 0;

    // If idle, start a new frame
    if (this->frame_.stage == FrameDecodeStage::IDLE) {
        this->frame_.stage = FrameDecodeStage::FRAME_HEADER;
        this->frame_.footer_pending = false;
        // CRC-16 covers all frame bytes from sync code through the last byte before the 2-byte
        // CRC field. Accumulated incrementally across three phases:
        //   1. header_buffer after header parse (decode_frame_header_phase)
        //   2. full user buffer on subframe NEED_MORE_DATA
        //   3. current buffer up to CRC field on footer entry (decode_frame_footer_phase)
        // Each phase CRCs exactly the bytes it consumed.
        this->frame_.running_crc16 = 0;
        this->frame_.check_crc = this->enable_crc_check_;
    }

    if (this->frame_.stage == FrameDecodeStage::FRAME_HEADER) {
        FLACDecoderResult ret =
            this->decode_frame_header_phase(buffer, buffer_length, bytes_consumed);
        if (ret != FLAC_DECODER_SUCCESS) {
            return ret;
        }
    }

    // Remaining user buffer bytes after header consumption
    const uint8_t* data = buffer + bytes_consumed;
    size_t data_len = buffer_length - bytes_consumed;

    if (this->frame_.stage == FrameDecodeStage::SUBFRAME) {
        FLACDecoderResult ret = this->subframes_.decode(data, data_len);
        if (ret == FLAC_DECODER_NEED_MORE_DATA) {
            if (this->frame_.check_crc) {
                this->frame_.running_crc16 =
                    update_crc16(this->frame_.running_crc16, data, data_len);
            }
            bytes_consumed = buffer_length;
            return ret;
        }
        if (ret != FLAC_DECODER_SUCCESS) {
            // Resume right after the byte where it failed, whatever the input chunking
            bytes_consumed += this->subframes_.get_bytes_read();
            return this->fail_frame(ret);
        }

        this->frame_.stage = FrameDecodeStage::FRAME_FOOTER;
        this->frame_.footer_pending = false;
    }

    if (this->frame_.stage == FrameDecodeStage::FRAME_FOOTER) {
        FLACDecoderResult ret = this->decode_frame_footer_phase(data, data_len);

        if (ret == FLAC_DECODER_NEED_MORE_DATA) {
            bytes_consumed = buffer_length;
            return ret;
        }
        // Even if the CRC-16 is wrong, the frame is consumed to its end, so the caller can resume
        // at the next one
        bytes_consumed += this->subframes_.get_bytes_read();
        if (ret != FLAC_DECODER_SUCCESS) {
            return this->fail_frame(ret);
        }
        this->frame_.stage = FrameDecodeStage::IDLE;
    }

    // Output phase: output what fits; decode_impl() drains the rest on later calls
    if (this->frame_.stage == FrameDecodeStage::IDLE) {
        const SubframeDecoder::Block& block = this->subframes_.get_block();
        this->position_ = this->frame_.position;
        if (FLAC_UNLIKELY(this->frame_.longer_block)) {
            // A stream with no STREAMINFO: the longest block that decoded is the maximum
            this->stream_info_.set_block_sizes(this->stream_info_.min_block_size(), block.size);
        }
        // A frame in a new format is adopted only once it has decoded and passed its CRC, so a
        // corrupt header can't change the stream's format. The whole frame is left pending:
        // decode_impl() outputs it once the caller has reconfigured and calls again.
        if (FLAC_UNLIKELY(this->frame_.format_changed)) {
            this->frame_.format_changed = false;
            this->stream_info_.set_format(this->frame_.sample_rate, block.channels,
                                          block.bits_per_sample);
            this->pending_output_offset_ = 0;
            this->pending_output_frames_ = block.size;
            return FLAC_DECODER_STREAM_INFO_CHANGED;
        }
        const uint32_t frames =
            this->output_block(output_buffer, output_size, 0, block.size, output_32bit);
        samples_decoded = static_cast<size_t>(frames) * this->stream_info_.num_channels();
        return FLAC_DECODER_SUCCESS;
    }

    // Should not reach here
    return this->fail_frame(FLAC_DECODER_ERROR_INTERNAL);
}

uint32_t FLACDecoder::output_block(uint8_t* output, size_t output_size, uint32_t first,
                                   uint32_t count, bool output_32bit) {
    // The caller has checked that output_size holds at least one interleaved frame
    uint32_t frames = count;
    const size_t frame_bytes = this->get_output_frame_bytes(output_32bit);
    if (static_cast<size_t>(count) * frame_bytes > output_size) {
        frames = static_cast<uint32_t>(output_size / frame_bytes);
    }
    this->subframes_.write_frames(output, first, frames, output_32bit);

    this->pending_output_offset_ = first + frames;
    this->pending_output_frames_ = count - frames;
    this->position_.set(this->position_.get() + frames);
    return frames;
}

void FLACDecoder::reset_frame_state() {
    this->pending_output_offset_ = 0;
    this->pending_output_frames_ = 0;
    this->frame_ = FrameState{};
}

// ============================================================================
// Streaming State Machine
// ============================================================================

FLAC_COLD_SECTION FLAC_NOINLINE FLACDecoderResult
FLACDecoder::fail_frame(FLACDecoderResult result) {
    this->reset_frame_state();
    return result;
}

// Position of a frame's first sample, in samples per channel
static uint64_t get_frame_position(const FrameHeaderInfo& header, const FLACStreamInfo& stream,
                                   bool headerless) {
    const uint32_t max_block_size = stream.max_block_size();
    // Before the blocking strategy bit existed, only STREAMINFO said that a stream's block sizes
    // vary. Without one, they differ only because the first frame decoded was a shorter last one.
    if (header.variable_block_size || (!headerless && stream.min_block_size() != max_block_size)) {
        return header.coded_number;
    }
    // The longest block so far, this frame's included, is the best guess with no STREAMINFO
    return header.coded_number * std::max(max_block_size, header.block_size);
}

FLAC_HOT FLACDecoderResult FLACDecoder::decode_frame_header_phase(const uint8_t* buffer,
                                                                  size_t buffer_length,
                                                                  size_t& bytes_consumed) {
    size_t buf_offset = 0;

    // Phase 1: Accumulate first 5 bytes
    while (buf_offset < buffer_length && this->frame_.header_buffer_len < 5) {
        this->frame_.header_buffer[this->frame_.header_buffer_len++] = buffer[buf_offset++];
    }
    bytes_consumed = buf_offset;
    if (this->frame_.header_buffer_len < 5) {
        return FLAC_DECODER_NEED_MORE_DATA;
    }

    // From here on, reject what is no header as soon as a byte shows it. The next frame may start
    // at any 0xFF after the first byte, and a header has none before its last 5 bytes, so
    // reject_header() never has to keep more bytes than the next header takes.
    const uint8_t* const header = this->frame_.header_buffer;
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (header[0] != 0xFF || (header[1] & 0xFE) != 0xF8 || header[2] == 0xFF || header[3] == 0xFF) {
        return this->reject_header(buffer, buffer_length, bytes_consumed,
                                   FLAC_DECODER_ERROR_SYNC_NOT_FOUND);
    }

    // Phase 2: Compute exact target length, accumulate remaining bytes
    uint8_t target = compute_frame_header_length(this->frame_.header_buffer);
    if (target < FRAME_HEADER_MIN_LENGTH) {
        // Minimum valid frame header is 6 bytes; 0 indicates an invalid UTF-8 coded number
        return this->reject_header(buffer, buffer_length, bytes_consumed,
                                   FLAC_DECODER_ERROR_BAD_HEADER);
    }
    while (buf_offset < buffer_length && this->frame_.header_buffer_len < target) {
        const uint8_t byte = buffer[buf_offset++];
        this->frame_.header_buffer[this->frame_.header_buffer_len++] = byte;
        if (FLAC_UNLIKELY(byte == 0xFF) && this->frame_.header_buffer_len + 4 < target) {
            bytes_consumed = buf_offset;  // 0xFF in the coded number
            return this->reject_header(buffer, buffer_length, bytes_consumed,
                                       FLAC_DECODER_ERROR_BAD_HEADER);
        }
    }
    bytes_consumed = buf_offset;
    if (this->frame_.header_buffer_len < target) {
        return FLAC_DECODER_NEED_MORE_DATA;
    }

    // Fields coded as "see STREAMINFO" mean the STREAMINFO block's values, not stream_info_'s
    // after a format change; with no STREAMINFO, they are invalid
    FrameHeaderInfo header_info{};
    FLACDecoderResult ret = parse_frame_header(
        this->frame_.header_buffer, this->frame_.header_buffer_len, this->streaminfo_sample_rate_,
        this->streaminfo_bits_per_sample_, this->frame_.check_crc, header_info);

    if (ret != FLAC_DECODER_SUCCESS) {
        return this->reject_header(buffer, buffer_length, bytes_consumed, ret);
    }

    this->frame_.sample_rate = header_info.sample_rate;
    this->frame_.position.set(
        get_frame_position(header_info, this->stream_info_, this->headerless_));

    // No STREAMINFO bounds a headerless stream's blocks: a longer one raises max_block_size()
    // once it has decoded (decode_frame's output phase), up to the 16 bits the field holds
    const uint32_t max_block_size = this->stream_info_.max_block_size();
    const bool longer_block = header_info.block_size > max_block_size;
    if (FLAC_UNLIKELY(longer_block) &&
        (!this->headerless_ || header_info.block_size > UINT16_MAX)) {
        // Without its CRC-8 checked, this may be no header at all
        return this->frame_.check_crc ? this->fail_frame(FLAC_DECODER_ERROR_BAD_BLOCK_SIZE)
                                      : this->reject_header(buffer, buffer_length, bytes_consumed,
                                                            FLAC_DECODER_ERROR_BAD_BLOCK_SIZE);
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
            return this->reject_header(buffer, buffer_length, bytes_consumed,
                                       FLAC_DECODER_ERROR_CRC_MISMATCH);
        }
    }

    // With format changes disabled (the default), reject the frame before sizing a buffer for
    // it. The first frame of a stream with no STREAMINFO (the HEADER phase's search) sets the
    // format.
    if (FLAC_UNLIKELY(this->frame_.format_changed) && !this->enable_format_change_ &&
        this->decode_phase_ == DecodePhase::AUDIO) {
        return this->fail_frame(FLAC_DECODER_ERROR_FRAME_MISMATCH);
    }

    if (!this->subframes_.start({header_info.block_size, header_info.num_channels,
                                 header_info.channel_assignment, header_info.bits_per_sample},
                                max_block_size)) {
        return this->fail_frame(FLAC_DECODER_ERROR_MEMORY_ALLOCATION);
    }

    // CRC the frame header bytes
    if (this->frame_.check_crc) {
        this->frame_.running_crc16 = update_crc16(
            this->frame_.running_crc16, this->frame_.header_buffer, this->frame_.header_buffer_len);
    }

    this->frame_.header_buffer_len = 0;

    this->frame_.stage = FrameDecodeStage::SUBFRAME;

    return FLAC_DECODER_SUCCESS;
}

// Whether the bytes can start a frame header, as far as its first 5 tell
FLAC_COLD_SECTION static bool can_start_frame(const uint8_t* bytes, size_t length) {
    // NOLINTBEGIN(readability-magic-numbers) -- sync code bytes
    return bytes[0] == 0xFF && (length < 2 || (bytes[1] & 0xFE) == 0xF8) &&
           (length < 3 || bytes[2] != 0xFF) && (length < 4 || bytes[3] != 0xFF) &&
           (length < 5 || compute_frame_header_length(bytes) >= FRAME_HEADER_MIN_LENGTH);
    // NOLINTEND(readability-magic-numbers)
}

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::reject_header(const uint8_t* buffer,
                                                               size_t buffer_length,
                                                               size_t& bytes_consumed,
                                                               FLACDecoderResult result) {
    uint8_t header[sizeof(this->frame_.header_buffer)];
    const size_t header_len = this->frame_.header_buffer_len;
    std::memcpy(header, this->frame_.header_buffer, header_len);
    this->fail_frame(result);

    // The next frame may start at any byte after the rejected header's first. If that byte came in
    // an earlier call, or first in this one, keep what there is of its header for the next call.
    assert(bytes_consumed > 0 && bytes_consumed <= header_len);
    const size_t earlier = header_len - bytes_consumed;
    for (size_t i = 1; i <= earlier; i++) {
        const size_t left = header_len - i;
        if (can_start_frame(header + i, left)) {
            assert(left <= 5);  // Fewer than any header has
            std::memcpy(this->frame_.header_buffer, header + i, left);
            this->frame_.header_buffer_len = static_cast<uint8_t>(left);
            return result;
        }
    }
    bytes_consumed = 1;
    while (bytes_consumed < buffer_length &&
           !can_start_frame(buffer + bytes_consumed, buffer_length - bytes_consumed)) {
        bytes_consumed++;
    }
    return result;
}

FLAC_HOT FLACDecoderResult FLACDecoder::decode_frame_footer_phase(const uint8_t* buffer,
                                                                  size_t buffer_length) {
    // The CRC-16 goes through the bit reader too: its first bytes may be in the bit buffer since an
    // earlier call
    if (!this->frame_.footer_pending) {
        // `buffer` is still the input of the call that decoded the last subframe
        const size_t frame_data_end = this->subframes_.skip_padding();
        if (this->frame_.check_crc) {
            this->frame_.running_crc16 =
                update_crc16(this->frame_.running_crc16, buffer, frame_data_end);
        }
    } else {
        this->subframes_.set_input(buffer, buffer_length);
    }

    uint16_t crc_read = 0;
    if (!this->subframes_.read_crc16(crc_read)) {
        this->frame_.footer_pending = true;
        return FLAC_DECODER_NEED_MORE_DATA;
    }
    if (this->frame_.check_crc && crc_read != this->frame_.running_crc16) {
        return FLAC_DECODER_ERROR_CRC_MISMATCH;
    }
    return FLAC_DECODER_SUCCESS;
}

}  // namespace micro_flac
