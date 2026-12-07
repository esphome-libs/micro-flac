# FLAC Encode Benchmark for ESP32

Measures FLAC encoding performance on ESP32-S3 and ESP32-P4. Decodes the embedded test clip to PCM once at startup, then re-encodes it repeatedly across a set of test cases (block sizes, LPC orders, Rice partitioning, 24-bit, mono and 32-bit) to benchmark encode throughput and the compression achieved.

## Features

- Real music as the test signal, decoded from an embedded FLAC clip at startup (no filesystem required)
- 16-bit stereo at block sizes 4096, 1152, 576 and 192
- LPC (`FLACEncoderOptions::lpc`) at orders 4, 8 and 12, and with `lpc_stereo_search`
- Rice partitioning up to order 6 (`max_rice_partition_order`, the "r6" cases)
- 24-bit stereo and mono (the same clip widened to 24 bits), with and without LPC
- 32-bit stereo (the clip's first 20 seconds widened to 32 bits, which is all that fits in PSRAM beside the 16-bit copy), with and without Rice partitioning
- Per-frame timing with min/max/avg/stddev
- Real-Time Factor (RTF) and realtime multiple per test case
- Achieved bytes/sample, bits/sample, and compression ratio vs. the input PCM
- Channel assignment histogram (independent / left-side / right-side / mid-side)
- Combined summary table of every case

## Test Signal

The benchmark reuses the `decode_benchmark` example's 16-bit/48 kHz clip of public domain music (see that example's README for how to regenerate it): `main/CMakeLists.txt` compiles its `test_audio_flac.cpp` and adds its directory to `INCLUDE_DIRS` for `test_audio_flac.h`. At startup it decodes the clip with `FLACDecoder` into an interleaved PCM buffer, which every encode pass then reads.

## Building and Running

The project takes the library from this repository through `EXTRA_COMPONENT_DIRS` in `CMakeLists.txt`. ESP-IDF names a component after its directory, so the repository checkout must be named micro-flac, the default git clone name. CI builds it with ESP-IDF v5.5. From this directory, with one build directory per target:

```bash
# ESP32-S3 or ESP32-P4
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor

# ESP32-P4 before chip revision 3.0 (v0.x/v1.x, such as the early eval boards)
idf.py -B build/esp32p4_rev1 -DSDKCONFIG=build/esp32p4_rev1/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4_rev1" set-target esp32p4 build
```

ESP-IDF adds the target's `sdkconfig.defaults.<target>` on its own. Each build keeps its `sdkconfig` in its build directory, so targets build side by side; after the first build, `-B` alone finds the right one.

ESP-IDF builds ESP32-P4 images for chip revision 3.0 or later by default, at 400 MHz, and supports older revisions only in separate images: the default build refuses to flash on an older chip ("requires chip revision in range [v3.1 - v3.99]"), and a `_rev1` build refuses to boot on a 3.x one. `esptool.py --port <port> chip_id`, run from the ESP-IDF environment, reports the revision. The `_rev1` build layers `sdkconfig.defaults.esp32p4_rev1` (revisions 0.0-1.99, 360 MHz) on the usual files; ESP-IDF still adds `sdkconfig.defaults.esp32p4` on its own.

## Expected Output

The benchmark runs each test case in turn and prints a combined summary table at the end. The 16-bit cases encode the 30-second 48 kHz stereo clip; the 24-bit cases encode the same clip widened to 24 bits, and the 32-bit cases its first 20 seconds widened to 32 bits. Each case encodes its clip 8 times: Time (ms) is the total across all 8 passes (240 s of audio, 160 s for the 32-bit cases), while Real-time is per pass.

### ESP32-S3 @ 240 MHz

