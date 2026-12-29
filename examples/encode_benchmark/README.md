# FLAC Encode Benchmark for ESP32

Measures FLAC encoding performance on ESP32-S3 and ESP32-P4. Decodes the embedded test clip to PCM once at startup, then re-encodes it repeatedly across a set of test cases (block sizes, LPC orders, Rice partitioning, 24-bit, mono and 32-bit) to benchmark encode throughput and the compression achieved.

## Features

- Real music as the test signal, decoded from an embedded FLAC clip at startup (no filesystem required)
- 16-bit stereo at block sizes 4096, 1152, 576 and 192
- LPC (`FLACEncoderOptions::lpc`) at orders 4, 8 and 12, and with `lpc_stereo_search`
- Rice partitioning up to order 6 (`max_rice_partition_order`, the "r6" cases)
- The LPC window search (`lpc_window_subdivisions` 2 and 3, the "w2" and "w3" cases), beside the same settings without it
- 24-bit stereo and mono (the same clip widened to 24 bits), with and without LPC
- 8-channel 16- and 24-bit (7.5 seconds whose four channel pairs are the four quarters of the clip), with and without LPC
- 32-bit stereo (the clip's first 20 seconds widened to 32 bits, which is all that fits in PSRAM beside the 16-bit copy), with and without Rice partitioning
- Per-frame timing with min/max/avg/stddev
- Real-Time Factor (RTF) and realtime multiple per test case
- Achieved bytes/sample, bits/sample, and compression ratio vs. the input PCM
- Channel assignment histogram (independent / left-side / right-side / mid-side)
- Combined summary table of every case

## Test Signal

The benchmark reuses the `decode_benchmark` example's 16-bit/48 kHz clip of public domain music (see that example's README for how to regenerate it): `main/CMakeLists.txt` embeds its `clip_16bit.flac` with `EMBED_FILES`. At startup it decodes the clip with `FLACDecoder` into an interleaved PCM buffer, which every encode pass then reads.

## Building and Running

The project takes the library from this repository through `EXTRA_COMPONENT_DIRS` in `CMakeLists.txt`. ESP-IDF names a component after its directory, so the repository checkout must be named micro-flac, the default git clone name. CI builds it with ESP-IDF v5.5 and v6.1. From this directory, with one build directory per target:

```bash
# ESP32-S3 or ESP32-P4
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor

# ESP32-P4 before chip revision 3.0 (v0.x/v1.x, such as the early eval boards)
idf.py -B build/esp32p4_rev1 -DSDKCONFIG=build/esp32p4_rev1/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4_rev1" set-target esp32p4 build
```

On a module with 8 MB of PSRAM, `-DBENCHMARK_SECONDS=10` keeps only the clip's first 10 seconds, so that every case fits.

To measure one change without the whole run, `-DBENCHMARK_FILTER=<text>` runs only the cases whose name contains the text (`-DBENCHMARK_FILTER="LPC-8 r6"`), and `-DBENCHMARK_PASSES=<n>` changes how many times each encodes its clip from 8.

ESP-IDF adds the target's `sdkconfig.defaults.<target>` on its own. Each build keeps its `sdkconfig` in its build directory, so targets build side by side; after the first build, `-B` alone finds the right one.

ESP-IDF builds ESP32-P4 images for chip revision 3.0 or later by default, at 400 MHz, and supports older revisions only in separate images: the default build refuses to flash on an older chip ("requires chip revision in range [v3.1 - v3.99]"), and a `_rev1` build refuses to boot on a 3.x one. `esptool.py --port <port> chip_id`, run from the ESP-IDF environment, reports the revision. The `_rev1` build layers `sdkconfig.defaults.esp32p4_rev1` (revisions 0.0-1.99, 360 MHz) on the usual files; ESP-IDF still adds `sdkconfig.defaults.esp32p4` on its own.

## Expected Output

The benchmark runs each test case in turn and prints a combined summary table at the end. The 16-bit cases encode the 30-second 48 kHz stereo clip; the 24-bit cases encode the same clip widened to 24 bits, and the 32-bit cases its first 20 seconds widened to 32 bits. Each case encodes its clip 8 times: Time (ms) is the total across all 8 passes (240 s of audio, 160 s for the 32-bit cases), while Real-time is per pass.

### ESP32-S3 @ 240 MHz

Without the PIE assembly kernels (`CONFIG_MICRO_FLAC_ENABLE_XTENSA_PIE_ASM=n`):

