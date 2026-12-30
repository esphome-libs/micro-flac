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

/// @file flac_decoder.h
/// @brief FLAC decoder optimized for ESP32
///
/// Based on: https://www.nayuki.io/res/simple-flac-implementation/
/// Spec: https://xiph.org/flac/format.html

#pragma once

#include "micro_flac/version.h"  // IWYU pragma: export

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// Marks functions whose return value must not be ignored (errors are reported
// only through return codes). [[nodiscard]] needs C++17; the library builds
// at C++14, so fall back to the GNU attribute there. flac_decoder.h and
// flac_encoder.h each define it, so either can be included alone.
#ifndef MICRO_FLAC_NODISCARD
#if defined(__cplusplus) && __cplusplus >= 201703L
#define MICRO_FLAC_NODISCARD [[nodiscard]]
#elif defined(__GNUC__)
#define MICRO_FLAC_NODISCARD __attribute__((warn_unused_result))
#else
#define MICRO_FLAC_NODISCARD
#endif
#endif

namespace micro_flac {

#ifndef MICRO_FLAC_DISABLE_OGG
class OggReader;
#endif

// ============================================================================
// Bit Buffer Configuration
// ============================================================================

// Use a 32-bit bit buffer on 32-bit platforms and a 64-bit bit buffer on 64-bit
// platforms to reduce refill frequency. MICRO_FLAC_FORCE_32BIT_BUFFER is only
// for the library's host tests: it moves FLACDecoder's members, so the library
// and all code that includes this header must be built alike.
#if UINTPTR_MAX == 0xFFFFFFFF || defined(MICRO_FLAC_FORCE_32BIT_BUFFER)
using bit_buffer_t = uint32_t;
#else
using bit_buffer_t = uint64_t;
#endif

// ============================================================================
// Public Types
// ============================================================================

/// @brief Result codes returned by FLACDecoder methods
/// Positive values indicate success/informational states, negative values indicate errors.
///
/// @note FLAC_DECODER_STREAM_INFO_CHANGED is negative but recoverable: handle it before a
///       generic `result < 0` bail. A caller that doesn't know it stops cleanly instead of
///       reading the new format's samples as the old one's.
enum FLACDecoderResult : int8_t {
    // Success / informational (>= 0)
    FLAC_DECODER_SUCCESS = 0,         // Frame decoded (check samples_decoded)
    FLAC_DECODER_HEADER_READY = 1,    // Header parsed, stream info available
    FLAC_DECODER_END_OF_STREAM = 2,   // Ogg FLAC only: its last page is done (see decode())
    FLAC_DECODER_NEED_MORE_DATA = 3,  // Feed more input data

    // Errors (< 0)
    FLAC_DECODER_ERROR_BAD_HEADER = -1,
    FLAC_DECODER_ERROR_SYNC_NOT_FOUND = -2,
    FLAC_DECODER_ERROR_CRC_MISMATCH = -3,
    FLAC_DECODER_ERROR_MEMORY_ALLOCATION = -4,
    FLAC_DECODER_ERROR_BAD_MAGIC_NUMBER = -5,
    FLAC_DECODER_ERROR_BAD_SAMPLE_DEPTH = -6,
    FLAC_DECODER_ERROR_RESERVED_CHANNEL_ASSIGNMENT = -7,
    FLAC_DECODER_ERROR_RESERVED_SUBFRAME_TYPE = -8,
    FLAC_DECODER_ERROR_RESERVED_RESIDUAL_CODING_METHOD = -9,
    FLAC_DECODER_ERROR_BAD_BLOCK_SIZE = -10,
    FLAC_DECODER_ERROR_BLOCK_SIZE_NOT_DIVISIBLE_RICE = -11,
    FLAC_DECODER_ERROR_BAD_SAMPLE_RATE = -12,
    FLAC_DECODER_ERROR_BAD_LPC_PARAMS = -13,
    FLAC_DECODER_ERROR_OGG_DEMUX = -14,
    FLAC_DECODER_ERROR_OGG_BAD_HEADER = -15,
    FLAC_DECODER_ERROR_INPUT_INVALID = -16,
    FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL = -17,
    FLAC_DECODER_ERROR_FRAME_MISMATCH = -18,  // A frame's format differs from the stream's
                                              // and format changes are disabled (the
                                              // default; see set_format_change_enabled())
    FLAC_DECODER_ERROR_INTERNAL = -19,
    FLAC_DECODER_ERROR_BAD_RICE_PARTITION = -20,
    FLAC_DECODER_ERROR_INVALID_ARGUMENT = -21,  // Null input with bytes, or null output
    FLAC_DECODER_STREAM_INFO_CHANGED = -22,     // Recoverable: the sample rate, channel count, or
                                                // bit depth changed mid-stream, with format
                                                // changes enabled. See decode()
};

/// @brief FLAC metadata block types as defined in the FLAC specification
/// These identify the different types of metadata that can appear in a FLAC file's header.
enum FLACMetadataType : uint8_t {
    FLAC_METADATA_TYPE_STREAMINFO = 0,  // Required stream information (sample rate, channels, etc.)
    FLAC_METADATA_TYPE_PADDING = 1,     // Empty space for future metadata
    FLAC_METADATA_TYPE_APPLICATION = 2,     // Application-specific data
    FLAC_METADATA_TYPE_SEEKTABLE = 3,       // Seek points for fast random access
    FLAC_METADATA_TYPE_VORBIS_COMMENT = 4,  // Vorbis-style comments (tags)
    FLAC_METADATA_TYPE_CUESHEET = 5,        // CD cuesheet information
    FLAC_METADATA_TYPE_PICTURE = 6,         // Embedded album art or pictures
    FLAC_METADATA_TYPE_INVALID = 127        // Forbidden by RFC 9639: the decoder rejects it
};

/// @brief Container for a decoded FLAC metadata block
///
/// Owns its data buffer via FLAC_MALLOC/FLAC_FREE for consistent PSRAM routing on ESP32.
/// Move-only: copy construction and assignment are deleted.
struct FLACMetadataBlock {
    FLACMetadataType type{FLAC_METADATA_TYPE_INVALID};  // Type of metadata block
    uint32_t length{0};                                 // Length of data in bytes
    uint8_t* data{nullptr};                             // Raw metadata block data (FLAC_MALLOC'd)

