# FLAC Encode Benchmark for ESP32

Measures FLAC encoding performance on ESP32-S3 and ESP32-P4. Decodes the embedded test clip to PCM once at startup, then re-encodes it repeatedly across a set of test cases (block sizes, LPC orders, Rice partitioning, 24-bit, mono and 32-bit) to benchmark encode throughput and the compression achieved.

## Features

- Real music as the test signal, decoded from an embedded FLAC clip at startup (no filesystem required)
- 16-bit stereo at block sizes 4096, 1152, 576 and 192
- LPC (`FLACEncoderOptions::lpc`) at orders 4, 8 and 12, and with `lpc_stereo_search`
- Rice partitioning up to order 6 (`max_rice_partition_order`, the "r6" cases)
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
  24b 4096 (large)        11431.39         21.0x       1.880      1.596x
  24b 1152 (typical)      11699.98         20.5x       1.879      1.596x
  24b 4096 r6             14164.16         16.9x       1.874      1.601x
  24b LPC-8 4096          46010.81          5.2x       1.836      1.634x
  24b mono 4096            4244.86         56.4x       1.882      1.594x
  32b 4096 (large)        31440.92          5.1x       2.797      1.430x
  32b 4096 r6             33686.50          4.7x       2.793      1.432x
```

### ESP32-P4 @ 400 MHz

Measured on a revision 3.2 chip, whose builds use the PIE assembly kernels (`CONFIG_MICRO_FLAC_ENABLE_RISCV_PIE_ASM`, on by default).

```text
================================================================
                     Benchmark Summary
================================================================

  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)             3509.14         68.3x       0.879      2.276x
  1152 (typical)           3704.64         64.8x       0.878      2.277x
  576 (small)              3984.72         60.2x       0.887      2.255x
  192 (tiny)               4753.47         50.5x       0.925      2.163x
  LPC-4 4096               6908.36         34.7x       0.838      2.386x
  LPC-8 4096               7454.95         32.1x       0.836      2.392x
  LPC-8 1152               8052.09         29.8x       0.841      2.379x
  LPC-12 4096              7751.66         30.9x       0.836      2.392x
  LPC-8 search 4096       12264.97         19.5x       0.833      2.401x
  LPC-8 search 1152       12896.33         18.6x       0.838      2.387x
  4096 r6                  4624.24         51.8x       0.874      2.290x
  1152 r6                  5380.73         44.6x       0.878      2.278x
  LPC-8 r6 4096            9150.41         26.2x       0.830      2.411x
  LPC-8 search r6 4096    14338.67         16.7x       0.828      2.417x
  24b 4096 (large)         4319.28         55.5x       1.880      1.596x
  24b 1152 (typical)       4522.00         53.1x       1.879      1.596x
  24b 4096 r6              5754.15         41.6x       1.874      1.601x
  24b LPC-8 4096          26210.67          9.1x       1.836      1.634x
  24b mono 4096            1660.13        144.3x       1.882      1.594x
  32b 4096 (large)        16465.03          9.7x       2.797      1.430x
  32b 4096 r6             18044.74          8.9x       2.793      1.432x
  8ch 4096                 2732.52         21.7x       0.880      2.272x
  8ch 1152                 2752.88         21.8x       0.877      2.280x
  8ch 4096 r6              3911.57         15.2x       0.874      2.288x
  8ch LPC-8 4096           6126.93          9.7x       0.834      2.398x
  8ch LPC-8 1152           6437.15          9.3x       0.837      2.391x
  8ch 24b 4096             4232.22         14.0x       1.881      1.595x
  8ch 24b LPC-8 4096      27880.55          2.1x       1.835      1.635x
```

Without the kernels (`CONFIG_MICRO_FLAC_ENABLE_RISCV_PIE_ASM=n`) the same chip encodes the 16-bit stereo cases at 30-35x realtime without LPC and 15x with LPC-8, the 8-channel ones at 12x and 4.2x, and 24-bit stereo at 31x. LPC above 16 bits has no kernels of its own, so only the fixed-predictor scan, mid/side and Rice coding around it are faster, and of the 32-bit cases' loops only Rice coding has one.

### ESP32-P4 @ 360 MHz

Measured on a revision 1.3 chip with the `_rev1` build, which runs at 360 MHz and also uses the PIE assembly kernels, except for Rice coding.

```text
================================================================
                     Benchmark Summary
