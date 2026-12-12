#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern uint32_t ticks_per_us;

void timing_init();
void spinUntil(int32_t endTicks);

// Blocking delay for very short time intervals
void delay_us(int32_t us);

int32_t usToCpuTicks(int32_t us);
int32_t usToEndTicks(int32_t us);
int32_t getCpuTicks();

// Test only ($Test/TickWrap): move this core's cycle counter. Waits are
// "(now - end) < 0" in wrapping arithmetic, so a forward move (< 2^31) can
// only end a wait early.
void setCpuTicks(int32_t ticks);

#ifdef __cplusplus
}
#endif