    ~FLACMetadataBlock();
    FLACMetadataBlock() = default;
    FLACMetadataBlock(FLACMetadataBlock&& other) noexcept;
    FLACMetadataBlock& operator=(FLACMetadataBlock&& other) noexcept;
    FLACMetadataBlock(const FLACMetadataBlock&) = delete;
    FLACMetadataBlock& operator=(const FLACMetadataBlock&) = delete;
};

/// @brief Stream information from the FLAC STREAMINFO metadata block
///
/// Stores the raw 34-byte STREAMINFO block and provides computed accessors.
/// This avoids duplicating data between parsed fields and raw storage, and
/// reduces struct size from ~44 bytes (with alignment) to exactly 34 bytes.
///
/// Raw STREAMINFO layout (34 bytes, big-endian):
///   [0..1]   min_block_size  (16 bits)
///   [2..3]   max_block_size  (16 bits)
///   [4..6]   min_frame_size  (24 bits)
///   [7..9]   max_frame_size  (24 bits)
///   [10..12] sample_rate     (20 bits) | num_channels-1 (3 bits) | bits_per_sample-1 (5 bits)
///   [13..17] total_samples   (36 bits, upper 4 bits in byte 13)
///   [18..33] MD5 signature   (128 bits)
///
/// After a mid-stream format change (FLAC_DECODER_STREAM_INFO_CHANGED), sample_rate(),
/// num_channels() and bits_per_sample() report the new format. total_samples_per_channel() and
/// md5_signature() keep the file's values: they describe the whole stream (RFC 9639 Section
/// 8.2), and the MD5 covers every frame's samples at that frame's own channel count and bit
/// depth.
class FLACStreamInfo {
    friend class FLACDecoder;

    static constexpr size_t RAW_SIZE = 34;  // Size of raw STREAMINFO block
    uint8_t raw_[RAW_SIZE]{};               // Raw STREAMINFO bytes

    /// @brief Adopt a format change: the rate, channel count and depth; the rest is unchanged
    void set_format(uint32_t rate, uint32_t channels, uint32_t depth);

    /// @brief Set the minimum and maximum block sizes (a stream with no STREAMINFO block)
    void set_block_sizes(uint32_t min_size, uint32_t max_size);

public:
    uint32_t min_block_size() const {
        return (static_cast<uint32_t>(raw_[0]) << 8) | raw_[1];
    }
    uint32_t max_block_size() const {
        return (static_cast<uint32_t>(raw_[2]) << 8) | raw_[3];
    }
    // NOLINTBEGIN(readability-magic-numbers) -- byte offsets per FLAC STREAMINFO spec
    uint32_t sample_rate() const {
        return (static_cast<uint32_t>(raw_[10]) << 12) | (static_cast<uint32_t>(raw_[11]) << 4) |
               (raw_[12] >> 4);
    }
    uint32_t num_channels() const {
        return ((raw_[12] >> 1) & 0x07) + 1;
    }
    uint32_t bits_per_sample() const {
        return static_cast<uint32_t>(((raw_[12] & 0x01) << 4) | (raw_[13] >> 4)) + 1;
    }
    uint32_t bytes_per_sample() const {
        return (bits_per_sample() + 7) / 8;
    }
    /// @brief The header's claim: 0 if unknown, and some files get it wrong
    uint64_t total_samples_per_channel() const {
        return (static_cast<uint64_t>(raw_[13] & 0x0F) << 32) |
               (static_cast<uint64_t>(raw_[14]) << 24) | (static_cast<uint64_t>(raw_[15]) << 16) |
               (static_cast<uint64_t>(raw_[16]) << 8) | raw_[17];
    }
    const uint8_t* md5_signature() const {
        return raw_ + 18;
    }
    // NOLINTEND(readability-magic-numbers)

    /// @brief Check if the STREAMINFO has been populated with valid data
    ///
    /// Before FLAC_DECODER_HEADER_READY, accessors like num_channels() and bits_per_sample()
    /// return non-zero values (1) due to the FLAC spec's +1 encoding of zero-initialized fields.
    /// Use this method to verify the STREAMINFO has been parsed before relying on its values.
    bool is_valid() const {
        return sample_rate() != 0;
    }
};

// ============================================================================
// FLACDecoder
// ============================================================================

/**
 * @brief FLAC audio decoder optimized for ESP32
 *
 * Supports both native FLAC and Ogg FLAC containers with automatic format detection.
 * The unified decode() method handles header parsing, frame decoding, and container
 * demuxing in a single streaming API.
 *
 * Usage:
 * 1. Create a FLACDecoder instance
 * 2. (Optional) Configure metadata limits and CRC checking
 * 3. Call decode() in a loop, feeding input data and receiving PCM output
 *
 * The decoder auto-detects the container format from the first 4 bytes:
 * - "fLaC" → native FLAC stream
 * - "OggS" → Ogg FLAC container
 * - anything else → a native FLAC stream with no "fLaC" marker or metadata, which must
 *   start with a frame unless set_sync_search_limit() allows skipping bytes before it
 *
 * @code
 * FLACDecoder decoder;
 * uint8_t* output = nullptr;
 * size_t output_size = 0;
 *
 * // Keep calling while samples are pending, even once the input has run out (input_len 0):
 * // the last frame, or the first one of a stream with no STREAMINFO, may still be waiting
 * while (has_data || decoder.get_pending_samples() > 0) {
 *     size_t consumed = 0, samples = 0;
 *     auto result = decoder.decode(input, input_len, output, output_size, consumed, samples);
 *     input += consumed; input_len -= consumed;
 *
 *     if (result == FLAC_DECODER_HEADER_READY || result == FLAC_DECODER_STREAM_INFO_CHANGED) {
 *         auto& info = decoder.get_stream_info();
 *         delete[] output;
 *         output_size = info.max_block_size() * info.num_channels()
 *                     * info.bytes_per_sample();
 *         output = new uint8_t[output_size];
 *         // After STREAM_INFO_CHANGED (only with set_format_change_enabled(true)), the next
 *         // calls output the new-format frame
 *     } else if (result == FLAC_DECODER_SUCCESS) {
 *         // Process 'samples' decoded samples in output buffer
 *     } else if (result == FLAC_DECODER_NEED_MORE_DATA) {
 *         // Feed more input data
 *     } else if (result == FLAC_DECODER_END_OF_STREAM) {
 *         break;
 *     } else {
 *         break;  // Negative values are errors
 *     }
 * }
 * @endcode
 */
class FLACDecoder {
public:
    // ========================================
    // Lifecycle
    // ========================================

    FLACDecoder();

    ~FLACDecoder();

    FLACDecoder(const FLACDecoder&) = delete;
    FLACDecoder& operator=(const FLACDecoder&) = delete;
    FLACDecoder(FLACDecoder&&) = delete;
    FLACDecoder& operator=(FLACDecoder&&) = delete;

    /// @brief Reset the decoder to its initial state, ready to decode a new stream
    ///
    /// Resets all decode state (container detection, header parsing, frame decoding,
    /// subframe state, LPC state, residual state, Rice state, bit buffer, stream info,
    /// and metadata blocks). Any allocated Ogg demuxer is freed. The working sample buffers
    /// are kept and reallocated only when a later stream needs larger ones, so a run of
    /// streams of the same or smaller block size and channel count allocates them once.
    ///
    /// User configuration is preserved across the reset:
    /// - CRC checking enable/disable (set via set_crc_check_enabled())
    /// - Per-type metadata size limits (set via set_max_metadata_size())
    /// - The sync search limit (set via set_sync_search_limit())
    /// - Mid-stream format changes enable/disable (set via set_format_change_enabled())
    ///
    /// After this call the decoder is in the same state as a freshly constructed
    /// FLACDecoder, except that the preserved configuration above is retained.
    void reset();