```text
================================================================
                     Benchmark Summary
================================================================

  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)             9365.84         25.6x       0.879      2.276x
  1152 (typical)           9625.02         24.9x       0.878      2.277x
  576 (small)              9962.94         24.1x       0.887      2.255x
  192 (tiny)              11129.90         21.6x       0.925      2.163x
  LPC-4 4096              19483.87         12.3x       0.838      2.386x
  LPC-8 4096              24713.51          9.7x       0.836      2.392x
  LPC-8 1152              24168.21          9.9x       0.841      2.379x
  LPC-12 4096             27905.75          8.6x       0.836      2.392x
  LPC-8 search 4096       35410.98          6.8x       0.833      2.401x
  LPC-8 search 1152       34612.81          6.9x       0.838      2.387x
  4096 r6                 11518.43         20.8x       0.874      2.290x
  1152 r6                 12555.60         19.1x       0.878      2.278x
  LPC-8 r6 4096           27374.69          8.8x       0.830      2.411x
  LPC-8 search r6 4096    38482.67          6.2x       0.828      2.417x
  LPC-12 search r6        44766.23          5.4x       0.828      2.417x
  LPC-12 search r6 w2     87025.95          2.8x       0.827      2.420x
  LPC-12 search r6 w3    130167.07          1.8x       0.826      2.420x
  24b 4096 (large)        11431.39         21.0x       1.880      1.596x
  24b 1152 (typical)      11699.98         20.5x       1.879      1.596x
  24b 4096 r6             14164.16         16.9x       1.874      1.601x
  24b LPC-8 4096          46010.81          5.2x       1.836      1.634x
  24b mono 4096            4244.86         56.4x       1.882      1.594x
  32b 4096 (large)        31440.92          5.1x       2.797      1.430x
  32b 4096 r6             33686.50          4.7x       2.793      1.432x
```

With the kernels (on by default), on a module with 8 MB of PSRAM, which holds only the 16-bit stereo cases:

```text
  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)             5073.53         47.2x       0.879      2.276x
  1152 (typical)           5356.36         44.8x       0.878      2.277x
  576 (small)              5780.13         41.5x       0.887      2.255x
  192 (tiny)               7046.45         34.1x       0.925      2.163x
  LPC-4 4096              10808.59         22.2x       0.838      2.386x
  LPC-8 4096              11811.34         20.3x       0.836      2.392x
  LPC-8 1152              13286.82         18.1x       0.841      2.379x
  LPC-12 4096             12387.93         19.3x       0.836      2.392x
  LPC-8 search 4096       21455.31         11.2x       0.833      2.401x
  LPC-8 search 1152       23276.39         10.3x       0.838      2.387x
  4096 r6                  6586.56         36.4x       0.874      2.290x
  1152 r6                  7644.84         31.4x       0.878      2.278x
  LPC-8 r6 4096           14480.95         16.5x       0.830      2.411x
  LPC-8 search r6 4096    24897.17          9.6x       0.828      2.417x
  LPC-12 search r6        28480.68          8.4x       0.828      2.417x
  LPC-12 search r6 w2     47544.34          5.0x       0.827      2.420x
  LPC-12 search r6 w3     70598.70          3.4x       0.826      2.420x
```

The other cases on the same module, built with `-DBENCHMARK_SECONDS=10` (the clip's first 10 seconds, whose Bytes/smp differ from the whole clip's):

```text
  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  24b 4096 (large)         2470.04         32.3x       1.736      1.728x
  24b 1152 (typical)       2574.11         31.0x       1.740      1.724x
  24b 4096 r6              3147.46         25.4x       1.734      1.730x
  24b LPC-8 4096          14426.50          5.5x       1.698      1.767x
  24b mono 4096             915.43         87.3x       1.745      1.719x
  32b 4096 (large)        15451.57          5.2x       2.736      1.462x
  32b 4096 r6             16666.89          4.8x       2.734      1.463x
  8ch 4096                 1388.70         14.3x       0.735      2.722x
  8ch 1152                 1437.71         13.9x       0.737      2.712x
  8ch 4096 r6              1861.95         10.6x       0.732      2.731x
  8ch LPC-8 4096           3187.61          6.2x       0.697      2.871x
  8ch LPC-8 1152           3404.34          5.9x       0.707      2.828x
  8ch 24b 4096             5417.66          3.7x       1.737      1.727x
  8ch 24b LPC-8 4096      20805.50          1.0x       1.697      1.767x
```

This benchmark compiles the LPC window search in, which shifts the S3's LPC cases by up to about 3% either way even where they don't use it: the extra code changes where the hot loops land in the instruction cache. `CONFIG_MICRO_FLAC_ENCODER_ENABLE_LPC_WINDOW_SEARCH=n` measures ESP-IDF's default configuration, and the "w2" and "w3" cases then run without the search.

LPC above 16 bits and the 32-bit cases have no kernels: only their Rice coding, and at 24 bits the fixed predictors, are faster. The 8-channel 24-bit case at block size 4096 is slow because its 98 KB block of input no longer fits the 64 KB data cache and every channel walks the whole block in PSRAM.

### ESP32-P4 @ 400 MHz

