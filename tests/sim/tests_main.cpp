// Runs tests in the simulator, on the code as compiled for the chip, one per run (argument 0):
// 0: examples/test_lpc_asm's checks of the LPC assembly. Without FreeRTOS there is no second task
//    overwriting the MAC16 registers, so only a board covers preemption.
// 1: tests/regression/test_rice_window.cpp, for the Xtensa instructions in bit_reader.h
// 2: tests/regression/test_random_streams.cpp, for the whole decoder
#define SIM_REUSE_HEAP
#include "runtime.h"

#include <cstdint>

static uint32_t g_lines = 0;
static uint32_t g_failed = 0;

// Enough of printf() to count the tests' lines, and those that say FAIL
extern "C" int printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const char* first = (format[0] == '%' && format[1] == 's') ? va_arg(args, const char*) : format;
    if (strncmp(first, "FAIL", 4) == 0) {
        g_failed++;
        if (g_failed <= 3) {  // The text and the arguments' words, in order
            result(first == format ? "FAILURE" : first, g_lines);
            for (uint32_t i = 0; i < 8 && first == format; i++) {
                result("argument", va_arg(args, uint32_t));
            }
        }
    }
    va_end(args);
    g_lines++;
    return 0;
}
extern "C" int puts(const char* text) {
    return printf(text);
}
extern "C" int putchar(int c) {
    return c;
}

#define main test_rice_window_main
#include "../regression/test_rice_window.cpp"
#undef main

#define main test_random_streams_main
#define STREAMS_PER_RUN arg(3)
#define STREAMS_SEED arg(4)
#include "../regression/test_random_streams.cpp"
#undef main

int test_rice_window() {
    return 0;  // test_lpc_asm calls it at its end; here it has a run of its own
}

#ifndef SIM_NO_LPC_TEST  // To run the other tests on a commit with another lpc.h
#define CONFIG_MICRO_FLAC_ENABLE_XTENSA_ASM 1
#define app_main lpc_test
#include "../../examples/test_lpc_asm/main/main.cpp"
#else
static void lpc_test() {}
#endif

[[noreturn]] void sim_test_end() {
    result("lines", g_lines);
    result("failed", g_failed);
    sim_service(SERVICE_EXIT, 0, 0, 0);
    while (true) {}
}

extern "C" void sim_main() {
    if (arg(0) == 0) {
        lpc_test();  // Ends where the test would go on repeating its summary
    }
    g_failed +=
        static_cast<uint32_t>(arg(0) == 1 ? test_rice_window_main() : test_random_streams_main());
    sim_test_end();
}