    // ========================================
    // Core Decoding API
    // ========================================

    /// @brief Decode FLAC audio from a streaming input (native byte packing)
    ///
    /// Auto-detects container format (native FLAC or Ogg FLAC) from the first 4 bytes.
    /// Call repeatedly in a loop, feeding input data. The decoder handles header parsing,
    /// metadata extraction, and frame decoding internally.
    ///
    /// Output samples use the stream's native byte packing (e.g., 2 bytes for 16-bit,
    /// 3 bytes for 24-bit), little-endian on every host. Use the int32_t* overload for
    /// uniform 32-bit output.
    ///
    /// The output buffer must hold at least one interleaved frame (num_channels *
    /// bytes_per_sample bytes); a smaller one returns FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL.
    /// A buffer of get_output_buffer_size_samples() samples (max_block_size * num_channels *
    /// bytes_per_sample bytes) is recommended: it always takes a whole FLAC frame per call.
    /// A smaller buffer receives as many whole interleaved frames as fit, and the following
    /// calls output the rest of that FLAC frame before any more input is read: each returns
    /// FLAC_DECODER_SUCCESS with bytes_consumed == 0 until get_pending_samples() is 0. The
    /// frame is decoded only once; those calls only copy out the next part of it.
    ///
    /// After the last input, keep calling with no new input (input_len 0, input may be null)
    /// until decode() returns FLAC_DECODER_NEED_MORE_DATA or FLAC_DECODER_END_OF_STREAM, or
    /// until get_pending_samples() is 0: neither result is returned while samples are pending,
    /// so a loop that stops as soon as its input runs out loses the end of the last frame.
    ///
    /// @param input Pointer to input data buffer (may be null only when input_len is 0)
    /// @param input_len Number of bytes available in input buffer
    /// @param output Pointer to output buffer for PCM samples (may be nullptr before HEADER_READY)
    /// @param output_size_bytes Size of the output buffer in bytes (at least one interleaved frame)
    /// @param bytes_consumed [out] Number of input bytes consumed by this call
    /// @param samples_decoded [out] Number of total interleaved samples decoded (all channels)
    /// @return FLAC_DECODER_HEADER_READY when header is complete (allocate output buffer now)
    ///         FLAC_DECODER_SUCCESS when samples were output (a whole frame, or with a
    ///         buffer smaller than the frame, the part that fit)
    ///         FLAC_DECODER_NEED_MORE_DATA when more input is needed
    ///         FLAC_DECODER_END_OF_STREAM after an Ogg FLAC stream's last page. What follows it
    ///         is not consumed, so a chained stream can be decoded from there after a reset().
    ///         Native FLAC has no end marker, so it never returns this: stop once the input has
    ///         run out and no samples are pending, which a stream cut short looks like too
    ///         FLAC_DECODER_STREAM_INFO_CHANGED when a frame's sample rate, channel count, or
    ///         bit depth differs from the stream's and format changes are enabled
    ///         (recoverable, see the note below); FLAC_DECODER_ERROR_FRAME_MISMATCH when they
    ///         are disabled (the default, see set_format_change_enabled())
    ///         Negative error code on failure (call reset() before decoding a new stream)
    ///
    /// @note Mid-stream format change, with set_format_change_enabled(true):
    ///       FLAC_DECODER_STREAM_INFO_CHANGED means the frame just
    ///       consumed (bytes_consumed covers it) decoded correctly in a new format, but none
    ///       of it was output (samples_decoded is 0). get_stream_info() now reports the new
    ///       format, and the whole frame is pending (get_pending_samples()). Reconfigure for
    ///       the new format and keep calling decode(), even with no input left: the following
    ///       calls output the frame like any pending output, consuming no input. A buffer that
    ///       can't hold one interleaved frame of the new format returns
    ///       FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL and the frame stays pending. The change is
    ///       adopted only after the frame passes its CRC, so a corrupt header can't change
    ///       the format. When a frame needs more bytes, the decoder's own sample buffer grows to
    ///       max_block_size * num_channels * bytes_per_sample (at most 2 MB, for 65535-sample
    ///       blocks of 8 32-bit channels) before the frame decodes; if that allocation fails, each
    ///       frame in the new format returns FLAC_DECODER_ERROR_MEMORY_ALLOCATION. A change at
    ///       the first frame (FLAC_DECODER_HEADER_READY, then FLAC_DECODER_STREAM_INFO_CHANGED
    ///       before any audio) means STREAMINFO's format was wrong.
    ///
    /// @note Streams with no STREAMINFO: a native stream that doesn't start with "fLaC" has
    ///       no metadata, like a multicast stream picked up mid-way. The decoder decodes its
    ///       first frame, skipping at most get_sync_search_limit() bytes before it (see there),
    ///       and returns FLAC_DECODER_HEADER_READY once that frame passes its CRC-16, checked
    ///       even with CRC checking off. Data that only starts like a frame header, such as an
    ///       AAC ADTS frame, fails that check (a false match passes both CRCs about once in 16
    ///       million candidates). get_stream_info() then reports the first frame's format, and
    ///       its block size as min_block_size() and max_block_size(); total_samples_per_channel()
    ///       and md5_signature() are 0 (unknown). max_block_size() grows when a longer frame
    ///       decodes (up to 65535; with CRC checking off, its header must still pass its
    ///       CRC-8), which a buffer sized at HEADER_READY takes across several calls. The first
    ///       frame is pending output, as after FLAC_DECODER_STREAM_INFO_CHANGED: the next calls
    ///       output it, consuming no input. Input that ends before HEADER_READY, with
    ///       FLAC_DECODER_NEED_MORE_DATA, held no stream.
    ///
    /// @note Error recovery: After a negative error code during audio decoding (after
    ///       HEADER_READY), advance by bytes_consumed as always and go on with the bytes that
    ///       follow: the decoder looks for the next frame itself. It may already hold the first
    ///       bytes of one, so bytes_consumed is not always where a frame starts. An error in a
    ///       subframe leaves bytes_consumed right after the byte that shows it, a rejected format
    ///       (FLAC_DECODER_ERROR_FRAME_MISMATCH) at the end of the frame's header, and a CRC-16
    ///       mismatch at the end of the frame as it decoded. Skipping bytes that are no frame
    ///       header returns FLAC_DECODER_ERROR_SYNC_NOT_FOUND or a header error, usually once a
    ///       call. A damaged frame costs only itself, unless the damage changes its length, so
    ///       that it reads into the next frame, or it holds what looks like a valid header.
    ///       In Ogg FLAC, the following calls skip the rest of a failed frame's packet and decode
    ///       the next one, so advance by bytes_consumed and no further. Bytes after the frame in
    ///       its packet are an error too: the frame is output first, whole, then one call returns
    ///       FLAC_DECODER_ERROR_SYNC_NOT_FOUND. So are bytes after the last metadata block in its
    ///       packet, once HEADER_READY has been returned. A packet that ends before its frame does
    ///       returns that code too, and the frame is lost. Two errors are fatal in Ogg FLAC, as
    ///       below: FLAC_DECODER_ERROR_FRAME_MISMATCH and FLAC_DECODER_ERROR_OGG_DEMUX. Two
    ///       negative codes are not errors in the stream and keep a frame pending instead:
    ///       FLAC_DECODER_STREAM_INFO_CHANGED (reconfigure for the new format) and
    ///       FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL (enlarge the buffer). After them, advance by
    ///       bytes_consumed as always but skip no further input, or the start of the next frame is
    ///       lost. However, errors during container detection or header parsing (before
    ///       HEADER_READY) are fatal. The decoder enters an error state and will return the same
    ///       error code on every subsequent call until reset() is called. To decode a different
    ///       stream, always call reset() first.
    MICRO_FLAC_NODISCARD
    FLACDecoderResult decode(const uint8_t* input, size_t input_len, uint8_t* output,
                             size_t output_size_bytes, size_t& bytes_consumed,
                             size_t& samples_decoded);

