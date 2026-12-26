// Simulator stand-in for FreeRTOS (see ../../../README.md): no second task runs
#pragma once
#include <cstdint>
#define pdMS_TO_TICKS(ms) (ms)
