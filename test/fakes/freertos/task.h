#pragma once
#include "FreeRTOS.h"
using TaskHandle_t   = void*;
using TaskFunction_t = void (*)(void*);
TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t, const char*, uint32_t, void*,
                                           UBaseType_t, StackType_t*, StaticTask_t*, BaseType_t);
BaseType_t   xTaskCreate(TaskFunction_t, const char*, uint32_t, void*, UBaseType_t, TaskHandle_t*);
void         vTaskDelete(TaskHandle_t);
void         vTaskDelay(TickType_t);

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t);

TaskHandle_t xTaskCreateStatic(TaskFunction_t, const char*, uint32_t, void*, UBaseType_t,
                               StackType_t*, StaticTask_t*);
