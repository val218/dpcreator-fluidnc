// Copyright (c) 2024 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Interface between Stepping.cpp and low-level stepping engine drivers.

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <vector>
#include "Driver/fluidnc_gpio.h"

typedef struct step_engine {
    const char* name;

    // Prepare the engine for use
    // The return value is the actual pulse delay according to the
    // characteristics of the engine.
    uint32_t (*init)(uint32_t dir_delay_us, uint32_t pulse_delay_us, uint32_t& frequency, bool (*fn)(void));

    // Setup the step pin, returning a number to identify it.
    // In many cases, the return value is the same as pin, but some step
    // engines might allocate a surrogate object and return its ID
    uint32_t (*init_step_pin)(pinnum_t pin, bool inverted);

    // Set the state of the direction pin to level
    void (*set_dir_pin)(pinnum_t pin, bool level);

    // Commit all of the direction pin changes and wait for dir_delay_us
    // if necessary
    void (*finish_dir)();

    // Set the state of the step pin to level
    void (*start_step)();

    // Set the state of the step pin to level
    void (*set_step_pin)(pinnum_t pin, bool level);

    // Commit all of the direction pin changes and either wait for pulse_delay_us
    // or arrange for start_unstep to do it
    void (*finish_step)();

    // Wait for pulse_delay_us if necessary
    // If the return value is true, Stepping.cpp will skip the rest of the
    // the unstep process
    bool (*start_unstep)();

    // Commit all changes (deassertions) of step pins
    void (*finish_unstep)();

    // The maximum step rate for this engine as a function of dir_delay_us,
    // pulse_delay_us, and other characteristics of this stepping engine
    uint32_t (*max_pulses_per_sec)();

    // Set the period to the next pulse event in ticks of the stepping timer
    void (*set_timer_ticks)(uint32_t ticks);

    // Start the pulse event timer
    void (*start_timer)();

    // Stop the pulse event timer
    void (*stop_timer)();

    // Reserved for compatibility with older engine definitions.
    struct step_engine* link;

    // Optional (null in most engines): the DIR pin of the motor whose STEP
    // pin has this ID (from init_step_pin). The RMT engine's step pulse check
    // counts each STEP pin up or down by its DIR pin's level.
    void (*bind_dir)(uint32_t step_id, pinnum_t dir_pin);
} step_engine_t;

// Step pulse HIGH time in ns from stepping/pulse_ns, set by Stepping::init()
// before engine->init(); 0 = use pulse_us. Only engines that can time pulses
// below 1 us (RMT on the ESP32-S3) read it.
extern uint32_t step_pulse_ns;

// Optional, defined by engines that keep their own statistics (RMT_Queued):
// one "[...]\n" line for $SST, or nullptr when that engine is not in use.
const char* step_engine_stats() __attribute__((weak));

// Optional, defined by engines that keep CPU-tick deadlines (Timed): the
// cycle counter was moved forward by delta ticks ($Test/TickWrap), move the
// pending deadlines with it.
void step_engine_tick_shift(uint32_t delta) __attribute__((weak));

// Registered step engines.
extern std::vector<step_engine_t*> step_engines;

// clang-format off
#define REGISTER_STEP_ENGINE(name, engine)                       \
    __attribute__((constructor)) void __register_##name(void) {  \
        step_engines.push_back(engine);                          \
    }