```text
================================================================
                     Benchmark Summary
================================================================

  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)            11262.28         21.3x       0.879      2.276x
  1152 (typical)          11493.44         20.9x       0.878      2.277x
  576 (small)             11797.50         20.3x       0.887      2.255x
  192 (tiny)              12839.89         18.7x       0.925      2.163x
  LPC-4 4096              21270.43         11.3x       0.838      2.386x
  LPC-8 4096              26489.53          9.0x       0.836      2.392x
  LPC-8 1152              25995.45          9.2x       0.841      2.379x
  LPC-12 4096             29659.51          8.1x       0.836      2.392x
  LPC-8 search 4096       37169.20          6.4x       0.833      2.401x
  LPC-8 search 1152       36322.90          6.6x       0.838      2.387x
  4096 r6                 13400.26         17.9x       0.874      2.290x
  1152 r6                 14420.34         16.6x       0.878      2.278x
  LPC-8 r6 4096           29140.56          8.2x       0.830      2.411x
  LPC-8 search r6 4096    40272.71          5.9x       0.828      2.417x
  24b 4096 (large)        15043.33         15.9x       1.880      1.596x
  24b 1152 (typical)      15275.85         15.7x       1.879      1.596x
  24b 4096 r6             17705.10         13.5x       1.874      1.601x
  24b LPC-8 4096          57755.35          4.1x       1.836      1.634x
  24b mono 4096            6045.62         39.6x       1.882      1.594x
  32b 4096 (large)        41655.28          3.8x       2.797      1.430x
  32b 4096 r6             48137.54          3.3x       2.793      1.432x
```

### ESP32-P4 @ 360 MHz

Measured on a pre-rev.3.0 eval board with the `_rev1` build, which runs at 360 MHz; rev 3.0 and later chips run at 400 MHz, so their times will differ.

```text
================================================================
                     Benchmark Summary
================================================================

  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)             9304.43         25.8x       0.879      2.276x
  1152 (typical)           9471.14         25.3x       0.878      2.277x
  576 (small)              9695.74         24.8x       0.887      2.255x
  192 (tiny)              10497.51         22.9x       0.925      2.163x
  LPC-4 4096              16466.11         14.6x       0.838      2.386x
  LPC-8 4096              19498.94         12.3x       0.836      2.392x
  LPC-8 1152              19420.68         12.4x       0.841      2.379x
  LPC-12 4096             21583.63         11.1x       0.836      2.392x
  LPC-8 search 4096       25550.42          9.4x       0.833      2.401x
  LPC-8 search 1152       25463.47          9.4x       0.838      2.387x
  4096 r6                 11155.46         21.5x       0.874      2.290x
  1152 r6                 12060.71         19.9x       0.878      2.278x
  LPC-8 r6 4096           21714.25         11.0x       0.830      2.411x
  LPC-8 search r6 4096    28092.73          8.5x       0.828      2.417x
  24b 4096 (large)        11929.91         20.1x       1.880      1.596x
  24b 1152 (typical)      12097.33         19.8x       1.879      1.596x
  24b 4096 r6             14054.34         17.0x       1.874      1.601x
  24b LPC-8 4096          35678.58          6.7x       1.836      1.634x
  24b mono 4096            4677.44         51.2x       1.882      1.594x
  32b 4096 (large)        22455.69          7.1x       2.797      1.430x
  32b 4096 r6             24704.16          6.5x       2.793      1.432x
```

The encoder's output is platform-independent, so the Bytes/smp and Ratio columns are identical on every device; only the times differ.

## Interpreting Results

### Real-Time Factor (RTF)

RTF = encode_time / audio_duration, per pass (Time (ms) / 8 / 30 s; 20 s for the 32-bit cases)

- **RTF < 1.0**: Faster than real-time; the encoder keeps up with live input
- **RTF = 1.0**: Exactly real-time
- **RTF > 1.0**: Slower than real-time (cannot keep up with live input)

### Expected Performance

| Device | Clock | Test cases | Expected RTF | Real-time |
|--------|-------|------------|--------------|-----------|
| ESP32-S3 | 240 MHz | 16-bit no LPC, blocks 192-4096 | 0.047-0.054 | 19-21x |
| ESP32-S3 | 240 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.108-0.111 | 9x |
| ESP32-S3 | 240 MHz | 24-bit no LPC, blocks 1152/4096 | 0.063-0.064 | 16x |
| ESP32-S3 | 240 MHz | 32-bit, block 4096 | 0.26-0.30 | 3.3-3.8x |
| ESP32-P4 | 360 MHz | 16-bit no LPC, blocks 192-4096 | 0.039-0.044 | 23-26x |
| ESP32-P4 | 360 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.081 | 12x |
| ESP32-P4 | 360 MHz | 24-bit no LPC, blocks 1152/4096 | 0.050 | 20x |
| ESP32-P4 | 360 MHz | 32-bit, block 4096 | 0.14-0.15 | 6.5-7.1x |