Measured on a revision 3.2 chip, whose builds use the PIE assembly kernels (`CONFIG_MICRO_FLAC_ENABLE_RISCV_PIE_ASM`, on by default).

```text
================================================================
                     Benchmark Summary
================================================================

  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)             3197.71         74.9x       0.879      2.276x
  1152 (typical)           3379.44         71.0x       0.878      2.277x
  576 (small)              3659.35         65.6x       0.887      2.255x
  192 (tiny)               4445.40         54.0x       0.925      2.163x
  LPC-4 4096               6586.77         36.4x       0.838      2.386x
  LPC-8 4096               7139.40         33.6x       0.836      2.392x
  LPC-8 1152               7726.43         31.1x       0.841      2.379x
  LPC-12 4096              7434.69         32.2x       0.836      2.392x
  LPC-8 search 4096       11951.56         20.0x       0.833      2.401x
  LPC-8 search 1152       12560.21         19.1x       0.838      2.387x
  4096 r6                  4305.21         55.7x       0.874      2.290x
  1152 r6                  5048.10         47.5x       0.878      2.278x
  LPC-8 r6 4096            8828.50         27.1x       0.830      2.411x
  LPC-8 search r6 4096    14042.27         17.1x       0.828      2.417x
  LPC-12 search r6        15688.76         15.3x       0.828      2.417x
  LPC-12 search r6 w2     26865.64          8.9x       0.827      2.420x
  LPC-12 search r6 w3     40083.49          6.0x       0.826      2.420x
  24b 4096 (large)         4113.09         58.3x       1.880      1.596x
  24b 1152 (typical)       4314.75         55.6x       1.879      1.596x
  24b 4096 r6              5581.61         42.9x       1.874      1.601x
  24b LPC-8 4096          25889.66          9.3x       1.836      1.634x
  24b mono 4096            1620.64        147.9x       1.882      1.594x
  32b 4096 (large)        16459.03          9.7x       2.797      1.430x
  32b 4096 r6             18054.86          8.8x       2.793      1.432x
  8ch 4096                 2579.17         23.0x       0.880      2.272x
  8ch 1152                 2592.26         23.1x       0.877      2.280x
  8ch 4096 r6              3720.89         16.0x       0.874      2.288x
  8ch LPC-8 4096           5935.71         10.0x       0.834      2.398x
  8ch LPC-8 1152           6276.38          9.5x       0.837      2.391x
  8ch 24b 4096             3981.40         14.9x       1.881      1.595x
  8ch 24b LPC-8 4096      27794.72          2.1x       1.835      1.635x
```

Without the kernels (`CONFIG_MICRO_FLAC_ENABLE_RISCV_PIE_ASM=n`) the same chip encodes the 16-bit stereo cases at 30-35x realtime without LPC and 15x with LPC-8, the 8-channel ones at 12x and 4.2x, and 24-bit stereo at 31x. LPC above 16 bits has no kernels of its own, so only the fixed-predictor scan, mid/side and Rice coding around it are faster, and of the 32-bit cases' loops only Rice coding has one.

### ESP32-P4 @ 360 MHz

Measured on a revision 1.3 chip with the `_rev1` build, which runs at 360 MHz and also uses the PIE assembly kernels, except for Rice coding. The window search cases are not measured on it.

```text
================================================================
                     Benchmark Summary
================================================================

  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)             4055.52         59.1x       0.879      2.276x
  1152 (typical)           4253.85         56.4x       0.878      2.277x
  576 (small)              4570.80         52.5x       0.887      2.255x
  192 (tiny)               5474.57         43.8x       0.925      2.163x
  LPC-4 4096               7902.84         30.3x       0.838      2.386x
  LPC-8 4096               8550.31         28.0x       0.836      2.392x
  LPC-8 1152               9167.50         26.2x       0.841      2.379x
  LPC-12 4096              8895.82         26.9x       0.836      2.392x
  LPC-8 search 4096       14244.29         16.8x       0.833      2.401x
  LPC-8 search 1152       14918.38         16.1x       0.838      2.387x
  4096 r6                  5380.31         44.5x       0.874      2.290x
  1152 r6                  6207.74         38.7x       0.878      2.278x
  LPC-8 r6 4096           10512.09         22.8x       0.830      2.411x
  LPC-8 search r6 4096    16671.08         14.4x       0.828      2.417x
  24b 4096 (large)         5067.24         47.3x       1.880      1.596x
  24b 1152 (typical)       5278.40         45.5x       1.879      1.596x
  24b 4096 r6              6738.66         35.6x       1.874      1.601x
  24b LPC-8 4096          29405.23          8.1x       1.836      1.634x
  24b mono 4096            1986.29        120.6x       1.882      1.594x
  32b 4096 (large)        18568.85          8.6x       2.797      1.430x
  32b 4096 r6             20367.69          7.8x       2.793      1.432x
  8ch 4096                 3328.59         17.8x       0.880      2.272x
  8ch 1152                 3373.93         17.8x       0.877      2.280x
  8ch 4096 r6              4714.31         12.6x       0.874      2.288x
  8ch LPC-8 4096           7167.76          8.3x       0.834      2.398x
  8ch LPC-8 1152           7573.23          7.9x       0.837      2.391x
  8ch 24b 4096             4989.19         11.9x       1.881      1.595x
  8ch 24b LPC-8 4096      31033.82          1.9x       1.835      1.635x
```

