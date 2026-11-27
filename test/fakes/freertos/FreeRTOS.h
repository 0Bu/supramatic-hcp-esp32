#pragma once
#include <cstdint>
#include <mutex>
using TickType_t  = uint32_t;
using BaseType_t  = int;
using UBaseType_t = unsigned;
using StackType_t = uint8_t;
struct StaticTask_t {
    uint8_t data[64];
};
struct StaticQueue_t {
    uint8_t data[64];
};
inline constexpr BaseType_t pdTRUE  = 1;
inline constexpr BaseType_t pdFALSE = 0;
inline constexpr BaseType_t pdPASS  = pdTRUE;
#define pdMS_TO_TICKS(ms) (ms)
using portMUX_TYPE = std::recursive_mutex;
#define portMUX_INITIALIZER_UNLOCKED                                                               \
    {}
#define portENTER_CRITICAL(p) ((p)->lock())
#define portEXIT_CRITICAL(p) ((p)->unlock())
