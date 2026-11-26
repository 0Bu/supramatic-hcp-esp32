#pragma once
#include_next "freertos/task.h"
inline constexpr TickType_t portMAX_DELAY = 0xffffffff;
uint32_t                    ulTaskNotifyTake(BaseType_t, TickType_t);
void                        xTaskNotifyGive(TaskHandle_t);
