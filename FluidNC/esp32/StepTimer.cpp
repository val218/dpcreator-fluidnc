// Copyright 2022 Mitch Bradley
//
// Interface to the ESP32 alarm timer for step timing
// Uses the timer_ll API from ESP-IDF v4.4.1

#include "Platform.h"
#include "hal/timer_ll.h"
#include "esp_intr_alloc.h"

#include <esp_idf_version.h>

#if ESP_IDF_VERSION_MAJOR < 5

static const uint32_t fTimers = 80000000;  // the frequency of ESP32 timers

static bool (*timer_isr_callback)(void);

static void IRAM_ATTR timer_isr(void* arg) {
    // esp_intr_alloc_intrstatus() takes care of filtering based on the interrupt status register
    timer_ll_clear_intr_status(&TIMERG0, TIMER_0);

    if (timer_isr_callback()) {
        // We could just pass the result of timer_isr_callback() as
        // the argument to timer_ll_set_alarm_enable(), but the
        // enable is automatically cleared when the alarm occurs,
        // so setting it to false is redundant.  Writing the
        // device register is much slower than a branch, so
        // this way of doing it is the most efficient.
        timer_ll_set_alarm_enable(&TIMERG0, TIMER_0, true);
    }
}

// Possibly-unnecessary optimization to avoid rewriting the alarm value
static uint32_t old_ticks = 0xffffffff;

// Arm the alarm LAST. The counter keeps running while stepping is off (only
// the alarm is disabled), and alarm-enable and counter-enable are two bits
// of one config register, each set by a read-modify-write. The old order
// (arm the 10-tick alarm, then enable the counter) left a window: if the
// alarm fired between the counter-enable's read and its write, the first
// ISR pass re-armed the alarm and the stale write then disarmed it again.
// The stepper stayed "awake" with no interrupt ever coming, so every later
// wake_up() was a no-op: a job in Run with no motion, no alarm, no error
// (5540ccd4 run 6: ISR_PASSES=1, then nothing for 50 min). With the alarm
// armed by the last write, no write to the register can follow it here,
// and an alarm value below the count fires at once (ESP32-S3 TRM 10.2.3).
void IRAM_ATTR stepTimerStart() {
    timer_ll_set_alarm_enable(&TIMERG0, TIMER_0, false);
    timer_ll_set_alarm_value(&TIMERG0, TIMER_0, 10ULL);  // Interrupt very soon to start the stepping
    old_ticks = 10ULL;
    timer_ll_set_counter_enable(&TIMERG0, TIMER_0, true);
    timer_ll_set_alarm_enable(&TIMERG0, TIMER_0, true);  // last: see above
}

void IRAM_ATTR stepTimerSetTicks(uint32_t ticks) {
    if (ticks != old_ticks) {
        timer_ll_set_alarm_value(&TIMERG0, TIMER_0, (uint64_t)ticks);
        old_ticks = ticks;
    }
}

void IRAM_ATTR stepTimerStop() {
    timer_ll_set_alarm_enable(&TIMERG0, TIMER_0, false);  // first: no alarm can fire between the two writes
    timer_ll_set_counter_enable(&TIMERG0, TIMER_0, false);
}

uint32_t stepTimerInit(bool (*callback)(void)) {
    timer_ll_intr_disable(&TIMERG0, TIMER_0);
    timer_ll_set_counter_enable(&TIMERG0, TIMER_0, TIMER_PAUSE);
    timer_ll_set_counter_value(&TIMERG0, TIMER_0, 0ULL);

    timer_ll_set_divider(&TIMERG0, TIMER_0, fTimers / STEPPING_FREQUENCY);
    timer_ll_set_counter_increase(&TIMERG0, TIMER_0, true);
    timer_ll_intr_disable(&TIMERG0, TIMER_0);
    timer_ll_clear_intr_status(&TIMERG0, TIMER_0);
    timer_ll_set_alarm_enable(&TIMERG0, TIMER_0, false);
    timer_ll_set_auto_reload(&TIMERG0, TIMER_0, true);
    timer_ll_set_counter_enable(&TIMERG0, TIMER_0, false);
    timer_ll_set_counter_value(&TIMERG0, TIMER_0, 0);

    timer_isr_callback = callback;

    esp_intr_alloc_intrstatus(timer_group_periph_signals.groups[TIMER_GROUP_0].t0_irq_id,
                              ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL3,
                              timer_ll_get_intr_status_reg(&TIMERG0),
                              1 << TIMER_0,
                              timer_isr,
                              NULL,
                              NULL);

    timer_ll_intr_enable(&TIMERG0, TIMER_0);
    return STEPPING_FREQUENCY;
}

void stepTimerDiag(uint32_t* d) {
    for (int i = 0; i < 6; i++) {
        d[i] = 0;
    }
}

#else
#    include <esp_attr.h>
#    include <esp_compiler.h>
// #    include "esp_intr_types.h"
#    include "soc/timer_periph.h"

#    define IRAM IRAM_ATTR

#    define TIMER_0 0
static const uint32_t fTimers = 80000000;  // the frequency of ESP32 timers... SdB TODO FIXME: Or is it?

static bool (*timer_isr_callback)(void);