    /// @brief Decode FLAC audio from a streaming input (32-bit output)
    ///
    /// Same as the uint8_t* overload, but outputs all samples as 32-bit left-justified
    /// (MSB-aligned) values regardless of the original bit depth. For example, 24-bit
    /// audio is shifted left by 8 bits, 16-bit by 16 bits, etc. This simplifies
    /// downstream processing on embedded devices by providing a uniform sample format.
    /// The samples are int32_t values, so they are in the host's byte order.
    ///
    /// @param input Pointer to input data buffer (may be null only when input_len is 0)
    /// @param input_len Number of bytes available in input buffer
    /// @param output Pointer to int32_t output buffer (may be nullptr before HEADER_READY)
    /// @param output_size_samples Size of the output buffer in samples (number of int32_t elements,
    ///        all channels; e.g., stereo block_size=4096 → 8192 samples). At least num_channels;
    ///        a buffer smaller than a frame is filled across calls as in the uint8_t* overload
    ///        (get_output_buffer_size_samples() is the recommended full-frame size)
    /// @param bytes_consumed [out] Number of input bytes consumed by this call
    /// @param samples_decoded [out] Number of total interleaved samples decoded (all channels)
    /// @return Same result codes as the uint8_t* overload
    MICRO_FLAC_NODISCARD
    FLACDecoderResult decode(const uint8_t* input, size_t input_len, int32_t* output,
                             size_t output_size_samples, size_t& bytes_consumed,
                             size_t& samples_decoded);

    // ========================================
    // Stream Information
    // ========================================

    /// @brief Get stream information from the FLAC STREAMINFO metadata block
    ///
    /// Only valid after decode() returns FLAC_DECODER_HEADER_READY. Before that, fields like
    /// num_channels() and bits_per_sample() return invalid values. Use
    /// get_stream_info().is_valid() to check. After FLAC_DECODER_STREAM_INFO_CHANGED it
    /// reports the stream's current format (see FLACStreamInfo).
    ///
    /// @return Reference to the FLACStreamInfo struct
    const FLACStreamInfo& get_stream_info() const {
        return this->stream_info_;
    }

    // ========================================
    // Output Buffer Helpers
    // ========================================

    /// @brief Get the recommended output buffer size in samples (max_block_size * num_channels)
    ///
    /// A buffer this size receives every frame in one decode() call. Smaller buffers (down to
    /// one interleaved frame) also work; see decode().
    ///
    /// @return Output buffer size in total samples (all channels)
    uint32_t get_output_buffer_size_samples() const {
        return this->stream_info_.max_block_size() * this->stream_info_.num_channels();
    }

    /// @brief Get the decoded samples still waiting to be output
    ///
    /// Nonzero only after decode() was given an output buffer smaller than the frame it
    /// decoded. The next decode() calls output these samples first, consuming no input.
    /// A fatal error drops them: it is 0 once decode() has latched an error.
    ///
    /// @return Pending interleaved samples (frames * num_channels), 0 when nothing is pending
    // Public API accessor; no in-tree library caller needs it, but consumers do.
    // cppcheck-suppress unusedFunction
    uint32_t get_pending_samples() const {
        return this->pending_output_frames_ * this->stream_info_.num_channels();
    }

    /// @brief Get the position in the stream of the next sample decode() will output
    ///
    /// In samples per channel, like total_samples_per_channel(); 0 before the first frame. After
    /// a call that output samples, its first one was at get_position() - samples_decoded /
    /// num_channels().
    ///
    /// Each frame's header gives its position, so the position stays right where frames are lost
    /// and follows the stream's own numbering where that starts over. It is out of date after an
    /// error, or once the input continues from another place in the stream, until the next frame
    /// decodes. With CRC checking off, a damaged header can give a wrong position.
    ///
    /// @note In a stream with a fixed block size and no STREAMINFO, the position is right only once
    ///       a full block has decoded: the first frame may be a shorter last one.
    ///
    /// @return Position in samples per channel
    // Public API accessor; no in-tree library caller needs it, but consumers do.
    // cppcheck-suppress unusedFunction
    uint64_t get_position() const {
        return this->position_.get();
    }

    // ========================================
    // Metadata Access
    // ========================================

    /// @brief Get all decoded metadata blocks
    /// @return Vector of all metadata blocks parsed from the file
    const std::vector<FLACMetadataBlock>& get_metadata_blocks() const {
        return this->metadata_.get_blocks();
    }

    /// @brief Get the first metadata block matching a given type
    ///
    /// Only returns the first match. For types that can appear multiple times (e.g.,
    /// FLAC_METADATA_TYPE_PICTURE), use get_metadata_blocks() and filter manually.
    ///
    /// @param type The metadata type to find (e.g., FLAC_METADATA_TYPE_PICTURE for album art)
    /// @return Pointer to the first matching metadata block, or nullptr if not found
    const FLACMetadataBlock* get_metadata_block(FLACMetadataType type) const;

    // ========================================
    // Configuration
    // ========================================

    /// @brief Set maximum metadata block size for a specific type
    ///
    /// Controls which metadata blocks are stored during header parsing. Blocks larger
    /// than the specified size will be skipped to save memory. Set to 0 to skip that
    /// metadata type entirely.
    ///
    /// @note Call it before the first call to decode(): a later change applies only to the
    ///       blocks whose header has not been read yet.
    ///
    /// @param type The metadata type (e.g., FLAC_METADATA_TYPE_VORBIS_COMMENT)
    /// @param max_size Maximum size in bytes (0 = skip this type)
    void set_max_metadata_size(FLACMetadataType type, uint32_t max_size) {
        this->metadata_.set_max_size(type, max_size);
    }

