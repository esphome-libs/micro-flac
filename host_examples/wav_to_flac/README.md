# WAV to FLAC Converter Example

Converts PCM WAV files to native FLAC using the microFLAC encoder. Supports 8, 16, 24 and 32-bit input in 1-8 channels, and shallower depths carried in those widths (a 20-bit stream in 24-bit samples). Uses fixed predictors (orders 0-4), optionally linear prediction (`--lpc`), and a fixed block size.

## Building

### Prerequisites

- CMake 3.16 or later
- A C++14 compatible compiler (gcc, clang, etc.)
- Make or Ninja build system

### Build Steps

```bash
# From the wav_to_flac directory
cmake -B build
cmake --build build
```

### Install

After building, install `wav_to_flac` to `/usr/local/bin`:

```bash
sudo cmake --install build
```

To install to a custom location:

```bash
cmake --install build --prefix ~/.local
```

### Build with Sanitizers

```bash
cmake -B build -DENABLE_SANITIZERS=ON
cmake --build build
```

## Usage

```bash
./build/wav_to_flac [-0 ... -8] [--block-size N] [--lpc] [--lpc-order N] [--lpc-stereo-search] [--lpc-windows N] [--partition-order N] [--no-wasted-bits] <input.wav> <output.flac>
```

### Flags

