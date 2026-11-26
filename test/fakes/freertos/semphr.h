#pragma once
#include "FreeRTOS.h"
#include <chrono>

struct StaticSemaphore_t {
    std::timed_mutex mutex;
};
using SemaphoreHandle_t = StaticSemaphore_t*;
namespace supramatic_fake {
inline bool semaphore_create_failure{};
}
inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t* storage) {
    return supramatic_fake::semaphore_create_failure ? nullptr : storage;
}
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks) {
    return (ticks ? semaphore->mutex.try_lock_for(std::chrono::milliseconds(ticks))
                  : semaphore->mutex.try_lock())
               ? pdTRUE
               : pdFALSE;
}
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {
    semaphore->mutex.unlock();
    return pdTRUE;
}