    /// @brief Get current maximum metadata block size for a specific type
    /// @param type The metadata type
    /// @return Maximum size in bytes (0 = this type is skipped)
    uint32_t get_max_metadata_size(FLACMetadataType type) const {
        return this->metadata_.get_max_size(type);
    }

    /// @brief Enable or disable CRC checking
    ///
    /// When enabled, frame header CRC-8 and frame data CRC-16 values are validated.
    /// Disabling can improve performance but may allow corrupted data to go undetected.
    /// A change takes effect from the next frame: a frame already being decoded keeps the
    /// setting it started with, since its CRC-16 covers bytes already read.
    ///
    /// @param enabled true to enable CRC checks (default), false to disable
    void set_crc_check_enabled(bool enabled) {
        this->enable_crc_check_ = enabled;
    }

    /// @brief Get current CRC checking state
    /// @return true if CRC checking is enabled, false otherwise
    // Public API accessor mirroring set_crc_check_enabled(); no in-tree caller needs to
    // read the flag back, but library consumers do.
    // cppcheck-suppress unusedFunction
    bool is_crc_check_enabled() const {
        return this->enable_crc_check_;
    }

    /// @brief Enable or disable decoding mid-stream format changes
    ///
    /// Disabled (the default), a frame whose sample rate, channel count, or bit depth differs
    /// from the stream's returns FLAC_DECODER_ERROR_FRAME_MISMATCH as soon as its header is
    /// read, before the decoder sizes its sample buffer for the frame. In a native stream the
    /// error is a frame error (see decode()): bytes_consumed ends at the frame's header, so its
    /// subframes are still ahead in the input, and the next calls skip them with
    /// FLAC_DECODER_ERROR_SYNC_NOT_FOUND; a caller that can't use another format usually ends
    /// the stream here. In Ogg FLAC it is fatal. A STREAMINFO whose format is wrong rejects every
    /// frame. With CRC checking off, a header whose format fields fail its CRC-8 returns
    /// FLAC_DECODER_ERROR_CRC_MISMATCH instead.
    ///
    /// Enabled, such a frame decodes and returns FLAC_DECODER_STREAM_INFO_CHANGED (see
    /// decode()). Enable it only where the caller handles that result and can afford the new
    /// format: a frame with more channels or bytes per sample than the stream's grows the decoder's
    /// sample buffer to hold max_block_size() of them (up to 2 MB) before the change is reported.
    ///
    /// Either way, the first frame of a stream with no STREAMINFO sets the stream's format.
    ///
    /// A change applies from the next frame header the decoder completes; it is kept across
    /// reset().
    ///
    /// @param enabled true to decode format changes, false to reject them (default)
    void set_format_change_enabled(bool enabled) {
        this->enable_format_change_ = enabled;
    }

    /// @brief Get whether mid-stream format changes are decoded (see set_format_change_enabled())
    /// @return true if format changes are decoded, false if they are rejected
    // Public API accessor mirroring set_format_change_enabled(); the library itself never reads
    // the flag back, but consumers and tests do.
    // cppcheck-suppress unusedFunction
    bool is_format_change_enabled() const {
        return this->enable_format_change_;
    }

    /// @brief Set how many bytes may precede the first frame of a stream with no STREAMINFO
    ///
    /// A native stream that doesn't start with "fLaC" is decoded from its first frame (see
    /// decode()). By default (0) it must start with that frame. A nonzero limit lets the
    /// decoder skip up to that many bytes of other data before it, such as the rest of a
    /// frame cut off when a multicast stream is picked up mid-way. The limit bounds the search:
    /// once more bytes than that precede the next candidate frame header, decode() returns
    /// FLAC_DECODER_ERROR_INPUT_INVALID, or FLAC_DECODER_ERROR_MEMORY_ALLOCATION if a
    /// candidate's sample buffers couldn't be allocated. A candidate is decoded before it is
    /// judged, and counts toward the limit if it fails, so the search reads at most the limit
    /// plus one candidate. A candidate stops at the largest frame its header describes (its
    /// samples stored uncompressed), so a first frame larger than that isn't recognized.
    ///
    /// The search can miss the first frame and start at a later one: when a failed
    /// candidate's bytes cover the start of one or more frames, or when stray sync bytes (FF F8
    /// or FF F9) lie within 9 bytes before the first frame.
    ///
    /// Streams that start with "fLaC" or "OggS" are unaffected, except that with a nonzero
    /// limit, a "fLaC" stream behind other data (such as an ID3v2 tag) is decoded from its first
    /// frame like a stream with no STREAMINFO: its metadata, total and MD5 are skipped, and its
    /// frames that code their rate or depth as "see STREAMINFO" are rejected.
    ///
    /// @note Must be called before the first call to decode(); it is kept across reset().
    ///
    /// @param max_bytes Bytes that may be skipped before the first frame (0 = none)
    void set_sync_search_limit(size_t max_bytes) {
        this->search_.set_limit(max_bytes);
    }

    /// @brief Get the sync search limit (see set_sync_search_limit())
    /// @return Bytes that may be skipped before the first frame of a stream with no STREAMINFO
    // Public API accessor mirroring set_sync_search_limit(); the library itself never reads
    // the limit back, but consumers and tests do.
    // cppcheck-suppress unusedFunction
    size_t get_sync_search_limit() const {
        return this->search_.get_limit();
    }

private:
    // ========================================
    // Private Types
    // ========================================

    /// @brief Decode phase state machine
    enum class DecodePhase : uint8_t { DETECT_CONTAINER, HEADER, AUDIO, ERROR };

    /// @brief Decode stage for incremental streaming state machine
    enum class FrameDecodeStage : uint8_t {
        IDLE,          // No frame in progress
        FRAME_HEADER,  // Accumulating/parsing header (~5-16 bytes)
        SUBFRAME,      // Decoding subframes (dispatches to sub-stages)
        FRAME_FOOTER,  // Reading + discarding CRC-16 (2 bytes)
    };

    // ========================================
    // Private Structs
    // ========================================

    /// @brief Reads the metadata in front of a stream's first frame, in input chunks of any size:
    /// the "fLaC" marker, STREAMINFO, and the other blocks, storing those within their type's limit
    class MetadataReader {
    public:
        MetadataReader() = default;
        ~MetadataReader();
        MetadataReader(const MetadataReader&) = delete;
        MetadataReader& operator=(const MetadataReader&) = delete;

        /// @brief Get ready for a new stream: drops the stored blocks and keeps the limits
        void reset();

