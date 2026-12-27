# Speed without a board

Runs the decoder, as compiled for the chip, on a host and estimates its speed. Confirm on a board
before relying on a result: see [On a board](#on-a-board). [PACKED_BUFFER_REPORT.md](PACKED_BUFFER_REPORT.md) has the results it was
made for.

```sh
./run_sim.py                                    # the working tree, 16-bit clip, ESP32-S3
./run_sim.py main .                             # compare commits or directories with the working tree
./run_sim.py --chip esp32 --memory internal main .
./run_sim.py --clip clip_24bit --chunk 0,1000,100 main .
./run_sim.py --define MICRO_FLAC_DECODE_SLICE_SAMPLES=256 .
./run_sim.py --profile .                        # where the time goes, by function
./run_tests.py --chip esp32                     # LPC assembly, Rice window and random streams
```

It needs a host C++ compiler, and ESP-IDF 5.5 with its toolchains and ROM ELFs. Nothing here opens a port.

`xtensa_sim.cpp` comes from micro-alac (`tests/compare/sim_s3`), with the MAC16 instructions, separate flash
and PSRAM costs, and the ESP32 added. It executes the program and the ROM functions it calls bit for bit, and
stops at an instruction it does not know. `decode_main.cpp` is `examples/decode_benchmark`'s decode loop, with the
same buffers in the same memories. The cycles are a model: one per instruction, plus result latencies, taken
branches, register window spills and cache misses.

## ESP32-S3

Every value is micro-alac's, except the cost of a cache line from flash, 150 cycles: fitted to the README's
16-bit, full-frame, CRC-off time. The other results of `main` (c4716c5) against the tables in
`examples/decode_benchmark/README.md`:

| Clip and output | Input | CRC off | CRC on |
| --- | --- | --- | --- |
| 16-bit | full frames | fitted | +0.8% |
| 16-bit | 1000, 500 bytes | +0.6%, +1.0% | +0.4%, +0.8% |
| 16-bit | 100 bytes | +3.9% | +3.2% |
| 24-bit | full frames | -1.6% | -0.1% |
| 24-bit | 1000, 500 bytes | -1.1%, -0.3% | -1.2%, -0.7% |
| 24-bit | 100 bytes | +4.3% | +3.3% |
| 24-bit, 32-bit output | full frames | | -0.1% |

It gives internal RAM a gain of 4% to 5% at 16 bits and 6% to 7% at 24, where the README has 4% and 8%.

## ESP32

One 32 KB, 2-way cache with 32-byte lines for code, constants and PSRAM; the LX6's measured
latencies (loads 3, taken branches 3, `memw` 5 cycles); and the esp32 build,
with the compiler's PSRAM fences. Three values are fitted to the README's 80 MHz DIO results: 517 cycles for a line
from flash, 430 for one from PSRAM and 230 to write one back. The other clock settings scale the fitted costs by the
length of the bus transfer (307 for a line from QIO flash; 973, 670 and 446 at 40 MHz), so they test the model:

| Frame buffer | Flash, PSRAM | CRC off: simulated, measured | CRC on |
| --- | --- | --- | --- |
| Internal | DIO 80 | 885, 885 ms (fitted) | 948, 929 |
| Internal | QIO 80 | 802, 804 | 850, 840 |
| Internal | DIO 40 | 1066, 1064 | 1163, 1119 |
| PSRAM | DIO 80, 80 | 1952, 1948 (fitted) | 2320, 2326 (fitted) |
| PSRAM | QIO 80, 80 | 1809, 1796 | 2110, 2098 |
| PSRAM | DIO 40, 40 | 2949, 3030 | 3593, 3704 |

The measured values are the README's speeds, which have three digits, turned into times. A model whose
write-backs stop the core (`--sim "--dmiss 330 --writeback_async 0"`) fits about as well, so check with both.

**Code placement moves ESP32 results, as it does on the chip**, by up to tens of percent for streams with short blocks.
`run_sim.py` therefore averages over 6 placements of the code and buffers there (`--placements`) and prints the
range of the change. With blocks of 4096 samples the range is a few percent.

## ESP32-P4

`riscv_sim.cpp`, also micro-alac's, counts instructions of the build for chips before revision 3 (no Zbb). No caches,
no timing, not calibrated: compare instruction counts only.

## On a board

In an ESP-IDF 5.5 shell, in `board/`, for the same configuration of `main` (or `BASE=commit`) and the working tree:

```sh
./ab_build.sh esp32                             # its header lists the configurations
PORT=/dev/ttyUSB0 ./ab_run.sh - esp32
./compare.py esp32                              # VARIANTS=release above, and --from release, for the last release
```

An image takes about 170 MB in `build/board/`. For the ESP32, compare several code placements (`esp32_pad1..3`).

The benchmark does not check its output. The `verify` images do: they compare every frame of the clips in `build/clips_verify/`
(yours to choose, 2 MB in all; needs `flac` and `metaflac`) with the reference decoder's, while cache lines are evicted
from under the decoder.

```sh
VARIANTS="release new" ./ab_build.sh esp32_verify
PORT=/dev/ttyUSB0 VARIANTS="release new" ./ab_run.sh - esp32_verify
```

On an ESP32 before revision 3.0, "control, stress" must report lost stores, and v0.5.2 must fail on a clip with LPC order 2
(`flac -l 2` on two sine waves with a little noise). If they don't, a pass proves nothing.

## Not modelled

Interrupts, the second core, DMA and other tasks using the cache. In `run_tests.py` no second task overwrites the MAC16
registers either, so `examples/test_lpc_asm` on a board stays the real check of the assembly.
