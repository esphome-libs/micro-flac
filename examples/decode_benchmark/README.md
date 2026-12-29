# FLAC Decode Benchmark for ESP32

Measures FLAC decoding performance on ESP32 devices. Runs multiple test cases with varying input chunk sizes to benchmark both full-frame and streaming decode paths, with and without CRC checking.

## Features

- Embedded FLAC data (no filesystem required)
- Tests multiple streaming chunk sizes (full frame, 1000, 500, 100, 4, and 1 byte)
- Runs each test case with CRC disabled and CRC enabled
- Per-frame timing with min/max/avg/stddev
- Combined summary table for easy comparison

## Audio Source Preparation

The benchmark links its FLAC clips, `main/clip_16bit.flac` and `main/clip_24bit.flac`, into flash with ESP-IDF's `EMBED_FILES` (see `main/CMakeLists.txt`). The repository includes both; replace them to benchmark other audio.

### Recommended Source

Use public domain music from [Musopen on Archive.org](https://archive.org/details/MusopenCollectionAsFlac):

- Beethoven Symphony No. 3 "Eroica" - Czech National Symphony Orchestra
- Same source used by the micro-opus benchmark

### Steps

1. **Download a FLAC file** from Musopen or another public domain source

2. **Extract a 10-30 second clip** using ffmpeg:

   16-bit/48 kHz:

   ```bash
   ffmpeg -i input.flac -ss 60 -t 30 -c:a flac -ar 48000 -sample_fmt s16 clip_16bit.flac
   ```

   24-bit/48 kHz:

   ```bash
   ffmpeg -i input.flac -ss 60 -t 30 -c:a flac -ar 48000 -sample_fmt s32 clip_24bit.flac
   ```

   Options:
   - `-ss 60`: Start at 60 seconds into the file
   - `-t 30`: Extract 30 seconds of audio
   - `-ar 48000`: Sample rate 48 kHz
   - `-sample_fmt s16`: 16-bit samples (`s32` for 24-bit)

   Write them to `main/clip_16bit.flac` and `main/clip_24bit.flac`, replacing the clips in the repository.

## Building and Running

The project takes the library from this repository through `EXTRA_COMPONENT_DIRS` in `CMakeLists.txt`. ESP-IDF names a component after its directory, so the repository checkout must be named micro-flac, the default git clone name. CI builds it with ESP-IDF v5.5 and v6.1. From this directory, with one build directory per target:

```bash
# ESP32, ESP32-S3 or ESP32-P4
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor

# With the 24-bit clip (ESP32-S3 or ESP32-P4, which use the 16 MB partition table)
idf.py -B build/esp32s3_24bit -DSDKCONFIG=build/esp32s3_24bit/sdkconfig \
    -DBENCHMARK_INCLUDE_24BIT=ON set-target esp32s3 build
idf.py -B build/esp32s3_24bit -p /dev/ttyUSB0 flash monitor

# ESP32-P4 before chip revision 3.0 (v0.x/v1.x, such as the early eval boards)
idf.py -B build/esp32p4_rev1 -DSDKCONFIG=build/esp32p4_rev1/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4_rev1" set-target esp32p4 build
```

ESP-IDF adds the target's `sdkconfig.defaults.<target>` on its own. Each build keeps its `sdkconfig` in its build directory, so targets build side by side; after the first build, `-B` alone finds the right one.

ESP-IDF builds ESP32-P4 images for chip revision 3.0 or later by default, at 400 MHz, and supports older revisions only in separate images: the default build refuses to flash on an older chip ("requires chip revision in range [v3.1 - v3.99]"), and a `_rev1` build refuses to boot on a 3.x one. `esptool.py --port <port> chip_id`, run from the ESP-IDF environment, reports the revision. The `_rev1` build layers `sdkconfig.defaults.esp32p4_rev1` (revisions 0.0-1.99, 360 MHz) on the usual files; ESP-IDF still adds `sdkconfig.defaults.esp32p4` on its own.

## Expected Output

The benchmark runs each chunk size first with CRC disabled, then with CRC enabled, and prints a combined summary table at the end.

### ESP32-S3 @ 240 MHz (16-bit/48 kHz stereo, 30 seconds)

```text
================================================================
                     Benchmark Summary
================================================================

                                CRC Disabled           CRC Enabled
  Test Case              Time (ms) Real-time   Time (ms) Real-time
  --------------------  ---------- ---------  ---------- ---------
  Full frame                606.63     49.5x      623.62     48.1x
  1000 byte chunks          614.76     48.8x      640.14     46.9x
  500 byte chunks           623.85     48.1x      658.90     45.5x
  100 byte chunks           697.62     43.0x      777.33     38.6x
  4 byte chunks            2160.93     13.9x     2339.86     12.8x
  1 byte chunks            6111.60      4.9x     6462.18      4.6x
```

### ESP32-S3 @ 240 MHz (24-bit/48 kHz stereo, 30 seconds, packed 24-bit output)

```text
================================================================
                     Benchmark Summary
================================================================

                                CRC Disabled           CRC Enabled
  Test Case              Time (ms) Real-time   Time (ms) Real-time
  --------------------  ---------- ---------  ---------- ---------
  Full frame                909.68     33.0x      951.30     31.5x
  1000 byte chunks          926.65     32.4x      986.38     30.4x
  500 byte chunks           945.37     31.7x     1024.87     29.3x
  100 byte chunks          1083.73     27.7x     1262.95     23.8x
  4 byte chunks            4028.12      7.4x     4425.31      6.8x
  1 byte chunks           12643.10      2.4x    13416.32      2.2x
```

### ESP32-S3 @ 240 MHz (24-bit/48 kHz stereo, 30 seconds, 32-bit output)

```text
================================================================
                     Benchmark Summary
================================================================

                                CRC Disabled           CRC Enabled
  Test Case              Time (ms) Real-time   Time (ms) Real-time
  --------------------  ---------- ---------  ---------- ---------
  Full frame                960.88     31.2x     1000.51     30.0x
  1000 byte chunks          977.96     30.7x     1035.81     29.0x
  500 byte chunks           995.15     30.1x     1074.12     27.9x
  100 byte chunks          1133.46     26.5x     1311.29     22.9x
  4 byte chunks            4051.49      7.4x     4447.25      6.7x
  1 byte chunks           12583.37      2.4x    13356.13      2.2x
```

Streaming in chunks of 500 bytes or larger adds 1-8% over full-frame decoding (100-byte chunks: 15-33%). On full frames, CRC checking adds roughly 3% for 16-bit and 5% for 24-bit audio. It adds more in small chunks (11% and 17% at 100 bytes), which are too short for the word-at-a-time CRC.

## Interpreting Results

### Real-Time Factor (RTF)

RTF = decode_time / audio_duration

- **RTF < 1.0**: Faster than real-time
- **RTF = 1.0**: Exactly real-time
- **RTF > 1.0**: Slower than real-time (cannot stream)

### Expected Performance

| Device | Clock | Bit depth | Frame buffer | Expected RTF | Real-time |
|--------|-------|-----------|----------------|--------------|-----------|
| ESP32 | 240 MHz | 16-bit | PSRAM | 0.039-0.054 | 18-26x |
| ESP32 | 240 MHz | 16-bit | Internal | 0.031-0.041 | 24-32x |
| ESP32-S3 | 240 MHz | 16-bit | PSRAM | 0.020-0.026 | 38-50x |
| ESP32-S3 | 240 MHz | 24-bit | PSRAM | 0.030-0.044 | 23-33x |
| ESP32-P4 (rev < 3.0) | 360 MHz | 16-bit | PSRAM | 0.023-0.026 | 38-43x |
| ESP32-P4 (rev < 3.0) | 360 MHz | 24-bit | PSRAM | 0.042-0.049 | 21-24x |

On the original ESP32, PSRAM access is much slower than internal SRAM, so placing the decoder's frame buffer in internal memory (`CONFIG_MICRO_FLAC_PREFER_INTERNAL=y`) is 1.2-1.4x faster. The ESP32 rows run flash and PSRAM at 80 MHz; see [ESP32 flash and PSRAM clocks](#esp32-flash-and-psram-clocks). On the ESP32-S3, the same switch saves only about 1% (16-bit) to 4% (24-bit), and on the ESP32-P4 less than 1%. The S3/P4 numbers above are measured with the default PSRAM placement.

Performance varies based on:

- FLAC compression level
- Block size
- Number of channels
- Bit depth
- Streaming chunk size (significant below ~100 bytes)

## Configuration

### sdkconfig.defaults

- CPU frequency: 240 MHz
- Watchdogs disabled (for accurate timing)
- PSRAM enabled (for boards with PSRAM)
- Main task stack: 10KB
- Log level: WARN (reduced overhead)

### ESP32 flash and PSRAM clocks

The ESP32 build runs flash at 80 MHz in DIO mode (`CONFIG_ESPTOOLPY_FLASHFREQ_80M` in `sdkconfig.defaults.esp32`), and PSRAM at 80 MHz. ESP-IDF only offers 80 MHz PSRAM with 80 MHz flash: at 40 MHz flash, `CONFIG_SPIRAM_SPEED_80M` silently falls back to 40 MHz.

Measured on an ESP32 (rev v1.0), 16-bit clip, full frame, decode speed as a multiple of real time (`1 / RTF`), CRC off / on:

| Frame buffer   | DIO 40 MHz    | DIO 80 MHz (default here) | QIO 80 MHz    |
| -------------- | ------------- | ------------------------- | ------------- |
| Internal       | 26.5x / 25.1x | 31.8x / 30.3x             | 34.9x / 33.5x |
| PSRAM          | 19.7x / 15.7x | 25.8x / 21.9x             | 28.7x / 24.8x |

Flash speed matters here mostly because the benchmark reads its FLAC input from flash: a slice copied to internal RAM first decodes at the same speed under all three settings. With the frame buffer in PSRAM, the 80 MHz PSRAM clock helps either way.

Caveats before using these settings in an application:

- The module and its flash chip must be rated for 80 MHz at the operating temperature ([ESP-IDF speed guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-guides/performance/speed.html)). Espressif's common modules are; marginal third-party boards may not be.
- Some ESP32-WROVER-B and -E batches run flash at 80 MHz but PSRAM only at 40 MHz, and fail at boot with "PSRAM chip not found or not supported" ([forum report](https://esp32.com/viewtopic.php?p=86792)). Set `CONFIG_SPIRAM_SPEED_40M=y` on those boards.
- QIO is another 10-13% faster but needs the flash's WP/HD pins wired for quad mode, which DIO does not. In a QIO build `CONFIG_ESPTOOLPY_FLASHMODE` still reads "dio" (the bootloader switches modes); the boot log's `SPI Mode : QIO` confirms it.
- With some 32 Mbit PSRAM chips at 80 MHz, ESP-IDF uses an SPI peripheral (HSPI or VSPI, `CONFIG_SPIRAM_OCCUPY_*_HOST`) to output the PSRAM clock, so the application cannot use it.
- An existing `build/esp32/sdkconfig` keeps its old clock settings: delete it once to pick up these defaults.

## File Structure

```text
decode_benchmark/
├── main/
│   ├── CMakeLists.txt         # ESP-IDF component file
│   ├── main.cpp               # Benchmark code
│   ├── clip_16bit.flac        # 16-bit FLAC clip, embedded in flash
│   └── clip_24bit.flac        # 24-bit FLAC clip, embedded in flash (opt-in)
├── CMakeLists.txt             # ESP-IDF project file
├── partitions_4mb.csv         # Partition table with a ~4 MB app partition (ESP32)
├── partitions_16mb.csv        # Partition table with an ~8 MB app partition (ESP32-S3, ESP32-P4)
├── sdkconfig.defaults         # ESP-IDF settings
├── sdkconfig.defaults.<target> # Per-target settings (flash size, clocks, PSRAM, partition table)
├── sdkconfig.defaults.esp32p4_rev1 # ESP32-P4 chips before revision 3.0 (opt-in, see above)
└── README.md                  # This file
```

## Troubleshooting

### "Failed to read FLAC header"

- Ensure you've generated the header file with valid FLAC data
- Check that the FLAC file is not corrupted

### "Failed to allocate output buffer"

- The ESP32 may not have enough RAM
- Try a smaller FLAC clip or reduce block size

### "PSRAM chip not found" on the ESP32

- The board's PSRAM may not run at 80 MHz (see [ESP32 flash and PSRAM clocks](#esp32-flash-and-psram-clocks)): set `CONFIG_SPIRAM_SPEED_40M=y` in `sdkconfig.defaults.esp32` and delete the generated `sdkconfig.esp32`

### Very slow performance

- Verify CPU frequency is 240 MHz
- Check that optimization flags (-O2) are enabled
- Ensure you're not running in debug mode
