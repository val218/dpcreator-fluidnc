#pragma once

#include <stdint.h>
#include <stdbool.h>

uint32_t stepTimerInit(bool (*fn)(void));

void stepTimerStop();
void stepTimerSetTicks(uint32_t ticks);
// Timer ticks since the last alarm (the counter auto-reloads to 0 there).
// For engines whose ISR can run longer than its next period (RMT_Queued):
// the next alarm is then set relative to this, so it is never in the past.
// ESP-IDF 5 (ESP32-S3) only.
uint32_t stepTimerCount();
void stepTimerStart();
