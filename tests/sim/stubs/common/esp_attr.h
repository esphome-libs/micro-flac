// Simulator stand-in for ESP-IDF's esp_attr.h (see ../../README.md)
#pragma once
#define DRAM_ATTR __attribute__((section(".data.dram")))
