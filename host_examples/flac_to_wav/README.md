# FLAC to WAV Converter Example

Converts FLAC files to WAV format using the microFLAC decoder. Supports native FLAC and Ogg FLAC containers, all bit depths (4-32 bits), and various channel configurations (mono to 8 channels).

## Building

### Prerequisites

- CMake 3.16 or later
- A C++14 compatible compiler (gcc, clang, etc.)
- Make or Ninja build system

### Build Steps

```bash
# From the flac_to_wav directory
cmake -B build
cmake --build build
```

### Install

After building, install `flac_to_wav` to `/usr/local/bin`:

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
./build/flac_to_wav [--streaming <chunk_size>] [--output-frames <n>] [--output-32bit] [--split-on-format-change] [--sync-search-limit <bytes>] <input.flac|.ogg|.oga> <output.wav>
```

- `--streaming <chunk_size>`: feed the decoder this many bytes at a time (default 65536)
- `--output-frames <n>`: decode into a buffer of `n` interleaved frames instead of a whole block, so a frame is output across several calls
- `--output-32bit`: write 32-bit left-justified samples from the `int32_t*` `decode()` overload
- `--split-on-format-change`: see [Mid-stream format changes](#mid-stream-format-changes)
- `--sync-search-limit <bytes>`: for a stream with no `fLaC` header, skip up to this many bytes of other data before its first frame. Without it, such a stream must start with a frame

### Example

```bash
./build/flac_to_wav song.flac song.wav
```

The program displays stream info (sample rate, channels, bit depth, total samples, metadata blocks) and performs MD5 verification of the decoded audio against the signature in the FLAC header.

```text
=== MD5 Verification ===
Expected MD5: ac3c581ce17991866b0dcdea3b9dfd43
Computed MD5: ac3c581ce17991866b0dcdea3b9dfd43
Result: PASS - MD5 signatures match!
```

### Mid-stream format changes

A FLAC stream may change its sample rate, channel count, or bit depth between frames. A WAV file holds one format, so by default `flac_to_wav` stops at the first change and names the flag:

```text
Error: stream format changed after frame 40: 32000 Hz, 2 channels, 16-bit -> 24000 Hz, 2 channels, 16-bit
  Pass --split-on-format-change to write each format to its own WAV file
```

With `--split-on-format-change`, each change starts a new file: the first segment keeps the given name and later ones get `.1`, `.2`, ... before the extension (`song.wav`, `song.1.wav`, `song.2.wav`). A change back to an earlier format still starts a new file. The run ends with one line per file. The MD5 check still covers the whole stream: STREAMINFO's MD5 spans every frame, each at its own channel count and bit depth, so `flac_to_wav` hashes straight through the changes:

```text
Segment 0: 32000 Hz, 2 channels, 16-bit, 163840 samples per channel: song.wav
Segment 1: 24000 Hz, 2 channels, 16-bit, 114688 samples per channel: song.1.wav
```

A change at the very first frame, before any audio, isn't a mid-stream change: STREAMINFO stated the wrong format. `flac_to_wav` warns and writes the one WAV file in the frames' format, with or without the flag.

## Output Format

The converter produces standard WAV files:

- **8-bit, 16-bit, 1-2 channels**: PCM format (format code 1)
- **Everything else**: WAVE_FORMAT_EXTENSIBLE (format code 0xFFFE): 24 and 32-bit output, 3-8 channels, and any depth that doesn't fill its container, stored as valid bits (4-7 bits in 8-bit samples, 12 in 16, 20 in 24)
- **Signedness**: 1-byte samples (4-8 bit) are unsigned with a 128 bias, as RIFF requires; wider samples are signed
- **Byte order**: Little-endian (standard for WAV)
- **Bit alignment**: Non-byte-aligned bit depths are zero-padded in the LSB

## Testing

A test suite validates the decoder against the official FLAC test files. See [TESTING.md](TESTING.md) for details on setting up test files, running the test suite, and interpreting results.
