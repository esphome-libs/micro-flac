// Simulator stand-in for ESP-IDF's esp_heap_caps.h (see ../../README.md)
#pragma once
#include <stddef.h>
#include <stdint.h>
#define MALLOC_CAP_32BIT (1 << 1)
#define MALLOC_CAP_8BIT (1 << 2)
#define MALLOC_CAP_DMA (1 << 3)
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_INTERNAL (1 << 11)
#ifdef __cplusplus
extern "C" {
#endif
void* heap_caps_malloc(size_t size, uint32_t caps);
void* heap_caps_malloc_prefer(size_t size, size_t num, ...);
void heap_caps_free(void* p);
#ifdef __cplusplus
}
#endif
