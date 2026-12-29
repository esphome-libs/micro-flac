# microFLAC - Claude Development Guide

FLAC audio decoder and encoder library optimized for ESP32 embedded devices. The decoder supports both native FLAC and Ogg FLAC containers with automatic format detection; the encoder produces native FLAC from 4-32 bit PCM in 1-8 channels.

See `README.md` for full API docs, configuration options, and performance details.
See `src/README.md` for internal architecture, decoder/encoder pipelines, and LPC optimization details.

## Build Commands

### Host Build (Linux/macOS)

```bash
cd host_examples/flac_to_wav
cmake -B build && cmake --build build
./build/flac_to_wav input.flac output.wav       # native FLAC
./build/flac_to_wav input.oga output.wav        # Ogg FLAC

# With sanitizers (recommended for development)
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
```

```bash
cd host_examples/wav_to_flac
cmake -B build && cmake --build build
./build/wav_to_flac input.wav output.flac

# With sanitizers (recommended for development)
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
```

### ESP32 Build (ESP-IDF)

The ESP32 apps in `examples/` build with `idf.py` (CI: ESP-IDF v5.5 and v6.1), one build directory per target with its `sdkconfig` inside. ESP-IDF names a component after its directory, so the checkout must be named `micro-flac`.

```bash
cd examples/decode_benchmark                # or encode_benchmark, test_lpc_asm, test_pie_asm (ESP32-S3, ESP32-P4)
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build   # Configure + build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor                                  # Flash and monitor

# decode_benchmark's 24-bit clip (ESP32-S3/P4 only: needs the 16 MB partition table)
idf.py -B build/esp32s3_24bit -DSDKCONFIG=build/esp32s3_24bit/sdkconfig -DBENCHMARK_INCLUDE_24BIT=ON set-target esp32s3 build

# microFLAC's warning set (as CI builds): opt-in, since ESP-IDF's bare -Werror would make it fatal for consumers
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig -DMICRO_FLAC_STRICT_WARNINGS=ON set-target esp32s3 build

# The library's flash and static RAM in a built firmware (CI adds it, and the change from main, to each benchmark job's summary)
python ../../script/library_size.py build/esp32s3/decode_benchmark.map

# ESP32-P4 chips before revision 3.0 (such as the early eval boards) need their own image; see the benchmark READMEs
idf.py -B build/esp32p4_rev1 -DSDKCONFIG=build/esp32p4_rev1/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4_rev1" set-target esp32p4 build
```

### Run Tests

```bash
cd host_examples/flac_to_wav
cmake -B build && cmake --build build
python3 test_flac_decoder.py                            # Run normal decode tests
python3 test_flac_decoder.py --mode all                 # Run all tests (slow: includes byte-by-byte streaming)
python3 test_flac_decoder.py --format flac              # Native FLAC only
python3 test_flac_decoder.py --format ogg               # Ogg FLAC only
python3 test_flac_decoder.py --mode streaming            # Streaming tests only
python3 test_flac_decoder.py --chunk-sizes 1,64,4096     # Custom chunk sizes
python3 test_flac_decoder.py --jobs 1                    # One file at a time (default: one per CPU)
python3 test_flac_decoder.py --mode partial              # Output buffers smaller than a block (1,7,100,max-1 frames)
```

```bash
cd tests/encoder
cmake -B build && cmake --build build
./build/test_bit_writer                                 # Bit writer unit test (assert-based)
./build/test_crc                                        # CRC-16 unit test
./build/test_version                                    # version.h vs the CMake project version
./build/test_encoder_config                             # Encoder config/argument validation unit test
./build/test_vector_kernels                             # Encodes with the x86-64 AVX2 kernels off vs on
```

