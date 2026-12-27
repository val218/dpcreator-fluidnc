// dpCREATOR - when something began, kept where 0 means "not running".
//
// "now | 1" was used for that, and for an even now it is 1 ms in the FUTURE:
// "now - since" is then about 49 days and every limit has already passed.
// Prepare failed at once with "the pendant did not show the preview", and the
// 1 s of standing still before a flash erase was skipped, every second time.
// This one is never 0 and never later than now.
#pragma once
#include <stdint.h>

__attribute__((always_inline)) static inline uint32_t stamp_ms(uint32_t now) {
    return (now - 1) | 1;
}
