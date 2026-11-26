#pragma once
#include "freertos/FreeRTOS.h"
struct StaticSemaphore_t {
    bool given{};
};
using SemaphoreHandle_t = StaticSemaphore_t*;
inline SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* p) { return p; }
inline int               xSemaphoreTake(SemaphoreHandle_t p, unsigned) {
    if (!p->given) return pdFALSE;
    p->given = false;
    return pdTRUE;
}
inline void xSemaphoreGive(SemaphoreHandle_t p) { p->given = true; }