```bash
cd host_examples/wav_to_flac
cmake -B build && cmake --build build
python3 test_flac_encoder.py                            # Encoder round-trip/reference test suite
python3 test_flac_encoder.py --block-sizes 16,192,4096   # Custom block sizes
python3 test_flac_encoder.py --skip-real-audio           # Synthetic sources only, no test corpus decode
python3 test_flac_encoder.py --skip-depth-channel        # Skip the 4-8/24/25-32-bit and 3-8 channel matrix
python3 test_flac_encoder.py --skip-lpc --skip-partitions  # Skip the LPC and Rice partitioning passes
python3 test_flac_encoder.py --jobs 1                    # One case at a time (default: one per CPU)
```

## Key Architecture Decisions

1. **Namespace**: All code in `micro_flac` namespace
2. **Unified decode() API**: Single `decode()` method handles container detection, header parsing, and frame decoding via an internal state machine
3. **Container auto-detection**: Detects native FLAC ("fLaC") vs Ogg FLAC ("OggS") from the first 4 bytes; anything else is a native stream with no STREAMINFO, decoded from its first frame (`set_sync_search_limit()` bounds the bytes skipped before it)
4. **Streaming design**: All parsing supports incremental byte-by-byte processing
5. **Modular CMake**: Separate files for sources (`cmake/sources.cmake`), ESP-IDF config (`cmake/esp-idf.cmake`), and host config (`cmake/host.cmake`)
6. **Platform-aware**: Automatic Xtensa assembly selection on ESP32/ESP32-S3; software leading-zero counts on RISC-V without Zbb (`FLAC_SOFT_CLZ`)
7. **C++14 standard**: Modern C++ with minimal STL usage (`std::vector` for optional metadata storage, `std::unique_ptr` for owned resources)
8. **FLACEncoder never buffers input or allocates**: configured from a `PcmFormat` and `FLACEncoderOptions` by the constructor or `reset(format, options)` (both go through `configure()`, which clears every derived field first so a rejected config leaves fresh-encoder state); neither fails, and the next call reports config errors. `encode()` consumes exactly one block and writes one frame, or consumes nothing. Pass A picks each subframe's fixed predictor and the stereo assignment (with `lpc_stereo_search`, the search then designs LPC for all four candidates and picks the assignment from each one's better FIXED/LPC estimate); Pass B writes subframes, trying LPC (unless the search already designed it) and Rice partitioning there, and writes nothing larger than VERBATIM. Every format takes one path: the input is unpacked 256 samples per channel at a time into the object's 2 KB `chunk_`. Single-signal walks read through `PackedSignal`, deriving mid/side straight from the packed input (`unpack_mid()`/`unpack_side()`); stereo Pass A unpacks left/right (`unpack_stereo()`) and derives mid/side in place, and the search's joint walk gets mid's/side's autocorrelations from left's, right's and their windowed sum's. See `src/README.md`
9. **Files are named for the FLAC concept they handle**: a concept both directions touch keeps both in one file pair (`frame_header` parses and writes, `pcm_packing` packs and unpacks); `flac_format.h` holds every RFC 9639 constant (except the CRC tables in `crc.cpp` and the few the public headers expose). Class files hold their own pipelines

## Common Tasks

### Adding a source file

1. Add `.cpp` or `.S` file to `src/`
2. Update `cmake/sources.cmake` (add to `FLAC_SOURCES` or `FLAC_XTENSA_SOURCES`)
3. Rebuild

### Adding a Kconfig option

1. Add option to `Kconfig`
2. Map to compile definition in `cmake/esp-idf.cmake`
3. Use in code with `#ifdef MICRO_FLAC_NEW_FEATURE`

### Testing changes

1. **Host tests first** (faster iteration):

   ```bash
   cd host_examples/flac_to_wav
   cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
   python3 test_flac_decoder.py                    # Normal decode tests (fast)
   python3 test_flac_decoder.py --mode all          # All tests including streaming (slow)
   ```

2. **ESP32 performance test**:

   ```bash
   cd examples/decode_benchmark
   idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
   idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
   ```

