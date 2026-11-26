#pragma once
#include "FreeRTOS.h"
struct FakeQueue;
using QueueHandle_t = FakeQueue*;
QueueHandle_t xQueueCreateStatic(UBaseType_t, UBaseType_t, uint8_t*, StaticQueue_t*);
BaseType_t    xQueueOverwrite(QueueHandle_t, const void*);
BaseType_t    xQueueReceive(QueueHandle_t, void*, TickType_t);
BaseType_t    xQueuePeek(QueueHandle_t, void*, TickType_t);

BaseType_t  xQueueReset(QueueHandle_t);
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t);
