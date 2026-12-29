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
#include "bit_reader.h"
#include "compiler.h"
#include "decorrelation.h"
#include "flac_format.h"
#include "lpc.h"
#include "micro_flac/flac_decoder.h"
#include "pcm_packing.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace micro_flac {

// ============================================================================
// Blocks and Sample Buffers
// ============================================================================

// Whether a channel is the side one of a joint stereo pair, which has one more bit
static bool is_side(uint32_t channel_assignment, uint32_t channel) {
    return channel_assignment >= CHANNEL_LEFT_SIDE &&
           channel == ((channel_assignment == CHANNEL_RIGHT_SIDE) ? 0U : 1U);
}

// Bytes from one channel to the next in frame_buffer_, where more than two channels are in rows
static size_t packed_row_bytes(size_t block_size, uint32_t bytes_per_sample) {
    return (block_size * bytes_per_sample + 3) & ~static_cast<size_t>(3);
}

FLACDecoder::SubframeDecoder::~SubframeDecoder() {
    this->free_buffers();
}

bool FLACDecoder::SubframeDecoder::start(const Block& block, uint32_t max_block_size) {
    // The last frame may have been dropped anywhere. A subframe sets the rest of the state itself.
    this->block_ = block;
    this->channel_ = 0;
    this->subframe_ = SubframeState{};
    this->bit_buffer_ = 0;
    this->bit_buffer_length_ = 0;

    // The frame can have more channels or bytes per sample than the stream after a format change,
    // and a longer block than the stream's maximum in a stream with no STREAMINFO
    const size_t block_capacity = std::max(block.size, max_block_size);
    const size_t frame_bytes =
        packed_row_bytes(block_capacity, (block.bits_per_sample + 7) / 8) * block.channels;
    if (this->frame_buffer_capacity_ < frame_bytes) {
        this->free_frame_buffer();
        this->frame_buffer_ = static_cast<uint8_t*>(FLAC_MALLOC(frame_bytes));
        this->frame_buffer_capacity_ = (this->frame_buffer_ != nullptr) ? frame_bytes : 0;
    }

    // Joint stereo's side channel has 33 bits with 32-bit audio, and its warm-up samples and
    // predictions need them all
    const bool wide = block.bits_per_sample == 32 && block.channel_assignment >= CHANNEL_LEFT_SIDE;
    const size_t slice_bytes = (SLICE_HISTORY + std::min(block_capacity, size_t{SLICE_SAMPLES})) *
                               (wide ? sizeof(int64_t) : sizeof(int32_t));
    if (this->slice_buffer_capacity_ < slice_bytes) {
        this->free_slice_buffer();
        this->slice_buffer_ = FLAC_MALLOC_SLICE(slice_bytes);
        this->slice_buffer_capacity_ = (this->slice_buffer_ != nullptr) ? slice_bytes : 0;
    }
    return this->frame_buffer_ != nullptr && this->slice_buffer_ != nullptr;
}

void FLACDecoder::SubframeDecoder::free_buffers() {
    this->free_frame_buffer();
    this->free_slice_buffer();
}

void FLACDecoder::SubframeDecoder::free_frame_buffer() {
    if (this->frame_buffer_) {
        FLAC_FREE(this->frame_buffer_);
        this->frame_buffer_ = nullptr;
    }
    this->frame_buffer_capacity_ = 0;
}

void FLACDecoder::SubframeDecoder::free_slice_buffer() {
    if (this->slice_buffer_) {
        FLAC_FREE(this->slice_buffer_);
        this->slice_buffer_ = nullptr;
    }
    this->slice_buffer_capacity_ = 0;
}

uint8_t* FLACDecoder::SubframeDecoder::get_packed(uint32_t channel, uint32_t index) const {
    const uint32_t bytes_per_sample = (this->block_.bits_per_sample + 7) / 8;
    const uint32_t num_channels = this->block_.channels;
    if (num_channels <= 2) {
        return this->frame_buffer_ +
               (((static_cast<size_t>(index) * num_channels) + channel) * bytes_per_sample);
    }
    return this->frame_buffer_ + (channel * packed_row_bytes(this->block_.size, bytes_per_sample)) +
           (static_cast<size_t>(index) * bytes_per_sample);
}