3. **Encoder host tests**:

   ```bash
   cd host_examples/wav_to_flac
   cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
   python3 test_flac_encoder.py     # Round-trip/reference test suite

   cd ../../tests/encoder           # Unit tests (sanitizers on by default)
   cmake -B build && cmake --build build
   ./build/test_bit_writer          # Bit writer unit test
   ./build/test_crc                 # CRC-16 unit test
   ./build/test_encoder_config      # Encoder config/argument validation unit test
   ./build/test_vector_kernels      # Encodes with the x86-64 AVX2 kernels off vs on

   # The encoder's compile-time switches: test_encoder_config adapts to each
   # (options for a feature compiled out must be ignored)
   cmake -DMICRO_FLAC_ENCODER_ENABLE_LPC=OFF -DMICRO_FLAC_ENCODER_ENABLE_RICE_PARTITIONS=OFF -B build-min
   cmake --build build-min && ./build-min/test_encoder_config
   ```

4. **ESP32 encoder benchmark**:

   ```bash
   cd examples/encode_benchmark
   idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
   idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
   ```

### Debugging decode issues

1. Verify CRC checking is enabled (enabled by default): `decoder.is_crc_check_enabled()`
2. Check result codes: negative = error, see `flac_decoder.h` for full enum
3. Use host build with sanitizers to catch memory issues
4. Compare output to ffmpeg: `ffmpeg -i input.flac -f s16le output.raw`

### Debugging encode issues

1. Check result codes: negative = error, see `flac_encoder.h` for full enum
2. Use host build with sanitizers to catch memory issues
3. Round-trip through the decoder (`flac_to_wav`) or `ffmpeg`/`flac -t` to confirm the output is valid FLAC
4. Verify the output buffer is at least `encoder.get_max_output_bytes()`

## Things to Watch Out For

