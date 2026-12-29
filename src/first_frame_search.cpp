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

#include "compiler.h"
#include "flac_format.h"
#include "frame_header.h"
#include "micro_flac/flac_decoder.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace micro_flac {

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

FLAC_COLD_SECTION void FLACDecoder::FirstFrameSearch::reset() {
    this->consumed_ = 0;
    this->candidate_bytes_left_ = 0;
    this->allocation_failed_ = false;
}

FLAC_COLD_SECTION FLACDecoderResult FLACDecoder::FirstFrameSearch::find_header(
    const uint8_t* input, size_t input_length, size_t& consumed, uint8_t* header,
    uint8_t& header_length) {
    for (;;) {
        // The buffered bytes may yet start the first frame: only those before them are skipped.
        // Checked at every byte skipped, so the search stops at the same one however the input is
        // chunked.
        if (this->consumed_ - header_length > this->limit_) {
            // A candidate too large for memory may have been the first frame: say so rather than
            // report data that isn't FLAC
            return this->allocation_failed_ ? FLAC_DECODER_ERROR_MEMORY_ALLOCATION
                                            : FLAC_DECODER_ERROR_INPUT_INVALID;
        }

        // Whether the buffered bytes can start a frame header: the sync code, then a header
        // that parses and passes its CRC-8. No STREAMINFO backs fields coded as "see
        // STREAMINFO", so a header using one fails.
        bool valid = true;
        // NOLINTBEGIN(readability-magic-numbers) -- sync code bytes and the 5 bytes
        // compute_frame_header_length() reads
        if ((header_length >= 1 && header[0] != 0xFF) ||
            (header_length >= 2 && (header[1] & 0xFE) != 0xF8)) {
            valid = false;  // Not a sync code
        } else if (header_length >= 5) {
            const uint8_t target = compute_frame_header_length(header);
            if (target < FRAME_HEADER_MIN_LENGTH || header_length > target) {
                // header_length > target: after a drop, the buffer holds bytes past this header
                // that are gone from the input. Drop it too; the next frame's header is found.
                valid = false;
            } else if (header_length == target) {
                FrameHeaderInfo info{};
                if (parse_frame_header(header, header_length, 0, 0, true, info) ==
                    FLAC_DECODER_SUCCESS) {
                    this->candidate_bytes_left_ =
                        max_frame_bytes(info, header_length) - header_length;
                    return FLAC_DECODER_SUCCESS;
                }
                valid = false;
            }
        }
        // NOLINTEND(readability-magic-numbers)

        if (!valid) {
            // Drop the first byte; a header may start at any later one
            header_length--;
            std::memmove(header, header + 1, header_length);
            continue;
        }
        if (consumed == input_length) {
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        if (header_length == 0) {
            // Nothing buffered: skip straight to the next possible sync byte, looking no
            // further than one byte past the limit
            const size_t left = input_length - consumed;
            const size_t allowed = this->limit_ - this->consumed_;
            const size_t span = (allowed >= left) ? left : allowed + 1;
            const uint8_t* const start = input + consumed;
            const void* sync = std::memchr(start, 0xFF, span);
            const size_t skipped =
                (sync != nullptr) ? static_cast<size_t>(static_cast<const uint8_t*>(sync) - start)
                                  : span;
            consumed += skipped;
            this->consumed_ += skipped;
            if (sync == nullptr) {
                continue;  // At the end of the input, or one byte past the limit
            }
        }
        header[header_length++] = input[consumed++];
        this->consumed_++;
    }
}

}  // namespace micro_flac
