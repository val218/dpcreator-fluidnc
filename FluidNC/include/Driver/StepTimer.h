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
// The step timer's registers, for a motion-hang report: [0] counter (low
// 32 bits), [1] alarm value (low 32), [2] config (alarm enable, counter
// enable, auto-reload, ...), [3] interrupt enable, [4] raw, [5] status.
// ESP32 only; zeros where not implemented.
void stepTimerDiag(uint32_t* d);
