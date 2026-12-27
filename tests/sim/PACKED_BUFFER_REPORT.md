# Packed decode buffer: results

The decoder's change from a frame-wide `int32_t` buffer to a working slice and packed samples, against `main` at c4716c5,
December 2026. `src/README.md` (Sample Buffers) describes the design. The speeds under "Speed, simulated" and "Slice size" were
predicted before the boards ran.

## Measured

An ESP32 rev 1.0, an ESP32-S3 rev 0.2 and an ESP32-P4 rev 1.3, with `examples/decode_benchmark` built from `main` and with
the change. Change in decode time, frame buffer in PSRAM unless noted:

| Board, clip and output | CRC off | CRC on | Simulated, CRC on |
| --- | --- | --- | --- |
| ESP32, 16-bit (mean of 4 code placements) | **-38%** (-41 to -37) | **-40%** (-42 to -39) | -37% |
| ESP32, 16-bit, internal RAM | +6.5% | +6.0% | +7% |
| S3, 16-bit | +0.5% | -0.2% | -0.2% |
| S3, 24-bit (first 14 s) | +0.4% | +0.3% | +0.3% |
| S3, 24-bit, `int32_t*` output | **+8.7%** | **+8.3%** | +7.9% |
| S3, 16-bit, internal RAM | +3.5% | +3.4% | +3.3% |
| P4, 16-bit | +0.8% | +0.9% | +3.5% instructions |
| P4, 24-bit | +1.5% | +1.5% | +3.7% instructions |
| P4, 24-bit, `int32_t*` output | +4.0% | +4.0% | not run |

- The ESP32 goes from 12.9x to 21.7x real time with CRC checking, and from 15.3x to 24.9x without.
- Input in 500- and 1000-byte chunks changes by about the same. In 4-byte chunks the new decoder is 4% to 10% faster on the
  S3 and P4 and 25% on the ESP32; in 1-byte chunks 7% to 13% and 18%.
- `examples/test_lpc_asm` passes on the ESP32 and the S3, with a second task overwriting the MAC16 registers.

### The ESP32's short blocks and code layout

The first version took 309 ms for the 16-bit clip with 192-sample blocks, against 232 on `main` and 293 for the release (means of 7
placements, CRC on). Its cache has 32 KB, two lines per set, for code, tables and PSRAM data together. The `int64_t` code for
33-bit side channels, 8 KB, lay among the code that every frame runs. A long block pays for reloading that code once in
thousands of samples, a short one every 192. With the decoder's code in IRAM the clip took 182 ms, with the frame buffer in internal
RAM 197.

That code and `read_header()` are now in `FLAC_COLD_SECTION` and `FLAC_COLD_INSTANCE` (`compiler.h`): 215 ms. Collecting the
hot functions in one section as well was worse: 238 ms, 355 at its worst placement.

Placement matters as much as the code here: 200 to 275 ms for `main`, 253 to 328 for the release. `esp32_pad1..3` used to shift only
the functions after the decoder, so the ranges in the first table are too narrow.

### Other formats, and against the last release

Whole frames, CRC on, frame buffer in PSRAM. The ESP32's figures are means of 2 code placements, 7 for short blocks,
and include the layout fix below; the S3 was measured again with it (no change), the P4 was not, as the fix is for Xtensa only. "Release" is v0.5.2, the last one
published; the v0.5.3 draft has the same decoder code.

| Clip | S3 vs main | S3 vs release | P4 vs main | P4 vs release | ESP32 vs main | ESP32 vs release |
| --- | --- | --- | --- | --- | --- | --- |
| 16-bit stereo | -0.2% | -35% | +0.9% | -6% | -40% | -47% |
| 24-bit stereo, 6 s | +0.9% | -33% | +2.5% | -6% | -15% | -26% |
| 32-bit stereo | -19% | -57% | -3% | -22% | -7% | -34% |
| 16-bit 5.1 | -31% | -82% | -9% | -35% | -32% | -73% |
| 24-bit 5.1 | -19% | -72% | -10% | -28% | -14% | -61% |
| 16-bit mono | +4.4% | -32% | +3.7% | -3% | -12% | -29% |
| 16-bit, 192-sample blocks | +2.9% | -25% | +2.9% | -6% | -7% | -27% |
| 24-bit, 192-sample blocks | +3.2% | -25% | +3.2% | -7% | 0% | -20% |