================================================================

  Test Case              Time (ms)     Real-time   Bytes/smp       Ratio
  --------------------  ----------  ------------  ----------  ----------
  4096 (large)             4405.32         54.4x       0.879      2.276x
  1152 (typical)           4617.08         52.0x       0.878      2.277x
  576 (small)              4928.97         48.7x       0.887      2.255x
  192 (tiny)               5769.94         41.6x       0.925      2.163x
  LPC-4 4096               8260.08         29.0x       0.838      2.386x
  LPC-8 4096               8916.98         26.9x       0.836      2.392x
  LPC-8 1152               9552.13         25.1x       0.841      2.379x
  LPC-12 4096              9268.73         25.9x       0.836      2.392x
  LPC-8 search 4096       14611.11         16.4x       0.833      2.401x
  LPC-8 search 1152       15295.54         15.7x       0.838      2.387x
  4096 r6                  5791.70         41.4x       0.874      2.290x
  1152 r6                  6604.31         36.3x       0.878      2.278x
  LPC-8 r6 4096           10881.91         22.0x       0.830      2.411x
  LPC-8 search r6 4096    17038.03         14.1x       0.828      2.417x
  24b 4096 (large)         5305.97         45.2x       1.880      1.596x
  24b 1152 (typical)       5476.28         43.8x       1.879      1.596x
  24b 4096 r6              7014.45         34.2x       1.874      1.601x
  24b LPC-8 4096          29487.79          8.1x       1.836      1.634x
  24b mono 4096            2093.36        114.5x       1.882      1.594x
  32b 4096 (large)        18653.48          8.6x       2.797      1.430x
  32b 4096 r6             20459.46          7.8x       2.793      1.432x
  8ch 4096                 3593.87         16.5x       0.880      2.272x
  8ch 1152                 3605.20         16.6x       0.877      2.280x
  8ch 4096 r6              5051.23         11.8x       0.874      2.288x
  8ch LPC-8 4096           7512.90          7.9x       0.834      2.398x
  8ch LPC-8 1152           7757.62          7.7x       0.837      2.391x
  8ch 24b 4096             5193.16         11.4x       1.881      1.595x
  8ch 24b LPC-8 4096      32314.37          1.8x       1.835      1.635x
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
| ESP32-S3 | 240 MHz | 16-bit no LPC, blocks 192-4096 | 0.039-0.046 | 22-26x |
| ESP32-S3 | 240 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.101-0.103 | 10x |
| ESP32-S3 | 240 MHz | 24-bit no LPC, blocks 1152/4096 | 0.048-0.049 | 20-21x |
| ESP32-S3 | 240 MHz | 32-bit, block 4096 | 0.20-0.21 | 4.7-5.1x |
| ESP32-P4 | 400 MHz | 16-bit no LPC, blocks 192-4096 | 0.015-0.020 | 50-68x |
| ESP32-P4 | 400 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.031-0.034 | 30-32x |
| ESP32-P4 | 400 MHz | 24-bit no LPC, blocks 1152/4096 | 0.018-0.019 | 53-56x |
| ESP32-P4 | 400 MHz | 8-channel 16-bit no LPC, blocks 1152/4096 | 0.046 | 22x |
| ESP32-P4 | 400 MHz | 8-channel 16-bit LPC-8, blocks 1152/4096 | 0.102-0.107 | 9.3-9.7x |
| ESP32-P4 | 400 MHz | 32-bit, block 4096 | 0.10-0.11 | 8.9-9.7x |
| ESP32-P4 | 360 MHz | 16-bit no LPC, blocks 192-4096 | 0.018-0.024 | 42-54x |
| ESP32-P4 | 360 MHz | 16-bit LPC-8, blocks 1152/4096 | 0.037-0.040 | 25-27x |
| ESP32-P4 | 360 MHz | 24-bit no LPC, blocks 1152/4096 | 0.022-0.023 | 44-45x |
| ESP32-P4 | 360 MHz | 8-channel 16-bit no LPC, blocks 1152/4096 | 0.060 | 17x |
| ESP32-P4 | 360 MHz | 8-channel 16-bit LPC-8, blocks 1152/4096 | 0.125-0.129 | 7.7-7.9x |
| ESP32-P4 | 360 MHz | 32-bit, block 4096 | 0.12-0.13 | 7.8-8.6x |

The 360 MHz rows are a chip before revision 3.0. Its 1.5x clock advantage and the PIE kernels give about twice the S3's throughput on the 16- and 24-bit cases without LPC and 2.3-3x on 16-bit LPC. Where the kernels do little or nothing it is 1.6x on 24-bit LPC-8 and 1.7x on the 32-bit cases (64-bit analysis).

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