| Flag | Description |
| ---- | ----------- |
| `-0` ... `-8` | Compression level, a preset for the options below (see [Compression Levels](#compression-levels)). Options after it adjust it; without one, the library's defaults apply |
| `--block-size N` | Samples per channel in every frame but the last, 16-65535 (default: 4096) |
| `--lpc` | Also try linear prediction (LPC) on every subframe, at the default maximum order of 8 |
| `--lpc-order N` | Highest LPC order tried, 1-12. Implies `--lpc` |
| `--lpc-stereo-search` | Design LPC for all four stereo candidates (left, right, mid, side) before choosing the channel assignment. Implies `--lpc` |
| `--lpc-windows N` | Also design predictors from halves (2) and thirds (3) of each block, keeping the cheapest (`lpc_window_subdivisions`, 1-3, default 1). Implies `--lpc` |
| `--partition-order N` | Largest Rice partition order tried, 0-6 (default 0, one partition per subframe) |
| `--no-wasted-bits` | Turn off wasted-bits detection (`FLACEncoderOptions::wasted_bits`) |

### Example

```bash
./build/wav_to_flac song.wav song.flac
./build/wav_to_flac --lpc song.wav song.flac   # about 7-9% smaller on typical music
./build/wav_to_flac -5 song.wav song.flac      # what flac does by default
./build/wav_to_flac -5 --partition-order 6 song.wav song.flac   # level 5, adjusted
```

### Compression Levels

The levels take the block size, LPC order, window subdivisions and Rice partition order of reference `flac`'s `-0` to `-8`. Only the stereo handling differs: every level picks the best of the four channel assignments, where `flac` considers fewer at 0, 1, 3 and 4. Nothing else separates `flac`'s levels 0, 1 and 2, so they are the same here.

| Level | Equivalent options |
| ----- | ------------------ |
| 0, 1, 2 | `--block-size 1152 --partition-order 3` |
| 3 | `--lpc-order 6 --partition-order 4` |
| 4 | `--lpc-order 8 --partition-order 4` |
| 5 | `--lpc-order 8 --lpc-stereo-search --partition-order 5` |
| 6 | `--lpc-order 8 --lpc-stereo-search --lpc-windows 2 --partition-order 6` |
| 7 | `--lpc-order 12 --lpc-stereo-search --lpc-windows 2 --partition-order 6` |
| 8 | `--lpc-order 12 --lpc-stereo-search --lpc-windows 3 --partition-order 6` |

Size relative to the WAV file and CPU time, MD5 included, for two minutes each of 18 music tracks (12 at 16 bits, 6 at 24) on an Apple M1 Max, against `flac` 1.5.0 at the same level, built from source with its default flags:

| Level | 16-bit | `flac` | 24-bit | `flac` |
| ----- | ------ | ------ | ------ | ------ |
| 0 | 57.62%\*, 1.0 s | 59.35%, 1.1 s | 64.00%\*, 1.5 s | 64.82%, 1.5 s |
| 1 | 57.62%\*, 1.0 s | 57.84%, 1.1 s | 64.00%\*, 1.5 s | 64.14%, 1.6 s |
| 2 | 57.62%, 1.0 s | 57.65%, 1.2 s | 64.00%, 1.5 s | 64.01%, 1.7 s |
| 3 | 54.66%\*, 1.3 s | 56.31%, 1.3 s | 59.21%\*, 1.9 s | 59.85%, 1.7 s |
| 4 | 54.46%\*, 1.3 s | 54.67%, 1.3 s | 57.97%\*, 1.9 s | 58.02%, 1.7 s |
| 5 | 54.37%, 1.4 s | 54.41%, 1.6 s | 57.90%, 2.1 s | 57.91%, 2.1 s |
| 6 | 54.28%, 2.1 s | 54.33%, 2.2 s | 57.85%, 3.2 s | 57.86%, 2.7 s |
| 7 | 54.10%, 2.4 s | 54.15%, 2.3 s | 56.77%, 3.5 s | 56.81%, 3.3 s |
| 8 | 54.08%, 3.2 s | 54.12%, 3.3 s | 56.70%, 4.8 s | 56.69%, 5.6 s |

\* Not a like-for-like size: `flac` saves time at this level by considering fewer channel assignments, and `wav_to_flac` does not. Its levels 0 and 1 are really level 2.

The library has no levels: a program sets the matching `FLACEncoderOptions` fields itself.

WAV data is already in the encoder's packed byte layout, so the program reads one block at a time straight into `encode()` and passes the short remainder to `finish()`. It then seeks back and rewrites the stream header, so STREAMINFO carries the total sample count, the frame size range and the MD5 signature. The library leaves the MD5 to its caller; the program computes it with the `md5.h` it shares with `flac_to_wav`. It prints encode stats and, for stereo input, how many frames used each channel assignment.

```text
Done.
Frames written: 76
Samples per channel encoded: 308700
Output file: song.flac
MD5 signature: d220a9bf831451e7a1b4db4454323368
Output bytes: 589401
Bits per sample (average, all channels): 7.637
Largest frame: 10701 bytes (max_output_bytes bound: 17430 bytes)
Compression ratio vs 16-bit PCM: 2.095
Channel assignment counts: independent=25 left/side=1 right/side=7 mid/side=43
```

## Input Format

Uncompressed PCM WAV is accepted:

- **Format**: PCM (format code 1) or WAVE_FORMAT_EXTENSIBLE (format code 0xFFFE) wrapping PCM
- **Bit depth**: 8, 16, 24 or 32-bit samples. 8-bit WAV data is unsigned with a 128 bias (RIFF's one exception to signed samples), so its sign bit is flipped on the way in; 16, 24 and 32-bit are signed. Shallower depths that use the sample's top byte (4-8 bits in 8-bit samples, 9-16 in 16-bit, 17-24 in 24-bit, 25-32 in 32-bit) come from a WAVE_FORMAT_EXTENSIBLE file's valid bits, as `flac_to_wav` writes them, or a plain PCM file's odd bits per sample; the samples stay left-justified, and the MD5 signature is computed over them right-justified, as RFC 9639 defines it
- **Channels**: 1 to 8
- **Byte order**: Little-endian (standard for WAV)
- **Data size**: a data chunk that claims more than the file holds (a WAV streamed to a pipe declares 0xFFFFFFFF) is read to the end of the file

## Testing

`test_flac_encoder.py` encodes synthetic and real-audio WAV sources across block sizes, bit depths, channel counts and encoder options, decodes the result with `flac_to_wav` (and `ffmpeg`/`flac` when available), and checks for bit-exact PCM. For sources deeper than 24 bits it also recomputes every subframe's residuals from the source samples (with the predictors `flac -a` reports) and checks they stay below 2^31, as RFC 9639 §9.2.7.3 requires: decoders that wrap would decode a stream that breaks that limit correctly, so no round trip can catch it. See the root [README.md](../../README.md#testing) for the command.

The unit tests in `tests/encoder` cover what the round trip cannot reach: `test_bit_writer` covers `src/bit_writer.h`, `test_crc` checks `update_crc16()` against the CRC's bitwise definition (the encoder and decoder share the function), and `test_encoder_config` covers every call's result codes, the finished stream header, depths a plain WAV cannot carry (4-32 bits) and internal state such as the frame-number limit.