- With CRC on, every case measured on the ESP32 and the S3 is faster than the release, at every input chunk size and code placement.
- ESP32, blocks of 384 to 1152 samples: 10% to 20% faster than the release. Against `main` they are about even: +2% to +13% in the mean of 2
  placements, -4% to -12% in a third. 2304 samples: 33% and 21% faster.
- 24-bit audio padded to 32 bits, with joint stereo (its side channel is a 33-bit one with wasted bits): 31% faster than `main` on the ESP32;
  15% on the S3, simulated.
- 16-bit stereo in internal RAM against the release: S3 -34%, ESP32 -22%.
- P4 against the release with CRC off: 16- and 24-bit stereo, mono and 24-bit short blocks +1% to +3%, `int32_t*` output +4%. With
  CRC on and 100-byte input chunks: +0.8% (16-bit), +1.6% (24-bit), +3.6% (`int32_t*`).
- Sample buffers are larger than the release's for 32-bit mono and for 32-bit stereo without joint-stereo frames (2.2 KB), and for
  short blocks (up to 1 KB): up to 544 samples in 16-bit stereo, 1088 in 16-bit mono and 24-bit stereo, 2176 in 24-bit mono.

## Memory (4096-sample blocks)

| Stream | Before | After |
| --- | --- | --- |
| 16-bit stereo | 32.0 KB | 18.1 KB |
| 24-bit stereo | 32.0 KB | 26.1 KB |
| 16-bit 5.1 | 96.0 KB | 50.1 KB |
| 24-bit 5.1 | 96.0 KB | 74.1 KB |
| 32-bit stereo with a side channel | 64.0 KB | 36.3 KB |

The slice prefers internal RAM, so the default PSRAM
setup now uses 2.1 KB of internal RAM where it used none (`PSRAM_ONLY` keeps it in PSRAM). The decoder object grows from
340 to 344 bytes, and flash by about 4 KB (S3 +4.1, ESP32 +4.4, P4 +3.9, whole images).

`FLAC_MALLOC`'s last resort, `MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT`, can return IRAM on the ESP32.
That was slow for `int32_t` samples, but the 1- and 2-byte stores of a packed buffer would fault there. The fallback
is gone, so an ESP32 with only IRAM left now gets `MEMORY_ALLOCATION`.

## Speed, simulated

Change in decode time against `main`. CRC on, full-frame input, frame buffer in PSRAM unless noted.

| Stream | ESP32-S3 | ESP32 | ESP32-P4, instructions only |
| --- | --- | --- | --- |
| 16-bit stereo, benchmark clip | -0.2% (CRC off +0.6%) | -37% (CRC off -35%) | +3.5% * |
| 24-bit stereo | +0.3% (CRC off +1.5%) | -16% (CRC off -8%) * | +3.7% * |
| 24-bit stereo, `int32_t*` output | **+7.9%** | not run | not run |
| 16-bit 5.1 * | -19% | -36% | +3.5% |
| 24-bit 5.1 * | -3.5% | not run | +4.8% |
| 32-bit stereo * | -9% | not run | +2.1% |
| 16-bit mono * | +4.0% | -8% (-18 to +4) | +3.8% |
| Blocks of 192, 16 and 24-bit * | +2.5%, +3.0% | +5% (-35 to +69), not run | +3.8%, not run |
| Blocks of 576, 16 and 24-bit * | +4.0%, +3.7% | 0% (-29 to +26), +6% (-18 to +32) | not run, +4.4% |
| Internal RAM, 16 and 24-bit stereo | +3.3%, +3.7% | +7%, +8% * | not run |
| 1000-byte input, 16 and 24-bit | +0.2%, +1.0% | -41% *, not run | not run |
| 100-byte input, 16 and 24-bit | -1.5%, -1.5% | -36% *, not run | not run |

\* 3 to 6 second clips cut from the benchmark clips; the others are the whole clips.

On the ESP32 the benchmark clip goes from 12.9x to about 20.5x real time with CRC checking, and 15.3x to 23.6x without.
A second cache model that fits the measurements about as well gives -36% instead of -37%. Ranges in brackets
are over placements of the code in flash: **for short blocks on the ESP32, the simulation cannot tell a gain from a loss.**

### How far to trust the simulators

[README.md](README.md) has the tables.

- **S3**: one fitted constant. `main` comes out within 1.6% of the README's full-frame and 500- to 1000-byte results,
  and 3% to 4% slow at 100 bytes.
- **ESP32**: three fitted constants. All 12 README results, over four clock settings, come out within 4%. It then
  predicted this change as -37%, and the board gave -40%.
- **P4**: instruction counts only. It has no cache model, so it cannot show any gain from the smaller buffer.