        /// @brief Start at the first block's header: the caller has read the marker
        void skip_marker() {
            this->marker_length_ = MARKER_SIZE;
        }

        /// @brief Read on from where the last call stopped
        /// @param[out] consumed Bytes read, in every case
        /// @param[in,out] stream_info Filled from STREAMINFO: valid at FLAC_DECODER_SUCCESS
        /// @return FLAC_DECODER_SUCCESS after the last block, FLAC_DECODER_NEED_MORE_DATA, or an
        ///         error
        FLACDecoderResult read(const uint8_t* buffer, size_t buffer_length, size_t& consumed,
                               FLACStreamInfo& stream_info);

        void set_max_size(FLACMetadataType type, uint32_t max_size);
        uint32_t get_max_size(FLACMetadataType type) const;
        const std::vector<FLACMetadataBlock>& get_blocks() const;

    private:
        /// @brief Check a block's header and decide whether to store the block
        FLACDecoderResult start_block();

        static constexpr uint8_t MARKER_SIZE = 4;        // "fLaC"
        static constexpr uint8_t BLOCK_HEADER_SIZE = 4;  // last-block flag, type, length
        static constexpr size_t LIMITS_COUNT = 8;        // Types 0-6, then one for all others

        FLACMetadataBlock block_;  // The current block: no data unless it is being stored, and
                                   // length 0 between blocks
        uint32_t block_bytes_read_{0};
        uint8_t block_header_[BLOCK_HEADER_SIZE]{};
        uint8_t block_header_length_{0};  // Bytes read into block_header_
        uint8_t marker_length_{0};        // Bytes of the marker read
        bool last_block_{false};          // The current block is the last one
        bool streaminfo_seen_{false};

        std::unique_ptr<std::vector<FLACMetadataBlock>> blocks_;
        // Allocated by the first nonzero limit: a decoder that stores no metadata, the default,
        // is 28 bytes smaller for it
        uint32_t* max_sizes_{nullptr};
    };

    /// @brief Finds the frame headers that may start a stream with no STREAMINFO, and counts the
    /// bytes skipped before them against the caller's limit
    ///
    /// A header it finds is only a candidate: find_first_frame() decodes the frame to find out.
    class FirstFrameSearch {
    public:
        void set_limit(size_t max_bytes) {
            this->limit_ = max_bytes;
        }
        size_t get_limit() const {
            return this->limit_;
        }

        /// @brief Get ready for a new stream, keeping the limit
        void reset();

        /// @brief Shift bytes into `header` until it holds a frame header that passes its CRC-8
        /// @param[in,out] consumed The position in `input`
        /// @param[in,out] header The bytes that may start a header, kept between calls
        /// @return FLAC_DECODER_SUCCESS: a candidate. FLAC_DECODER_NEED_MORE_DATA.
        ///         FLAC_DECODER_ERROR_INPUT_INVALID: the limit is passed, or
        ///         FLAC_DECODER_ERROR_MEMORY_ALLOCATION if a candidate didn't fit in memory.
        FLACDecoderResult find_header(const uint8_t* input, size_t input_length, size_t& consumed,
                                      uint8_t* header, uint8_t& header_length);

        /// @brief How much further the candidate may read: to the largest frame its header
        /// describes, so data that keeps a residual's unary run going can't hold the search open
        size_t candidate_bytes_left() const {
            return this->candidate_bytes_left_;
        }

        /// @brief Count bytes the candidate has read: skipped ones, if it fails
        void consume_candidate(size_t count) {
            this->consumed_ += count;
            this->candidate_bytes_left_ -= count;
        }

        /// @brief The candidate's sample buffers couldn't be allocated
        void set_allocation_failed() {
            this->allocation_failed_ = true;
        }

    private:
        size_t limit_{0};     // User configuration: bytes that may precede the first frame
        size_t consumed_{0};  // Bytes of the stream read
        size_t candidate_bytes_left_{0};
        bool allocation_failed_{false};
    };

    /// @brief Decodes a frame's subframes into packed samples, and holds them until they are output
    ///
    /// start() takes the block from the frame's header. decode() then reads the subframes from
    /// input chunks of any size, and skip_padding() and read_crc16() the frame's footer, which
    /// starts in the bits decode() has loaded.
    class SubframeDecoder {
    public:
        /// @brief A frame's format, from its header
        struct Block {
            uint32_t size;  // Samples per channel
            uint32_t channels;
            uint32_t channel_assignment;
            uint32_t bits_per_sample;
        };

        SubframeDecoder() = default;
        ~SubframeDecoder();
        SubframeDecoder(const SubframeDecoder&) = delete;
        SubframeDecoder& operator=(const SubframeDecoder&) = delete;

        /// @brief Start a frame, with sample buffers for blocks of up to `max_block_size` samples
        ///        (or for this one, if it is longer)
        /// @return false if an allocation failed
        bool start(const Block& block, uint32_t max_block_size);
        const Block& get_block() const {
            return this->block_;
        }
        void free_buffers();

        /// @brief Decode the frame's subframes, going on where the last call stopped
        /// @return FLAC_DECODER_SUCCESS after the last one, else FLAC_DECODER_NEED_MORE_DATA or
        ///         an error
        FLACDecoderResult decode(const uint8_t* input, size_t length);

        /// @brief Write the decoded block's frames [first, first + frames), interleaved
        void write_frames(uint8_t* output, uint32_t first, uint32_t frames,
                          bool output_32bit) const;

        /// @brief Go on reading from `input`: the last call used up the previous one
        void set_input(const uint8_t* input, size_t length);
        /// @brief Skip to the end of the byte the last subframe ends in
        /// @return Bytes of the input before the frame's CRC-16
        size_t skip_padding();
        /// @return false if the input ends first
        bool read_crc16(uint16_t& crc);

        /// @brief Bytes of the input read so far, a partly read one included but not the bytes
        ///        that the bit reader has loaded ahead
        size_t get_bytes_read() const;

    private:
        /// @brief Substage within subframe decoding
        enum class SubframeDecodeStage : uint8_t {
            SUBFRAME_HEADER,           // Reading subframe type + wasted bits
            SUBFRAME_CONSTANT,         // Reading constant value
            SUBFRAME_VERBATIM,         // Reading verbatim samples
            SUBFRAME_WARMUP,           // Reading warm-up samples (fixed/LPC)
            LPC_PARAMS,                // Reading LPC precision, shift, coefficients
            RESIDUAL_HEADER,           // Reading residual method + partition order
            RESIDUAL_PARTITION_PARAM,  // Reading partition Rice parameter
            RESIDUAL_ESCAPE_BITS,      // Reading 5-bit escape sample size
            RESIDUAL_SAMPLES,          // Decoding rice/escape samples
        };

