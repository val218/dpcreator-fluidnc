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
#include "Types.h"     // AxisMask
#include <cstdint>

namespace MotionStats {
    int  scurveMode();  // 0 Off, 1 Light, 2 Full
    bool     recoverySaves();       // $Recovery/Save
    uint32_t recoveryIntervalMs();  // $Recovery/Interval (s), as ms
    void make_settings();
    void make_commands();
    // Polling task: warns when an axis needs more steps/s at its max rate than the
    // step engine manages (at boot, after a setting change, once a measured limit exists)
    void poll();
    // the step engine's limit, steps/s: min(theory, 0.85 x 1e6 / ISR_AVG_US once measured)
    uint32_t engineLimit(bool* measured = nullptr, const char** from = nullptr);  // theory / measured / planner cap, the lowest
    uint32_t capRate();                                                          // the planner's cap (CAP_RATE)
    AxisMask overCapAxes();                                                      // axes whose max rate needs more than engineLimit()

    // From the segment generator (main / protocol task): one segment of n step
    // events (dominant axis) over dt minutes, at speed mm/min.
    // ramp: 'A' accelerating, 'C' cruise, 'D' decelerating; S: shaped.
    // The rate a segment was actually stepped at (after RATE_CAPPED), for PEAK_SENT
    void segmentSent(float rate, const uint32_t* axis_steps, uint32_t event_count, int n_axis);
    void segment(float dt_min, uint32_t n_events, const uint32_t* axis_steps, uint32_t event_count, int n_axis, float speed, char ramp,
                 bool shaped);

    // From the stepper ISR: how long one pass took, in CPU ticks
    extern volatile uint32_t isr_max_ticks;
    extern volatile uint64_t isr_sum_ticks;  // 64-bit: 26 M passes x ~1200 ticks overflowed 32 bits (ISR_AVG_US 0.32)
    extern volatile uint8_t  pass_kind;
    // Step gaps (see stepRise): passes since the last step rise; set by the
    // stepper ISR: live Z adjust state, the last added Z step (ms)
    extern volatile uint32_t gap_passes;
    extern volatile uint8_t  gap_zadj;     // 1: added Z steps are pending
    extern volatile uint32_t gap_zinj_ms;  // the last added Z step
    void zadjInjected();                   // IRAM: an added Z step went out now
    extern volatile uint32_t isr_passes;
    // What the pass did besides stepping, for the longest pass of each kind
    // ($SST ISR_MAX_DIR_US / _SEG_US / _STEP_US): a DIR pin changed, a new
    // segment was loaded, or neither.
    static const uint8_t PASS_DIR = 1, PASS_SEG = 2;
    extern volatile uint8_t  pass_kind;
    extern volatile uint32_t isr_max_kind[3];  // [0] plain, [1] DIR changed, [2] segment loaded (no DIR change)
    void isrTime(uint32_t ticks);  // IRAM: one ISR pass took this many CPU ticks

    // From Stepping::step(): step pulses sent per axis, both directions
    // ($SST PULSES; compare with the R3 Monitor's pulse counts)
    extern volatile uint32_t axis_pulses[6];
    inline void IRAM_ATTR pulse(int axis) {
        if (axis < 6) {
            axis_pulses[axis] = axis_pulses[axis] + 1;
        }
    }

    // From the stepper ISR (saturation guard in Stepper::pulse_func()): the
    // times the period was stretched because the passes left the motion core
    // almost no time ($SST ISR_SATURATED), and the least average time between
    // passes over a window, in CPU ticks ($SST IDLE_MIN_US)
    extern volatile uint32_t isr_saturated;
    extern volatile uint32_t isr_idle_min;
    inline void IRAM_ATTR isrIdle(uint32_t avg_ticks) {
        if (avg_ticks < isr_idle_min) {
            isr_idle_min = avg_ticks;
        }
    }

    // From the stepper ISR: the segment buffer ran empty in Cycle while the
    // planner still had motion for it (the steps stop until it refills)
    extern volatile uint32_t underruns;
    void underrunEvent(int32_t line, uint32_t queued, bool prepBlock);  // IRAM: the ring $SST prints
    inline void IRAM_ATTR underrun(int32_t line, uint32_t queued, bool prepBlock) {
        underruns = underruns + 1;
        underrunEvent(line, queued, prepBlock);
    }
    // Task context: things an underrun may line up with ($SST UNDERRUN lines)
    void noteJob(bool start);       // a file job started / ended
    // $Health: counts since boot that $Stepping/Stats=Reset does not clear
    uint32_t underrunsTotal();
    uint32_t rateCappedTotal();
    int32_t  firstUnderrunLine(uint32_t ms);  // the first underrun at/after ms (now_ms clock), -1 none
    void     noteRecoveryWrite(uint32_t start_ms, uint32_t dur_ms);  // a job recovery record went to flash
    uint32_t nowMs();                                               // the clock those use
    void noteStatsWrite();          // the hour counters went to the SD card

    // From the stepper ISR, at entry while stepping: the time since the previous
    // entry (gap) and the timer period it should have been, both in CPU ticks.
    // A late entry is a pause in the step stream.
    void lateEvent(uint32_t late_ticks);
    // Segment preparation: a segment faster than the engine can step was
    // stretched to the shortest safe ISR period ($SST RATE_CAPPED, MIN_PERIOD_US)
    void rateCapped(axis_t dominant_axis);
    void setMinPeriod(uint32_t timer_ticks, uint32_t timer_hz);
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
                lateEvent(late);
            }
        }
    }

    // A late entry for the ring $SST prints: when, how late, on which core,
    // the task that was running there and where the watched loops were.
    void lateEvent(uint32_t late_ticks);  // IRAM, from the step ISR

    // From Stepping::step() when step pins went high (CPU ticks): the shortest
    // time between two step pulses, rising edge to rising edge, as the firmware
    // makes it ($SST MIN_STEP_SPACING_US; the R3 Monitor measures the same).
    extern volatile uint32_t min_spacing_ticks;
    extern volatile int32_t  last_rise;
    extern volatile bool     rise_valid;
    //
    // Also the R3's own view of the R3 Monitor's "pause", on X, Y, Z each
    // alone and on the whole step stream: steps coming fast (< 300 us
    // apart), then one gap > 2 ms, then fast again (a stop and a later start
    // are not one; idle stretches over 500 ms are not gaps). Recorded with
    // what may explain it: the other axes stepping and planner blocks started
    // in the gap (a planned path change), ISR passes (0 = the ISR did not
    // run), the segment buffer running empty, underruns, live Z adjust. Not
    // reset by stepStop(), so a stop + restart at speed is seen too.
    extern volatile uint32_t gap_stops;   // counts stepStop()
    extern volatile uint32_t gap_blocks;  // counts new planner blocks in the ISR
    extern uint32_t          gap_fast;    // 300 us in CPU ticks
    extern uint32_t          gap_long;    // 2 ms
    void stepRise(int32_t t, uint8_t mask, uint8_t dir);  // IRAM: axes in mask stepped now
    inline void IRAM_ATTR stepStop() {  // the step stream stopped
        rise_valid  = false;
        gap_stops   = gap_stops + 1;
    }

}