### Slice size

Cycles per sample, simulated, CRC on, first 50 frames:

| Slice | S3 16-bit | S3 24-bit | S3 5.1 | ESP32 16-bit | ESP32 24-bit |
| --- | --- | --- | --- | --- | --- |
| 128 | 50.1 | 78.4 | 48.4 | 100.7 | 222.4 |
| 256 | 48.1 | 76.3 | 46.7 | 97.8 | 219.7 |
| 352 | 47.6 | 75.8 | 46.2 | 97.0 | 219.1 |
| **512** | 47.1 | 75.2 | 45.8 | 96.4 | 218.6 |
| 768 | 46.9 | 75.0 | 45.6 | 96.2 | 218.6 |
| 1024 | 46.6 | 74.7 | 45.4 | 95.2 | 217.9 |

A slice costs about 500 cycles however long it is. 512 is where that stops mattering: 1024 gains 1% or less for 2 KB more.
512 also divides the usual blocks and Rice partitions evenly, which 352 does not.

## Correctness

The old and new decoders ran in lockstep: same samples, result codes, `bytes_consumed`, pending counts and stream
info, and nothing written outside what was decoded.

- Random valid streams, also checked against the samples they were made from, and corrupted copies: about 90,000 stream
  decodes of the final code, and more of earlier versions.
  They cover all four stereo modes at full scale, LPC orders 1 to 32, fixed 0 to 4, escapes, wasted bits, depths 4 to 32,
  1 to 8 channels, blocks from 1 sample, format changes, and streams without STREAMINFO.
- Every two-part split of 150 short streams (320,000 decodes), which includes every byte around the slice boundaries.
- `test/flac-test-files` and the benchmark clips, native and Ogg, with corrupted copies.
- `test_flac_decoder.py --mode all`, which includes the partial-output tests, three times with sanitizers: plain, `FLAC_SOFT_CLZ`, and the Xtensa C++ paths. No
  failures.
- libFuzzer on the existing corpus, two runs of just under a minute with 4 and 7 workers: clean.
- Failed allocations report `MEMORY_ALLOCATION` and decoding goes on.
- The byte-order-independent loops, by forcing them on this Mac. Not run on a big-endian machine.
- **In the simulator, on the code as compiled for the S3 and the ESP32**: the checks of `examples/test_lpc_asm`, the windowed Rice
  loop's test, and random streams through the whole decoder.

Ten planted bugs are all caught by the repo's own tests. Six of the nine first tried were not, so there is a new one:
`tests/regression/test_random_streams.cpp`. An eleventh, in Xtensa-only code, was caught in the simulator.

## Tried and dropped

| Idea | Result (simulated) |
| --- | --- |
| Interleaved storage for every channel count | 16-bit 5.1 +43% on the ESP32, 24-bit 5.1 +21% on the S3: each channel's pass walks the whole frame |
| Planar storage for stereo too | S3 +6% to +9%, against +1% to +2% interleaved. The ESP32 gained 6 points more on 24-bit |
| First plain packing loops, 352-sample slices | S3 +5% to +6%, fixed by loading in groups and 512-sample slices |

One idea is left out because it would speed up `main` as well: unrolling the loop that joins split samples after the MAC16
split loop takes another 2.3% off 24-bit decoding on the S3 (simulated; nothing on the ESP32).

## PSRAM on the ESP32 before revision 3.0

These chips lose a store to PSRAM when an interrupt evicts its cache line at the wrong moment, and the compiler's default
workaround (`memw`) does not cover every case. `board/verify_main.cpp` provokes that on the rev 1.0 board: a timer interrupt evicts the
PSRAM lines that the interrupted code's registers point to, alone or in pairs a few instructions apart, while the
other core writes to PSRAM.

| Under that stress | Result |
| --- | --- |
| A plain loop that stores and loads back at once | 1,603 stores lost in 26,726 interrupts |
| v0.5.2, `restore_lpc()` at order 2 | Lost stores in 191 of 29,389 runs |
| v0.5.2, a clip with LPC order 2 | 34 of 72 frames wrong |
| The new packing, stereo and restore loops, one at a time | None lost, with 410,000 interrupts in them |
| The new decoder, 13 clips, each frame against the reference decoder | Every frame right |

The new decoder ran with its working slice in internal RAM and, with `PSRAM_ONLY`, in PSRAM (single interrupts only).
v0.5.2 loses stores because its LPC assembly had no fences. The S3 and the P4 don't have this fault; the same check, with random lines
evicted, passes there too.