void FLACDecoder::SubframeDecoder::write_frames(uint8_t* output, uint32_t first, uint32_t frames,
                                                bool output_32bit) const {
    const uint32_t num_channels = this->block_.channels;
    const uint32_t bytes_per_sample = (this->block_.bits_per_sample + 7) / 8;
    const uint8_t* const packed = this->get_packed(0, first);
    if (num_channels <= 2) {
        const size_t samples = static_cast<size_t>(frames) * num_channels;
        if (output_32bit) {
            widen_samples(reinterpret_cast<int32_t*>(output), packed, samples, bytes_per_sample);
        } else {
            std::memcpy(output, packed, samples * bytes_per_sample);
        }
    } else {
        const size_t row_bytes = packed_row_bytes(this->block_.size, bytes_per_sample);
        if (output_32bit) {
            widen_rows(reinterpret_cast<int32_t*>(output), packed, row_bytes, frames, num_channels,
                       bytes_per_sample);
        } else {
            interleave_rows(output, packed, row_bytes, frames, num_channels, bytes_per_sample);
        }
    }
}

// ============================================================================
// Subframe Decoding
// ============================================================================

FLAC_HOT FLACDecoderResult FLACDecoder::SubframeDecoder::decode(const uint8_t* input,
                                                                size_t length) {
    this->set_input(input, length);
    while (this->channel_ < this->block_.channels) {
        const uint32_t channel = this->channel_;
        const uint32_t depth = this->block_.bits_per_sample +
                               (is_side(this->block_.channel_assignment, channel) ? 1 : 0);
        const FLACDecoderResult result = FLAC_UNLIKELY(depth > 32)
                                             ? this->decode_subframe_impl<int64_t>(channel, depth)
                                             : this->decode_subframe_impl<int32_t>(channel, depth);
        if (result != FLAC_DECODER_SUCCESS) {
            if (result == FLAC_DECODER_NEED_MORE_DATA) {
                this->drain_input();
            }
            return result;
        }
        this->subframe_.stage = SubframeDecodeStage::SUBFRAME_HEADER;
        this->subframe_.slice_start = 0;
        this->channel_++;
    }
    return FLAC_DECODER_SUCCESS;
}