        struct SubframeState {
            uint32_t slice_start{0};      // The channel's samples already in frame_buffer_
            uint32_t slice_pos{0};        // Samples decoded into the working slice
            uint32_t shift{0};            // Wasted bits shift
            uint32_t bits_per_sample{0};  // Effective sample depth
            SubframeDecodeStage stage{SubframeDecodeStage::SUBFRAME_HEADER};  // Substage
            uint8_t type{0};                                                  // Subframe type code
            bool wasted_pending{false};  // Resuming mid-wasted-bits-loop
        };

        // LPC coefficient *values* fit in int16_t: FLAC spec bounds coefficient precision to
        // <= 15 bits (RFC 9639 §9.2.6), so values are in [-16384, 16383]. Storing them as
        // int16_t halves this array from 128 bytes to 64 bytes per decoder instance. The MAC16
        // loops take them two to a register, so they are aligned; the C++ loops rely on
        // implicit int16_t -> int32_t promotion in the multiply step.
        struct LpcState {
            // LPC coefficients (precision <= 15 bits => fits int16_t), after the leading zeros
            // LpcFilter (lpc.h) wants
            alignas(4) int16_t coefs[32]{};
            uint32_t order{0};       // Prediction order
            uint32_t precision{0};   // Coefficient precision
            int32_t shift{0};        // Quantization shift
            uint32_t coef_idx{0};    // Coefficient read progress
            int32_t coef_sum{0};     // Sum of the coefficients
            bool small_sums{false};  // lpc_has_small_sums()
        };

        struct ResidualState {
            uint32_t partition_order{0};
            uint32_t partition_idx{0};   // Partitions whose parameter has been read
            uint32_t partition_left{0};  // Samples left in the current partition
            uint32_t param{0};           // Current Rice parameter
            uint32_t escape_bits{0};     // Bits per escape sample
            uint8_t param_bits{0};       // 4 or 5
            uint8_t escape_param{0};     // 0xF or 0x1F
            bool is_escape{false};       // Escape partition flag
        };

        struct RiceState {
            uint32_t unary_count{0};     // Accumulated unary count
            bool binary_pending{false};  // Unary done, binary read pending
            bool pending{false};         // A rice read was interrupted and needs resume
        };

        /// @brief Decode a single subframe a slice at a time, storing each slice in frame_buffer_
        /// SampleT = int32_t for normal channels, int64_t for a 33-bit side channel
        template <typename SampleT>
        FLACDecoderResult decode_subframe_impl(uint32_t channel, uint32_t bits_per_sample);

        /// @brief Decode the residuals of the working slice's samples up to `length`, resuming from
        ///        saved state if applicable
        template <typename SampleT>
        FLACDecoderResult decode_residuals(SampleT* slice, uint32_t length);

        /// @brief Read the next `count` samples of an escaped partition, stored raw
        template <typename SampleT>
        FLACDecoderResult decode_escaped_samples(SampleT* out_ptr, uint32_t count);

        /// @brief Read partition parameter and escape bits, advancing stage accordingly
        FLACDecoderResult read_partition_param();

        /// @brief Decode the next `count` samples of a non-escape Rice partition (out-of-lined on
        /// purpose). Kept non-inline so the tight loop gets a clean register file, free of
        /// pressure from the surrounding subframe state machine.
        template <typename SampleT>
        FLACDecoderResult decode_rice_samples(SampleT* out_ptr, uint8_t rice_param, uint32_t count);

        /// @brief Turn the working slice's residuals into samples, keeping the last ones as the
        ///        next slice's history
        template <typename SampleT>
        void restore_slice(SampleT* slice, uint32_t length);

        /// @brief Pack the working slice into frame_buffer_, decorrelating a stereo pair's second
        ///        channel, and move on to the next slice
        template <typename SampleT>
        void store_slice(const SampleT* slice, uint32_t channel, uint32_t length);

        /// @brief The working slice's first sample; the history comes right before it
        template <typename SampleT>
        SampleT* get_slice() const {
            return reinterpret_cast<SampleT*>(this->slice_buffer_) + SLICE_HISTORY;
        }

        /// @brief Samples in the current channel's next slice (0 at the end of the block)
        uint32_t get_slice_length() const {
            const uint32_t left = this->block_.size - this->subframe_.slice_start;
            return (left < SLICE_SAMPLES) ? left : SLICE_SAMPLES;
        }

        /// @brief Where sample `index` of a channel is in frame_buffer_ (layout in pcm_packing.h)
        uint8_t* get_packed(uint32_t channel, uint32_t index) const;

        void free_frame_buffer();
        void free_slice_buffer();

        /// @brief Move the rest of the input into bit_buffer_, too few bits for the failed read
        void drain_input();

        /// @brief Read unsigned integer of specified bit width
        inline uint32_t read_uint(uint8_t num_bits);

        /// @brief Read signed integer of specified bit width (two's complement)
        /// SampleT = int32_t for normal channels (truncates 33-bit), int64_t for wide side channel
        template <typename SampleT>
        inline SampleT read_sint_t(uint8_t num_bits);

        // A channel is decoded and restored a slice at a time in slice_buffer_, at full precision,
        // and then packed into frame_buffer_, which holds the frame until it is output
        static constexpr uint32_t SLICE_SAMPLES = 512;  // Of one channel, at a time
        static constexpr uint32_t SLICE_HISTORY = 32;   // Samples kept from the last slice, at most

        // Bit reader
        const uint8_t* buffer_{nullptr};  // The current input
        size_t buffer_index_{0};          // Bytes loaded into bit_buffer_
        size_t bytes_left_{0};            // Bytes not loaded yet
        bit_buffer_t bit_buffer_{0};
        uint8_t bit_buffer_length_{0};  // Number of valid bits in bit_buffer_
        bool out_of_data_{false};       // The last read needed more bits than the input had

        uint8_t channel_{0};  // The channel being decoded
        Block block_{};
        SubframeState subframe_{};
        ResidualState residual_{};
        RiceState rice_{};
        uint8_t* frame_buffer_{nullptr};   // The frame's packed samples (layout in pcm_packing.h)
        void* slice_buffer_{nullptr};      // History and slice, as int32_t or int64_t samples
        size_t frame_buffer_capacity_{0};  // Bytes frame_buffer_ holds
        size_t slice_buffer_capacity_{0};  // Bytes slice_buffer_ holds
        LpcState lpc_{};
    };

    /// @brief A position in samples per channel, in 32-bit halves: a uint64_t member would raise
    /// the decoder's alignment to 8 bytes on 32-bit targets, more than ESP-IDF's heap guarantees
    class Position {
    public:
        uint64_t get() const {
            return (static_cast<uint64_t>(this->high_) << 32) | this->low_;
        }
        void set(uint64_t value) {
            this->high_ = static_cast<uint32_t>(value >> 32);
            this->low_ = static_cast<uint32_t>(value);
        }

    private:
        uint32_t high_{0};
        uint32_t low_{0};
    };

