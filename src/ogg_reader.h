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

/// @file ogg_reader.h
/// @brief Reads the FLAC data out of an Ogg FLAC stream

#pragma once

#ifndef MICRO_FLAC_DISABLE_OGG

#include "micro_flac/flac_decoder.h"
#include "micro_ogg/ogg_demuxer.h"

#include <cstddef>
#include <cstdint>

namespace micro_flac {

/// @brief Strips the Ogg pages and the mapping's prefix off a stream, in input chunks of any size
///
/// A packet holds one metadata block or one frame. Bytes after a frame or the last metadata block
/// in its packet are malformed: the decoder says where it ends (skip_packet()), and read() skips
/// the rest.
class OggReader {
public:
    /// @brief Bytes of one packet, in the caller's input
    struct Chunk {
        const uint8_t* data;
        size_t length;     // 0 where only the end of a packet is left to report
        bool ends_packet;  // The packet ends with these bytes
    };

    /// @brief Start a stream whose first 4 bytes ("OggS") the caller has read
    OggReader();

    /// @brief Get the next FLAC data
    /// @param[in,out] consumed The position in `input`: moves past what is read, `chunk` included
    /// @return FLAC_DECODER_SUCCESS: `chunk` is set.
    ///         FLAC_DECODER_NEED_MORE_DATA: no more in this input.
    ///         FLAC_DECODER_END_OF_STREAM: the last page is done. What follows it is left unread.
    ///         FLAC_DECODER_ERROR_SYNC_NOT_FOUND: bytes to skip in a packet, once a packet.
    ///         FLAC_DECODER_ERROR_OGG_DEMUX, FLAC_DECODER_ERROR_OGG_BAD_HEADER: fatal.
    FLACDecoderResult read(const uint8_t* input, size_t input_length, size_t& consumed,
                           Chunk& chunk);

    /// @brief Skip the rest of the packet `chunk` is from: its frame has decoded or failed, or the
    ///        metadata has ended
    /// @param unread Bytes at the chunk's end that the caller gives back, to come again at the
    ///        start of the next input
    /// @param error_reported Whether the packet's error has been returned: read() reports the
    ///        skipped bytes if not
    void skip_packet(const Chunk& chunk, size_t unread, bool error_reported);

private:
    micro_ogg::OggDemuxer demuxer_;
    size_t unread_bytes_{0};      // Bytes to skip that the demuxer has passed but the caller holds
    uint8_t prefix_length_{0};    // Bytes of the mapping's prefix read
    bool last_page_{false};       // The page with the end-of-stream flag has been read
    bool skipping_{false};        // The rest of the current packet is skipped
    bool error_reported_{false};  // The packet's error has been returned
};

}  // namespace micro_flac

#endif  // MICRO_FLAC_DISABLE_OGG