template <typename SampleT>
FLAC_HOT FLACDecoderResult
FLACDecoder::SubframeDecoder::decode_subframe_impl(uint32_t channel, uint32_t bits_per_sample) {
    using UnsignedT = typename std::make_unsigned<SampleT>::type;
    const uint32_t block_size = this->block_.size;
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

template FLACDecoderResult FLACDecoder::SubframeDecoder::decode_subframe_impl<int32_t>(uint32_t,
                                                                                       uint32_t);
template FLAC_COLD_INSTANCE FLACDecoderResult
    FLACDecoder::SubframeDecoder::decode_subframe_impl<int64_t>(uint32_t, uint32_t);

template <typename SampleT>
void FLACDecoder::SubframeDecoder::restore_slice(SampleT* slice, uint32_t length) {
    // A subframe's first slice starts with its warm-up samples, a later one right after the history
    // the last one left
    const bool first = this->subframe_.slice_start == 0;
    const uint32_t order = this->lpc_.order;
    const uint32_t begin = first ? order : 0;
    uint32_t history = order;
    if (this->subframe_.type >= SUBFRAME_TYPE_LPC_MIN) {
        history = lpc_history(order);
        const LpcFilter filter{this->lpc_.coefs, order, this->lpc_.shift, this->lpc_.coef_sum,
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
void FLACDecoder::SubframeDecoder::store_slice(const SampleT* slice, uint32_t channel,
                                               uint32_t length) {
    const uint32_t bits_per_sample = this->block_.bits_per_sample;
    const uint32_t bytes_per_sample = (bits_per_sample + 7) / 8;
    const uint32_t shift = (bytes_per_sample * 8) - bits_per_sample;
    const uint32_t start = this->subframe_.slice_start;
    if (channel == 1 && this->block_.channel_assignment >= CHANNEL_LEFT_SIDE) {
        decorrelate_packed(this->get_packed(0, start), slice, length,
                           this->block_.channel_assignment, bytes_per_sample, shift);
    } else {
        pack_samples(this->get_packed(channel, start), slice, length,
                     (this->block_.channels == 2) ? 2 : 1, bytes_per_sample, shift);
    }
    this->subframe_.slice_start += length;
    this->subframe_.slice_pos = 0;
}

// Only the 33-bit side channel of 32-bit stereo runs the int64_t instances: out of the hot code
template FLAC_COLD_INSTANCE void FLACDecoder::SubframeDecoder::restore_slice<int64_t>(int64_t*,
                                                                                      uint32_t);
template FLAC_COLD_INSTANCE void FLACDecoder::SubframeDecoder::store_slice<int64_t>(const int64_t*,
                                                                                    uint32_t,
                                                                                    uint32_t);

template <typename SampleT>
FLAC_OPTIMIZE_O3 FLACDecoderResult FLACDecoder::SubframeDecoder::decode_residuals(SampleT* slice,
                                                                                  uint32_t length) {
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
                if ((this->block_.size % num_partitions) != 0) {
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

template FLACDecoderResult FLACDecoder::SubframeDecoder::decode_residuals<int32_t>(int32_t*,
                                                                                   uint32_t);
template FLAC_COLD_INSTANCE FLACDecoderResult
FLACDecoder::SubframeDecoder::decode_residuals<int64_t>(int64_t*, uint32_t);

template <typename SampleT>
FLACDecoderResult FLACDecoder::SubframeDecoder::decode_escaped_samples(SampleT* out_ptr,
                                                                       uint32_t count) {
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
FLAC_HOT FLAC_NOINLINE FLACDecoderResult FLACDecoder::SubframeDecoder::decode_rice_samples(
    SampleT* out_ptr, uint8_t rice_param, uint32_t count) {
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

template FLACDecoderResult FLACDecoder::SubframeDecoder::decode_rice_samples<int32_t>(int32_t*,
                                                                                      uint8_t,
                                                                                      uint32_t);
template FLAC_COLD_INSTANCE FLACDecoderResult
FLACDecoder::SubframeDecoder::decode_rice_samples<int64_t>(int64_t*, uint8_t, uint32_t);

FLAC_HOT FLACDecoderResult FLACDecoder::SubframeDecoder::read_partition_param() {
    if (this->subframe_.stage == SubframeDecodeStage::RESIDUAL_PARTITION_PARAM) {
        this->residual_.param = this->read_uint(this->residual_.param_bits);
        if (FLAC_UNLIKELY(this->out_of_data_)) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }

        uint32_t partition_count = this->block_.size >> this->residual_.partition_order;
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

// ============================================================================
// Bit Stream Reading
// ============================================================================

void FLACDecoder::SubframeDecoder::set_input(const uint8_t* input, size_t length) {
    this->buffer_ = input;
    this->buffer_index_ = 0;
    this->bytes_left_ = length;
    this->out_of_data_ = false;
}

void FLACDecoder::SubframeDecoder::drain_input() {
    // Safe because: when read_uint fails, bit_buffer_length_ + 8*bytes_left_ < BIT_BUFFER_BITS
    while (this->bytes_left_ > 0) {
        this->bit_buffer_ = (this->bit_buffer_ << 8) |
                            static_cast<bit_buffer_t>(this->buffer_[this->buffer_index_++]);
        this->bit_buffer_length_ += 8;
        this->bytes_left_--;
    }
}

size_t FLACDecoder::SubframeDecoder::get_bytes_read() const {
    // Whole bytes still in the bit buffer were loaded from this call's input: a read that
    // drained an earlier call's last bytes needed more bits than they held, so a read that
    // later succeeded used them all
    return this->buffer_index_ -
           std::min(static_cast<size_t>(this->bit_buffer_length_ / 8), this->buffer_index_);
}

FLAC_HOT size_t FLACDecoder::SubframeDecoder::skip_padding() {
    this->bit_buffer_length_ = static_cast<uint8_t>(this->bit_buffer_length_ & ~7U);
    return this->get_bytes_read();
}

FLAC_HOT bool FLACDecoder::SubframeDecoder::read_crc16(uint16_t& crc) {
    crc = static_cast<uint16_t>(this->read_uint(16));
    if (FLAC_UNLIKELY(this->out_of_data_)) {
        this->drain_input();
        return false;
    }
    return true;
}

FLAC_ALWAYS_INLINE uint32_t FLACDecoder::SubframeDecoder::read_uint(uint8_t num_bits) {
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
FLAC_ALWAYS_INLINE SampleT FLACDecoder::SubframeDecoder::read_sint_t(uint8_t num_bits) {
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

template int32_t FLACDecoder::SubframeDecoder::read_sint_t<int32_t>(uint8_t num_bits);
template FLAC_COLD_INSTANCE int64_t
FLACDecoder::SubframeDecoder::read_sint_t<int64_t>(uint8_t num_bits);

}  // namespace micro_flac