    struct FrameState {
        uint8_t header_buffer[16]{};  // Internal buffer for frame header accumulation
        Position position{};          // Of the frame's first sample
        uint32_t sample_rate{0};
        uint16_t running_crc16{0};  // Running CRC-16 accumulated across decode_frame calls
        FrameDecodeStage stage{FrameDecodeStage::IDLE};  // Current decode stage
        uint8_t header_buffer_len{0};                    // Bytes accumulated in header buffer
        bool footer_pending{false};  // CRC-16 read is pending from previous call
        bool format_changed{false};  // Frame's rate/channels/depth differ from stream_info_
        bool check_crc{false};       // Verify this frame's CRCs (forced while finding the first
                                     // frame of a stream with no STREAMINFO)
        bool longer_block{false};    // No STREAMINFO: the block exceeds max_block_size(), which
                                     // grows once the frame has decoded
    };

    // ========================================
    // Decode Pipeline
    // ========================================

    /// @brief Internal decode implementation with explicit 32-bit output flag
    FLACDecoderResult decode_impl(const uint8_t* input, size_t input_len, uint8_t* output,
                                  size_t output_size, size_t& bytes_consumed,
                                  size_t& samples_decoded, bool output_32bit);

    /// @brief Native FLAC decode path
    FLACDecoderResult decode_native(const uint8_t* input, size_t input_len, uint8_t* output,
                                    size_t output_size, size_t& bytes_consumed,
                                    size_t& samples_decoded, bool output_32bit);

    /// @brief Find and decode the first frame of a stream with no STREAMINFO
    ///
    /// Skips at most the sync search limit before a frame whose header and CRC-16 check
    /// out, then adopts its format and leaves it pending. Returns
    /// FLAC_DECODER_HEADER_READY, FLAC_DECODER_NEED_MORE_DATA, or a fatal error.
    FLACDecoderResult find_first_frame(const uint8_t* input, size_t input_len, uint8_t* output,
                                       size_t output_size, size_t& bytes_consumed,
                                       bool output_32bit);

#ifndef MICRO_FLAC_DISABLE_OGG
    /// @brief Ogg FLAC decode path
    FLACDecoderResult decode_ogg(const uint8_t* input, size_t input_len, uint8_t* output,
                                 size_t output_size, size_t& bytes_consumed,
                                 size_t& samples_decoded, bool output_32bit);
#endif

    /// @brief Decode one frame, or as much of it as `buffer` holds, and output what fits
    /// @param bytes_consumed [out] Bytes of `buffer` read, whatever the result
    /// @param samples_decoded [out] Interleaved samples written to the output
    FLACDecoderResult decode_frame(const uint8_t* buffer, size_t buffer_length,
                                   uint8_t* output_buffer, size_t output_size,
                                   size_t& bytes_consumed, size_t& samples_decoded,
                                   bool output_32bit);

    /// @brief Pack the decoded block's frames [first, first + count) into the output, as many
    ///        whole interleaved frames as fit, and record the rest as pending
    /// @return Frames (samples per channel) written
    uint32_t output_block(uint8_t* output, size_t output_size, uint32_t first, uint32_t count,
                          bool output_32bit);

    void reset_frame_state();

    // ========================================
    // Streaming State Machine
    // ========================================

    /// @brief Process frame header phase (accumulation, parsing, and initial decode attempt)
    FLACDecoderResult decode_frame_header_phase(const uint8_t* buffer, size_t buffer_length,
                                                size_t& bytes_consumed);

    /// @brief Give up on the current frame: reset its state and return `result`
    FLACDecoderResult fail_frame(FLACDecoderResult result);

    /// @brief Give up on bytes that are no frame header, and go on to the next ones that can start
    ///        a frame, in the header or in the rest of `buffer`
    /// @return `result`
    FLACDecoderResult reject_header(const uint8_t* buffer, size_t buffer_length,
                                    size_t& bytes_consumed, FLACDecoderResult result);

    /// @brief Process frame footer phase (alignment + CRC-16)
    FLACDecoderResult decode_frame_footer_phase(const uint8_t* buffer, size_t buffer_length);

    // ========================================
    // Internal Utilities
    // ========================================

    /// @brief Transition to unrecoverable error state, latching the error code
    ///
    /// Drops any pending output: the error state returns the latched error before the
    /// drain in decode_impl() runs, so pending samples could never be delivered and
    /// get_pending_samples() must not report them.
    FLACDecoderResult set_fatal_error(FLACDecoderResult error) {
        this->decode_phase_ = DecodePhase::ERROR;
        this->latched_error_ = error;
        this->pending_output_offset_ = 0;
        this->pending_output_frames_ = 0;
        return error;
    }

    /// @brief Get the size in bytes of one interleaved output frame (accounts for 32-bit mode)
    uint32_t get_output_frame_bytes(bool output_32bit) const {
        uint32_t bytes_per_sample = output_32bit ? 4 : this->stream_info_.bytes_per_sample();
        return this->stream_info_.num_channels() * bytes_per_sample;
    }

    // ========================================
    // Member Variables
    // ========================================

    // The STREAMINFO block's rate and depth, which header fields coded as "see STREAMINFO"
    // refer to (stream_info_ changes with the format); 0 when the stream has no STREAMINFO
    uint32_t streaminfo_sample_rate_{0};
    uint32_t streaminfo_bits_per_sample_{0};
    uint32_t pending_output_offset_{0};  // Next of the decoded block's frames to output
    uint32_t pending_output_frames_{0};  // Decoded frames not yet output
    Position position_{};                // See get_position()

    // Decoder flags
    bool enable_crc_check_{true};       // Flag to enable/disable CRC validation
    bool enable_format_change_{false};  // Decode mid-stream format changes (else reject them)
    bool headerless_{false};            // The stream has no "fLaC" marker and no STREAMINFO

    FirstFrameSearch search_;  // For a stream with no STREAMINFO (see find_first_frame())

    // Container detection state
    DecodePhase decode_phase_{DecodePhase::DETECT_CONTAINER};
    FLACDecoderResult latched_error_{FLAC_DECODER_SUCCESS};  // Stored error for ERROR phase

    // Stream properties (from STREAMINFO)
    FLACStreamInfo stream_info_{};

    // The stream's first 4 bytes: they tell its container, and with no marker the first-frame
    // search starts in them
    static constexpr uint8_t DETECT_BUFFER_SIZE = 4;
    uint8_t detect_buffer_[DETECT_BUFFER_SIZE]{};
    uint8_t detect_buffer_len_{0};

#ifndef MICRO_FLAC_DISABLE_OGG
    std::unique_ptr<OggReader> ogg_reader_;  // Only an Ogg stream has one
#endif

    // Metadata: the header's reader, the stored blocks and their size limits
    MetadataReader metadata_;

    // Streaming decode state machine
    FrameState frame_{};
    SubframeDecoder subframes_;
};

}  // namespace micro_flac
