# ESP32-P4 PIE Kernel Test

Checks the encoder's ESP32-P4 PIE assembly (`src/riscv/`) on the chip. The kernels have no host build, so this is their correctness test. It needs an ESP32-P4. Chips before revision 3.0 run a different build of the kernels, so a change to them needs a run on each kind.

## What It Checks

- Every kernel against a C++ reference: random inputs at each alignment, length and bit depth the encoder can pass, including the values at which a lane saturates or a Rice code outgrows a word
- Whole encodes with the kernels switched off and on: 1, 2, 3, 6 and 8 channels, 8 to 32 bits, block sizes 16 to 4096, with and without LPC, the stereo search and Rice partitioning. The two outputs must be byte-identical
- All of it while a second task on the same core, which also uses PIE, preempts the test every millisecond: ESP-IDF v5.5 does not carry every PIE register across a context switch, and a kernel that depends on one it loses fails here
- Kernel speeds in cycles per sample, and the stack an encode uses with the kernels off and on

The app builds the library with `MICRO_FLAC_PIE_TEST_SWITCH`, which adds the runtime switch (`micro_flac_pie_off`) the comparison needs. Normal builds have no switch.

## Building and Running

```bash
cd examples/test_pie_asm
idf.py -B build/esp32p4 -DSDKCONFIG=build/esp32p4/sdkconfig set-target esp32p4 build
idf.py -B build/esp32p4 -p /dev/ttyUSB0 flash monitor

# ESP32-P4 before chip revision 3.0 (v0.x/v1.x, such as the early eval boards)
idf.py -B build/esp32p4_rev1 -DSDKCONFIG=build/esp32p4_rev1/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4_rev1" set-target esp32p4 build
```

The run takes about two minutes and ends with `ALL TESTS PASSED` or `SOME TESTS FAILED`, each failure on its own `FAIL:` line.
