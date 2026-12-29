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

#include "ogg_reader.h"

#ifndef MICRO_FLAC_DISABLE_OGG

#include "flac_format.h"

#include <algorithm>
#include <cassert>

namespace micro_flac {

OggReader::OggReader() {
    static const uint8_t CAPTURE_PATTERN[] = {'O', 'g', 'g', 'S'};
    const micro_ogg::OggDemuxState state =
        this->demuxer_.get_next_data(CAPTURE_PATTERN, sizeof(CAPTURE_PATTERN));
    assert(state.result == micro_ogg::OGG_NEED_MORE_DATA);
    (void)state;
}

FLACDecoderResult OggReader::read(const uint8_t* input, size_t input_length, size_t& consumed,
                                  Chunk& chunk) {
    if (this->unread_bytes_ != 0) {
        const size_t count = std::min(this->unread_bytes_, input_length - consumed);
        this->unread_bytes_ -= count;
        consumed += count;
        if (count != 0 && !this->error_reported_) {
            this->error_reported_ = true;
            return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
        }
        if (this->unread_bytes_ != 0) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }
    }

    // Each turn makes progress, by consuming input or by ending a packet with an empty segment, so
    // the turns are bounded by the input's length, however many tiny pages it holds
    while (true) {
        const micro_ogg::OggDemuxState state =
            this->demuxer_.get_next_data(input + consumed, input_length - consumed);
        consumed += state.bytes_consumed;

        if (state.result == micro_ogg::OGG_NEED_MORE_DATA) {
            if (this->last_page_) {
                return FLAC_DECODER_END_OF_STREAM;
            }
            // More input available (e.g., the next page's header), or a page header that used up
            // the input: its page may hold only the empty segment that ends a packet
            if (consumed < input_length || state.bytes_consumed != 0) {
                continue;
            }
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        if (state.result != micro_ogg::OGG_OK) {
            return FLAC_DECODER_ERROR_OGG_DEMUX;
        }
        if (state.packet.is_eos && state.packet.is_last_on_page) {
            this->last_page_ = true;
        }

        chunk = {state.packet.data, state.packet.length, state.packet.is_end_of_packet};
        if (chunk.length == 0) {
            // The empty segment that ends a packet continued from the last page
            this->skipping_ = false;
            return FLAC_DECODER_SUCCESS;
        }

        if (this->skipping_) {
            this->skipping_ = !chunk.ends_packet;
            if (!this->error_reported_) {
                this->error_reported_ = true;
                return FLAC_DECODER_ERROR_SYNC_NOT_FOUND;
            }
            continue;
        }

        while (this->prefix_length_ < OGG_BOS_HEADER_LENGTH && chunk.length != 0) {
            if (this->prefix_length_ < sizeof(OGG_BOS_PREFIX) &&
                chunk.data[0] != OGG_BOS_PREFIX[this->prefix_length_]) {
                return FLAC_DECODER_ERROR_OGG_BAD_HEADER;
            }
            this->prefix_length_++;
            chunk.data++;
            chunk.length--;
        }
        if (chunk.length != 0) {
            return FLAC_DECODER_SUCCESS;
        }
    }
}

void OggReader::skip_packet(const Chunk& chunk, size_t unread, bool error_reported) {
    this->unread_bytes_ = unread;
    this->skipping_ = !chunk.ends_packet;
    this->error_reported_ = error_reported;
}

}  // namespace micro_flac

#endif  // MICRO_FLAC_DISABLE_OGG