Without the kernels the same chip encodes the 16-bit stereo cases at 27-31x realtime without LPC and 13x with LPC-8, the 8-channel ones at 10.8x and 3.9x, and 24-bit stereo at 27x. The 32-bit cases have no kernels here.

The encoder's output is platform-independent, so the Bytes/smp and Ratio columns are identical on every device; only the times differ.

## Interpreting Results

### Real-Time Factor (RTF)

RTF = encode_time / audio_duration, per pass (Time (ms) / 8 / 30 s; 20 s for the 32-bit cases and 7.5 s for the 8-channel ones)

- **RTF < 1.0**: Faster than real-time; the encoder keeps up with live input
- **RTF = 1.0**: Exactly real-time
- **RTF > 1.0**: Slower than real-time (cannot keep up with live input)

### Expected Performance

| Device | Clock | Test cases | Expected RTF | Real-time |
|--------|-------|------------|--------------|-----------|
| ESP32-S3 | 240 MHz | 16-bit no LPC, blocks 192-4096 | 0.021-0.030 | 34-47x |
| ESP32-S3 | 240 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.049-0.055 | 18-20x |
| ESP32-S3 | 240 MHz | 24-bit no LPC, blocks 1152/4096 | 0.031-0.032 | 31-32x |
| ESP32-S3 | 240 MHz | 8-channel 16-bit no LPC, blocks 1152/4096 | 0.070-0.072 | 14x |
| ESP32-S3 | 240 MHz | 8-channel 16-bit LPC-8, blocks 1152/4096 | 0.16-0.17 | 5.9-6.2x |
| ESP32-S3 | 240 MHz | 32-bit, block 4096 | 0.19-0.21 | 4.8-5.2x |
| ESP32-P4 | 400 MHz | 16-bit no LPC, blocks 192-4096 | 0.013-0.019 | 54-75x |
| ESP32-P4 | 400 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.030-0.032 | 31-34x |
| ESP32-P4 | 400 MHz | 24-bit no LPC, blocks 1152/4096 | 0.017-0.018 | 56-58x |
| ESP32-P4 | 400 MHz | 8-channel 16-bit no LPC, blocks 1152/4096 | 0.043 | 23x |
| ESP32-P4 | 400 MHz | 8-channel 16-bit LPC-8, blocks 1152/4096 | 0.100-0.105 | 9.5-10x |
| ESP32-P4 | 400 MHz | 32-bit, block 4096 | 0.10-0.11 | 8.8-9.7x |
| ESP32-P4 | 360 MHz | 16-bit no LPC, blocks 192-4096 | 0.017-0.023 | 44-59x |
| ESP32-P4 | 360 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.036-0.038 | 26-28x |
| ESP32-P4 | 360 MHz | 24-bit no LPC, blocks 1152/4096 | 0.021-0.022 | 45-47x |
| ESP32-P4 | 360 MHz | 8-channel 16-bit no LPC, blocks 1152/4096 | 0.056 | 18x |
| ESP32-P4 | 360 MHz | 8-channel 16-bit LPC-8, blocks 1152/4096 | 0.120-0.126 | 7.9-8.3x |
| ESP32-P4 | 360 MHz | 32-bit, block 4096 | 0.12-0.13 | 7.8-8.6x |

The 360 MHz rows are a chip before revision 3.0. With 1.5x the S3's clock, it has 1.3x the throughput on 16-bit input without LPC, 1.4x on 16-bit LPC-8, 1.5x on 24-bit input without LPC, and 1.7x on the 32-bit cases (64-bit analysis).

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
- The LPC window search compiled in, which ESP-IDF builds leave out by default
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
│   ├── CMakeLists.txt         # ESP-IDF component file (also embeds decode_benchmark's clip_16bit.flac)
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

- The board has neither enough PSRAM nor enough internal RAM free for the decoded clip; replace `decode_benchmark/main/clip_16bit.flac` with a shorter clip (see that example's README)

### Very slow performance

- Verify CPU frequency is 240 MHz (ESP32-S3), 400 MHz (ESP32-P4) or 360 MHz (ESP32-P4 before revision 3.0)
- Check that optimization flags (`-O2`) are enabled
- Build in release mode, not debug
