# microFLAC Decoder Test Suite

This document describes how to test the microFLAC decoder using the official FLAC test suite.

## Overview

The test suite validates the FLAC decoder against the official FLAC test files. It performs validation using:

1. **MD5 verification** (primary): Decoded audio MD5 matches the signature in the FLAC header
2. **ffmpeg comparison** (secondary): Cross-validation against ffmpeg's output

## Prerequisites

1. **Python 3** with standard library
2. **ffmpeg** (for reference decoding and Ogg FLAC conversion fallback)
3. **flac** CLI (for generating Ogg FLAC test files with preserved MD5 signatures)
4. **FLAC test files** (cloned separately, see below)

## Setting Up Test Files

The test files are not included as a submodule to keep the library lightweight for consumers. Clone them manually:

```bash
# From the microFLAC root directory
git clone --depth 1 https://github.com/ietf-wg-cellar/flac-test-files.git test/flac-test-files
```

Expected directory structure:

```text
micro-flac/
├── test/
│   └── flac-test-files/          # Cloned test suite
│       ├── subset/               # Standard FLAC files
│       ├── uncommon/             # Edge cases
│       └── faulty/               # Invalid files
├── host_examples/
│   └── flac_to_wav/
│       ├── build/
│       ├── src/
│       │   └── flac_to_wav.cpp
│       ├── test_flac_decoder.py
│       ├── README.md
│       └── TESTING.md (this file)
```

## Running Tests

```bash
# From the flac_to_wav directory
# Build the decoder first
cmake -B build
cmake --build build

# Run the test suite
python3 test_flac_decoder.py
```

## Understanding Test Results

The test script will:

1. Decode each FLAC file using our decoder
2. Verify the MD5 hash computed during decoding against the FLAC header signature
3. Cross-validate against ffmpeg output (for additional confidence)
4. Generate a detailed report

**Test output example:**

```text
Testing subset files (64 files)...
  [1/64] Testing 01 - blocksize 4096.flac... PASS
  [2/64] Testing 02 - blocksize 4608.flac... PASS
  ...
```

**Results are saved to:**

- `test_results/test_report.txt` - Human-readable report
- `test_results/test_report.json` - Machine-readable JSON report
- `test_results/<category>/our_decoder/` - WAV files from our decoder
- `test_results/<category>/ffmpeg/` - WAV files from ffmpeg

## Test Categories

The test suite includes three categories:

### 1. subset (64 files)

Standard FLAC files using streaming subset features (should all pass)

- Various bit depths (8, 12, 16, 20, 24, 32 bits)
  - All bit depths supported with proper MD5 verification
  - Non-byte-aligned depths (12, 15, 20 bits) are correctly packed per FLAC spec for MD5 computation
- Various sample rates (22.05kHz to 384kHz)
- Various block sizes (16 to 16384 samples)
- Various channel configurations (mono to 8 channels)
- Files with large metadata blocks
- Variable block size files

### 2. uncommon (11 files)

Files with uncommon or exotic features of the FLAC format

- Uncommon bit depths (15 or 32 bits) - passes
- Uncommon sample rate (768kHz) - passes
- Uncommon block size (65535) or rice partition orders (15) - passes
- Changes to streaming settings (sample rate, number of channels, bit depth) - passes, one WAV file per format (see below)
- Files with no STREAMINFO, starting at a frame header (10) or with unparsable data before the first frame (11) - passes

The four files whose format changes have no MD5, and ffmpeg's single WAV resamples and remixes the whole stream to its first format, so it can't serve as the reference. The test script runs `flac_to_wav --split-on-format-change`, cuts the FLAC file at the frames where the format changes (confirming each frame boundary by its CRC-16), and compares each WAV segment with ffmpeg's decode of the matching piece. It also writes the MD5 RFC 9639 defines (computed from ffmpeg's decode of each piece) into a copy of each file, and checks that `flac_to_wav` verifies it straight through the changes and rejects it once altered, and that without the flag `flac_to_wav` stops and names it.

Files 10 and 11 have no `fLaC` marker, STREAMINFO or MD5; their decodes are compared with ffmpeg's, sample rate and channel count included. The script passes `--sync-search-limit` on every native decode, which file 11 needs to skip its leading data. It also checks the default without the option: file 10 decodes the same, file 11 is rejected (error -16), and input with no FLAC stream at all fails rather than producing an empty WAV.

Every mode runs the categories `--categories` selects (all three by default; CI runs `subset,uncommon`, and `faulty` too in its native normal decode). Streaming and partial output leave out faulty files, which have no valid decode to compare with. The Ogg passes take the subset files when `subset` is selected and the four format-change files when `uncommon` is (ffmpeg stream copies, one frame per packet).

### 3. faulty (11 files)

Files with invalid data or corruption

- `FAULTY_REJECTIONS` in the script lists the six files the decoder rejects, each with its error code. A listed file that decodes, or fails any other way (a crash, a timeout, another code), is a failure, and so is any other file that doesn't decode. Update the list when the decoder changes on purpose
- The other five decode: their errors are in metadata the decoder doesn't rely on
- Files 03 and 04 state the wrong bit depth or channel count in STREAMINFO. The decoder reports the frames' format at the first frame and decodes them; both pass MD5 verification
- File 11's Vorbis comment block declares the wrong length, so the decoder reads audio bytes as the next metadata block header. That header has the forbidden type 127, and the decoder rejects the file (`Error code: -1`, a bad header)

