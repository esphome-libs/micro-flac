# PIE Kernel Test

Checks the encoder's PIE assembly on the chip: `src/xtensa/*_pie_xtensa.S` on an ESP32-S3 (with PSRAM, which holds the encode test's buffers) and `src/riscv/` on an ESP32-P4. The kernels have no host build, so this is their correctness test. ESP32-P4 chips before revision 3.0 run a different build of the kernels, so a change to them needs a run on each kind.

## What It Checks

- Every kernel against a C++ reference: random inputs at each alignment, length and bit depth the encoder can pass, including the values at which a lane saturates or a Rice code outgrows a word
- Whole encodes with the kernels switched off and on: 1, 2, 3, 6 and 8 channels, 8 to 32 bits, block sizes 16 to 4096, with and without LPC, the stereo search and Rice partitioning. The two outputs must be byte-identical, and no lane of the scan's sums may fill up, which the output alone rarely shows
- All of it while a second task on the same core, which also uses PIE, preempts the test every millisecond: ESP-IDF v5.5 does not carry every PIE register across a context switch, and a kernel that depends on one it loses fails here
- Kernel speeds in cycles per sample, and the stack an encode uses with the kernels off and on

The app builds the library with `MICRO_FLAC_PIE_TEST_SWITCH`, which adds the runtime switch (`micro_flac_pie_off`) and the lane check (`micro_flac_pie_lane_full`) that the comparison needs. Normal builds have neither.

## Building and Running

```bash
cd examples/test_pie_asm
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build   # or esp32p4
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor

# ESP32-P4 before chip revision 3.0 (v0.x/v1.x, such as the early eval boards)
idf.py -B build/esp32p4_rev1 -DSDKCONFIG=build/esp32p4_rev1/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4_rev1" set-target esp32p4 build
```

The run takes about two minutes on an ESP32-P4, longer on an ESP32-S3, and ends with `ALL TESTS PASSED` or `SOME TESTS FAILED`, each failure on its own `FAIL:` line.
