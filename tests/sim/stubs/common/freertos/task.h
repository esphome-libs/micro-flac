// Simulator stand-in for FreeRTOS (see ../../../README.md): no second task runs
#pragma once
[[noreturn]] void sim_test_end();
static inline int uxTaskPriorityGet(void*) {
    return 0;
}
static inline int xPortGetCoreID() {
    return 0;
}
static inline void vTaskDelay(int ticks) {
    if (ticks == 5000) {
        sim_test_end();
    }
}
template <typename... Args>
static void xTaskCreatePinnedToCore(Args...) {}