The P4's 1.5x clock advantage translates into about 1.2x the S3's throughput on the 16- and 24-bit cases without LPC, 1.3-1.5x on 16-bit LPC (the stereo search gains the most), 1.6x on 24-bit LPC-8, and 1.9x on the 32-bit cases (64-bit analysis).

### Bytes/Sample and Compression Ratio

`Bytes/sample` is the average FLAC output size per PCM sample across all channels; multiply by 8 for bits/sample. `Ratio` is `(bits_per_sample / 8) / bytes_per_sample`, i.e. how much smaller the FLAC output is than the input PCM (2 bytes per sample for the 16-bit cases, 3 for the 24-bit ones and 4 for the 32-bit ones).

Performance and compression both vary with:

- Block size (larger blocks amortize per-frame overhead)
- Signal content (tonal material compresses better than noise)
- Stereo channel assignment (side subframes are cheaper when channels correlate)

## Configuration

### sdkconfig.defaults

- Custom partition table (`partitions_4mb.csv`) with a ~4 MB app partition for the embedded test audio
- Watchdogs disabled (for uninterrupted, accurately-timed benchmark runs)
- PSRAM enabled (for boards with PSRAM)
- Main task stack: 10KB
- Log level: WARN (reduced overhead)
- Compiler optimization: performance

### Target-specific files

- `sdkconfig.defaults.esp32s3`: 240 MHz CPU, 16 MB flash, octal PSRAM at 80 MHz, 64 KB data cache with 64-byte lines, 32 KB instruction cache
- `sdkconfig.defaults.esp32p4`: 16 MB flash, hex PSRAM at 200 MHz; chip revision 3.0 or later at ESP-IDF's default 400 MHz
- `sdkconfig.defaults.esp32p4_rev1`: opt-in for chips before revision 3.0, at 360 MHz (see [Building and Running](#building-and-running))

## Memory Usage

The decoded test signal (30 seconds of 48 kHz stereo 16-bit PCM, about 5.5 MB) is allocated from PSRAM, falling back to any available RAM. A 24-bit copy (about 8.2 MB) also goes in PSRAM; without room for it, the 24-bit cases are skipped. It is freed before the 32-bit cases, whose copy of the first 20 seconds (about 7.3 MB) takes its place, or they are skipped too. The encoder reads them sequentially, so PSRAM's latency has little effect. The full run needs about 14 MB of free PSRAM, such as a 16 MB S3 module or the P4 eval board's 32 MB; with 8 MB only the 16-bit cases run. The output buffer, sized by `FLACEncoder::get_max_output_bytes()`, uses the default heap.

## File Structure

```text
encode_benchmark/
├── main/
│   ├── CMakeLists.txt         # ESP-IDF component file (also builds decode_benchmark's test_audio_flac.cpp)
│   └── main.cpp                # Benchmark code (test clip decode + encode timing)
├── CMakeLists.txt              # ESP-IDF project file
├── partitions_4mb.csv          # Partition table with a ~4 MB app partition
├── sdkconfig.defaults          # ESP-IDF settings
├── sdkconfig.defaults.esp32s3  # ESP32-S3 specific settings
├── sdkconfig.defaults.esp32p4  # ESP32-P4 specific settings
├── sdkconfig.defaults.esp32p4_rev1 # ESP32-P4 chips before revision 3.0 (opt-in)
└── README.md                   # This file
```

## Troubleshooting

### "failed to allocate ... byte PCM buffer" / "ERROR: failed to decode embedded test audio"

- The board has neither enough PSRAM nor enough internal RAM free for the decoded clip; regenerate `decode_benchmark/main/test_audio_flac.cpp` with a shorter clip (see that example's README)

### Very slow performance

- Verify CPU frequency is 240 MHz (ESP32-S3), 400 MHz (ESP32-P4) or 360 MHz (ESP32-P4 before revision 3.0)
- Check that optimization flags (`-O2`) are enabled
- Build in release mode, not debug
