// Copyright (c) 2024 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Stepping engine that uses direct GPIO accesses timed by spin loops.

#include "Driver/step_engine.h"
#include "Driver/fluidnc_gpio.h"
#include "Driver/delay_usecs.h"
#include "Driver/StepTimer.h"
#include "Driver/isr_trace.h"
#include "Driver/step_diag.h"  // DPC_STEP_DIAG
#include <esp32-hal-gpio.h>
#include <esp_attr.h>  // IRAM_ATTR

static uint32_t _pulse_delay_us;
static uint32_t _dir_delay_us;

static uint32_t init_engine(uint32_t dir_delay_us, uint32_t pulse_delay_us, uint32_t& frequency, bool (*callback)(void)) {
    frequency       = stepTimerInit(callback);
    _dir_delay_us   = dir_delay_us;
    _pulse_delay_us = pulse_delay_us;
    return _pulse_delay_us;
}

static uint32_t init_step_pin(pinnum_t step_pin, bool step_invert) {
    return step_pin;
}

// _stepPulseEndTime and _stepPulsePending are read/written from both the
// stepper timer ISR (via Stepping::step()/finish_step()) and the foreground
// reset path (Stepper::reset() -> stop_stepping() -> unstep()), so they're
// volatile to keep the compiler from caching stale values across contexts.
static volatile int32_t _stepPulseEndTime;

static void IRAM_ATTR set_pin(pinnum_t pin, bool level) {
    gpio_write(pin, level);
}

static void IRAM_ATTR finish_dir() {
    delay_us(_dir_delay_us);
}

// Minimum LOW time between two step pulses (R3 Monitor findings, Dec 2026).
// The step timer reloads at a fixed period, so an ISR that ran late finds the
// next alarm already due: the pins went low at the end of one pass and high
// again ~1 us later - drivers that need a LOW time (DM856: >= 2.5 us) merge
// the two pulses and lose a microstep. Only the HIGH time was enforced.
// finish_unstep() marks when the LOW time ends; start_step() waits for it,
// which only costs time after a late pass. The instantaneous rate is then
// capped at 1 / (2 * pulse_us), the engine's stated maximum.
static volatile int32_t _stepLowEndTime;
static volatile bool    _stepLowPending = false;

// Ticks from now until end, in wrapping arithmetic (never a raw compare of
// two tick values: the counter wraps every 17.9 s).
static inline int32_t IRAM_ATTR ticks_left(int32_t end) {
    return (int32_t)((uint32_t)end - (uint32_t)getCpuTicks());
}

static void IRAM_ATTR start_step() {
    if (_stepLowPending) {
        _stepLowPending = false;
        // Spin only for what is left of this LOW time. A mark from a step long
        // ago (motion stopped meanwhile) is in the past - or, after the 32-bit
        // CPU tick counter wrapped (~18 s at 240 MHz), looks far in the future:
        // never wait longer than one pulse time.
        int32_t left = ticks_left(_stepLowEndTime);
        if (left > 0 && left <= usToCpuTicks(_pulse_delay_us)) {
            spinUntil(_stepLowEndTime);
        }
    }
}

// Instead of waiting here for the step end time, we mark when the
// step pulse should end, then return.  The stepper code can then do
// some work that is overlapped with the pulse time.  The spin loop
// will happen in start_unstep()
static volatile bool _stepPulsePending = false;

static void IRAM_ATTR finish_step() {
    _stepPulseEndTime = usToEndTicks(_pulse_delay_us);
#if DPC_STEP_DIAG
    isr_trace.pulse_end = _stepPulseEndTime;  // crash report, $Test/TickWrap
#endif
    _stepPulsePending = true;
}

static bool IRAM_ATTR start_unstep() {
    // Only spin out the pulse width if a step pulse is actually in flight.
    // unstep() is also called from stop_stepping() on soft reset, where
    // _stepPulseEndTime is stale; the CCOUNT-based spinUntil() can then
    // spin for up to ~half the 32-bit wraparound and trip the task watchdog.
    if (_stepPulsePending) {
        _stepPulsePending = false;
        // Never longer than one pulse (as start_step()): an end time that is
        // not within one pulse from now is not this pulse's - spinning to it
        // kept the step interrupt from returning (4593d258 and earlier:
        // int-watchdog restarts with the PC here). Counted, kept for the
        // crash report (isr_trace.h).
        int32_t left = ticks_left(_stepPulseEndTime);
        if (left > 0) {
            if (left <= usToCpuTicks(_pulse_delay_us)) {
#if DPC_STEP_DIAG
                isr_trace.spin_left = left;
#endif
                spinUntil(_stepPulseEndTime);
            } else {
                isr_trace.bad_end      = isr_trace.bad_end + 1;
                isr_trace.bad_end_left = left;
            }
        }
    }
    return false;
}

// Each gpio_write() takes effect immediately, so there is nothing to commit;
// the LOW time starts now (see start_step()).
static void IRAM_ATTR finish_unstep() {
    _stepLowEndTime = usToEndTicks(_pulse_delay_us);
    _stepLowPending = true;
}

// $Test/TickWrap moved the cycle counter at the start of a pass: keep the
// LOW-time mark the same distance ahead (the pulse end is set later in the pass).
void IRAM_ATTR step_engine_tick_shift(uint32_t delta) {
    _stepLowEndTime   = (int32_t)((uint32_t)_stepLowEndTime + delta);
    _stepPulseEndTime = (int32_t)((uint32_t)_stepPulseEndTime + delta);
}

static uint32_t max_pulses_per_sec() {
    return 1000000 / (2 * _pulse_delay_us);
}

static void IRAM_ATTR set_timer_ticks(uint32_t ticks) {
    stepTimerSetTicks(ticks);
}

static void IRAM_ATTR start_timer() {
    stepTimerStart();
}

static void IRAM_ATTR stop_timer() {
    stepTimerStop();
}

// clang-format off
static step_engine_t engine = {
    "Timed",
    init_engine,
    init_step_pin,
    set_pin,
    finish_dir,
    start_step,
    set_pin,
    finish_step,
    start_unstep,
    finish_unstep,
    max_pulses_per_sec,
    set_timer_ticks,
    start_timer,
    stop_timer,
    NULL
};

REGISTER_STEP_ENGINE(Timed, &engine);