static void IRAM timer_isr(void* arg) {
    // esp_intr_alloc_intrstatus() takes care of filtering based on the interrupt status register
    timer_ll_clear_intr_status(&TIMERG0, TIMER_LL_EVENT_ALARM(TIMER_0));

    if (timer_isr_callback()) {
        // We could just pass the result of timer_isr_callback() as
        // the argument to timer_ll_enable_alarm(), but the
        // enable is automatically cleared when the alarm occurs,
        // so setting it to false is redundant.  Writing the
        // device register is much slower than a branch, so
        // this way of doing it is the most efficient.
        timer_ll_enable_alarm(&TIMERG0, TIMER_0, true);
    }
}

// Possibly-unnecessary optimization to avoid rewriting the alarm value
static uint32_t old_ticks = 0xffffffff;

// Arm the alarm LAST. The counter keeps running while stepping is off (only
// the alarm is disabled), and alarm-enable and counter-enable are two bits
// of one config register, each set by a read-modify-write. The old order
// (arm the 10-tick alarm, then enable the counter) left a window: if the
// alarm fired between the counter-enable's read and its write, the first
// ISR pass re-armed the alarm and the stale write then disarmed it again.
// The stepper stayed "awake" with no interrupt ever coming, so every later
// wake_up() was a no-op: a job in Run with no motion, no alarm, no error
// (5540ccd4 run 6: ISR_PASSES=1, then nothing for 50 min). With the alarm
// armed by the last write, no write to the register can follow it here,
// and an alarm value below the count fires at once (ESP32-S3 TRM 10.2.3).
void IRAM stepTimerStart() {
    timer_ll_enable_alarm(&TIMERG0, TIMER_0, false);
    timer_ll_set_reload_value(&TIMERG0, TIMER_0, 0ULL);
    timer_ll_trigger_soft_reload(&TIMERG0, TIMER_0);
    timer_ll_set_alarm_value(&TIMERG0, TIMER_0, 10ULL);  // Interrupt very soon to start the stepping
    old_ticks = 10ULL;
    timer_ll_enable_counter(&TIMERG0, TIMER_0, true);
    timer_ll_enable_alarm(&TIMERG0, TIMER_0, true);  // last: see above
}

void IRAM stepTimerSetTicks(uint32_t ticks) {
    if (ticks != old_ticks) {
        timer_ll_set_alarm_value(&TIMERG0, TIMER_0, (uint64_t)ticks);
        old_ticks = ticks;
    }
}

void IRAM stepTimerStop() {
    timer_ll_enable_alarm(&TIMERG0, TIMER_0, false);  // first: no alarm can fire between the two writes
    timer_ll_enable_counter(&TIMERG0, TIMER_0, false);
}

uint32_t IRAM stepTimerCount() {
    timer_ll_trigger_soft_capture(&TIMERG0, TIMER_0);
    return uint32_t(timer_ll_get_counter_value(&TIMERG0, TIMER_0));
}

// Read only, from any core (the counter is latched by a soft capture, which
// nothing else in the firmware uses at the same time on this timer)
void stepTimerDiag(uint32_t* d) {
    timer_ll_trigger_soft_capture(&TIMERG0, TIMER_0);
    d[0] = uint32_t(timer_ll_get_counter_value(&TIMERG0, TIMER_0));
    d[1] = TIMERG0.hw_timer[TIMER_0].alarmlo.val;
    d[2] = TIMERG0.hw_timer[TIMER_0].config.val;
    d[3] = TIMERG0.int_ena_timers.val;
    d[4] = TIMERG0.int_raw_timers.val;
    d[5] = TIMERG0.int_st_timers.val;
}

uint32_t stepTimerInit(bool (*callback)(void)) {
    timer_ll_enable_intr(&TIMERG0, TIMER_LL_EVENT_ALARM(TIMER_0), false);
    timer_ll_enable_counter(&TIMERG0, TIMER_0, false);
    timer_ll_set_reload_value(&TIMERG0, TIMER_0, 0ULL);
    timer_ll_trigger_soft_reload(&TIMERG0, TIMER_0);

    timer_ll_set_clock_prescale(&TIMERG0, TIMER_0, fTimers / STEPPING_FREQUENCY);
    timer_ll_set_count_direction(&TIMERG0, TIMER_0, gptimer_count_direction_t::GPTIMER_COUNT_UP);
    timer_ll_enable_intr(&TIMERG0, TIMER_LL_EVENT_ALARM(TIMER_0), false);
    timer_ll_clear_intr_status(&TIMERG0, TIMER_LL_EVENT_ALARM(TIMER_0));
    timer_ll_enable_alarm(&TIMERG0, TIMER_0, false);
    timer_ll_enable_auto_reload(&TIMERG0, TIMER_0, true);
    timer_ll_enable_counter(&TIMERG0, TIMER_0, false);
    timer_ll_set_reload_value(&TIMERG0, TIMER_0, 0);
    timer_ll_trigger_soft_reload(&TIMERG0, TIMER_0);

    timer_isr_callback = callback;

    esp_intr_alloc_intrstatus(timer_group_periph_signals.groups[0].timer_irq_id[0],
                              ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL3,
                              (uint32_t)timer_ll_get_intr_status_reg(&TIMERG0),
                              TIMER_LL_EVENT_ALARM(TIMER_0),
                              timer_isr,
                              NULL,
                              NULL);

    timer_ll_enable_intr(&TIMERG0, TIMER_LL_EVENT_ALARM(TIMER_0), true);
    return STEPPING_FREQUENCY;
}

#endif
