# microFLAC - Embedded FLAC Decoder and Encoder

[![CI](https://github.com/esphome-libs/micro-flac/actions/workflows/ci.yml/badge.svg)](https://github.com/esphome-libs/micro-flac/actions/workflows/ci.yml)
[![Component Registry](https://components.espressif.com/components/esphome/micro-flac/badge.svg)](https://components.espressif.com/components/esphome/micro-flac)

A FLAC (Free Lossless Audio Codec) decoder and encoder optimized for ESP32 embedded devices. The decoder supports both native FLAC and Ogg FLAC containers with automatic format detection; the encoder produces native FLAC from 4-32 bit PCM in 1-8 channels. Designed as an ESP-IDF component with PSRAM support and assembly optimizations for ESP32, ESP32-S3 and ESP32-P4.

[![A project from the Open Home Foundation](https://www.openhomefoundation.org/badges/ohf-project.png)](https://www.openhomefoundation.org/)

## Features

### Decoding

- **Native FLAC and Ogg FLAC**: Automatic container detection from first 4 bytes, plus native streams with no `fLaC` header (a multicast stream picked up mid-way)
- **Unified streaming API**: Single `decode()` method handles container detection, header parsing, and frame decoding
- **All FLAC bit depths**: 4-bit through 32-bit samples
- **CRC validation**: Optional frame integrity checking with CRC-8 (header) and CRC-16 (data)
- **PSRAM support**: Configurable memory placement with automatic fallback
- **Metadata extraction**: Album art, Vorbis comments, seektable, and more with configurable size limits
- **Xtensa optimizations**: LPC prediction with hardware multiply-accumulate on ESP32/ESP32-S3; C fallback on RISC-V chips (C3, C6, P4) and host
- **RISC-V optimizations**: table-based Rice decoding on chips without the Zbb extension (C2/C3/C5/C6/C61/H2/H21, and the P4 before rev 3.0 or on ESP-IDF 5.x), which have no leading-zero count instruction

### Encoding

- **4-32 bit PCM input, 1-8 channels**: Packed interleaved bytes in exactly the layout the decoder outputs (`PcmFormat`)
- **Fixed predictors, plus opt-in LPC**: Fixed predictors (orders 0-4) always; linear prediction up to order 12 on request (up to 24 bits), typically 7-9% smaller on music. All integer arithmetic, so output is identical on every platform
- **Opt-in Rice partitioning and LPC stereo search**: With both and LPC order 8, output is within 0.01% of reference `flac -5`
- **Stereo decorrelation**: Each frame takes the cheapest of the four channel assignments
- **Wasted-bits detection**: 16-bit audio in a 24-bit stream codes nearly as small as a 16-bit stream
- **PIE vector assembly**: On ESP32-S3 and ESP32-P4 the encoder's loops run on the PIE extension, 1.5-2.4x faster on 16-bit input
- **AVX2 kernels**: On x86-64 processors with AVX2, chosen at run time, 1.4-2.3x faster with identical output
- **No buffering, no allocation**: `encode()` reads one block straight from the caller's buffer; all working memory is the ~2.1 KB object plus up to ~4.5 KB of task stack (5.4 KB with the LPC window search)
- **Finished stream header**: After `finish()`, a same-size header carrying the total sample count and frame-size range can overwrite the first

## Quick Start

### ESP-IDF Component

Add via the ESP Component Registry by listing it in your project's `idf_component.yml`:

```yaml
dependencies:
  esphome/micro-flac: "^0.5.0"
```

Then configure via `idf.py menuconfig` (Component config → microFLAC), and include and use it:

```cpp
#include "micro_flac/flac_decoder.h"

using namespace micro_flac;

FLACDecoder decoder;

// Optional: configure metadata limits before first decode() call
decoder.set_max_metadata_size(FLAC_METADATA_TYPE_PICTURE, 50 * 1024);  // 50KB album art
decoder.set_max_metadata_size(FLAC_METADATA_TYPE_VORBIS_COMMENT, 4096);
// Optional: decode mid-stream format changes (STREAM_INFO_CHANGED below) instead of
// rejecting them; see Mid-Stream Format Changes
decoder.set_format_change_enabled(true);

// Decode in a loop (works with both .flac and .oga files automatically)
uint8_t* output = nullptr;
size_t output_size_bytes = 0;

// Keep calling while samples are pending, even once the input has run out: a frame can
// still be waiting to be output (see Small Output Buffers and STREAM_INFO_CHANGED below)
while (have_data || decoder.get_pending_samples() > 0) {
    size_t bytes_consumed = 0, samples_decoded = 0;
    auto result = decoder.decode(input, input_len, output, output_size_bytes,
                                 bytes_consumed, samples_decoded);
    input += bytes_consumed;
    input_len -= bytes_consumed;

    if (result == FLAC_DECODER_HEADER_READY || result == FLAC_DECODER_STREAM_INFO_CHANGED) {
        // Stream info now available, or the format changed mid-stream: (re)configure the
        // audio sink, and grow the output buffer if the new format needs more room
        const auto& info = decoder.get_stream_info();
        const size_t needed = info.max_block_size() * info.num_channels()
                            * info.bytes_per_sample();  // or get_output_buffer_size_samples() for int32_t*
        if (needed > output_size_bytes) {
            delete[] output;
            output = new uint8_t[needed];
            output_size_bytes = needed;
        }
        configure_sink(info.sample_rate(), info.num_channels(), info.bits_per_sample());
        // After STREAM_INFO_CHANGED, the next decode() calls output the new-format frame
    } else if (result == FLAC_DECODER_SUCCESS) {
        // Process samples_decoded interleaved PCM samples in output
    } else if (result == FLAC_DECODER_NEED_MORE_DATA) {
        // Read more data into buffer and try again
    } else if (result == FLAC_DECODER_END_OF_STREAM) {
        break;
    } else {
        break;  // Negative values are errors
    }
}
delete[] output;
```

### Encoding Example

```cpp
#include "micro_flac/flac_encoder.h"

using namespace micro_flac;

// 44.1kHz 16-bit stereo input; FLACEncoderOptions (block size, LPC, Rice
// partitioning, wasted bits) can be passed as a second argument.
FLACEncoder encoder(PcmFormat{44100, 2, 16});

std::vector<uint8_t> out(encoder.get_max_output_bytes());  // fits the header and any frame
size_t bytes_written = 0;

// The first call reports an unsupported configuration
if (encoder.write_header(out.data(), out.size(), bytes_written) != FLAC_ENCODER_SUCCESS) {
    // handle error
}
// write out.data()[0 .. bytes_written) to the output stream/file

while (have_input) {
    size_t bytes_consumed = 0;
    auto result = encoder.encode(input, input_len, out.data(), out.size(),
                                 bytes_consumed, bytes_written);
    if (result == FLAC_ENCODER_NEED_MORE_DATA) {
        // Less than one block (encoder.get_input_block_bytes()) is available and nothing
        // was consumed: append more input and call again
    } else if (result == FLAC_ENCODER_SUCCESS) {
        // write out.data()[0 .. bytes_written) to the output stream/file
        input += bytes_consumed;
        input_len -= bytes_consumed;
    } else {
        break;  // negative values are errors
    }
}

// Encode whatever is left (less than one block) as the final frame
if (encoder.finish(input, input_len, out.data(), out.size(), bytes_written) == FLAC_ENCODER_SUCCESS) {
    // write out.data()[0 .. bytes_written) to the output stream/file
}

// Optional, for seekable output: the finished header carries the total sample
// count and frame sizes, and is the same size as the first one
if (encoder.write_header(out.data(), out.size(), bytes_written) == FLAC_ENCODER_SUCCESS) {
    // overwrite the first bytes_written (FLACEncoder::HEADER_BYTES) of the output with it
}
```

The stream is decodable exactly as emitted. The header written before `finish()` leaves STREAMINFO's total sample count and minimum/maximum frame size as "unknown" (spec-legal); rewriting it after `finish()` fills them in. The MD5 signature is always left unset; `host_examples/wav_to_flac` shows how a caller computes it and writes it into the finished header's last 16 bytes.

### PlatformIO

Add to `platformio.ini`:

```ini
[env:esp32dev]
platform = espressif32
framework = espidf
lib_deps =
    esphome/micro-flac@^0.5.0

# Configure memory preference
build_flags =
    -DMICRO_FLAC_MEMORY_PREFER_PSRAM
```

### Host Build (Linux/macOS)

```bash
cd host_examples/flac_to_wav
cmake -B build && cmake --build build
./build/flac_to_wav input.flac output.wav       # Native FLAC
./build/flac_to_wav input.oga output.wav        # Ogg FLAC

cd ../wav_to_flac
cmake -B build && cmake --build build
./build/wav_to_flac input.wav output.flac       # Encode
```

## API Reference

### Decoder Methods

| Method | Description |
| ------ | ----------- |
| `decode(input, len, uint8_t* output, output_size_bytes, bytes_consumed, samples_decoded)` | Decode with native byte packing (e.g., 2 bytes for 16-bit, 3 for 24-bit), little-endian on every host. `output_size_bytes` in bytes: at least one interleaved frame (`channels * bytes_per_sample`), recommended `max_block_size * channels * bytes_per_sample`. See [Small Output Buffers](#small-output-buffers). |
| `decode(input, len, int32_t* output, output_size_samples, bytes_consumed, samples_decoded)` | Decode with 32-bit left-justified output (all bit depths → 4 bytes), as `int32_t` in the host's byte order. `output_size_samples` in samples: at least `channels`, recommended `get_output_buffer_size_samples()`. |
| `get_stream_info()` | Get stream info struct (sample rate, channels, bit depth, etc.) after HEADER_READY. Use `get_stream_info().is_valid()` to check if parsed. |
| `get_output_buffer_size_samples()` | Get the recommended output buffer size in samples (max_block_size * num_channels), which takes a whole frame per call |
| `get_pending_samples()` | Get the decoded interleaved samples not yet output (nonzero only with a buffer smaller than a frame) |
| `discard_pending_samples()` | Drop the pending samples, so the next `decode()` call goes on with the input after their frame |
| `reset()` | Reset decoder state for decoding a new stream (preserves configuration) |
| `set_crc_check_enabled(bool)` | Enable/disable CRC validation |
| `set_format_change_enabled(bool)` | Decode mid-stream format changes (`FLAC_DECODER_STREAM_INFO_CHANGED`), or reject them with `FLAC_DECODER_ERROR_FRAME_MISMATCH` before allocating for them (default). See [Mid-Stream Format Changes](#mid-stream-format-changes) |
| `set_sync_search_limit(bytes)` | Bytes that may precede the first frame of a stream with no `fLaC` header (default 0: it must start with a frame; call before first `decode()`). See [Streams With No STREAMINFO](#streams-with-no-streaminfo) |
| `set_max_metadata_size(type, size)` | Set max stored size for a metadata type (call before first `decode()`) |
| `get_metadata_block(type)` | Get a specific metadata block by type (album art, tags, etc.) |
| `get_metadata_blocks()` | Get all stored metadata blocks |

> **Note:** The decoder always outputs **signed** samples at all bit depths, including 8-bit. WAV files require unsigned 8-bit samples - consumers writing WAV must add 128 to each byte themselves.

### FLACStreamInfo Methods

Available after `decode()` returns `FLAC_DECODER_HEADER_READY` via `decoder.get_stream_info()`:

| Method | Description |
| ------ | ----------- |
| `sample_rate()` | Sample rate in Hz (e.g., 44100, 48000) |
| `num_channels()` | Channel count (1=mono, 2=stereo, etc.) |
| `bits_per_sample()` | Bit depth (4-32) |
| `min_block_size()` / `max_block_size()` | Block size range in samples |
| `total_samples_per_channel()` | Total samples per channel (0 if unknown) |
| `bytes_per_sample()` | Bytes per sample, rounded up (e.g., 2 for 16-bit, 3 for 24-bit) |
| `md5_signature()` | Pointer to 16-byte MD5 signature of unencoded audio data |
| `is_valid()` | Whether STREAMINFO has been parsed |

After `FLAC_DECODER_STREAM_INFO_CHANGED`, `sample_rate()`, `num_channels()` and `bits_per_sample()` report the new format. `total_samples_per_channel()` and `md5_signature()` keep the file's values: both describe the whole stream (RFC 9639 Section 8.2), and the MD5 covers every frame's samples at that frame's own channel count and bit depth, so a caller can verify it by hashing straight through the changes. A change reported for the very first frame, before any audio, means STREAMINFO stated the wrong format.

#### Mid-Stream Format Changes

By default, a frame whose sample rate, channel count, or bit depth differs from the stream's returns `FLAC_DECODER_ERROR_FRAME_MISMATCH` as soon as its header is read, before anything is allocated for it. In a native stream it is a frame error: `bytes_consumed` ends at the frame's header, and the next calls skip the rest of the frame with `FLAC_DECODER_ERROR_SYNC_NOT_FOUND` (see the error recovery note on `decode()` in `flac_decoder.h`). A caller that can't take another format usually ends the stream there. In Ogg FLAC it is fatal. A STREAMINFO with the wrong format rejects every frame. With CRC checking off, a header whose format fields fail its CRC-8 returns `FLAC_DECODER_ERROR_CRC_MISMATCH` instead. A stream with no STREAMINFO still takes its first frame's format.

`set_format_change_enabled(true)` decodes such a frame instead and returns `FLAC_DECODER_STREAM_INFO_CHANGED`, as described above. Enable it only in a caller that reconfigures for the new format and can afford it: a frame with more channels or bytes per sample than the stream's grows the decoder's frame buffer to hold `max_block_size()` of them before the change is reported, up to 2 MB for 8 channels of 32 bits and 65535-sample blocks, and `reset()` keeps that buffer. The setting is kept across `reset()`.

> **Upgrading from 0.4.x:** 0.4.x decoded format changes by default. Since 0.5.0 they are rejected unless enabled, as before 0.4.0. A caller that handles `FLAC_DECODER_STREAM_INFO_CHANGED` calls `set_format_change_enabled(true)`.

#### Streams With No STREAMINFO

A native stream that doesn't start with `fLaC` has no metadata, like a multicast stream picked up mid-way. The decoder decodes its first frame and returns `FLAC_DECODER_HEADER_READY` once that frame passes its CRC-16, which is checked even with CRC checking off. Data that only starts like a frame header, such as an AAC ADTS frame (`FF F9`), fails that check; a false match passes both CRCs about once in 16 million candidates. The frame is then pending output, as after `FLAC_DECODER_STREAM_INFO_CHANGED`: allocate the output buffer and keep calling `decode()`. `get_stream_info()` reports the first frame's format, and its block size as `min_block_size()` and `max_block_size()`; `total_samples_per_channel()` and `md5_signature()` are 0 (unknown). `max_block_size()` grows when a longer frame decodes (up to 65535; with CRC checking off, its header must still pass its CRC-8), which an output buffer sized at `HEADER_READY` takes across several calls. Input that ends before `HEADER_READY`, with `FLAC_DECODER_NEED_MORE_DATA`, held no stream.

By default the stream must start with a frame. `set_sync_search_limit(bytes)` lets the decoder skip up to that many bytes of other data first, such as the rest of a frame cut off mid-way. The limit bounds the search: once more bytes than that precede the next candidate frame header, `decode()` returns `FLAC_DECODER_ERROR_INPUT_INVALID`, or `FLAC_DECODER_ERROR_MEMORY_ALLOCATION` if a candidate's sample buffers couldn't be allocated. A candidate is decoded before it is judged, and counts toward the limit if it fails, so the search reads at most the limit plus one candidate. A candidate stops at the largest frame its header describes (its samples stored uncompressed), so a first frame larger than that isn't recognized. The search can miss the first frame and start at a later one: when a failed candidate's bytes cover the start of one or more frames, or when stray sync bytes (`FF F8` or `FF F9`) lie within 9 bytes before the first frame.

With a nonzero limit, a `fLaC` stream behind other data (such as an ID3v2 tag) is decoded the same way, from its first frame: its metadata, total and MD5 are skipped, and frames that code their rate or depth as "see STREAMINFO" are rejected.

### Decoder Result Codes

`decode()` returns `FLACDecoderResult`: non-negative values indicate success/informational states, negative values indicate errors, with one recoverable exception, `FLAC_DECODER_STREAM_INFO_CHANGED` (returned only with `set_format_change_enabled(true)`), to handle before a generic `result < 0` check. See `flac_decoder.h` for the full enum.

| Code | Value | Description |
| ---- | ----- | ----------- |
| `FLAC_DECODER_SUCCESS` | 0 | Frame decoded successfully |
| `FLAC_DECODER_HEADER_READY` | 1 | Header parsed, stream info available (allocate output buffer now) |
| `FLAC_DECODER_END_OF_STREAM` | 2 | An Ogg FLAC stream's last page is done. Native FLAC has no end marker and never returns this: stop when the input has run out and `get_pending_samples()` is 0. A file cut short ends the same way; `total_samples_per_channel()` can reveal that, but it is 0 when unknown and wrong in some files |
| `FLAC_DECODER_NEED_MORE_DATA` | 3 | Not enough input data; feed more and call `decode()` again |
| `FLAC_DECODER_ERROR_FRAME_MISMATCH` | -18 | A frame's sample rate, channel count, or bit depth differs from the stream's, with format changes disabled (the default). Rejected at the frame's header; fatal in Ogg FLAC |
| `FLAC_DECODER_ERROR_INVALID_ARGUMENT` | -21 | `input` is null with a nonzero `input_len`, or `output` is null after `HEADER_READY`. Fix the argument and retry; the decoder's state is unchanged. A null `input` with `input_len` 0 is valid: it supplies no new bytes |
| `FLAC_DECODER_STREAM_INFO_CHANGED` | -22 | Recoverable, with `set_format_change_enabled(true)`: a frame's sample rate, channel count, or bit depth differs from the stream's. The frame is consumed and decoded but none of it is output yet, and `get_stream_info()` reports the new format. Reconfigure and keep calling `decode()` (even with no input left): the frame comes out like any pending output (`get_pending_samples()`), consuming no input. Negative so a caller that doesn't handle it stops rather than reading the new format as the old |

### Encoder Methods

`FLACEncoder` encodes interleaved 4-32 bit PCM in 1-8 channels to native FLAC with a fixed block size: every frame but the last holds exactly `block_size` samples per channel. It is configured at construction, or later with `reset(format, options)`, from two structs:

- **`PcmFormat`** (`micro_flac/pcm_format.h`) describes the input. Construct it as `PcmFormat{sample_rate, num_channels, bits_per_sample}` (1-1048575 Hz, 1-8 channels, 4-32 bits) and read it back through `sample_rate()`, `num_channels()`, `bits_per_sample()`, `bytes_per_sample()`, `bytes_per_frame()` and `is_valid()`, as in the other micro-* libraries. Samples are interleaved, little-endian, signed and `ceil(bits_per_sample() / 8)` bytes wide, with other depths left-justified (a 12-bit sample fills the top 12 bits of its 2 bytes). This is exactly what the decoder's `uint8_t*` `decode()` produces. 2-byte samples must be 2-byte aligned; 4-byte samples need no alignment.
- **`FLACEncoderOptions`** controls compression (see [Encoding Performance](#encoding-performance) for the costs):
  - `block_size` (16-65535, default 4096).
  - `lpc` (default off): also try linear prediction on each subframe, keeping it where it is estimated smaller. Typically 7-9% smaller on 16-bit music. Streams of 17-24 bits need more than 32-bit arithmetic, which is much slower on an ESP32 (see [Encoding Performance](#encoding-performance)). Streams of 25-32 bits ignore it and use the fixed predictors only.
  - `max_lpc_order` (1-12, default 8): the highest LPC order tried. Orders 4, 8 and 12 come out about 6.8%, 8.6% and 9% smaller than the fixed predictors alone.
  - `lpc_stereo_search` (default off): with `lpc` on stereo, choose each frame's channel assignment after designing LPC for all four candidates (left, right, mid, side) rather than from the fixed predictors. Typically 0.01-0.25% smaller (median about 0.06%), up to about 0.5%.
  - `lpc_window_subdivisions` (1-3, default 1): with `lpc`, also design predictors from each half of the block (2) and each third (3), and from the block without each of those, keeping the cheapest, much as reference `flac`'s `subdivide_tukey` does. With order 12, the stereo search and partitions, 0.2% smaller at 16 bits and 0.5-0.6% at 24, for 1.5 to 3 times the encode time; on `lpc` alone it gains 0.1% at most. In host builds; an ESP-IDF build needs `CONFIG_MICRO_FLAC_ENCODER_ENABLE_LPC_WINDOW_SEARCH` and ignores it otherwise (`FLACEncoder::LPC_WINDOW_SEARCH_AVAILABLE`).
  - `max_rice_partition_order` (0-6, default 0): split each subframe's residuals into up to 2^order partitions with their own Rice parameters. About 1% smaller at block size 4096, 0.3% at 1152.
  - `wasted_bits` (default on): code a subframe whose samples all end in the same k zero bits k bits shallower (RFC 9639 §9.2.2), as with 16-bit audio in a 24-bit stream.

Every format is unpacked 256 samples per channel at a time into a 2 KB buffer inside the encoder object, which never allocates.

| Method | Description |
| ------ | ----------- |
| `FLACEncoder(format, options = {})` | Construct for one input format. Never fails and allocates nothing; the configuration is validated here and reported by the first call below |
| `write_header(output, output_size_bytes, bytes_written)` | Write the `HEADER_BYTES` (42) byte `fLaC` marker and STREAMINFO block. Before `finish()` the total sample count and frame sizes are "unknown"; afterwards they are filled in (unless too large for STREAMINFO's fields), at the same size, so the finished header can overwrite the first one |
| `encode(input, input_len, output, output_size_bytes, bytes_consumed, bytes_written)` | Consume exactly one block (`get_input_block_bytes()`) and write one frame, or return `FLAC_ENCODER_NEED_MORE_DATA` without consuming anything if `input_len` is shorter than a block |
| `finish(input, input_len, output, output_size_bytes, bytes_written)` | Encode the remainder (0 bytes up to one block, whole sample frames) as the final frame and end the stream |
| `reset()` | Reset stream state for encoding a new stream (preserves configuration) |
| `reset(format, options = {})` | Reset and reconfigure, leaving the encoder as the constructor would. Never fails; a rejected configuration is reported by the next call. Re-check the output buffer against `get_max_output_bytes()` afterwards |
| `get_max_output_bytes()` | Output buffer size that fits the header and every frame; constant until `reset(format, options)` reconfigures the encoder |
| `FLACEncoder::get_max_output_bytes(format, options = {})` | Static: the same size without constructing an encoder, or 0 if the configuration is unsupported |
| `get_input_block_bytes()` | Input bytes one `encode()` call consumes (`block_size * num_channels * bytes_per_sample`) |
| `get_total_samples_encoded()` | Samples per channel encoded in the current stream |
| `get_pcm_format()` / `get_options()` | The current configuration, from the constructor or the last `reset(format, options)` |

### Encoder Result Codes

Every call returns `FLACEncoderResult`: non-negative values are success/informational, negative values are errors. An error consumes no input and reports no output (`bytes_written` is 0; the output buffer's contents are unspecified). `OUTPUT_BUFFER_TOO_SMALL` and `INVALID_ARGUMENT` can be fixed and retried; `BAD_CONFIG` persists until `reset(format, options)` supplies a supported configuration; after `STREAM_FINISHED` or `STREAM_TOO_LONG`, `reset()` starts a new stream (`finish()` with no input still ends a too-long stream cleanly).

| Code | Value | Description |
| ---- | ----- | ----------- |
| `FLAC_ENCODER_SUCCESS` | 0 | The call did its work (check `bytes_written`) |
| `FLAC_ENCODER_NEED_MORE_DATA` | 1 | `encode()` was given less than one block; nothing consumed |
| `FLAC_ENCODER_ERROR_OUTPUT_BUFFER_TOO_SMALL` | -1 | Output buffer smaller than `get_max_output_bytes()` (or `HEADER_BYTES` for `write_header()`) |
| `FLAC_ENCODER_ERROR_INVALID_ARGUMENT` | -2 | Null `output`; null `input` to `encode()`, or to `finish()` with bytes (`finish(nullptr, 0, ...)` ends a stream with no remainder); misaligned 2-byte-sample input, or a `finish()` remainder that is not whole sample frames or is longer than one block |
| `FLAC_ENCODER_ERROR_BAD_CONFIG` | -3 | Unsupported `PcmFormat` or `FLACEncoderOptions`. Persists until `reset(format, options)` with a supported configuration |
| `FLAC_ENCODER_ERROR_STREAM_FINISHED` | -4 | `encode()` or `finish()` after `finish()`; call `reset()` to start a new stream |
| `FLAC_ENCODER_ERROR_STREAM_TOO_LONG` | -5 | The next frame number would exceed the format's 2^31 - 1 |

### Output Bound Guarantee

`get_max_output_bytes()` is a hard upper bound on `bytes_written`: the size of the header or frame any call produces. A call may also change the rest of the `output_size_bytes` it was given, so only the first `bytes_written` bytes are meaningful. A call with a frame to write checks the output size first and returns `FLAC_ENCODER_ERROR_OUTPUT_BUFFER_TOO_SMALL` without touching `output` if it is smaller. The bound holds for every input because a FIXED or LPC subframe is written only when it is provably smaller than VERBATIM.

### Library Version

`micro_flac/version.h`, which both the decoder's and the encoder's header include, gives the library's version for checks at compile time:

| Macro | Description |
| ----- | ----------- |
| `MICRO_FLAC_VERSION` | String, such as `"0.6.0"` |
| `MICRO_FLAC_VERSION_MAJOR`, `_MINOR`, `_PATCH` | The three numbers |
| `MICRO_FLAC_VERSION_NUM` | The version as one number, to compare with `MICRO_FLAC_VERSION_VAL(major, minor, patch)`, whose parts must each be below 256 |

Releases before 0.6.0 define none of these. To support them too, put the comparison inside an `#ifdef` of its own. Joining the two with `defined(...) &&` does not compile there, as `MICRO_FLAC_VERSION_VAL` is missing too.

```cpp
#ifdef MICRO_FLAC_VERSION_NUM
#if MICRO_FLAC_VERSION_NUM >= MICRO_FLAC_VERSION_VAL(0, 7, 0)
// 0.7.0 or later
#endif
#endif
```

## Configuration

Configure via ESP-IDF menuconfig (`Component config → microFLAC`) or compile flags. Host CMake builds take the same feature switches as options (`-DMICRO_FLAC_ENABLE_OGG=OFF`, `-DMICRO_FLAC_ENCODER_ENABLE_LPC=OFF`, `-DMICRO_FLAC_ENCODER_ENABLE_LPC_WINDOW_SEARCH=OFF`, `-DMICRO_FLAC_ENCODER_ENABLE_RICE_PARTITIONS=OFF`, `-DMICRO_FLAC_ENABLE_X86_AVX2=OFF`).

| Option | Default | Kconfig / Compile Flag | Notes |
| ------ | ------- | ---------------------- | ----- |
| Memory preference | Prefer PSRAM | `CONFIG_MICRO_FLAC_PREFER_PSRAM` / `-DMICRO_FLAC_MEMORY_PREFER_PSRAM` | Also: prefer internal, PSRAM-only, internal-only |
| CRC checking | Enabled | Runtime: `set_crc_check_enabled(bool)` | CRC-8 (header) and CRC-16 (data) |
| Format changes | Disabled | Runtime: `set_format_change_enabled(bool)` | Disabled, a frame in another format returns `FLAC_DECODER_ERROR_FRAME_MISMATCH`; enabled, `FLAC_DECODER_STREAM_INFO_CHANGED` |
| Sync search limit | 0 | Runtime: `set_sync_search_limit(size_t)` | Bytes skipped before the first frame of a stream with no `fLaC` header |
| Xtensa assembly | Enabled (ESP32/S3) | `CONFIG_MICRO_FLAC_ENABLE_XTENSA_ASM` | MAC16 and hardware loops for LPC |
| ESP32-S3 PIE assembly | Enabled (ESP32-S3) | `CONFIG_MICRO_FLAC_ENABLE_XTENSA_PIE_ASM` | Vector kernels for the encoder; same output, 1.5-2.3x faster on 16-bit input |
| ESP32-P4 PIE assembly | Enabled (ESP32-P4) | `CONFIG_MICRO_FLAC_ENABLE_RISCV_PIE_ASM` | Vector kernels for the encoder; same output, 1.7-2.4x faster on 16-bit input (1.6-2.2x before chip revision 3.0) |
| x86-64 AVX2 kernels | Enabled (x86-64, GCC or Clang) | `-DMICRO_FLAC_DISABLE_X86_AVX2` | Vector kernels for the encoder, used on processors with AVX2; same output, 1.4-2.3x faster |
| Ogg FLAC support | Enabled | `CONFIG_MICRO_FLAC_ENABLE_OGG` / `-DMICRO_FLAC_DISABLE_OGG` | Disabling saves ~3-5 KB flash |
| Encoder LPC | Enabled | `CONFIG_MICRO_FLAC_ENCODER_ENABLE_LPC` / `-DMICRO_FLAC_ENCODER_DISABLE_LPC` | Disabling saves ~21 KB flash (ESP32-S3); the LPC options are then ignored. `FLACEncoder::LPC_AVAILABLE` reports it |
| Encoder LPC window search | Enabled on hosts, disabled under ESP-IDF | `CONFIG_MICRO_FLAC_ENCODER_ENABLE_LPC_WINDOW_SEARCH` / `-DMICRO_FLAC_ENCODER_DISABLE_LPC_WINDOW_SEARCH` | `lpc_window_subdivisions` is ignored without it. Enabling adds ~1.3 KB flash (ESP32-S3), and using it needs up to 1.5 KB more stack. `FLACEncoder::LPC_WINDOW_SEARCH_AVAILABLE` reports it |
| Encoder Rice partitioning | Enabled | `CONFIG_MICRO_FLAC_ENCODER_ENABLE_RICE_PARTITIONS` / `-DMICRO_FLAC_ENCODER_DISABLE_RICE_PARTITIONS` | Disabling saves ~7 KB flash (ESP32-S3); `max_rice_partition_order` is then ignored. `FLACEncoder::RICE_PARTITIONS_AVAILABLE` reports it |

## Performance

Decoding performance for 48kHz stereo audio (full frame, CRC enabled):

| Chip | Clock | 16-bit | 24-bit |
| ---- | ----- | ------ | ------ |
| ESP32 (internal SRAM) | 240 MHz | ~30x realtime | n/a |
| ESP32 (PSRAM) | 240 MHz | ~22x realtime | n/a |
| ESP32-S3 | 240 MHz | ~48x realtime | ~32x realtime |
| ESP32-P4 (rev < 3.0) | 360 MHz | ~43x realtime | ~23x realtime |

ESP32-S3 and ESP32-P4 numbers are measured with the decoder's frame buffer in PSRAM (the default); PSRAM is fast enough on these chips that switching to internal SRAM only saves about 1-4% on the S3 and less than 1% on the P4. On the original ESP32, PSRAM is much slower than internal SRAM, so placing the frame buffer in internal memory (`CONFIG_MICRO_FLAC_PREFER_INTERNAL=y`) is about 1.4x faster and is recommended for performance-sensitive use. The ESP32 numbers run flash at 80 MHz in DIO mode, which also lets PSRAM run at 80 MHz; at the dev board's default 40 MHz they are ~25x (internal) and ~16x (PSRAM). Not every board's PSRAM runs at 80 MHz; see the benchmark README's notes on ESP32 flash and PSRAM clocks. Performance also varies with block size, prediction order, and sample depth (24-bit takes a slower LPC loop). See [examples/decode_benchmark/README.md](examples/decode_benchmark/README.md) for detailed benchmarks, streaming overhead analysis, and instructions for running your own.

### Encoding Performance

Encoding the 30-second 48 kHz stereo clip on an ESP32-S3 at 240 MHz (`examples/encode_benchmark`), without the PIE assembly kernels. Sizes are relative to the default settings at block size 4096.

| Settings | 16-bit | 24-bit | Size |
| -------- | ------ | ------ | ---- |
| Defaults, block size 4096 | 25.6x realtime | 21.0x realtime | baseline |
| Defaults, block size 1152 | 24.9x realtime | 20.5x realtime | same |
| `max_rice_partition_order` 6 | 20.8x realtime | 16.9x realtime | -0.6% |
| `lpc`, order 4 | 12.3x realtime | n/a | -4.6% |
| `lpc`, order 8 | 9.7x realtime | 5.2x realtime | -4.9% |
| `lpc`, order 12 | 8.6x realtime | n/a | -4.9% |
| `lpc` order 8 + `lpc_stereo_search` | 6.8x realtime | n/a | -5.2% |
| `lpc` order 8 + search + partitions | 6.2x realtime | n/a | -5.8% |

At 32 bits (the clip's first 20 seconds widened with 16 bits of noise; fixed predictors only), the defaults encode at 5.1x realtime and with `max_rice_partition_order` 6 at 4.7x: 25-32 bit streams are analyzed in 64-bit arithmetic.

With its PIE assembly kernels (on by default), an ESP32-S3 encodes about twice as fast at 16 bits:

| Settings, stereo 16-bit | Kernels | C++ only |
| -------- | ------- | -------- |
| Defaults, block size 4096 | 47.2x realtime | 25.6x realtime |
| `max_rice_partition_order` 6 | 36.4x realtime | 20.8x realtime |
| `lpc`, order 8 | 20.3x realtime | 9.7x realtime |
| `lpc` order 8 + `lpc_stereo_search` | 11.2x realtime | 6.8x realtime |

An ESP32-P4 of chip revision 3.0 or later, at 400 MHz, runs the encoder's loops in PIE vector assembly:

| Settings | Stereo 16-bit | 8-channel 16-bit | Stereo 24-bit | 8-channel 24-bit |
| -------- | ------------- | ---------------- | ------------- | ---------------- |
| Defaults, block size 4096 | 75x realtime | 23x realtime | 58x realtime | 15x realtime |
| `max_rice_partition_order` 6 | 56x realtime | 16x realtime | 43x realtime | n/a |
| `lpc`, order 8 | 34x realtime | 10x realtime | 9.3x realtime | 2.1x realtime |
| `lpc` order 8 + `lpc_stereo_search` | 20x realtime | n/a | n/a | n/a |

That is 1.7-2.4x the same chip's C++ speed, except for LPC above 16 bits (1.1x).

A chip before revision 3.0, at 360 MHz, runs most of the same kernels: the defaults encode 16-bit stereo at 59x realtime (31x in C++), LPC order 8 at 28x (13x), 8-channel 16-bit at 18x (10.7x) and 24-bit stereo at 47x (27.5x).

On a typical music corpus LPC gains more (7-9%) than on this clip. A desktop CPU encodes some 40-200 times faster. LPC on 24-bit audio needs more than 32-bit arithmetic, hence its lower speed. The 16-bit vector multipliers do not cover it, nor the stereo search's 17-bit side channel.

On a host the encoder can trade time for size as reference `flac -8` does. Two minutes each of 18 music tracks (12 at 16 bits, 6 at 24) on one core, with `lpc` order 12, `lpc_stereo_search` and `max_rice_partition_order` 6, timing the whole `wav_to_flac` and `flac` commands (`flac` 1.5.0 built from source with its default flags, since packaged builds can be much slower: Homebrew's is optimized for size):

| Settings | 16-bit size | Apple M1 Max | Core i5-4590 | 24-bit size | Apple M1 Max | Core i5-4590 |
| -------- | ----------- | ------------ | ------------ | ----------- | ------------ | ------------ |
| `lpc_window_subdivisions` 1 | 54.19% | 1.4 s | 2.3 s | 57.05% | 2.1 s | 3.5 s |
| `lpc_window_subdivisions` 2 | 54.10% | 2.2 s | 3.6 s | 56.77% | 3.3 s | 6.1 s |
| `lpc_window_subdivisions` 3 | 54.08% | 3.0 s | 4.9 s | 56.70% | 4.6 s | 8.7 s |
| `flac -8` | 54.12% | 3.4 s | 6.5 s | 56.69% | 5.6 s | 10.4 s |

`wav_to_flac` also takes `flac`'s levels `-0` to `-8`; [its README](host_examples/wav_to_flac/README.md#compression-levels) compares the two at each.

On x86-64 the encoder's loops run in AVX2 where the processor has it, as in the i5 columns above. The same tracks on the i5 with and without those kernels:

| Settings | 16-bit AVX2 | 16-bit C++ | 24-bit AVX2 | 24-bit C++ |
| -------- | ----------- | ---------- | ----------- | ---------- |
| Defaults | 1.3 s | 1.9 s | 1.5 s | 2.2 s |
| `lpc`, order 8 | 1.6 s | 3.1 s | 2.4 s | 4.4 s |
| `lpc` order 12 + search + partitions | 2.3 s | 4.6 s | 3.5 s | 6.5 s |
| The same with `lpc_window_subdivisions` 2 | 3.6 s | 8.2 s | 6.1 s | 12.7 s |

### Memory Usage

| Allocation | Size | Notes |
| ---------- | ---- | ----- |
| Decoder object | ~340 bytes | Stack or heap. A task that only runs `decode()` peaks at about 1.1 KB of stack on the ESP32 and 1.4 KB on the ESP32-S3, including the task's own 0.3-0.5 KB (measured in QEMU over the conformance files, with chunked, small-buffer and damaged input) |
| Decoder frame buffer | `max_block_size × channels × bytes_per_sample` | 16 KB for 16-bit stereo in blocks of 4096. Placed by the memory preference; kept across `reset()`, reallocated only when a later stream needs more |
| Decoder working buffer | Up to 2.1 KB; 4.3 KB for 32-bit joint stereo | Prefers internal RAM, falls back to PSRAM; "PSRAM only" and "Internal RAM only" apply to it too |
| Metadata blocks | Variable | Configurable per type |
| Output buffer | `max_block_size × channels × bytes_per_sample` | Allocated by user |
| Encoder object | ~2.1 KB | Stack or heap. `encode()` itself needs up to about 1.6 KB of task stack, 2.3 KB with partitioning, 3.4 KB with LPC, or 4.3 KB with the stereo search (ESP32-S3); the LPC window search adds 1.5 KB to the LPC figure and 0.9 KB to the last. The PIE kernels add up to about 0.3 KB to the first figure on an ESP32-P4 and up to 0.5 KB on an ESP32-S3, where the stereo search needs 0.2 KB more too. From a task's first encode FreeRTOS pins it to its core. An ESP32-P4 also keeps the task's PIE registers (about 0.2 KB) on its stack once another task uses PIE too |
| Encoder output buffer | `get_max_output_bytes()` | Allocated by user; fits one worst-case frame |
| Encoder input | One block (`get_input_block_bytes()`) | The caller's buffer, unpacked a chunk at a time |

**PSRAM is recommended** for the decoder's block samples buffer to conserve internal RAM.

**Flash:** with the default options, a firmware that only decodes links about 32 KB of the library on the ESP32 and ESP32-S3 and 36 KB on the ESP32-P4. One that decodes and encodes links about 88 KB on the ESP32-S3 and 97 KB on the ESP32-P4.

## Testing

The decoder is validated against the [FLAC test suite](https://github.com/ietf-wg-cellar/flac-test-files) with bit-perfect output compared to ffmpeg.

```bash
cd host_examples/flac_to_wav
cmake -B build && cmake --build build
python3 test_flac_decoder.py
```

Tests validate bit-perfect PCM output, MD5 signatures, various bit depths (8-32; the encoder's round-trip suite covers 4-7), sample rates, channel counts (1-8), embedded album art, byte-by-byte streaming, and Ogg FLAC containers. See [host_examples/flac_to_wav/TESTING.md](host_examples/flac_to_wav/TESTING.md) for full test suite details, test categories, and troubleshooting.

```bash
# ESP32 benchmark (ESP-IDF; see examples/decode_benchmark/README.md)
cd examples/decode_benchmark
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
```

The encoder is validated with a round-trip suite: synthetic and real-audio WAV sources are encoded, decoded back with the decoder above (and, when available, `ffmpeg`/`flac`), and checked for bit-exact PCM.

```bash
cd host_examples/wav_to_flac
cmake -B build && cmake --build build
python3 test_flac_encoder.py
```

Unit tests for the bit writer, the CRC-16 and the encoder's configuration and argument handling live in `tests/encoder`:

```bash
cd tests/encoder
cmake -B build && cmake --build build
ctest --test-dir build
```

```bash
# ESP32 benchmark (ESP-IDF; see examples/encode_benchmark/README.md)
cd examples/encode_benchmark
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
```

## Advanced Features

### 32-bit Sample Output Mode

For embedded systems, unpacking 24-bit samples (3 bytes each) can be inefficient. Use the `int32_t*` overload of `decode()` to get left-justified (MSB-aligned) 32-bit samples:

```cpp
// Allocate a 32-bit output buffer after HEADER_READY
size_t output_size_samples = decoder.get_output_buffer_size_samples();
int32_t* output = new int32_t[output_size_samples];

// Use the int32_t* decode overload - 24-bit audio is shifted left by 8, 16-bit by 16, etc.
auto result = decoder.decode(input, input_len, output, output_size_samples,
                             bytes_consumed, samples_decoded);
```

### Small Output Buffers

The output buffer may be smaller than a frame, down to one interleaved frame (`channels * bytes_per_sample` bytes, or `channels` samples for the `int32_t*` overload). `decode()` then outputs as many whole interleaved frames as fit and returns `FLAC_DECODER_SUCCESS`. The following calls output the rest of that frame, consuming no input (`bytes_consumed` is 0), until `get_pending_samples()` is 0; then decoding continues with the next frame. Each frame is decoded once, so later calls only copy samples out. `FLAC_DECODER_END_OF_STREAM` is returned only once every sample has been output.

**Drain after the last input.** The last frame's input is consumed by the call that decodes it, so a loop that stops as soon as its input runs out loses whatever part of that frame did not fit. Keep calling with no new input (`input_len` 0; `input` may be null) until `decode()` returns `FLAC_DECODER_NEED_MORE_DATA` or `FLAC_DECODER_END_OF_STREAM`, neither of which is ever returned while samples are pending:

```cpp
// A 256-frame stereo 16-bit buffer, whatever the stream's block size
uint8_t output[256 * 2 * 2];

// Feed the input; each call returns at most 256 frames (512 samples)
while (input_len > 0 || decoder.get_pending_samples() > 0) {
    size_t bytes_consumed = 0, samples_decoded = 0;
    auto result = decoder.decode(input, input_len, output, sizeof(output),
                                 bytes_consumed, samples_decoded);
    input += bytes_consumed;
    input_len -= bytes_consumed;
    if (result < 0) {
        break;  // handle the error; a fatal one consumes no input and drops pending samples
    }
    write_pcm(output, samples_decoded);
    if (result == FLAC_DECODER_END_OF_STREAM) {
        break;  // even with input left: what follows an Ogg stream is not consumed
    }
    if (result == FLAC_DECODER_NEED_MORE_DATA) {
        break;  // nothing pending; refill the input here when streaming
    }
}
```

With a full-frame buffer (`get_output_buffer_size_samples()`), nothing is pending except the frame held after `FLAC_DECODER_STREAM_INFO_CHANGED`, and loops written for earlier versions need no change. After a format change, a small buffer needs resizing only if it can't hold one interleaved frame of the new format; its contents follow the new format from the next call.

### Metadata Extraction

Configure size limits before the first `decode()` call:

```cpp
// Enable album art up to 50KB
decoder.set_max_metadata_size(FLAC_METADATA_TYPE_PICTURE, 50 * 1024);

// Increase Vorbis comment storage
decoder.set_max_metadata_size(FLAC_METADATA_TYPE_VORBIS_COMMENT, 4096);

// After decode() returns FLAC_DECODER_HEADER_READY, access metadata:
const FLACMetadataBlock* art = decoder.get_metadata_block(FLAC_METADATA_TYPE_PICTURE);
if (art) {
    // art->data contains the raw FLAC PICTURE block; parse per the FLAC spec
    // to extract the embedded image (type, MIME, description, then image bytes)
    // art->length is the total block size in bytes
}

const FLACMetadataBlock* tags = decoder.get_metadata_block(FLAC_METADATA_TYPE_VORBIS_COMMENT);
if (tags) {
    // Parse Vorbis comments: ARTIST=..., ALBUM=..., etc.
}
```

Default limits (conservative for embedded): STREAMINFO is always stored; all others are 0 bytes (skipped by default).

### Custom Memory Allocation

Override `FLAC_MALLOC` and `FLAC_FREE` at compile time (`-DFLAC_MALLOC=my_custom_malloc -DFLAC_FREE=my_custom_free`). Custom functions must match `void* malloc(size_t)` and `void free(void*)` signatures.

## Known Limitations

- **No seeking support**: Decoder is designed for streaming, not random access
- **No automatic MD5 validation**: The MD5 signature is extracted from STREAMINFO and accessible via `get_stream_info().md5_signature()`, but not automatically validated during decoding
- **No LPC above 24 bits**: 25-32 bit streams use the fixed predictors only (`lpc` is ignored there). A fixed order whose residuals would reach 2^31, the limit RFC 9639 §9.2.7.3 sets, is never used; with none left, the subframe is VERBATIM. Full-scale 32-bit audio therefore compresses less than reference `flac`, whose LPC can still predict it
- **Encoder uses a fixed block size**: Every frame but the last is `block_size` samples; there is no variable-blocksize mode
- **Streamable subset is up to the caller**: Block sizes above 16384, or above 4608 at 48 kHz or below, bit depths other than 8/12/16/20/24, and sample rates no frame header code can carry (above 65535 Hz, other than multiples of 10 up to 655350 Hz and whole kHz up to 255 kHz; these are read from STREAMINFO) fall outside RFC 9639's streamable subset (§7), which a strict subset-only decoder may refuse. The defaults are within it
- **Encoder writes no MD5 signature**: STREAMINFO's MD5 is left zeroed ("unknown"). The caller can hash the input and patch the digest into the finished header, as `wav_to_flac` does
- **Encoder output is native FLAC only**: No Ogg FLAC container, seektables, or Vorbis comments
- **Encoder assembly covers 16-bit LPC only**: The ESP32-S3's and ESP32-P4's PIE kernels speed up fixed predictors up to 24 bits and Rice coding at every depth (not on an ESP32-P4 before revision 3.0), but LPC only for samples of up to 16 bits. The original ESP32 and the other RISC-V chips run C++

## License

Apache License 2.0

## Links

- [FLAC Format Specification](https://xiph.org/flac/format.html)
- [Nayuki's Simple FLAC Implementation](https://www.nayuki.io/res/simple-flac-implementation/) (original basis)
- [Mike Hansen's C++ FLAC decoder port](https://github.com/synesthesiam/flac-decoder)
- [FLAC Test Suite](https://github.com/ietf-wg-cellar/flac-test-files)
