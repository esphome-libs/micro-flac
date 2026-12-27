// Simulator stand-in for ESP-IDF's sdkconfig.h (see ../../README.md)
#pragma once
// Chips before revision 3.0: the assembly puts a memw after every store
#define CONFIG_SPIRAM_CACHE_WORKAROUND 1
