// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Motion quality: the S-curve setting, step-rate statistics and a segment trace.
//
//   $Stepping/SCurve=Off|Light|Full   S-shaped speed ramps (Stepper.cpp, SCurve.h); persisted
//   $Stepping/Stats   ($SST)          step engine limits, measured step rates, stepper ISR time
//   $Stepping/Stats=Reset             start measuring again (peaks, ISR times, underruns, lateness)
//   $Recovery/Save=ON|OFF             OFF: no job-recovery writes to flash while a job runs (A/B test of
//                                     step-stream pauses; a power cut then loses the resume point)
//   $Stepping/Trace=On                record the speed of the next 1000 step segments (~10 s)
//   $Stepping/Trace   ($STR)          print them: [TRACE:<ms>,<mm/min>,<ramp>]
#pragma once

#include "Platform.h"  // IRAM_ATTR
#include <cstdint>

namespace MotionStats {
    int  scurveMode();  // 0 Off, 1 Light, 2 Full
    bool recoverySaves();  // $Recovery/Save
    void make_settings();
    void make_commands();
    // Polling task: warns when an axis needs more steps/s at its max rate than the
    // step engine manages (at boot, after a setting change, once a measured limit exists)
    void poll();
    // the step engine's limit, steps/s: min(theory, 0.85 x 1e6 / ISR_AVG_US once measured)
    uint32_t engineLimit(bool* measured = nullptr);

    // From the segment generator (main / protocol task): one segment of n step
    // events (dominant axis) over dt minutes, at speed mm/min.
    // ramp: 'A' accelerating, 'C' cruise, 'D' decelerating; S: shaped.
    void segment(float dt_min, uint32_t n_events, const uint32_t* axis_steps, uint32_t event_count, int n_axis, float speed, char ramp,
                 bool shaped);

    // From the stepper ISR: how long one pass took, in CPU ticks
    extern volatile uint32_t isr_max_ticks;
    extern volatile uint32_t isr_sum_ticks;
    extern volatile uint32_t isr_passes;
    inline void IRAM_ATTR isrTime(uint32_t ticks) {
        if (ticks > isr_max_ticks) {
            isr_max_ticks = ticks;
        }
        isr_sum_ticks = isr_sum_ticks + ticks;
        isr_passes    = isr_passes + 1;
    }

    // From the stepper ISR: the segment buffer ran empty in Cycle while the
    // planner still had motion for it (the steps stop until it refills)
    extern volatile uint32_t underruns;
    inline void IRAM_ATTR underrun() { underruns = underruns + 1; }

    // From the stepper ISR, at entry while stepping: the time since the previous
    // entry (gap) and the timer period it should have been, both in CPU ticks.
    // A late entry is a pause in the step stream.
    extern volatile uint32_t late_max_ticks;
    extern volatile uint32_t late_count;    // entries more than late_threshold late
    extern uint32_t          late_threshold;  // CPU ticks (100 us)
    inline void IRAM_ATTR isrGap(uint32_t gap, uint32_t expected) {
        if (gap > expected) {
            uint32_t late = gap - expected;
            if (late > late_max_ticks) {
                late_max_ticks = late;
            }
            if (late > late_threshold) {
                late_count = late_count + 1;
            }
        }
    }
}
