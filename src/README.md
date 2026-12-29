# microFLAC - Internal Architecture

Internal documentation for developers working on the decoder and encoder internals. For the public API and usage guide, see the [root README](../README.md).

## Origins

Based on [Nayuki's Simple FLAC Implementation](https://www.nayuki.io/res/simple-flac-implementation/) and [Mike Hansen's C++ FLAC decoder port](https://github.com/synesthesiam/flac-decoder), rewritten and extensively optimized for embedded systems.

## File Organization

Files are named for the FLAC concept they handle. A concept both directions touch keeps both in one file pair (`frame_header` parses and writes); a direction-specific one says which only where the name alone would be ambiguous (`lpc` restores, `lpc_analysis` designs). Each class file holds its own pipeline.

### Public API

- `include/micro_flac/flac_decoder.h` - `FLACDecoder`, `FLACStreamInfo`, `FLACMetadataBlock`, result codes
- `include/micro_flac/flac_encoder.h` - `FLACEncoder`, `FLACEncoderOptions`, result codes
- `include/micro_flac/pcm_format.h` - `PcmFormat`, the packed PCM layout the encoder reads
- `include/micro_flac/version.h` - Version macros; the release workflow rewrites their numbers

### Shared

- `flac_format.h` - Every RFC 9639 constant: code tables, subframe types, channel assignments, field widths and limits (except the CRC lookup tables in `crc.cpp` and the few values the public headers expose)
- `frame_header.h` / `frame_header.cpp` - Parsing (`compute_frame_header_length()`, `parse_frame_header()`) and writing (`select_sample_rate_code()`, `select_bits_per_sample_code()`, `write_frame_header()`)
- `pcm_packing.h` / `pcm_packing.cpp` - Packing decoded samples into the frame buffer (`pack_samples()`) and writing it out (`interleave_rows()`, `widen_samples()`, `widen_rows()`; see [Output](#output)) and unpacking the encoder's input (`unpack_channel()`, `unpack_stereo()`, `unpack_mid()`, `unpack_side()`, `unpack_sample()`, and the 4-byte `unpack_channel32()`, `unpack_stereo32()`, `unpack_mid32()` and `unpack_side32()`)
- `bit_reader.h` / `bit_writer.h` - Header-only MSB-first bit-stream primitives on stack-local state (`BitReaderLocal`, `BitWriterLocal`), including Rice codes. Header-only so `FLAC_ALWAYS_INLINE` is honored at every call site
- `crc.h` / `crc.cpp` - CRC-8 and CRC-16 functions (see [CRC-16](#crc-16))

### Decoder

- `flac_decoder.cpp` - `FLACDecoder`: state machine, container detection, frame headers and footers, pending output
- `subframe_decoder.cpp` - `FLACDecoder::SubframeDecoder`: subframe and residual decoding, with the bit reader's state and the [sample buffers](#sample-buffers)
- `first_frame_search.cpp` - `FLACDecoder::FirstFrameSearch`: finding a frame header in a stream with no STREAMINFO, and the limit on the bytes skipped before it
- `ogg_reader.h` / `ogg_reader.cpp` - `OggReader`: strips the Ogg pages and the mapping's prefix off an Ogg FLAC stream, and skips what a malformed packet holds after its frame or the metadata
- `metadata.cpp` - `FLACDecoder::MetadataReader`: parsing the metadata blocks before the first frame and storing the ones the caller asked for; also `FLACMetadataBlock` and `FLACStreamInfo`
- `decorrelation.h` / `decorrelation.cpp` - `decorrelate_packed()` for the LEFT_SIDE, RIGHT_SIDE, and MID_SIDE joint stereo modes
- `lpc.h` / `lpc.cpp` - Fixed-predictor and LPC restoration: overflow detection, the C loops and the MAC16 dispatch
- `xtensa/lpc_xtensa.h`, `xtensa/lpc_mac16_xtensa.S` - LPC restoration in Xtensa assembly (ESP32 and ESP32-S3 only)

### Encoder

- `flac_encoder.cpp` - `FLACEncoder`: stream header, frame assembly, the two-pass predictor and stereo-assignment selection, and subframe encoding (see [Encoding](#encoding) below)
- `subframe_coding.h` / `subframe_coding.cpp` - What the subframe coders share: `PackedSignal` (a subframe's signal, read from the packed input a chunk at a time), Pass A's `ChannelAnalysis`, the fixed predictors' difference cascade, Rice code estimation and emission, Pass B's size bound, and the subframe header writers
- `rice_partitions.h` / `rice_partitions.cpp` - Rice partitioning (see [Rice partitioning](#rice-partitioning) below); compiled out with `MICRO_FLAC_ENCODER_DISABLE_RICE_PARTITIONS`
- `lpc_analysis.h` / `lpc_analysis.cpp` - LPC analysis on `int32_t` sample arrays: windowed autocorrelation, predictor design, and the residual kernel, all in integer arithmetic (see [LPC Subframes](#lpc-subframes) below). Nothing here knows about `PackedSignal` or the bitstream
- `lpc_window.h` - The LPC analysis window's table and fixed-point formats, shared with the kernels that reproduce it
- `riscv/pie_kernels.h`, `riscv/fixed_predictor_pie.S`, `riscv/lpc_analysis_pie.S`, `riscv/rice_coding_pie.S`, `riscv/pcm_unpacking_pie.S` - The encoder's loops in ESP32-P4 PIE assembly (see [PIE Kernels](#pie-kernels) below)
- `xtensa/pie_kernels_xtensa.h`, `xtensa/fixed_predictor_pie_xtensa.S`, `xtensa/lpc_analysis_pie_xtensa.S`, `xtensa/rice_coding_pie_xtensa.S` - The same for the ESP32-S3, without unpacking kernels
- `x86/avx2_kernels.h` - The x86-64 AVX2 kernels' declarations and switches (see [AVX2 Kernels](#avx2-kernels) below)
- `x86/fixed_predictor_avx2.cpp`, `x86/lpc_analysis_avx2.cpp`, `x86/pcm_packing_avx2.cpp`, `x86/avx2_intrinsics.h` - The AVX2 kernels for x86-64 and the helpers they share

### Utilities

- `alloc.h` - Memory allocation macros (`FLAC_MALLOC`, `FLAC_MALLOC_SLICE`, `FLAC_FREE`) with ESP-IDF PSRAM support
- `compiler.h` - Compiler hints (optimization, inlining, branch prediction, aliasing) and bit buffer constants
- `wrapping_arithmetic.h` - uint32_t-based wrapping arithmetic helpers (`wadd32`, `wsub32`, `wshl32`, `u32`) for FLAC's modulo-2^bps semantics

## Decode State Machine

The decoder uses a multi-level state machine that makes all parsing resumable across `decode()` calls, enabling streaming with arbitrarily small input buffers.

### Top-Level Phases (`DecodePhase`)

```text
DETECT_CONTAINER ──→ HEADER ──→ AUDIO
```

- **DETECT_CONTAINER**: Accumulates the first 4 bytes to identify `"fLaC"` (native FLAC) or `"OggS"` (Ogg FLAC), then delegates to the appropriate decode path. Any other bytes start a native stream with no STREAMINFO (`headerless_`)
- **HEADER**: Parses STREAMINFO and other metadata blocks, or for a stream with no STREAMINFO finds and decodes its first frame (`find_first_frame()`). Returns `HEADER_READY` when complete
- **AUDIO**: Decodes frames until the input ends

### Container Paths

```text
                    ┌─────────────────────┐
                    │  Container Detect    │
                    │  (first 4 bytes)     │
                    └──────────┬──────────┘
                               │
                ┌──────────────┴──────────────┐
                │                             │
                ▼                             ▼
       ┌────────────────┐           ┌─────────────────┐
       │  decode_native │           │   decode_ogg    │
       │  ("fLaC")      │           │   ("OggS")      │
       └────────┬───────┘           └────────┬────────┘
                │                            │
                │                   ┌────────┴────────┐
                │                   │  OggReader      │
                │                   │  (strips pages, │
                │                   │   BOS prefix)   │
                │                   └────────┬────────┘
                │                            │
                └──────────┬─────────────────┘
                           │
                           ▼
                  ┌────────────────┐
                  │ Header/Frame   │
                  │ Parsing        │
                  │ (shared path)  │
                  └────────────────┘
```

In the Ogg path, `OggReader` uses `micro_ogg::OggDemuxer` to strip Ogg page framing and the 9-byte BOS prefix (`0x7F "FLAC" 0x01 ...`), and `decode_ogg` passes the raw FLAC data it returns to `decode_native` for the actual header/frame parsing.

A packet holds one frame or metadata, so bytes after the frame or the last metadata block, a frame that fails, or a frame still unfinished at the packet's end make the packet malformed. `decode_ogg()` then has the reader skip to the packet's end (`OggReader::skip_packet()`), returning one error for the packet, and the next packet decodes as usual. The demuxer counts all the packet's bytes in the input as consumed when it hands them over, so for extra bytes after a good frame or the metadata `decode_ogg()` takes them back out of `bytes_consumed`, and the reader skips them itself on the next call (`unread_bytes_`). That makes the call end at the same byte however the input is chunked, and a caller at the end of its input still makes the call that reports them. An unfinished frame is dropped at the packet's end, so it can't take the next packet's bytes as its own.

### Frame Decode Stages (`FrameDecodeStage`)

```text
IDLE ──→ FRAME_HEADER ──→ SUBFRAME ──→ FRAME_FOOTER ──→ IDLE
```

Each stage is resumable. The decoder saves its position and returns `NEED_MORE_DATA` if the input is exhausted mid-stage.

- **FRAME_HEADER**: Accumulates header bytes, then delegates to `parse_frame_header()` (in `frame_header.cpp`) for parsing and validation. It flags a frame whose sample rate, channel count, or bit depth differs from `stream_info_`, then hands the block to `SubframeDecoder::start()`, which sizes the [sample buffers](#sample-buffers)
- **SUBFRAME**: `SubframeDecoder::decode()` decodes all channels' subframes (constant, verbatim, fixed, LPC + residuals)
- **FRAME_FOOTER**: Reads the CRC-16 through the `SubframeDecoder`, whose bit buffer may already hold it, and validates frame integrity

**Finding the next frame after an error.** Bytes that are no frame header end in `reject_header()`, which looks for the next sync code after the rejected header's first byte, and leaves `bytes_consumed` there. One that began in an earlier call can't be handed back, so its bytes stay in `frame_.header_buffer` for the next call. A header is rejected at the first `0xFF` it can't hold, so at most 5 bytes are ever kept, fewer than any header has. Ogg drops them: a frame starts with its packet.

**Mid-stream format changes.** A flagged frame decodes like any other, so its format is adopted only after it passes its CRC. In place of writing output, `decode_frame()` then updates `stream_info_` (`FLACStreamInfo::set_format()`), marks the whole frame as pending output (`pending_output_offset_` 0, `pending_output_frames_` the block size), and returns `STREAM_INFO_CHANGED`. From there it is ordinary pending output: `decode_impl()` checks the caller's buffer against the new format's interleaved frame size at the API boundary and drains the frame before touching the container path, consuming no input, across several calls when the buffer is smaller than the frame. Holding a fully decoded frame, rather than stopping at its header, keeps the Ogg path's rule that every packet is consumed whole. `set_format()` changes only the rate, channel count and depth: the total sample count and MD5 describe the whole stream and stay as the file states them. Fields a later frame header codes as "see STREAMINFO" resolve against the block's own rate and depth, which `decode_native()` keeps (`streaminfo_sample_rate_`, `streaminfo_bits_per_sample_`; 0 with no STREAMINFO, which makes those codes invalid). With `enable_format_change_` off (the default), FRAME_HEADER returns `FRAME_MISMATCH` for a flagged frame instead, right after the CRC-8 check and before `SubframeDecoder::start()` allocates for it; only in the AUDIO phase, so a stream with no STREAMINFO still takes its first frame's format. `decode_ogg()` latches it.

**Streams with no STREAMINFO.** `find_first_frame()` runs the HEADER phase. `FirstFrameSearch::find_header()` shifts bytes, starting with the 4 detection bytes, through `frame_.header_buffer` until it holds a sync code and a header that parses and passes its CRC-8, dropping the first byte whenever they can't start one. The candidate then goes to `decode_frame()` at `FRAME_HEADER` with `frame_.check_crc` forced on (every frame otherwise copies `enable_crc_check_` into it at `IDLE`), so its CRC-16 decides whether it is a frame. `stream_info_` starts empty, so a frame that passes reports a format change: `decode_frame()` adopts its format and leaves it pending, and `find_first_frame()` sets the block sizes and returns `HEADER_READY` in place of `STREAM_INFO_CHANGED`. A candidate that fails resets the frame state, and the scan resumes where its decode stopped: right after the byte where it failed, since a subframe failure leaves out the bit reader's read-ahead (`SubframeDecoder::get_bytes_read()`), which depends on the input chunking. The decoder streams, so the bytes the candidate consumed are gone and a real frame starting inside them is lost. The header window loses one too: after drops, a buffer holding more bytes than its new candidate's header can't pass the extra bytes on, so it drops them, and a real header among them. A failed candidate also frees the sample buffers its header sized (`free_buffers()`). The search counts every byte consumed (`consumed_`); once the bytes before the current candidate exceed the limit, `find_header()` ends it with `INPUT_INVALID`, or `MEMORY_ALLOCATION` if any candidate couldn't be allocated (`allocation_failed_`). Each candidate may consume at most the largest frame its header describes, its samples stored uncompressed plus subframe headers (`max_frame_bytes()`, tracked in `candidate_bytes_left()`): `find_first_frame()` hands `decode_frame()` no more input than that, and a candidate still unfinished there fails, so data that keeps a Rice unary run going can't hold the search open. `find_header()` stops the moment the bytes it skips pass the limit, and bounds its `memchr()` to one byte past it, so the search fails at the same byte however the input is chunked, and one large input buffer isn't read through to its end. The search functions sit in `FLAC_COLD_SECTION`, out of the hot decoder text. With no STREAMINFO, FRAME_HEADER accepts a frame longer than `max_block_size()`, up to 65535 (`frame_.longer_block`; with CRC checking off, only if its header passes its CRC-8, as for a format change), and the output phase raises `max_block_size()` once it has decoded.

### Subframe Decode Stages (`SubframeDecodeStage`)

```text
SUBFRAME_HEADER ──→ SUBFRAME_CONSTANT
                  │  SUBFRAME_VERBATIM
                  │  SUBFRAME_WARMUP ──→ LPC_PARAMS ──→ RESIDUAL_HEADER
                  │                  └──→ RESIDUAL_HEADER
                  │
                  └──→ RESIDUAL_HEADER ──→ RESIDUAL_PARTITION_PARAM ──→ RESIDUAL_SAMPLES
                                                                     └→ RESIDUAL_ESCAPE_BITS ──→ RESIDUAL_SAMPLES
```

Subframe types:

- **Constant**: Single value repeated for entire block
- **Verbatim**: Raw uncompressed samples
- **Fixed**: Fixed-order linear prediction (orders 0-4)
- **LPC**: Arbitrary-order linear prediction with encoded coefficients

### Sample Buffers

Two buffers hold a frame while it is decoded:

- **The working slice** (`slice_buffer_`): 512 samples of one channel (`SLICE_SAMPLES`) after up to 32 samples of history, as `int32_t`, or `int64_t` for a 33-bit side channel. Every sample passes through it several times, so `FLAC_MALLOC_SLICE` prefers internal RAM and falls back to PSRAM, unless the build is `PSRAM_ONLY` or `INTERNAL_ONLY`
- **The frame buffer** (`frame_buffer_`): the whole frame, packed to `ceil(bps / 8)` bytes a sample and left-justified. It holds the frame until its CRC-16 has passed and all of it is output, so no sample leaves the decoder early and none is kept in the caller's buffer

For each slice of a channel, `decode_residuals()` fills the slice, `restore_slice()` turns residuals into samples and keeps the last ones as the next slice's history, and `store_slice()` packs the slice into the frame buffer. The history is at full precision and from before the wasted bits are shifted back in. A Rice partition may end anywhere in a slice (`ResidualState::partition_left`), and running out of input leaves the slice as it is for the next call. The predictor is prepared once a subframe (`LpcState`).

Mono and stereo frames are packed interleaved, as they are output. With three or more channels, each has a row of its own, 4-byte aligned: FLAC codes one channel after another, so interleaved storage would walk the whole frame once per channel, more than the original ESP32's cache holds.

Joint stereo is decorrelated as its second channel is packed (`decorrelate_packed()`). The result is needed only modulo the packed size, so the first channel is read back without sign extension. Mid-side does need the side channel at its full width, for `side >> 1`; that is always the second channel, still in the slice.

The `int64_t` instances and header parsing are kept out of the per-frame code with `FLAC_COLD_INSTANCE` and `FLAC_COLD_SECTION` (`compiler.h`). Streams with short blocks run all of that code every few hundred samples, and the ESP32's cache has only two lines per set for code, tables and PSRAM together.

## Encoding

`FLACEncoder` has no state machine and never buffers input or allocates. `encode()` consumes exactly one block from the caller's buffer and writes one frame, or consumes nothing (`FLAC_ENCODER_NEED_MORE_DATA`); `finish()` writes the remainder as a shorter final frame. Between calls it carries only the stream's bookkeeping: the frame number (the stream is fixed-blocksize), the sample count, and the frame-size range the finished STREAMINFO reports. The constructor validates and precomputes, and every public call reports its verdict.

### Chunked Unpacking

Every format takes the same path. The input is unpacked `CHUNK_SAMPLES` (256) samples per channel at a time into `chunk_`, a 2 KB buffer inside the object, and every pass works on those chunks. A walk over one signal reads it through `PackedSignal`: `unpack_channel()` reads one channel, and `unpack_mid()`/`unpack_side()` derive mid or side straight from the packed stereo input in one pass (`pcm_packing.cpp`). Stereo Pass A instead unpacks left and right once per chunk (`unpack_stereo()`) and derives mid and side in place. The stereo search's joint walk also unpacks with `unpack_stereo()`, but never forms mid or side: their autocorrelations follow from left's, right's and their windowed sum's. One chunk layout means one instantiation of the per-order code for every format, with no block-sized buffer. 4-byte samples (25-32 bit streams) unpack through functions of their own (`unpack_*32()`), which form mid and side in 64 bits: a call inside the 1-3 byte unpack functions would cost their loops registers. The cost is unpacking the input again for each walk over a subframe: on the ESP32-S3, 16-bit stereo encodes 5-7% slower with fixed predictors and about 1% slower with LPC than a dedicated path that read `int16_t` in place, which cost 38 KB of flash. Chunks of 512 samples would be under 1% faster than 256, for 2 KB more per object. The scan, the cascade and the Rice writer are tuned against Xtensa's register budget; check the disassembly of `scan_range()`, `write_subframe()` and the unpack loops after changing them.

### Two-Pass Algorithm

Fixed-predictor residuals are computed as a running difference cascade: the order-o residual is the o-th difference of the signal, the same values as the fixed-predictor polynomials with one subtraction per order and no multiplies.

- **Pass A (analysis)**: `scan_range()` walks each candidate signal once (mono or each channel; for stereo, left, right, mid and side), summing `|e_o|` for orders 0-4 in one loop. A constant signal shows up as a zero order-1 sum. `estimate_rice_bits()` prices each order at the better of two Rice parameters, and the cheapest wins, capped at VERBATIM's size. For stereo, `choose_stereo_assignment()` picks the cheapest of the four channel assignments, with side coded one bit deeper. The loop accumulates 32-bit partial sums, spilled at intervals proven overflow-free for the depth (`sum_chunk_samples()`); builds defining `MICRO_FLAC_CHECK_SCAN_SUMS` check that proof at run time.
- **Pass A in 64 bits** (streams of 25-32 bits): residuals outgrow the 32-bit cascade (32-bit stereo's side is 33 bits, and its order-4 residuals reach 2^36), and RFC 9639 §9.2.7.3 requires every Rice-coded residual to stay below 2^31 in magnitude, falling back to VERBATIM when no predictor keeps it there. `scan64()` runs the cascade in `int64_t`, summing each order's magnitudes and also ORing them; the OR is below 2^31 exactly when every residual is. Wasted bits shift both right, so the check stays exact after `finish_analysis64()` rescales it, and `finish_analysis()` then chooses among the orders in range only, or marks the signal VERBATIM. These frames take `encode_frame64()`, which shares Pass B. The 64-bit code has no speed target and sits in `FLAC_COLD_SECTION`, apart from the hot functions: emitted among them, it moved them into conflicting instruction-cache sets on the ESP32-S3.
- **Pass B (emission)**: `write_subframe()` writes each chosen signal's subframe in one walk, at Pass A's Rice parameter. There is no exact cost pass. Since `zigzag(r) <= 2|r|`, a subframe's exact size is at most Pass A's estimate plus half a bit per residual (`fixed_subframe_bits_bound()`). When that bound is below VERBATIM's size, FIXED is written and the bound proves the output capacity once for the unchecked `write_rice_block()`. Otherwise the residuals are priced exactly and VERBATIM is written unless FIXED is strictly smaller. Never writing a subframe larger than VERBATIM is what makes `get_max_output_bytes()` a hard bound. Pass B's cascade stays in 32 bits for every depth: it subtracts modulo 2^32, so a residual that fits `int32_t` comes out exact even when lower orders overflow or the signal itself is a 33-bit side unpacked to its low 32 bits. Only the samples written raw (warmup, CONSTANT and VERBATIM) need a 33-bit side's top bit, and read it again from the input.

### LPC Subframes

With `FLACEncoderOptions::lpc`, Pass B also tries linear prediction on each subframe it writes, in streams of up to 24 bits (`MAX_LPC_BITS_PER_SAMPLE`); deeper streams use the fixed predictors only. Pass A is unchanged, so the stereo assignment still comes from the fixed predictors unless the stereo search below is on. An attempt walks the signal three times:

1. **Autocorrelation and design** (`lpc_analysis.cpp`). Each piece is windowed with Tukey(0.5), libFLAC's default, and correlated two lags at a time (one at a time on the wide path, except on Xtensa). `lpc_design()` normalizes the autocorrelation, runs the Schur recursion in fixed point, picks the order by libFLAC's error estimate, steps up to direct-form coefficients and quantizes them. On the narrow path the precision is capped so the residual dot product stays in `int32_t`.
2. **Pricing**. `lpc_residual_sum()` sums the residual magnitudes, which price the candidate with the same `estimate_rice_bits()` as Pass A. A residual of 2^23 or more (2^30 on the wide path) rejects LPC for the subframe.
3. **Emission**, if LPC is estimated smaller than FIXED. The same size bound applies, so the capacity is again proven once per subframe.

Everything is integer arithmetic, so output is identical on every platform and needs no FPU, within about 0.02% of a double-precision design. Only the three walks read the signal; the kernels, pricing and header writer are shared and out of line.

**Stereo search** (`FLACEncoderOptions::lpc_stereo_search`). The assignment cheapest with fixed predictors is often not the one cheapest with LPC. The search designs LPC for all four candidates first and chooses from each one's better estimate, then hands the chosen two designs to Pass B. One walk over left and right (`LpcStereoAutocorrelation`) yields all four autocorrelations, since mid's and side's follow exactly from left's, right's and their windowed sum's: (a + b)(c + d) + (a - b)(c - d) = 2(ac + bd).

**Window search** (`FLACEncoderOptions::lpc_window_subdivisions`, in builds without `MICRO_FLAC_ENCODER_DISABLE_LPC_WINDOW_SEARCH`). A stretch of a block often has its own spectrum, which a predictor fitted to the whole block averages away. Much as libFLAC's `subdivide_tukey` does, `search_lpc_windows()` also windows each half of the block on its own (and each third, at 3), and designs a predictor from each part's autocorrelation and from the whole block's less that part's: 4 more candidates at 2 subdivisions, 10 at 3. (libFLAC does not try the block without a half, which gains a little at 24 bits.) For the subtraction the whole block's taper is as short as the shortest part's: with a longer one the difference weights the block's ends negatively, and compresses less. One extra walk feeds every window (each sample goes to the whole block's sums and to one part's per subdivision); then each candidate is designed and priced exactly as the whole block's is, one at a time, and the cheapest kept. With the stereo search it runs only on the two signals the assignment would code, which is then chosen again: searching all four gave the same sizes for 60% more time. Cheaper ways of ranking the candidates (the residual energy each leaves on the whole block's autocorrelation, or unpartitioned residual sums from one shared walk) lost half or more of the gain, so every candidate is priced. With order 12, the stereo search and partition order 6, 2 subdivisions match reference `flac -8`'s size at 16 bits, and 3 do at 24 (see the main README).

It is off by default under ESP-IDF because a device gains little from it: on an ESP32-S3 it takes 1.7-2.6 times as long. Compiled in but unused, it only moves the LPC code in the instruction cache, which shifts that chip's LPC encodes by up to about 3% either way.

**Wide path** (every subframe of a 17-24 bit stream). The 32-bit kernels cannot carry a 25-bit side channel, and deep, oversampled audio needs a more precise design: its high-order reflection coefficients sit within a hair of 1, where the direct-form coefficients are very sensitive to rounding. The wide path windows to 24 bits with Q31 taper weights, normalizes R[0] near 2^45, carries reflection coefficients in Q40 (64x64-bit products from 32-bit halves, no `__int128`), and computes residuals in 64 bits. On Xtensa, whose registers a 64-bit accumulator exhausts, the per-channel autocorrelation, and the residuals of any predictor whose predictions stay within 2^30 (`LpcPredictor::split`), run as pairs of 32-bit sums with identical results (`FLAC_SPLIT_WIDE_LPC`, `lpc_analysis.cpp`). The wide path's code stays out of the narrow functions' loops (`autocorrelation_update_wide()` is out of line), which would otherwise lose registers to it.

### Rice Partitioning

With `FLACEncoderOptions::max_rice_partition_order`, a subframe's residuals may be split into 2^p partitions, each with its own Rice parameter (RFC 9639 §9.2.7). It is chosen after the predictor, in Pass B (or, for the stereo search's LPC candidates, when the search prices them): one walk sums the residual magnitudes per leaf partition at the highest order allowed, and `choose_partitions()` prices every order from those sums, merging neighbors bottom-up. The size bound holds partition by partition. A subframe that does not split takes the single-partition code, so with partitioning off every other option runs unchanged. Subframes deeper than 25 bits sum their leaves in 64 bits (`add_leaf_residuals64()`), since each residual may reach 2^31 - 1.

### Wasted Bits

With `FLACEncoderOptions::wasted_bits`, a subframe whose samples all end in the same k zero bits is coded k bits shallower (RFC 9639 §9.2.2). Pass A finds k as the trailing zeros of the OR of each candidate's samples. Every residual of the shifted signal is the original's divided by 2^k, so the sums are rescaled rather than rescanned, and Pass B folds the shift into the unpacking. Mid is detected from its own samples: when left and right share k wasted bits, mid may keep only k - 1, because the decoder rebuilds mid's dropped low bit from side's. The unary count in the subframe header is the same for every coding of a signal, so the estimates leave it out and only the capacity checks add it.

### Compile-Time Switches

`MICRO_FLAC_ENCODER_DISABLE_LPC` and `MICRO_FLAC_ENCODER_DISABLE_RICE_PARTITIONS` (Kconfig `MICRO_FLAC_ENCODER_ENABLE_*`, host CMake options of the same names) each compile a feature out, and so does `MICRO_FLAC_ENCODER_DISABLE_LPC_WINDOW_SEARCH`, whose Kconfig option alone is off by default. Options for a missing feature are validated and then ignored. They are PUBLIC definitions because `flac_encoder.h` reads them: it reports them (`FLACEncoder::LPC_AVAILABLE`, `LPC_WINDOW_SEARCH_AVAILABLE`, `RICE_PARTITIONS_AVAILABLE`, `MAX_LPC_BITS_PER_SAMPLE`). No switch changes the class layout.

### PIE Kernels

On an ESP32-S3 (Kconfig `MICRO_FLAC_ENABLE_XTENSA_PIE_ASM`) or ESP32-P4 (`MICRO_FLAC_ENABLE_RISCV_PIE_ASM`), the encoder's loops run in assembly on the PIE vector extension. `xtensa/pie_kernels_xtensa.h` and `riscv/pie_kernels.h` declare the kernels, with the same contracts, and the latter lists what one may use on the P4. The two share the C++ that calls them, which sits beside the loops they replace, behind `#if (FLAC_PIE_ENABLED == 1)`. Every kernel computes exactly what its C++ loop does, so the output is unchanged.

| Kernel | Replaces |
| ------ | -------- |
| `micro_flac_pie_scan` | Pass A's magnitude sums for fixed orders 0-4 (`scan_range()`), four samples a vector |
| `micro_flac_pie_cascade` | Pass B's fixed-predictor differences |
| `micro_flac_pie_mid_side` | Deriving mid/side from left/right |
| `micro_flac_pie_write_rice`, `_rice_codes`, `_write_codes` | `write_rice_block()` (not on a P4 before revision 3.0) |
| `micro_flac_pie_window`, `_narrow`, `_correlate` | The narrow path's windowed autocorrelation, on 16-bit copies |
| `micro_flac_pie_lpc_residual_sum`, `_lpc_residuals` | LPC residual pricing and emission for samples of up to 16 bits |
| `micro_flac_pie_unpack_16bit_channel`, `_24bit_channel` | `unpack_channel()` (P4 only) |

What shapes the C++ around them:

- **Vector-aligned chunks**: `encode_frame()` starts its chunks at `chunk_`'s first 16-byte boundary and makes them a vector shorter (252 samples), so the kernels load and store whole aligned vectors. Samples before a boundary or after the last whole vector go through the C++ loops, which carry the same state.
- **16-bit multipliers only**: PIE multiplies 16x16 bits. The LPC kernels therefore cover samples of up to 16 bits (not a 17-bit side channel, and not the wide path), accumulate in the wide QACC lanes, and report when a residual left 16 bits so the caller redoes that piece in C++.
- **31-bit lanes on the S3**: its adds saturate signed, so a lane of the scan's sums holds a bit less (`FLAC_PIE_LANE_BITS`).
- **What the S3's extension lacks**: a vector magnitude (`max(e, 0 - e)` instead), wrapping adds, sign extension (zipping with a sign mask) and a widening multiply (the window's product goes through QACC).
- **Rice codes in two steps**: for k from 1 to `FLAC_PIE_RICE_K_MAX` on a vector boundary, one kernel computes a batch of codes and lengths four at a time and a second only places them, storing 32 bits at a time. Mid-word, the writer reads back the bytes it already wrote to the current aligned word, so up to three bytes before the write position must be the caller's output. Codes longer than a word go back to `write_rice()`.
- **Small batches**: the scan's and the Rice writer's scratch buffers are on the stack, so each takes a batch (`FLAC_PIE_SCAN_VECTORS`, `FLAC_PIE_RICE_BATCH`) sized for the stack an encode may use rather than for the last few percent of speed.
- **Early P4 chips**: before revision 3.0 the vector instructions have other encodings, the hardware loop can drop iterations, and shifts round by a mode in the CFG register, which ESP-IDF does not save per task. The same source covers both: `pie_loop` (`riscv/pie_macros.inc`) becomes a counted branch, and shifts only drop bits already cleared, so the mode cannot matter. That costs the LPC residual kernels 4 to 8 instructions per eight samples. Turning interrupts off around them instead was no faster and kept them off for up to 50 us; suspending the scheduler made LPC encodes up to 15% slower.

`examples/test_pie_asm` checks each kernel against a C++ reference on the chip and compares whole encodes with the kernels switched off and on, while a second task that uses PIE preempts it. Its "off" still runs this C++, with every kernel call skipped; that the result also matches a build without the kernels is what `encode_benchmark`'s output hashes show.

### AVX2 Kernels

On x86-64 (GCC or Clang), the scan, the LPC loops and the unpacking of 2- and 3-byte mono and stereo samples have AVX2 kernels in `src/x86/`, declared in `x86/avx2_kernels.h` and laid out as the PIE kernels are: a kernel takes a count of whole vectors, and the C++ beside the scalar loop it replaces (behind `#if (FLAC_AVX2 == 1)`) calls it and runs the scalar loop over what is left. Each kernel is compiled for AVX2 on its own (`FLAC_AVX2_TARGET`), so the build's `-march` does not matter, and is called only where `avx2_enabled()` finds the instructions at run time. `MICRO_FLAC_DISABLE_X86_AVX2` (host CMake `-DMICRO_FLAC_ENABLE_X86_AVX2=OFF`) compiles them out.

Every kernel computes exactly what its scalar loop does, so the output is unchanged:

- **Scan** (`avx2_scan()`): eight samples' differences come from five loads of the chunk, one sample apart, rather than from the running `prev` state. `scan_chunk_avx2()` therefore starts it at chunk index 4, rebuilds `prev` from the last four samples it took, and bounds each call so its 32-bit sums cannot overflow, as the scalar partial sums are bounded.
- **Window tapers** (`avx2_taper()`, `avx2_taper_wide()`): the weights come from the same table and polynomial as the scalar window's, which is why those live in `lpc_window.h`. The table lookup is one gather that reads an entry and the next, 16 bits each; the wide path's Q31 sine polynomial runs in 64-bit lanes, each product a signed 32x32 multiply of the lanes' low halves.
- **Autocorrelation**: narrow windowed samples fit 16 bits, so a piece is packed to 16 bits and each lag takes sixteen products per multiply-add (`avx2_correlate_narrow()`); a pair of them reaches almost 2^31, so each result is widened before it is added. The wide path and the stereo pair's windowed sum multiply 32x32 into 64-bit lanes (`avx2_correlate_wide()`).
- **Residuals** (`avx2_lpc_residual_sum()`, `avx2_lpc_residuals()` and their wide forms): eight predictions at a time on the narrow path, with a 16-bit multiply-add per coefficient where the samples fit 16 bits (`LpcPredictor::samples16`) and a 32-bit multiply for a 17-bit side channel; four at a time in 64 bits on the wide path, whose arithmetic 64-bit shift AVX2 lacks and a biased logical shift replaces. In place, the kernel takes the whole vectors at the top, last first, before the scalar loop takes the samples below them: a residual reads only samples below it.
- **Unpacking** (`avx2_unpack_stereo()`, `avx2_unpack_channel()`, `avx2_unpack_mid_side()`): eight frames of 2- or 3-byte mono or stereo samples. A 2-byte stereo frame is one 32-bit lane, so shifts alone separate its samples; 3-byte samples are shuffled to the top of theirs.

`tests/encoder/test_vector_kernels` encodes the same input with the kernels off and on (`MICRO_FLAC_AVX2_TEST_SWITCH`, which only that build defines) and requires identical bytes, and that both reject the same out-of-range predictors, which no whole encode reaches.

### Bit Writer Design

`bit_writer.h` mirrors `bit_reader.h`: stack-local state (`BitWriterLocal`) the compiler can keep in registers, and header-only `FLAC_ALWAYS_INLINE` functions on it. `write_rice()` writes a whole code with one OR and shift when it fits the accumulator, and `write_zeros()` stores long unary runs as whole zero bytes. Residuals go through `write_rice_block()`, which skips the per-code bounds checks once the caller has proven the capacity, keeps the writer state in locals, and splits a code that does not fit over two accumulators. On x86-64 and arm64 it merges several codes before they reach the accumulator and stores whole words. Its output is identical to a `write_rice()` loop, which `test_bit_writer` checks.

CRC is not computed inside the writer. `write_frame_header()` runs `calculate_crc8()` over the header bytes it writes directly, and `close_frame()` runs `update_crc16()` once over the finished frame.

## Optimizations

### Bitstream Reading

The bit-stream primitives live in `bit_reader.h` as header-only `FLAC_ALWAYS_INLINE` functions operating on a `BitReaderLocal` stack struct. Hoisting bit-reader state into a local struct lets the compiler keep it in registers across hot loops, avoiding aliasing-induced spills through the decoder's member fields.

The decoder uses a platform-sized bit buffer: 64-bit on host/64-bit platforms (refilled 8 bytes at a time) and 32-bit on ESP32/32-bit platforms (refilled 4 bytes at a time). This avoids unnecessary 64-bit arithmetic on embedded targets while reducing refill frequency on desktop. The encoder's bit writer uses the same width. Hosts test the 32-bit one when `MICRO_FLAC_FORCE_32BIT_BUFFER` is defined globally, as CI's `embedded-paths` job does.

On Xtensa, `decode_rice_samples()` hands most of a partition to `decode_rice_window()`, which reads codes from a 32-bit window over two loaded words instead (`FLAC_RICE_WINDOW`). `SSL`/`SRC` extracts the window at any bit position in two instructions, so it always holds 32 unread bits: a code of up to 31 bits takes one leading-zero count and one field extraction, with no fields split across a refill, and one check afterwards for whether to load the next word. The bit buffer's reader (`read_rice_sint_local()`) takes the longer codes, those near either end of the input buffer, and partitions with a parameter above 28, where too many codes are longer. The windowed loop has not been measured on RISC-V.

### CRC-16

`update_crc16()` folds long runs a 32-bit word at a time (`crc16_fold()`) instead of looking up every byte. Squaring a polynomial over GF(2) doubles its exponents, so the generator P = x^16 + x^15 + x^2 + 1 raised to the power 32 is x^512 + x^480 + x^64 + 1, still a multiple of P. Subtracting multiples of it cancels each word by XORing it into the words 1, 14 and 16 further on: three XORs a word, whatever the byte order. The last whole block of 16 words goes through the byte-wise table, as do the bytes around the blocks and runs too short to gain.

### Leading-Zero Counts Without Zbb

RISC-V chips without the Zbb extension have no count-leading-zeros instruction, and GCC turns `__builtin_clz` into a call to libgcc's `__clzsi2`. ESP-IDF 5.x enables Zbb for no target; 6.x enables it for the ESP32-P4 from revision 3.0, the H4 and the S31, so the C2/C3/C5/C6/C61/H2/H21 and earlier P4s stay without it. `compiler.h` defines `FLAC_SOFT_CLZ` for these builds (`__riscv` without `__riscv_zbb`), and the code counts zeros without the call:

- **Rice decoding** (`rice_unary_clz()` in `bit_reader.h`) looks up the bit buffer's top byte in `LEADING_ZEROS_8`, a 256-byte table in internal RAM (`FLAC_DRAM_DATA`), so other tasks can't evict it from the flash cache. On the benchmark clips 99.97% of unary runs are shorter than 8 bits, so the common case is `srli`/`beqz`/`add`/`lbu` and returns at once; longer runs skip zero bytes first. `rice_clz_table()` passes the table address through an empty `asm`, so GCC keeps it in one register across the partition loop; otherwise it rebuilds the address's low half every sample. On an ESP32-P4 (rev < 3.0), this cuts full-frame decode time by 16% at 16 bits and 6.5% at 24 bits; the early return alone is worth about 1%.
- **The encoder** calls `clz32()`, `clz64()` and `ctz32()`: the Rice parameter estimates, LPC quantization and order selection (`floor_log2()`), and wasted bits (`ctz32()`). With `FLAC_SOFT_CLZ`, `clz32()` is a branchless binary search (`sltu`/`sll`/`add`), `clz64()` branches on the high word, and `ctz32()` takes `clz32()` of the lowest set bit.

Xtensa (`NSAU`), Zbb, x86 and ARM keep the builtins, and new code counts leading zeros through these helpers, never `__builtin_clz`. Every argument must be nonzero, as for the builtins; asserts check it on hosts and compile out on ESP-IDF, which builds the library with `NDEBUG`. Define `FLAC_SOFT_CLZ=1` globally to run the soft paths in a host build; CI's `embedded-paths` job does, and `test_bit_writer` covers `rice_unary_clz()` at both bit buffer widths.

### Fixed-Predictor Restoration

`restore_fixed()` runs the encoder's difference cascade backwards instead of applying the predictor's coefficients: order 1 adds each residual to the sample before, and each order above adds one more running sum ahead of that. With only additions, it is exact modulo 2^32, or 2^64 for the 33-bit side channel, so it needs no overflow analysis.

### LPC Restoration

`restore_lpc()` restores one slice of a subframe, with a specialized implementation chosen by overflow analysis, sample type and platform:

1. **Overflow Detection** (`lpc_has_small_sums()`, once a subframe):
   - Analyzes sample depth, LPC coefficients, order, and quantization shift
   - Calculates maximum possible values before and after shift
   - Determines if 32-bit arithmetic will overflow

2. **32-bit and 64-bit C Loops** (`restore_lpc_c<uint32_t>()`, `restore_lpc_c<int64_t>()`):
   - Every platform without the Xtensa assembly; the 64-bit loop takes subframes whose predictions may overflow 32 bits (mostly 24-bit audio)
   - Fully unroll orders 1-12 with `FLAC_UNROLL` (GCC doesn't at -O2), keeping the sample window and most coefficients in registers: on the ESP32-P4 (rev < 3.0), 29% less 16-bit and 19.5% less 24-bit decode time; unrolling the 64-bit loop costs about 2 KB of flash

3. **MAC16 Path** (`restore_lpc_mac16()`, ESP32 and ESP32-S3, every `int32_t` subframe):
   - The MAC16 unit multiplies, accumulates and loads the next sample in one instruction, but its operands are 16 bits wide, and a sample often isn't: a 16-bit stream's side channel has 17. Which loop runs therefore depends on the samples themselves, not only on the stream's bit depth
   - The **narrow loop** treats samples as 16 bits. It starts only if the order is at most 12, the prediction fits in 32 bits and the whole starting window fits in 16, and it checks every sample it restores. The first that doesn't fit is stored, still exact, and ends the loop for the slice; the next slice tries it again
   - The **split loop** takes over from there, and takes every other slice from the start. It holds each sample as `x ^ 0x8000`, whose two halves are signed 16-bit numbers for every 32-bit `x`, and sums each half on its own. The flip shifts every prediction by the same constant, which the loop adds back, so it is exact without checking any sample
   - The residual is added after the shift, never through a 16-bit multiply
   - FreeRTOS saves the MAC16 registers when it switches tasks. An interrupt handler above level 3 that uses MAC16 must save them itself, or it corrupts the frame being decoded
   - The loops exist for a few tap counts; leading zero coefficients pad an order up to the next one

4. **33-bit Side Channel** (`restore_lpc()` with `int64_t*` buffer):
   - Used for the side channel of 32-bit joint stereo, whose samples can need 33 bits
   - C loop with 64-bit accumulation (`restore_lpc_wide()`)
   - On the ESP32 and ESP32-S3, `restore_lpc_mac16_side()` first packs the slice to 32 bits and runs the **side loop**, the split loop with a check on each sample. It takes orders up to 12 whose coefficients' absolute values add up to less than 2^(14 + shift), which the check relies on. At the first sample that needs the 33rd bit, the C loop takes over for the rest of the slice

The MAC16 loops are scheduled for the ESP32-S3, where they do not stall; the latencies are in `lpc_mac16_xtensa.S`. On the ESP32 they stall for 1 to 5 cycles a sample in the narrow loop and 2 to 16 in the split loop, and the `MEMW` after each store (`STORE_BARRIER`), in builds that need it, adds 5 cycles a sample.

### Output

Once a frame's CRC-16 has passed, `output_block()` copies the frame buffer to the user's:

| | `uint8_t*` output | `int32_t*` output |
| --- | --- | --- |
| Mono, stereo | `memcpy()` | `widen_samples()` |
| 3 or more channels | `interleave_rows()` | `widen_rows()` |

An output buffer smaller than the frame gets as many whole interleaved frames as fit. The rest stays in `frame_buffer_` as pending output (`pending_output_offset_`, `pending_output_frames_`), and `decode_impl()` drains it at the top of each later call, before reading input or pulling an Ogg packet, so the frame is never decoded twice and `FLAC_DECODER_END_OF_STREAM` never comes while samples are pending.

The loops in `pcm_packing.cpp` and `decorrelation.cpp` that packed samples pass through:

- **16 and 32 bits**: native stores, unrolled with their loads first
- **24 bits**: whole words where the layout allows, four samples to three words in a row and two frames to three words in stereo; a 2-byte and a 1-byte store otherwise
- **Other depths**: the same number of bytes, shifted to the top; zero-padded at the LSBs
- **Three or more channels**: one channel at a time in slices of 256 frames, because a pass over a whole large block would evict the output from the cache before the next channel's. An output buffer that isn't aligned for native stores is written in bytes

Native output is little-endian on every host. So is the frame buffer, and the `int16_t`, `int32_t` and `uint32_t` paths, which access native words, are taken only on little-endian targets (`FLAC_LITTLE_ENDIAN`, compiler.h); big-endian targets write bytes. The encoder's unpacking does the same in reverse: its 16-bit loads, aligned 24-bit word reads and aligned 32-bit loads are little-endian only, and big-endian targets read bytes.

`int32_t*` output is left-justified to 32 bits, as native `int32_t` values in the host's byte order.

## References

- [FLAC Format Specification](https://xiph.org/flac/format.html)
- [Nayuki's Simple FLAC Implementation](https://www.nayuki.io/res/simple-flac-implementation/)
- [Mike Hansen's C++ FLAC decoder port](https://github.com/synesthesiam/flac-decoder)
- [Xtensa ISA Reference](https://www.cadence.com/content/dam/cadence-www/global/en_US/documents/tools/ip/tensilica-ip/isa-summary.pdf)