## Interpreting Test Results

### Primary Test Results (MD5-based)

#### PASS - MD5 verified

- Computed MD5 matches header signature
- Cryptographically verified bit-perfect decode
- Most reliable test result

#### PASS - MD5 verified + matches ffmpeg

- MD5 matches header signature
- Also matches ffmpeg output
- Highest confidence result (dual validation)

#### FAIL - MD5 mismatch

- Computed MD5 does not match header signature
- Decoder bug, needs investigation

#### PASS - Matches ffmpeg (no MD5 in file)

- No MD5 signature available in FLAC header
- Falls back to ffmpeg comparison
- Correct decode (secondary validation)

### Other Results

#### PASS - Rejected with error code N, as expected

- A faulty file that `FAULTY_REJECTIONS` lists, rejected with the code listed there

#### FAIL - Error code N, expected a decode

- Our decoder rejected a file it should decode
- May indicate missing feature support or decoder bug

#### FAIL - Crash or sanitizer report, or no error code

- The decoder crashed or timed out instead of rejecting the file

#### FAIL - No MD5 available and ffmpeg failed

- Nothing to validate the output against
- Manual inspection needed

## Troubleshooting Tests

### "Error: flac_to_wav not found"

```bash
# Build the decoder first
cmake -B build
cmake --build build
```

### "Error: Test files not found"

```bash
# Clone the test files from the microFLAC root
cd ../..
git clone --depth 1 https://github.com/ietf-wg-cellar/flac-test-files.git test/flac-test-files
cd host_examples/flac_to_wav
```

### "Error: ffmpeg not found"

```bash
# On macOS:
brew install ffmpeg

# On Ubuntu/Debian:
sudo apt-get install ffmpeg

# On Windows:
# Download from https://ffmpeg.org/download.html
```

### "Error: flac not found" (Ogg FLAC tests only)

```bash
# On macOS:
brew install flac

# On Ubuntu/Debian:
sudo apt-get install flac

# On Windows:
# Download from https://xiph.org/flac/download.html
```

### Test suite runs but all tests fail

- Check that `flac_to_wav` is built: `ls build/flac_to_wav`
- Try running manually: `./build/flac_to_wav "../../test/flac-test-files/subset/01 - blocksize 4096.flac" test.wav`
- Check console output for error messages

## Current Test Results

As of the latest run, the decoder achieves:

- **86/86 tests passing (100%)**
- **All 64 subset files pass** (100%) - all with MD5 verification
- **All 11 uncommon files pass**, including the four with mid-stream format changes and the two with no STREAMINFO (10 starts at a frame; 11 needs `--sync-search-limit`, which the script passes on every native decode)
- **All 11 faulty files pass**: 5 decode with MD5 verification, and 6 are rejected with their expected error codes

## Ogg FLAC Test File Generation

The test suite generates Ogg FLAC (`.oga`) files from the native FLAC test files for Ogg FLAC testing.
Generated files are cached in `test_results/ogg_flac_files/` and reused across runs.

**Why not just use ffmpeg?**

- `ffmpeg -c:a flac` (re-encode) zeros out the MD5 signature, preventing MD5 verification.
- `ffmpeg -c:a copy` (stream copy) preserves the MD5 but produces a malformed Ogg container
  for file 27 ("old format variable blocksize file created with Flake 0.11"). It sets
  incorrect continuation flags and generates backwards granule positions, violating RFC 3533.

**Conversion strategy:**

1. **`flac --ogg`** (primary): Re-encodes to Ogg FLAC while preserving the MD5 signature
   in STREAMINFO, enabling MD5 verification of decoded output.
2. **`ffmpeg -c:a copy`** (fallback): Stream-copies the FLAC data into an Ogg container
   without re-encoding. Used for files the `flac` CLI cannot handle.

Neither tool can correctly convert all 64 files on its own, so both are needed.

The `flac` CLI (reference encoder v1.5.0) cannot convert 3 of the 64 subset test files:

| File | Reason |
|------|--------|
| 45 - no total number of samples set | `flac` requires known total samples for Ogg encoding |
| 49 - Extremely large PADDING | Triggers `FLAC__STREAM_ENCODER_FRAMING_ERROR` |
| 52 - Extremely large APPLICATION | Triggers `FLAC__STREAM_ENCODER_FRAMING_ERROR` |

## Customizing Tests

Edit `test_flac_decoder.py` to:

- Test specific file categories: pass `--categories` (for example `subset,uncommon`), or change the `TEST_CATEGORIES` default
- Change timeout for slow systems: Adjust `timeout=` parameter in `run_command()`
- Test against different reference decoder: Replace ffmpeg commands
- Add custom validation logic

## Further Reading

- [FLAC Format Specification](https://xiph.org/flac/format.html)
- [FLAC Test Files Repository](https://github.com/ietf-wg-cellar/flac-test-files)
- [RFC 9639: FLAC Specification](https://www.rfc-editor.org/rfc/rfc9639.html)
