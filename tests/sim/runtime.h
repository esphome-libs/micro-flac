// What the simulated programs share: the simulator's services, two heaps, and the C++ runtime's few
// functions. Include it in one file.
#pragma once

#include "esp_heap_caps.h"

#include <cstdarg>
#include <cstring>
#include <new>

// Simulator services (xtensa_sim.cpp, Simulator::service())
enum Service : uint32_t {
    SERVICE_EXIT = 0,
    SERVICE_ARG = 1,      // a3 = index; returns the value
    SERVICE_PROFILE = 2,  // a3 = 1 on, 0 off
    SERVICE_RESULT = 3,   // a3 = name, a4 = low word, a5 = high word
    SERVICE_FATAL = 4,    // a3 = message
};

extern "C" uint32_t sim_service(uint32_t op, uint32_t a, uint32_t b, uint32_t c);
#if defined(__XTENSA__)
__asm__(".section .text.sim_service,\"ax\"\n"
        ".align 4\n.global sim_service\n.type sim_service,@function\n"
        "sim_service:\n entry a1, 32\n simcall\n retw\n .size sim_service, .-sim_service\n.text\n");
extern "C" uint32_t crc32_le(uint32_t crc, const uint8_t* data, uint32_t len);  // ROM
#else
__asm__(".section .text.sim_service,\"ax\"\n.global sim_service\n"
        ".type sim_service,@function\nsim_service:\n ecall\n ret\n.text\n");
static uint32_t crc32_le(uint32_t crc, const uint8_t* data, uint32_t len) {
    crc = ~crc;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1)));
        }
    }
    return ~crc;
}
#endif

[[noreturn]] static void fatal(const char* why) {
    sim_service(SERVICE_FATAL, reinterpret_cast<uint32_t>(why), 0, 0);
    while (true) {}
}

static void result(const char* name, uint64_t value) {
    sim_service(SERVICE_RESULT, reinterpret_cast<uint32_t>(name), static_cast<uint32_t>(value),
                static_cast<uint32_t>(value >> 32));
}

static uint32_t arg(uint32_t index) {
    return sim_service(SERVICE_ARG, index, 0, 0);
}

// Moves the PSRAM heap, for another placement of the buffers in the cache
static void set_heap_offset(uint32_t offset);

static uint32_t cycles() {
    uint32_t c;
#if defined(__XTENSA__)
    __asm__ __volatile__("rsr.ccount %0" : "=a"(c));
#else
    __asm__ __volatile__("rdcycle %0" : "=r"(c));
#endif
    return c;
}

// Two heaps that count what is in use. Blocks are never reused; 8 bytes before each block hold its
// size and heap.
struct Heap {
    uint32_t next = 0, end = 0, used = 0, peak = 0;
};
#if defined(SIM_ESP32)
static Heap g_dram{0x3FFB8000, 0x3FFF0000};
static Heap g_psram{0x3F800000, 0x3FC00000};
#else
static Heap g_dram{0x3FCA0040, 0x3FCE9710};
static Heap g_psram{0x3CA00000, 0x3DF00000};
#endif

static void set_heap_offset(uint32_t offset) {
    g_psram.next += offset;
}

static void* take(Heap& h, size_t size) {
    const uint32_t p = ((h.next + 15) & ~15U) + 16;
    if (p + size > h.end) {
        return nullptr;
    }
    h.next = p + static_cast<uint32_t>(size);
    reinterpret_cast<uint32_t*>(p)[-1] = static_cast<uint32_t>(size);
    reinterpret_cast<Heap**>(p)[-2] = &h;
    h.used += size;
    h.peak = h.used > h.peak ? h.used : h.peak;
    return reinterpret_cast<void*>(p);
}

#if defined(SIM_REUSE_HEAP)
// For tests that allocate a lot: every block is PSRAM, a power of two bytes, and reused
static void* g_free_blocks[32];

extern "C" void* malloc(size_t size) {
    const uint32_t bits = 32 - __builtin_clz(static_cast<uint32_t>(size) | 15);
    void* const p = g_free_blocks[bits];
    if (p != nullptr) {
        g_free_blocks[bits] = *static_cast<void**>(p);
        return p;
    }
    uint32_t* const block = static_cast<uint32_t*>(take(g_psram, (size_t{1} << bits) + 16));
    if (block == nullptr) {
        fatal("out of memory");
    }
    block[0] = bits;
    return block + 4;
}
extern "C" void free(void* p) {
    if (p != nullptr) {
        const uint32_t bits = static_cast<uint32_t*>(p)[-4];
        *static_cast<void**>(p) = g_free_blocks[bits];
        g_free_blocks[bits] = p;
    }
}
extern "C" void* heap_caps_malloc(size_t size, uint32_t /*caps*/) {
    return malloc(size);
}
extern "C" void heap_caps_free(void* p) {
    free(p);
}
#else
extern "C" void* heap_caps_malloc(size_t size, uint32_t caps) {
    return take((caps & MALLOC_CAP_SPIRAM) ? g_psram : g_dram, size);
}
extern "C" void heap_caps_free(void* p) {
    if (p != nullptr) {
        static_cast<Heap**>(p)[-2]->used -= static_cast<uint32_t*>(p)[-1];
    }
}
// CONFIG_SPIRAM_USE_CAPS_ALLOC, as the benchmarks set it: malloc() is internal RAM only
extern "C" void* malloc(size_t size) {
    return heap_caps_malloc(size, MALLOC_CAP_INTERNAL);
}
extern "C" void free(void* p) {
    heap_caps_free(p);
}
#endif

extern "C" void* heap_caps_malloc_prefer(size_t size, size_t num, ...) {
    va_list args;
    va_start(args, num);
    void* p = nullptr;
    for (size_t i = 0; i < num && p == nullptr; i++) {
        p = heap_caps_malloc(size, va_arg(args, uint32_t));
    }
    va_end(args);
    return p;
}
void* operator new(size_t size) {
    return malloc(size);
}
void* operator new[](size_t size) {
    return malloc(size);
}
void operator delete[](void* p) noexcept {
    free(p);
}
void operator delete(void* p) noexcept {
    free(p);
}
void operator delete(void* p, size_t /*size*/) noexcept {
    free(p);
}
extern "C" void abort() {
    fatal("abort()");
}
extern "C" int* __errno() {
    static int e;
    return &e;
}

// Spares linking the unwinder
extern "C" void __gxx_personality_v0() {}
namespace std {
void __throw_length_error(const char* why) {
    fatal(why);
}
void __throw_bad_alloc() {
    fatal("bad_alloc");
}
void __throw_bad_array_new_length() {
    fatal("bad_array_new_length");
}
}  // namespace std

extern "C" void sim_main();
#if defined(__XTENSA__)
#define SIM_CALL "call8"
#else
#define SIM_CALL "call"
#endif
__asm__(".section .text.sim_start,\"ax\"\n.align 4\n.global sim_start\n.type sim_start,@function\n"
        "sim_start:\n " SIM_CALL " sim_main\n.size sim_start, .-sim_start\n.text\n");