- **Metadata before decode**: Call `set_max_metadata_size()` BEFORE first `decode()` call
- **Buffer allocation**: Allocate output buffer after receiving `FLAC_DECODER_HEADER_READY`, using stream info to compute size
- **bytes_consumed tracking**: Always advance your input pointer by `bytes_consumed` after each `decode()` call
- **Error codes**: Negative return values are errors, positive are informational (SUCCESS=0, HEADER_READY=1, END_OF_STREAM=2, NEED_MORE_DATA=3). Exception: `FLAC_DECODER_STREAM_INFO_CHANGED` (-22) is recoverable: with `set_format_change_enabled(true)` (off by default, a change returns `FRAME_MISMATCH`; `flac_to_wav` opts in), the format changed mid-stream, `get_stream_info()` has the new one, and the whole frame is pending output (`get_pending_samples()`): the next `decode()` calls output it without consuming input
- **Mid-stream format changes**: `tests/regression/test_format_change` pins the `STREAM_INFO_CHANGED` contract (byte positions, pending frame with whole-block and 1/5-frame buffers, too-small buffer, CRC failure, first-frame correction) and the default's `FRAME_MISMATCH` (at the header's end, before allocating: built with `-fno-access-control` to read the sample buffer's capacity; latched in Ogg); `test_flac_decoder.py` checks the uncommon 01-04 files per segment against ffmpeg's decode of each piece, since ffmpeg resamples the whole file to its first format
- **Streams with no STREAMINFO**: `tests/regression/test_headerless` pins the contract (HEADER_READY at the first frame's end with it pending, the exact search limit at every chunk size, candidates capped at their uncompressed size, false frames and ADTS data rejected by the forced CRC-16, code-0 fields invalid, max block size raised only by a frame that decodes and never past 65535); it shares `synthetic_stream.h` with `test_format_change`. `test_flac_decoder.py` passes `--sync-search-limit` on every native decode and checks uncommon 10/11 also behave without it. Resuming without the bit reader's read-ahead (`SubframeDecoder::get_bytes_read()`) keeps it independent of input chunking: replay a failing candidate at chunk sizes 1-64 after touching it
- **Decoder sample buffers**: a channel is restored in a 512-sample slice at full precision, then packed into the frame buffer (`src/README.md`, Sample Buffers). `store_slice()` decorrelates against the packed first channel, so only the second one may need more bits than are packed. Request neither buffer with `MALLOC_CAP_32BIT`: it can return IRAM on the ESP32, where byte and halfword accesses fault. `tests/regression/test_random_streams` checks random streams of every subframe type, depth and channel count against known samples, at random input chunk and output buffer sizes; run it after touching the slices, `lpc.cpp`, `pcm_packing.cpp` or `decorrelation.cpp`
- **Speed on the ESP32 depends on code placement**: its 32 KB, 2-way cache holds code, tables and PSRAM data. Streams with short blocks swing by tens of percent, so compare the mean of several placements
- **32-bit output mode**: Use the `int32_t*` overload of `decode()` for 32-bit left-justified output
- **Xtensa assembly**: The decoder's LPC assembly is only available on ESP32/ESP32-S3 (LX6/LX7), not RISC-V chips
- **C LPC loops on GCC**: GCC at -O2 doesn't unroll the per-order restoration loops in `lpc.cpp` (Clang does), so they carry `FLAC_UNROLL`. They are the LPC path of every C build: RISC-V chips, hosts, and Xtensa with its assembly turned off. After touching them, check the RISC-V disassembly: no inner loop, and stack reloads only at orders 10-12
- **LPC assembly**: after changing `lpc_mac16_xtensa.S` or the MAC16 code in `lpc.cpp`, run `examples/test_lpc_asm` on a board: it is the only correctness check, and host tests never reach this code. The loops are scheduled for the ESP32-S3; the ESP32 (LX6) has a longer load-use latency
- **MAC16 operands are 16 bits, samples are not**: a 16-bit stream's side channel has 17 bits, a 32-bit stream's 33. Never pick `restore_lpc_mac16_narrow_asm()` from the bit depth alone, and never drop the check on each restored sample there or in `restore_lpc_mac16_side_asm()`: either corrupts only loud, wide passages, which most test files don't have. The split loop needs no check
- **Stores in Xtensa assembly**: put `STORE_BARRIER` on the line after each one; `lpc_xtensa.h` says why. `script/check-store-barriers.sh` (a pre-commit hook) finds the ones without
- **RISC-V without Zbb (`FLAC_SOFT_CLZ`)**: the C2/C3/C5/C6/C61/H2/H21, P4s before rev 3.0, and every RISC-V target on ESP-IDF 5.x have no clz instruction, so `__builtin_clz` becomes a libgcc call. Count leading zeros with `rice_unary_clz()` (decoder Rice loop, byte table) or `clz32()`/`clz64()`/`ctz32()` (`compiler.h`), never the builtins, and only of nonzero values (asserted on hosts; ESP-IDF builds the library with `NDEBUG`). Take the table with `rice_clz_table()` once before a partition loop, or GCC rebuilds its address every sample. Run the soft paths on the host with `-DCMAKE_CXX_FLAGS=-DFLAC_SOFT_CLZ=1` (CI's `embedded-paths` job; `CLANG_TIDY_EXTRA_ARGS=-DFLAC_SOFT_CLZ=1 ./script/clang-tidy.sh` lints them)
- **Embedded-only C++ paths**: plain host tests never build the 32-bit bit buffer, so they run the bit writer that devices use (`write_rice_block_scalar()`) only with a 64-bit accumulator. Nor do they build Xtensa's windowed Rice loop into the decoder (`FLAC_RICE_WINDOW`), or its 32-bit sums into the encoder's 17-24 bit LPC (`FLAC_SPLIT_WIDE_LPC`). After touching `bit_writer.h`, `bit_reader.h` or `lpc_analysis.cpp`, also run the host suites with `-DCMAKE_CXX_FLAGS="-DMICRO_FLAC_FORCE_32BIT_BUFFER -DFLAC_RICE_WINDOW=1 -DFLAC_SPLIT_WIDE_LPC=1"` (CI's `embedded-paths` job does). On a device, `examples/test_lpc_asm` runs the window's regression test with its Xtensa instructions. `-fsched-pressure` and `-fno-schedule-insns` cut the split residual loops' spills but measured slower on the S3: time a scheduling change, don't count instructions
- **No seeking support**: Decoder is designed for streaming, not random access
- **Encoder output buffer**: `encoder.get_max_output_bytes()` is constant until `reset(format, options)` reconfigures the encoder and fits the header and every frame; the check happens up front and the call fails cleanly with `FLAC_ENCODER_ERROR_OUTPUT_BUFFER_TOO_SMALL` if the buffer is too small
- **Encoder input**: packed bytes per `PcmFormat` (interleaved, little-endian, signed, `ceil(bps/8)` bytes per sample, odd depths left-justified), exactly the decoder's `uint8_t*` output. 2-byte samples must be 2-byte aligned. Advance the input by `bytes_consumed`
- **Encoder tests reach private members**: `test_encoder_config` is built with `-fno-access-control`; keep test-only hooks out of `flac_encoder.h` and set private fields from the test instead
- **Encoder compile-time switches**: `MICRO_FLAC_ENCODER_DISABLE_LPC`, `MICRO_FLAC_ENCODER_DISABLE_LPC_WINDOW_SEARCH` and `MICRO_FLAC_ENCODER_DISABLE_RICE_PARTITIONS` (Kconfig `MICRO_FLAC_ENCODER_ENABLE_LPC`/`_LPC_WINDOW_SEARCH`/`_RICE_PARTITIONS`, host CMake options of the same names; only the window search's Kconfig option is off by default) are PUBLIC definitions because `flac_encoder.h` reads them. Build all combinations (with `-DENABLE_WERROR=ON`) after touching guarded code; unused-function/constant warnings show up only in the reduced builds. A build without partitioning must run every other option's code unchanged: LPC keeps its single-partition walks, and only a subframe that actually splits takes the partitioned ones
- **Encoder LPC output must stay platform-independent**: the LPC analysis is all-integer (no `float`/`double`, no `__int128`), so host and ESP32 encode identical bytes; float32 also compressed 0.6-1% worse. The wide path needs its extra precision (Q31 window weights, R[0] near 2^45, Q40 reflection coefficients), or high orders on oversampled 24-bit audio come out several percent larger
- **Keep the wide LPC path out of the narrow functions**: wide (17-24 bit) code inlined into a function the 16-bit path runs costs its loops registers. `autocorrelation_update_wide()` stays out of line because inlined it spilled in the narrow correlation loop (2-4% on 16-bit LPC). After touching `lpc_analysis.cpp`, diff the narrow loops' Xtensa disassembly before and after
- **Stereo search's stack and the plain LPC path**: `price_lpc()` stays inlined into `design_lpc()`; out of line, its sums stack on top of walk 1's frame (+720 B on every ESP32 LPC encode). The search's walk 1 (`design_stereo()`) stays out of line for the same reason. Check `-fstack-usage` and the Xtensa disassembly of `lpc_autocorrelation_update()`/`design_lpc()` after touching either
- **Wasted bits stay outside the size estimates**: a subframe's unary wasted-bits count is the same for every coding of its signal, so every estimate and bound omits it and only the capacity checks (`capacity_for(bw, bound + signal.wasted_bits())`) add it. Pass A's analysis is rescaled from the unshifted scan (`finish_wasted_analysis()`), never rescanned
- **Encoder hot path**: the scan, cascade, unpack and Rice loops are tuned against Xtensa's 14 usable registers. After touching `scan_range()`, `write_subframe()`, the cascade primitives, `PackedSignal::unpack()` or the unpack loops in `pcm_packing.cpp`, diff the Xtensa disassembly of those functions before and after: a hot loop must not gain stack references or instructions. Frame setup (`start_frame()`, `finish_frame()`, `close_frame()`) and `write_subframe()` stay out of line. Xtensa's `l32i` reaches only 1020 bytes past its base: a stack frame that grows beyond that, or an object field placed after the 2 KB `chunk_` (hence its place in `FLACEncoder`'s member order), costs an extra instruction per access
- **Encoder 25-32 bit streams**: Pass A runs in 64 bits in `encode_frame64()` (`scan64()`), which also keeps only fixed orders whose residuals stay below 2^31 (RFC 9639 §9.2.7.3), else VERBATIM; Pass B is shared and stays 32-bit (a wrapping cascade). No LPC above 24 bits. Round trips cannot catch a residual-limit breach (decoders wrap), so `test_flac_encoder.py` recomputes residuals for sources deeper than 24 bits
- **Keep rarely-run code out of the hot text**: code the 16/24-bit path never runs goes in `FLAC_COLD_SECTION` (compiler.h). Emitted among the hot functions, the 64-bit Pass A cost 16/24-bit encodes 0.2-0.6% on the ESP32-S3 with identical hot loops (instruction-cache placement). In the decoder, the `int64_t` instances (`FLAC_COLD_INSTANCE`, for explicit template instantiations) cost 192-sample blocks 40% on the ESP32 until they moved out. Not `__attribute__((cold))`, which also optimizes for size. 4-byte unpacking likewise lives in separate `unpack_*32()` functions: even a compile-time-dead branch in the shared 1-3 byte templates rescheduled their loops. Moving a hot function to another object file moves it too: `PackedSignal::unpack()` stays defined in `subframe_coding.h`, so the linker keeps `flac_encoder.cpp`'s copy beside its callers (defined in `subframe_coding.cpp`, it cost 24-bit encodes 0.2-0.3%). Benchmark on the S3 after moving encoder code between files, even when its disassembly is unchanged
- **PIE kernels** (`src/riscv/` for the ESP32-P4, declared in its `pie_kernels.h`; `src/xtensa/*_pie_xtensa.S` for the ESP32-S3, declared in `pie_kernels_xtensa.h`; see `src/README.md`): the two chips' kernels share contracts and the C++ glue, so a contract change needs both. The P4's build from one source for both kinds of chip, before revision 3.0 (`FLAC_PIE_EARLY_CHIP`) and from it on, and neither image runs on the other. Their header lists what a kernel may use; ESP-IDF v5.5 does not carry every PIE register across a context switch on the P4, and the kernels must not depend on the ones it loses. Early P4s have a broken hardware loop and take the rounding mode only from an unsaved register: never write `esp.lp.*` outside `pie_loop` in code they run, or a shift that rounds. The S3's adds and subtracts saturate signed, so its lane sums hold 31 bits. After touching a kernel or its glue, run `examples/test_pie_asm` on an S3 and on a P4 of each kind (kernels vs C++ references, whole encodes off vs on including the window search), then `examples/encode_benchmark` with `CONFIG_MICRO_FLAC_ENABLE_RISCV_PIE_ASM` (P4) or `CONFIG_MICRO_FLAC_ENABLE_XTENSA_PIE_ASM` (S3) on and off: every case's output hash must match between the two builds. With the options off, and on every other target, the library must compile to the same code as before a change to the glue: it sits behind `#if (FLAC_PIE_ENABLED == 1)` for that reason
- **AVX2 kernels** (`src/x86/`, declared in its `avx2_kernels.h`; see `src/README.md`): x86-64 only, chosen at run time, and bit-exact with the scalar code, which stays the reference. They follow the PIE pattern: a kernel takes whole vectors and the glue beside the scalar loop (`#if (FLAC_AVX2 == 1)`) runs that loop over the rest. The window's table and formats live in `src/lpc_window.h` so the kernels and the scalar window share one copy. After touching a kernel, its glue, or the scalar loop it mirrors, run `test_vector_kernels` where it does not report "nothing compared": an x86-64 machine with AVX2, or an Apple Silicon Mac, with `-DCMAKE_OSX_ARCHITECTURES=x86_64` and `ROSETTA_ADVERTISE_AVX=1 ./build/test_vector_kernels`. The unpacking kernels also need `tests/regression/test_pcm_packing` there, built with sanitizers: only it ends every input where its buffer does, and it does not say when no kernel ran
- **Encoder output must not change by accident**: refactors should produce byte-identical output in all four switch builds; hash a set of encodes before and after
