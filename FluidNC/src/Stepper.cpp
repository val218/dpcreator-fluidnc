// Copyright (c) 2011-2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2009-2011 Simen Svale Skogsrud
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  Stepper.cpp - stepper motor driver: executes motion plans using stepper motors
*/

#include "Stepper.h"
#include "Driver/isr_trace.h"

#include "Machine/MachineConfig.h"
#include "MotionControl.h"
#include "Stepping.h"
#include "StepperPrivate.h"
#include "Planner.h"
#include "Protocol.h"
#include "ZAdjust.h"               // live Z adjust: extra Z steps
#include "Driver/delay_usecs.h"   // getCpuTicks
#include "SCurve.h"
#include "MotionStats.h"
#include "Job.h"  // Job::active(): the deeper segment buffer only for file jobs
#include "Report.h"            // state_name(): motion-hang report
#include "Driver/StepTimer.h"  // stepTimerDiag(): motion-hang report
#include "Driver/step_diag.h"  // DPC_STEP_DIAG
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>  // strtoul
#include <string>   // pulse_check_report()
#include <algorithm>
#ifdef ESP_PLATFORM
#    include <sdkconfig.h>  // CONFIG_IDF_TARGET_ESP32
#endif

using namespace Stepper;

static bool awake = false;

// Stores the planner block Bresenham algorithm execution data for the segments in the segment
// buffer. Normally, this buffer is partially in-use, but, for the worst case scenario, it will
// never exceed the number of accessible stepper buffer segments (Stepping::_segments-1).
// NOTE: This data is copied from the prepped planner blocks so that the planner blocks may be
// discarded when entirely consumed and completed by the segment buffer. Also, AMASS alters this
// data for its own use.
struct st_block_t {
    uint32_t steps[MAX_N_AXIS];
    uint32_t step_event_count;
    AxisMask direction_bits;
    bool     is_pwm_rate_adjusted;  // Tracks motions that require constant laser power/rate
};
static volatile st_block_t* st_block_buffer = nullptr;

// Primary stepper segment ring buffer. Contains small, short line segments for the stepper
// algorithm to execute, which are "checked-out" incrementally from the first block in the
// planner buffer. Once "checked-out", the steps in the segments buffer cannot be modified by
// the planner, where the remaining planner block steps still can.
struct segment_t {
    uint16_t     n_step;             // Number of step events to be executed for this segment
    uint16_t     isrPeriod;          // Time to next ISR tick, in units of timer ticks
    uint8_t      st_block_index;     // Stepper block data index. Uses this information to execute this segment.
    uint8_t      amass_level;        // AMASS level for the ISR to execute this segment
    uint32_t     spindle_dev_speed;  // Spindle speed scaled to the device
    SpindleSpeed spindle_speed;      // Spindle speed in GCode units
};
static segment_t* segment_buffer = nullptr;

// Segment buffer depth by time, not only by count (R3 Monitor, Dec 2026).
// A segment ends at the end of its planner block, so short G-code lines (3D
// carving: ~2 ms per line at 6 m/min) made 2 ms segments, and the stepping/segments
// entries held only ~25 ms of motion instead of ~110 ms - any short
// stall of the protocol task (which fills the buffer) let it run empty, a
// pause in the step stream. Now the buffer has room for more entries
// (seg_cap) and prep fills it up to the same amount of *time* as before
// (stepping.segments - 1 segments of 10 ms): long moves are buffered exactly
// as before (same feed hold latency), short ones get the depth back.
#if defined(CONFIG_IDF_TARGET_ESP32)
static const uint32_t SEG_CAPACITY = 24;  // ESP32 WROOM-32: RAM is short (each entry ~60 bytes)
#else
static const uint32_t SEG_CAPACITY = 48;
#endif
static uint32_t          seg_cap         = 0;  // entries in segment_buffer (st_block_buffer: seg_cap - 1)
static uint32_t          seg_time_budget = 0;  // step timer ticks of motion prep keeps buffered

// Shortest step ISR period (step timer ticks). A pass takes the pulse time
// (HIGH spin) plus its own work, and once it is late the Timed engine also
// waits out the LOW time before the next pulse - so a timer period shorter
// than 2 x pulse_us plus the pass overhead keeps the ISR running back to back:
// the motion core never gets back to its tasks and the interrupt watchdog
// restarts the board (R3, 128 kHz with pulse_us 3: "Interrupt wdt timeout on
// CPU1", PC in spinUntil). Faster segments are stretched to this period: the
// steps stay exact, the move just runs at the rate the engine can make.
// Timed: 5 us. With 3 us (aaa58221 and before) the int-watchdog restart
// still came at the cap (R3 Monitor, 1ac07409: streamed back-and-forth on Y at
// F6000, twice; decoded: the ISR in start_unstep()'s pulse spin). Once one pass
// is late, every pass waits out the minimum LOW: HIGH 3 + LOW 3 + work ~2 +
// interrupt entry/exit ~1.5 us = ~9.5 us, longer than the 9 us period - it
// never catches up. 2 x pulse + 5 us leaves ~1.5 us per step to catch up
// (pulse_us 3: 11 us, 90.9 kHz; the firmware's own ISR_LIMIT said ~80k).
// RMT makes the pulse and the LOW time in hardware and uses no margin.
static const uint32_t ISR_MARGIN_US   = 5;  // pass overhead + room for the tasks on that core
// RMT: the pulse and the LOW time are hardware, but the step interrupt still
// runs once per step event, ~8 us a pass on average (more on a DIR change or a
// new segment). Planned faster, the passes ran back to back, the saturation
// guard stretched the period and the move silently ran slower, in bursts:
// R3 Monitor, 15 Dec 2026, Y back and forth at F7781 (166 kHz planned, 1280
// steps/mm): 113-124 kHz sustained, ISR_SATURATED=9668, RATE_CAPPED=0, step
// diff 0. A full core 1 also delayed the SPI bus interrupt (SD card, W5500).
// So the shortest period on RMT is at least this: the planner caps the feed
// (RATE_CAPPED counts it, $SST CAP_RATE shows it) and the steps stay evenly
// spaced. 10 us = 100 kHz, ~12 % under the lowest rate the guard sustained
// (113 kHz): the R3's supported RMT maximum.
// Not the engine's max_pulses_per_sec(): that is the config check (an axis
// over it is a config error), and the cap must not refuse a config that the
// pulses allow - Timed's margin works the same way.
static const uint32_t RMT_PASS_NS     = 10000;
static uint32_t       min_isr_ticks   = 0;
static uint32_t          seg_time_in     = 0;  // ticks of the segments queued (prep only)
static volatile uint32_t seg_time_out    = 0;  // ticks of the segments finished (step ISR only)

// $Stepping/Stats: pauses in the step stream. The ISR notes when it was
// entered and the timer period that should separate it from the next entry.
// Saturation guard. The min-LOW wait (timed_engine.cpp) and the pass
// overhead can make a pass take longer than the period at the rate cap, and
// then the ISR is re-entered as soon as it returns: the level-3 step
// interrupt never lets the motion core's tasks or its tick run, and after
// 300 ms the interrupt watchdog restarts the board (R3 Monitor, ec42a6c3,
// stress job at the 111 kHz cap: int-watchdog, PC in start_unstep()). The
// guard watches windows of B2B_WINDOW passes. The core is saturated when
//   - the passes fell behind the timer: entry to entry took longer than the
//     period, on average over the window, by more than B2B_BEHIND_NS (on
//     time, the timer sets the pace exactly; running back to back, each
//     pass's own length does - independent of the interrupt overhead), or
//   - the time between the end of one pass and the start of the next
//     (interrupt exit and entry included) averaged under B2B_IDLE_NS.
// Then the running segment's period is stretched by a quarter of the
// shortest period (again while it keeps happening, up to 3x). The steps stay
// exact; that part of the move runs a little slower. The next segment starts
// at its own period again.
// 1ac07409 (idle test only, 2 us) still restarted twice in the streamed
// back-and-forth at the 111 kHz cap: the behind-the-timer test does not
// depend on how long the interrupt entry and exit take.
static const uint32_t B2B_WINDOW     = 32;    // passes (~0.3 ms at the cap)
static const uint32_t B2B_IDLE_NS    = 2500;  // average time between passes below this: saturated
static const uint32_t B2B_BEHIND_NS  = 250;   // average lateness per pass above this: saturated
static int32_t        isr_last_exit  = 0;
static uint32_t       win_passes     = 0;
static uint32_t       win_idle       = 0;  // CPU ticks between passes in this window
static int32_t        win_behind     = 0;  // CPU ticks the entries came later than the period, summed
// Intervals in the window that were longer than the period. On a periodic
// timer one late entry (an interrupts-off section elsewhere) is followed by an
// early one, so win_behind alone only compares the window's last entry with
// its first: a single late entry at a window edge read as "behind" (bench,
// 21 Dec 2026: ISR_SATURATED=278 in a 3D carve at F3042, far below the cap).
// Passes that cannot keep up make nearly every interval late by more than
// B2B_BEHIND_NS (timer jitter of a tick or two does not count).
static uint32_t       win_late       = 0;
static const uint32_t B2B_LATE_MIN   = B2B_WINDOW * 3 / 4;
static uint32_t       sat_extra      = 0;  // timer ticks added to the running segment's period
static uint32_t       b2b_idle_ticks = 0;  // B2B_WINDOW * B2B_IDLE_NS in CPU ticks
static int32_t        b2b_behind_ticks = 0;  // B2B_WINDOW * B2B_BEHIND_NS in CPU ticks
static int32_t        b2b_late_ticks   = 0;  // B2B_BEHIND_NS in CPU ticks: one interval counts as late above it
// The period was set in the last pass (a new segment, an AMASS level change,
// the guard's own stretch): the interval to this pass may still have run on
// the old period, so it says nothing about keeping up. aaa58221 counted it as
// "behind": ISR_SATURATED 350 per carve at F3000 with IDLE_MIN_US 9.
static bool           period_changed = false;
// Back to back: a pass that began within B2B_HARD_NS of the last one's end
// (interrupt exit and entry only). Counted in a row (isr_trace.h).
static const uint32_t B2B_HARD_NS    = 1000;
static uint32_t       b2b_hard_ticks = 0;

static uint32_t isr_cpu_per_timer = 0;      // CPU ticks per step timer tick
static int32_t  isr_last_entry    = 0;
static uint32_t isr_period_now    = 0;      // CPU ticks, the period last set
static uint32_t isr_period_before = 0;      // the one before (a new period may apply one entry late)
static bool     isr_gap_valid     = false;  // false after a stop: the next gap is not a pause

void Stepper::init() {
    isr_cpu_per_timer = Stepping::fStepperTimer ? uint32_t(uint64_t(ticks_per_us) * 1000000u / Stepping::fStepperTimer) : 0;
    b2b_idle_ticks    = B2B_WINDOW * B2B_IDLE_NS * ticks_per_us / 1000;
    b2b_behind_ticks  = int32_t(B2B_WINDOW * B2B_BEHIND_NS * ticks_per_us / 1000);
    b2b_late_ticks    = int32_t(B2B_BEHIND_NS * ticks_per_us / 1000);
    b2b_hard_ticks    = B2B_HARD_NS * ticks_per_us / 1000;
    if (st_block_buffer) {
        delete[] st_block_buffer;
    }
    seg_cap         = uint32_t(Stepping::_segments) > SEG_CAPACITY ? uint32_t(Stepping::_segments) : SEG_CAPACITY;
    seg_time_budget = uint32_t(Stepping::_segments - 1) * (Stepping::fStepperTimer / ACCELERATION_TICKS_PER_SECOND);
    {
        // RMT: pulse + minimum LOW (the hardware makes both; the ISR does not
        // spin them out), but never shorter than RMT_PASS_NS. Timed: plus
        // ISR_MARGIN_US for the spin's overhead.
        uint64_t ns = uint64_t(2 * Stepping::pulseNs()) + (Stepping::hardwarePulse() ? 0 : uint64_t(ISR_MARGIN_US) * 1000);
        if (Stepping::_engine && strcmp(Stepping::_engine->name, "RMT") == 0 && ns < RMT_PASS_NS) {
            ns = RMT_PASS_NS;
        }
        min_isr_ticks = uint32_t((uint64_t(Stepping::fStepperTimer) * ns + 999999999) / 1000000000);
        uint32_t eng  = Stepping::maxPulsesPerSec();  // the engine's own limit, if lower
        if (eng && Stepping::fStepperTimer / eng > min_isr_ticks) {
            min_isr_ticks = Stepping::fStepperTimer / eng;
        }
        MotionStats::setMinPeriod(min_isr_ticks, Stepping::fStepperTimer);
    }
    st_block_buffer = new st_block_t[seg_cap - 1];
    if (segment_buffer) {
        delete[] segment_buffer;
    }
    segment_buffer = new segment_t[seg_cap];
}

// Stepper ISR data struct. Contains the running data for the main stepper ISR.
typedef struct {
    // Used by the bresenham line algorithm

    uint32_t counter[MAX_N_AXIS];  // Counter variables for the bresenham line tracer

    AxisMask step_outbits;  // The next stepping-bits to be output
    AxisMask dir_outbits;
    uint32_t steps[MAX_N_AXIS];

    uint16_t             step_count;        // Steps remaining in line segment motion
    uint8_t              exec_block_index;  // Tracks the current st_block index. Change indicates new block.
    volatile st_block_t* exec_block;        // Pointer to the block data for the segment being executed
    volatile segment_t*  exec_segment;      // Pointer to the segment being executed
} stepper_t;
static stepper_t st;

// The Bresenham counters of a block stopped part way (feed hold), kept while
// other motion runs in between - the rewind's moves, its Z height changes,
// safety-door parking - and given back when that block resumes. Before, the
// ISR started the rest of the block with fresh counters (half the step event
// count): an axis that steps on fewer events than the main one could then get
// one step more or fewer over the block, and the job ended one step off
// (rewind host test: X 0.013 mm at 80 steps/mm, mostly on arc chords).
// A plain hold and resume never reloads the block, so its counters stay.
// The rewind's own moves are running (rewind_save() .. rewind_restore()):
// an empty segment buffer then is an underrun too (the state is Hold).
static volatile bool rewind_streaming = false;

static uint8_t       held_block = 0xff;         // st_block index of the stopped block
static uint32_t      held_counter[MAX_N_AXIS];  // its counters when it stopped
static bool          held_captured = false;     // taken at the first in-between motion after the hold
static volatile bool held_resume   = false;     // the block is about to continue: give them back


// Step segment ring buffer indices
static volatile uint32_t segment_buffer_tail;
static volatile uint32_t segment_buffer_head;
static uint32_t          segment_next_head;

// Pointers for the step segment being prepped from the planner buffer. Accessed only by the
// main program. Pointers may be planning segments or planner blocks ahead of what being executed.
static plan_block_t*        pl_block;       // Pointer to the planner block being prepped
static volatile st_block_t* st_prep_block;  // Pointer to the stepper block data being prepped

// Segment preparation data struct. Contains all the necessary information to compute new segments
// based on the current executing planner block.
typedef struct {
    uint8_t  st_block_index;  // Index of stepper common data block being prepped
    PrepFlag recalculate_flag;

    float dt_remainder;
    float steps_remaining;
    float step_per_mm;
    float req_mm_increment;

    uint8_t last_st_block_index;
    float   last_steps_remaining;
    float   last_step_per_mm;
    float   last_dt_remainder;

    uint8_t ramp_type;    // Current segment ramp state
    float   mm_complete;  // End of velocity profile from end of current planner block in (mm).
    // NOTE: This value must coincide with a step(no mantissa) when converted.
    float current_speed;     // Current speed at the end of the segment buffer (mm/min)
    float maximum_speed;     // Maximum speed of executing block. Not always nominal speed. (mm/min)
    float exit_speed;        // Exit speed of executing block (mm/min)
    float accelerate_until;  // Acceleration ramp end measured from end of block (mm)
    float decelerate_after;  // Deceleration ramp start measured from end of block (mm)

    float        inv_rate;  // Used by PWM laser mode to speed up segment calculations.
    SpindleSpeed current_spindle_speed;

    // S-curve ($Stepping/SCurve, SCurve.h).  A ramp is shaped only between two
    // points where the acceleration is zero anyway (a stop, a cruise, the top
    // of a triangle); ramps that run on through several short blocks stay
    // straight, so the acceleration never drops at a block boundary.
    SCurve::Ramp s_ramp;
    bool         s_on;         // s_ramp is shaping the current ramp
    uint8_t      s_type;       // RAMP_ACCEL or RAMP_DECEL
    bool         s_decel_ok;   // the coming deceleration of this block may be shaped
    float        s_floor;      // an S-deceleration stops at this speed and cruises to the block end (0 = at its own end)
    uint8_t      start_state;  // how the block was entered: 0 at rest / cruising, 1 accelerating, 2 decelerating
    uint8_t      end_state;    // how it ends, for the next block's start_state

} st_prep_t;
static st_prep_t prep;

// Before motion runs in between: keep the stopped block's counters (once
// per hold; a second in-between motion would only see its own counters).
static void capture_held_counters() {
    // Another motion runs in between first (the Z move after a rewind, the
    // rewind's way forward on Continue): it must not get the counters. Its
    // first block can land on the held block's index, and the ISR gave them
    // to it - used up, the job's block then resumed with fresh counters and
    // ended a step off (rewind host test, ~1 in 3: X 0.013 after Z +0.1 and
    // Continue). They are kept, and given back when that motion ends.
    held_resume = false;
    if (held_captured || !prep.recalculate_flag.holdPartialBlock || st.exec_block_index != prep.st_block_index) {
        return;
    }
    held_block = st.exec_block_index;
    for (axis_t axis = X_AXIS; axis < MAX_N_AXIS; axis++) {
        held_counter[axis] = st.counter[axis];
    }
    held_captured = true;
}

// The stopped block continues next: the ISR gives its counters back when it
// loads that block again.
static void resume_held_counters() {
    if (held_captured && prep.recalculate_flag.holdPartialBlock && prep.st_block_index == held_block) {
        held_resume = true;
    }
}

static void forget_held_counters() {
    held_captured = false;
    held_resume   = false;
}

/* "The Stepper Driver Interrupt" - This timer interrupt is the workhorse, employing
   the venerable Bresenham line algorithm to manage and exactly synchronize multi-axis moves.
   Unlike the popular DDA algorithm, the Bresenham algorithm is not susceptible to numerical
   round-off errors and only requires fast integer counters, meaning low computational overhead
   and maximizing the Arduino's capabilities. However, the downside of the Bresenham algorithm
   is, for certain multi-axis motions, the non-dominant axes may suffer from un-smooth step
   pulse trains, or aliasing, which can lead to strange audible noises or shaking. This is
   particularly noticeable or may cause motion issues at low step frequencies (0-5kHz), but
   is usually not a physical problem at higher frequencies, although audible.
     To improve Bresenham multi-axis performance, we use what we call an Adaptive Multi-Axis
   Step Smoothing (AMASS) algorithm, which does what the name implies. At lower step frequencies,
   AMASS artificially increases the Bresenham resolution without effecting the algorithm's
   innate exactness. AMASS adapts its resolution levels automatically depending on the step
   frequency to be executed, meaning that for even lower step frequencies the step smoothing
   level increases. Algorithmically, AMASS is achieved by a simple bit-shifting of the Bresenham
   step count for each AMASS level. For example, for a Level 1 step smoothing, we bit shift
   the Bresenham step event count, effectively multiplying it by 2, while the axis step counts
   remain the same, and then double the stepper ISR frequency. In effect, we are allowing the
   non-dominant Bresenham axes step in the intermediate ISR tick, while the dominant axis is
   stepping every two ISR ticks, rather than every ISR tick in the traditional sense. At AMASS
   Level 2, we simply bit-shift again, so the non-dominant Bresenham axes can step within any
   of the four ISR ticks, the dominant axis steps every four ISR ticks, and quadruple the
   stepper ISR frequency. And so on. This, in effect, virtually eliminates multi-axis aliasing
   issues with the Bresenham algorithm and does not significantly alter the performance, but
   in fact, more efficiently utilizes unused CPU cycles overall throughout all configurations.
     AMASS retains the Bresenham algorithm exactness by requiring that it always executes a full
   Bresenham step, regardless of AMASS Level. Meaning that for an AMASS Level 2, all four
   intermediate steps must be completed such that baseline Bresenham (Level 0) count is always
   retained. Similarly, AMASS Level 3 means all eight intermediate steps must be executed.
   Although the AMASS Levels are in reality arbitrary, where the baseline Bresenham counts can
   be multiplied by any integer value, multiplication by powers of two are simply used to ease
   CPU overhead with bitshift integer operations.
     This interrupt is simple and dumb by design. All the computational heavy-lifting, as in
   determining accelerations, is performed elsewhere. This interrupt pops pre-computed segments,
   defined as constant velocity over n number of steps, from the step segment buffer and then
   executes them by pulsing the stepper pins appropriately via the Bresenham algorithm. This
   ISR is supported by The Stepper Port Reset Interrupt which it uses to reset the stepper port
   after each pulse. The bresenham line tracer algorithm controls all stepper outputs
   simultaneously with these two interrupts.

   NOTE: This interrupt must be as efficient as possible and complete before the next ISR tick.
   NOTE: This ISR expects at least one step to be executed per segment.

	 The complete step timing should look this...
		Direction pin is set
		An optional delay (direction_delay_microseconds) is put after this
		The step pin is started
		A pulse length is determine (via option $0 ... pulse_microseconds)
		The pulse is ended
		Direction will remain the same until another step occurs with a change in direction.


*/

// Stepper shutdown
void IRAM_ATTR Stepper::stop_stepping() {
    Stepping::unstep();
    st.step_outbits = 0;
}

#ifdef DEBUG_STEPPER_ISR
uint32_t Stepper::isr_count;  // for debugging only
#endif

/**
 * This phase of the ISR should ONLY create the pulses for the steppers.
 * This prevents jitter caused by the interval between the start of the
 * interrupt and the start of the pulses. DON'T add any logic ahead of the
 * call to this method that might cause variation in the timing. The aim
 * is to keep pulse timing as regular as possible.
 * Returns true if step interrupts should continue
 */
// Live Z adjust (ZAdjust.h): an extra Z step goes out on a tick where the job
// does not step Z, with its own direction for that one tick.
static bool    zadj_inject     = false;
static bool    zadj_inject_neg = false;
static int32_t zadj_next_tick  = 0;

#ifdef ESP32
// $Test/TickWrap: every tw_every passes, move this core's cycle counter forward
// so that this pass's step pulse ends within about +-1 us of a counter wrap
// (0x7FFFFFFF -> 0x80000000 or 0xFFFFFFFF -> 0). The counter wraps there by
// itself only every 17.9 s: this tests the waits across the wrap ~10000x
// more often. Firmware before ccount-wrap hung in spinUntil (INTWDT) within
// seconds of this. Off at boot; only with the Timed engine.
static volatile uint32_t tw_every = 0;
static uint32_t          tw_count = 0;
static uint32_t          tw_rand  = 12345;
static uint32_t          tw_edge  = 0;      // the edge aimed at in this pass
static bool              tw_armed = false;  // this pass jumped: check where its pulse ended
static volatile uint32_t tw_jumps = 0;
static volatile uint32_t tw_near  = 0;  // pulse ends within 64 ticks before the edge (the old hang)
static volatile uint32_t tw_over  = 0;  // pulse ends within 64 ticks after it

static void IRAM_ATTR tick_wrap_jump() {
    uint32_t now = uint32_t(getCpuTicks());
    // Last pass: CPU ticks from the pass entry to its pulse end
    uint32_t off = uint32_t(isr_trace.pulse_end) - uint32_t(isr_trace.entry);
    if (off > 50 * ticks_per_us) {
        off = 5 * ticks_per_us;
    }
    tw_rand    = tw_rand * 1664525u + 1013904223u;
    int32_t r  = int32_t((tw_rand >> 16) & 511) - 256;  // +-256 ticks around the edge
    uint32_t e = (now & 0x80000000u) ? 0u : 0x80000000u;  // the next edge ahead
    uint32_t to    = e - off + uint32_t(r);
    uint32_t delta = to - now;
    // Forward and less than half the range: a wait on this core (task or
    // ISR) can then only end early, never longer.
    if (delta < 0x10000u || delta > 0x7FFF0000u) {
        return;
    }
    setCpuTicks(int32_t(to));
    isr_last_exit  = int32_t(uint32_t(isr_last_exit) + delta);
    isr_last_entry = int32_t(uint32_t(isr_last_entry) + delta);
    zadj_next_tick = int32_t(uint32_t(zadj_next_tick) + delta);
    if (step_engine_tick_shift) {
        step_engine_tick_shift(delta);
    }
    tw_edge  = e;
    tw_armed = true;
    tw_jumps = tw_jumps + 1;
}

static void IRAM_ATTR tick_wrap_check() {
    tw_armed     = false;
    uint32_t end = uint32_t(isr_trace.pulse_end);
    uint32_t d   = tw_edge - end;  // ticks from the pulse end to the edge
    if (d >= 1 && d <= 64) {
        tw_near = tw_near + 1;
    } else if (end - tw_edge < 64) {
        tw_over = tw_over + 1;
    }
}

const char* tick_wrap_set(const char* value) {
    static char b[120];
#if !DPC_STEP_DIAG
    return "$Test/TickWrap is only in the diagnostics build (r3-16m-diag-firmware.bin)\n";
#endif
    if (value && *value) {
        uint32_t n = uint32_t(strtoul(value, nullptr, 10));
        if (n && (!Machine::Stepping::_engine || strcmp(Machine::Stepping::_engine->name, "Timed") != 0)) {
            return "Stepping engine is not Timed\n";
        }
        tw_every = n;
    }
    snprintf(b, sizeof(b), "[TEST:TickWrap every=%u jumps=%u near_edge=%u over_edge=%u]\n", unsigned(tw_every), unsigned(tw_jumps),
             unsigned(tw_near), unsigned(tw_over));
    return b;
}
#else
const char* tick_wrap_set(const char*) {
    return "Not on this platform\n";
}
#endif

// Every entry, also the ones that leave at once because the stepper is not
// awake (a motion-hang report tells "the timer stopped firing" from "it
// fires but the ISR thinks it should not be running")
static volatile uint32_t isr_calls = 0;

// Set the active spindle's speed from the step ISR: one pointer read, so the
// object and its own thunk always belong together (Spindle.h: spindle_isr).
// Defined here, not as an inline in Spindle.h: an inline IRAM_ATTR function
// from a header fails to link on Xtensa ("l32r: literal placed after use").
static void IRAM_ATTR spindle_isr_set_speed(uint32_t dev_speed) {
    if (Spindles::Spindle::isr_hands_off.load(std::memory_order_relaxed)) {
        return;  // switched off: no motion starts it again
    }
    Spindles::Spindle* s = spindle_isr.load(std::memory_order_acquire);
    if (s && s->_isr_fn) {
        s->_isr_fn(s, dev_speed);
    }
}

bool IRAM_ATTR Stepper::pulse_func() {
#ifdef DEBUG_STEPPER_ISR
    isr_count++;
#endif
    isr_calls = isr_calls + 1;
    // This is a precaution in case we get a spurious interrupt
    if (!awake) {
        return false;
    }
#if defined(ESP32) && DPC_STEP_DIAG
    if (tw_every && ++tw_count >= tw_every) {
        tw_count = 0;
        tick_wrap_jump();
    }
#endif
    int32_t isr_t0 = getCpuTicks();  // $Stepping/Stats: how long a pass takes
    isr_trace.in_pass = 1;
    isr_trace.entry   = isr_t0;
    isr_trace.passes  = isr_trace.passes + 1;
#if DPC_STEP_DIAG
    if (isr_gap_valid && !Stepping::_batched) {
        MotionStats::isrGap(uint32_t(isr_t0 - isr_last_entry), isr_period_now > isr_period_before ? isr_period_now : isr_period_before);
        isr_period_before = isr_period_now;
    }
#endif
#ifdef ESP32  // a real interrupt; the host builds call pulse_func() back to back on purpose
    // Saturation guard (see B2B_WINDOW): time left between passes, and
    // whether the passes keep up with the timer, per window
    if (isr_gap_valid && st.exec_segment) {
        uint32_t idle = uint32_t(isr_t0 - isr_last_exit);
        win_idle += idle < b2b_idle_ticks ? idle : b2b_idle_ticks;
#if DPC_STEP_DIAG
        if (idle < b2b_hard_ticks) {
            uint32_t run = isr_trace.b2b_run + 1;
            isr_trace.b2b_run = run;
            if (run > isr_trace.b2b_max) {
                isr_trace.b2b_max = run;
            }
        } else if (isr_trace.b2b_run) {
            isr_trace.b2b_run = 0;
        }
#endif
        if (!period_changed) {
            int32_t per    = int32_t(isr_period_now);
            int32_t behind = int32_t(isr_t0 - isr_last_entry) - per;
            behind         = behind > per ? per : behind < -per ? -per : behind;
            win_behind += behind;
            if (behind > b2b_late_ticks) ++win_late;
        }
        period_changed = false;
        if (++win_passes >= B2B_WINDOW) {
            if (win_idle < b2b_idle_ticks || (win_behind > b2b_behind_ticks && win_late >= B2B_LATE_MIN)) {
                MotionStats::isr_saturated = MotionStats::isr_saturated + 1;
                uint32_t step = min_isr_ticks / 4 ? min_isr_ticks / 4 : 1;
                if (sat_extra < 8 * step) {  // at most 3x the shortest period in all
                    sat_extra += step;
                }
                uint32_t period = uint32_t(st.exec_segment->isrPeriod) + sat_extra;
                period          = period > 0xffff ? 0xffff : period;
                Stepping::setTimerPeriod(period);
                isr_period_now      = period * isr_cpu_per_timer;
                period_changed      = true;
                isr_trace.period    = period;
                isr_trace.sat_extra = sat_extra;
            }
#if DPC_STEP_DIAG
            MotionStats::isrIdle(win_idle / B2B_WINDOW);
#endif
            win_passes = 0;
            win_idle   = 0;
            win_behind = 0;
            win_late   = 0;
        }
    } else {
        win_passes = 0;
        win_idle   = 0;
        win_behind = 0;
        win_late   = 0;
    }
#endif
    isr_last_entry = isr_t0;
    isr_gap_valid  = isr_cpu_per_timer != 0;
    auto    n_axis = Axes::_numberAxis;

    AxisMask dirs = st.dir_outbits;
    if (zadj_inject) {
        zadj_inject = false;
        if (zadj_inject_neg) {
            set_bitnum(dirs, Z_AXIS);  // a set direction bit = negative
        } else {
            clear_bitnum(dirs, Z_AXIS);
        }
    }
    Stepping::step(st.step_outbits, dirs);
    st.step_outbits = 0;

    // If there is no step segment, attempt to pop one from the stepper buffer
    if (st.exec_segment == NULL) {
        // Anything in the buffer? If so, load and initialize next step segment.
        if (segment_buffer_head != segment_buffer_tail) {
            // Initialize new step segment and load number of steps to execute
            st.exec_segment = &segment_buffer[segment_buffer_tail];
#if DPC_STEP_DIAG
            MotionStats::pass_kind = MotionStats::pass_kind | MotionStats::PASS_SEG;
#endif
            // Initialize step segment timing per step and load number of steps to execute.
            // A new segment starts at its own period plus half the guard's
            // stretch of the last one (it was set to 0: back at the tight
            // period every ~10 ms segment while the cause went on)
            sat_extra = sat_extra / 2;
            {
                uint32_t period = uint32_t(st.exec_segment->isrPeriod) + sat_extra;
                period          = period > 0xffff ? 0xffff : period;
                Stepping::setTimerPeriod(period);
                isr_period_now      = period * isr_cpu_per_timer;
                isr_trace.period    = period;
                isr_trace.sat_extra = sat_extra;
            }
            period_changed = true;
            st.step_count = st.exec_segment->n_step;  // NOTE: Can sometimes be zero when moving slow.
            // If the new segment starts a new planner block, initialize stepper variables and counters.
            // NOTE: When the segment data index changes, this indicates a new planner block.
            if (st.exec_block_index != st.exec_segment->st_block_index) {
                st.exec_block_index = st.exec_segment->st_block_index;
                st.exec_block       = &st_block_buffer[st.exec_block_index];
#if DPC_STEP_DIAG
                MotionStats::gap_blocks = MotionStats::gap_blocks + 1;
#endif
                if (held_resume && st.exec_block_index == held_block) {
                    // The rest of a block stopped part way: where its counters were
                    for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
                        st.counter[axis] = held_counter[axis];
                    }
                    held_resume   = false;
                    held_captured = false;
                } else {
                    // Initialize Bresenham line and distance counters
                    for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
                        st.counter[axis] = st.exec_block->step_event_count >> 1;
                    }
                }
            }

            st.dir_outbits = st.exec_block->direction_bits;
            // Adjust Bresenham axis increment counters according to AMASS level.
            for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
                st.steps[axis] = st.exec_block->steps[axis] >> st.exec_segment->amass_level;
            }
            // Set real-time spindle output as segment is loaded, just prior to the first step.
            spindle_isr_set_speed(st.exec_segment->spindle_dev_speed);
        } else {
            // Segment buffer empty. Shutdown.
            // An underrun when the cycle still has motion that is not in the
            // segment buffer yet: the steps stop until it is refilled.
            if ((state_is(State::Cycle) || rewind_streaming) && (pl_block != NULL || plan_has_blocks())) {
                MotionStats::underrun(pl_block ? pl_block->line_number : -1, plan_queued_blocks(), pl_block != NULL);
            }
            isr_gap_valid = false;
#if DPC_STEP_DIAG
            MotionStats::stepStop();
#endif
            stop_stepping();
            if (!state_is(State::Jog)) {  // added to prevent ... jog after probing crash
                // Ensure pwm is set properly upon completion of rate-controlled motion.
                if (st.exec_block != NULL && st.exec_block->is_pwm_rate_adjusted) {
                    spindle_isr_set_speed(0);
                }
            }

            protocol_send_event_from_ISR(&cycleStopEvent);
            awake = false;
            // XXX this is probably redundant because stop_stepping()
            Stepping::unstep();
            isr_trace.in_pass = 0;
            return false;  // Nothing to do but exit.
        }
    }

    for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
        // Execute step displacement profile by Bresenham line algorithm
        st.counter[axis] += st.steps[axis];
        if (st.counter[axis] > st.exec_block->step_event_count) {
            set_bitnum(st.step_outbits, axis);
            st.counter[axis] -= st.exec_block->step_event_count;
        }
    }

    // Live Z adjust: one added Z step, at most one per zadj_isr_interval
#if DPC_STEP_DIAG
    MotionStats::gap_zadj = zadj_isr_target != zadj_isr_done;
#endif
    if (n_axis > Z_AXIS && zadj_isr_target != zadj_isr_done && !bitnum_is_true(st.step_outbits, Z_AXIS)) {
        int32_t now = getCpuTicks();
        if (now - zadj_next_tick >= 0) {
            zadj_next_tick  = now + zadj_isr_interval;
            bool neg        = zadj_isr_target < zadj_isr_done;
            zadj_inject     = true;
            zadj_inject_neg = neg;
            set_bitnum(st.step_outbits, Z_AXIS);
            zadj_isr_done            = zadj_isr_done + (neg ? -1 : 1);
#if DPC_STEP_DIAG
            MotionStats::zadjInjected();
#endif
        }
    }

    st.step_count--;  // Decrement step events count
    if (st.step_count == 0) {
        // Segment is complete. Discard current segment and advance segment indexing.
        seg_time_out        = seg_time_out + uint32_t(st.exec_segment->n_step) * st.exec_segment->isrPeriod;  // before the slot is freed
        st.exec_segment     = NULL;
        segment_buffer_tail = segment_buffer_tail >= (seg_cap - 1) ? 0 : segment_buffer_tail + 1;
    }

    Stepping::unstep();
#if defined(ESP32) && DPC_STEP_DIAG
    if (tw_armed) {
        tick_wrap_check();
    }
#endif
    isr_last_exit = getCpuTicks();
#if DPC_STEP_DIAG
    MotionStats::isrTime(uint32_t(isr_last_exit - isr_t0));
#endif
    isr_trace.in_pass = 0;
    return true;
}

// enabled. Startup init and limits call this function but shouldn't start the cycle.
void Stepper::wake_up() {
    if (awake) {
        return;
    }
    awake         = true;
    isr_gap_valid = false;  // the first entry after a start is not a pause
    MotionStats::stepStop();
    // Cancel any pending stepper disable
    protocol_cancel_disable_steppers();
    // Enable stepper drivers.
    Axes::set_disable(false, false);

    // Enable Stepping Driver Interrupt
    Stepping::startTimer();
}

void Stepper::go_idle() {
    awake = false;
    stop_stepping();
    protocol_disable_steppers();
}

// Reset and clear stepper subsystem variables
void Stepper::reset() {
    // Initialize Stepping driver idle state.
    Stepping::reset();

    go_idle();

    // Initialize stepper algorithm variables.
    memset(&prep, 0, sizeof(st_prep_t));
    memset(&st, 0, sizeof(stepper_t));
    forget_held_counters();
    st.exec_segment     = NULL;
    pl_block            = NULL;  // Planner block pointer used by segment buffer
    segment_buffer_tail = 0;
    segment_buffer_head = 0;  // empty = tail
    segment_next_head   = 1;
    seg_time_in         = 0;
    seg_time_out        = 0;
    st.step_outbits     = 0;
    st.dir_outbits      = 0;  // Initialize direction bits to default.
    // TODO do we need to turn step pins off?
}

// Called by planner_recalculate() when the executing block is updated by the new plan.
bool Stepper::update_plan_block_parameters() {
    if (pl_block != NULL) {  // Ignore if at start of a new block.
        prep.recalculate_flag.recalculate = 1;
        pl_block->entry_speed_sqr         = prep.current_speed * prep.current_speed;  // Update entry speed.
        pl_block                          = NULL;  // Flag prep_segment() to load and check active velocity profile.
        return true;
    }
    return false;
}

// Changes the run state of the step segment buffer to execute the special parking motion.
void Stepper::parking_setup_buffer() {
    capture_held_counters();
    st.exec_block_index = 0xff;  // the parking block always starts with fresh counters (see rewind_save())
    // Store step execution data of partially completed block, if necessary.
    if (prep.recalculate_flag.holdPartialBlock) {
        prep.last_st_block_index  = prep.st_block_index;
        prep.last_steps_remaining = prep.steps_remaining;
        prep.last_dt_remainder    = prep.dt_remainder;
        prep.last_step_per_mm     = prep.step_per_mm;
    }
    // Set flags to execute a parking motion
    prep.recalculate_flag.parking     = 1;
    prep.recalculate_flag.recalculate = 0;
    pl_block                          = NULL;  // Always reset parking motion to reload new block.
}

// Restores the step segment buffer to the normal run state after a parking motion.
void Stepper::parking_restore_buffer() {
    // Restore step execution data and flags of partially completed block, if necessary.
    if (prep.recalculate_flag.holdPartialBlock) {
        st_prep_block                          = &st_block_buffer[prep.last_st_block_index];
        prep.st_block_index                    = prep.last_st_block_index;
        prep.steps_remaining                   = prep.last_steps_remaining;
        prep.dt_remainder                      = prep.last_dt_remainder;
        prep.step_per_mm                       = prep.last_step_per_mm;
        prep.recalculate_flag.holdPartialBlock = 1;
        prep.recalculate_flag.recalculate      = 1;
        prep.req_mm_increment                  = REQ_MM_INCREMENT_SCALAR / prep.step_per_mm;  // Recompute this value.
        resume_held_counters();
    } else {
        prep.recalculate_flag = {};
    }
    st.exec_block_index = 0xff;  // the next block is loaded as new (see rewind_save())

    pl_block = NULL;  // Set to reload next block.
}

// Handwheel rewind (Stepper.h). The rewind's blocks go through the whole
// stepper block ring, so the held block's entry is kept too.
static st_prep_t  rewind_prep;
static st_block_t rewind_st_block;
static bool       rewind_saved = false;

void Stepper::rewind_save() {
    capture_held_counters();
    rewind_streaming = true;
    // The ISR resets its Bresenham counters only when the block index changes.
    // A motion in between (a rewind Z move, parking) can leave the ISR on the
    // very index the next motion's first block gets: that block then ran on
    // the previous one's counters and ended a step off on each axis (rewind
    // with a Z change: back at 882,607,9 instead of 881,608,8). The ISR is
    // idle here; the next block always loads as new.
    st.exec_block_index = 0xff;
    rewind_prep     = prep;
    rewind_st_block = *(st_block_t*)&st_block_buffer[prep.st_block_index];
    rewind_saved    = true;
    // The next block is loaded fresh, from rest
    prep.recalculate_flag = {};
    pl_block              = NULL;
}

void Stepper::rewind_restore() {
    rewind_streaming = false;
    if (!rewind_saved) {
        return;
    }
    rewind_saved = false;
    prep         = rewind_prep;
    *(st_block_t*)&st_block_buffer[prep.st_block_index] = rewind_st_block;
    st.exec_block_index = 0xff;  // the interrupt reloads the block and its counters
    if (prep.recalculate_flag.holdPartialBlock) {
        prep.recalculate_flag.recalculate = 1;  // its rest of the block, from rest
        resume_held_counters();
    } else {
        prep.recalculate_flag = {};
    }
    pl_block = NULL;  // reload the job's block
}

void Stepper::rewind_forget() {
    rewind_streaming = false;
    rewind_saved     = false;
    forget_held_counters();
}

// Motion time in the segment buffer (us): the recovery writer waits for
// enough of it before a flash write (which stalls segment preparation).
uint32_t Stepper::buffered_us() {
    if (!Stepping::fStepperTimer) {
        return 0;
    }
    return uint32_t(uint64_t(seg_time_in - seg_time_out) * 1000000u / Stepping::fStepperTimer);
}

bool Stepper::running() {
    return awake;
}

// Increments the step segment buffer block data ring buffer.
static uint8_t next_block_index(uint8_t block_index) {
    block_index++;
    return block_index == (seg_cap - 1) ? 0 : block_index;
}

/* Prepares step segment buffer. Continuously called from main program.

   The segment buffer is an intermediary buffer interface between the execution of steps
   by the stepper algorithm and the velocity profiles generated by the planner. The stepper
   algorithm only executes steps within the segment buffer and is filled by the main program
   when steps are "checked-out" from the first block in the planner buffer. This keeps the
   step execution and planning optimization processes atomic and protected from each other.
   The number of steps "checked-out" from the planner buffer and the number of segments in
   the segment buffer is sized and computed such that no operation in the main program takes
   longer than the time it takes the stepper algorithm to empty it before refilling it.
   Currently, the segment buffer conservatively holds roughly up to 40-50 msec of steps.
   NOTE: Computation units are in steps, millimeters, and minutes.
*/
// $Stepping/SCurve: Off, Light (k = 0.5), Full (k = 1)
static float scurve_strength() {
    switch (MotionStats::scurveMode()) {
        case 1:
            return 0.5f;
        case 2:
            return 1.0f;
        default:
            return 0.0f;
    }
}

// After a block's velocity profile was (re)computed: which of its ramps get
// the S shape.  See SCurve.h; the distances and times are those of the
// straight ramps, so nothing here can make a move longer or faster.
static void scurve_plan(bool recalc, uint8_t old_ramp_type, bool old_s_on, uint8_t old_s_type) {
    float k = sys.step_control.executeSysMotion ? 0.0f : scurve_strength();

    // How this block ends: still accelerating (into the next block),
    // decelerating on into the next block, or at a point of zero acceleration.
    if (prep.ramp_type == RAMP_ACCEL && prep.accelerate_until <= 0.0f) {
        prep.end_state = 1;
    } else if (prep.ramp_type != RAMP_CRUISE || prep.decelerate_after > 0.0f || prep.exit_speed < prep.maximum_speed) {
        prep.end_state = plan_next_block_starts_decel() ? 2 : 0;
    } else {
        prep.end_state = 0;
    }

    if (recalc && old_s_on) {
        // The planner changed this block while an S-ramp ran.  Keep it if it
        // still heads for the same speed; otherwise finish this ramp straight
        // (starting a new S-ramp now would drop the acceleration to zero).
        if (old_s_type == RAMP_ACCEL && prep.ramp_type == RAMP_ACCEL && prep.accelerate_until > 0.0f &&
            fabsf(prep.maximum_speed - prep.s_ramp.v1) <= 0.001f * prep.s_ramp.v1) {
            float end = prep.s_ramp.endMm();
            if (end >= prep.decelerate_after) {
                prep.accelerate_until = end;  // the S-ramp's own end
                prep.s_decel_ok       = k > 0 && prep.end_state != 2;
                return;  // s_on stays
            }
        }
        if (old_s_type == RAMP_DECEL && prep.ramp_type == RAMP_DECEL) {
            // Still decelerating to the block end.  An S-deceleration is faster
            // than the straight one at the same point, so it must not be
            // finished straight (the straight ramp could not slow down in time).
            // Keep it; if the new exit speed is higher (more blocks arrived), it
            // stops there and cruises to the block end.
            prep.s_floor = prep.exit_speed > prep.s_ramp.v1 + 0.001f ? prep.exit_speed : 0.0f;
            return;
        }
        // Accelerating, or the new plan has room to speed up or cruise: the
        // straight plan from here is feasible.
        prep.s_on       = false;
        prep.s_decel_ok = false;
        return;
    }
    prep.s_on = false;
    if (k <= 0.0f) {
        prep.s_decel_ok = false;
        return;
    }
    // A ramp that starts now starts from zero acceleration if this is a new
    // block entered at rest / cruising, or a recalculation while cruising.
    bool calm = recalc ? (old_ramp_type == RAMP_CRUISE) : (prep.start_state == 0);
    if (prep.ramp_type == RAMP_ACCEL && prep.accelerate_until > 0.0f && calm && prep.maximum_speed > prep.current_speed) {
        prep.s_ramp.start(k, prep.current_speed, prep.maximum_speed, pl_block->acceleration, pl_block->millimeters);
        prep.s_on   = true;
        prep.s_type = RAMP_ACCEL;
    }
    // The deceleration: shaped when it starts inside the block (after a
    // cruise or an S-acceleration) or the block starts with it from a calm
    // entry, and it does not run on into the next block.
    bool decel_inside = prep.ramp_type != RAMP_DECEL || calm;
    prep.s_decel_ok   = decel_inside && prep.end_state != 2 && prep.ramp_type != RAMP_DECEL_OVERRIDE;
}

void Stepper::prep_buffer() {
    // Block step prep buffer, while in a suspend state and there is no suspend motion to execute.
    if (sys.step_control.endMotion) {
        return;
    }

    // Fill while there is a free entry: up to stepping/segments - 1 entries as
    // always, and beyond that - up to the time budget - only while the planner
    // is well stocked during a file job in Cycle (the job streams ahead). For
    // motion fed just in time - jogging, the handwheel, rewind (it runs in Hold),
    // G-code streamed over a link - the last block's ramp down to zero would be
    // committed earlier and the motion slowed although the next request was
    // about to arrive: there the depth stays as it was.
    const uint32_t queued  = uint32_t(config->_planner_blocks - 1) - plan_get_block_buffer_available();
    const uint32_t deepMin = std::max<uint32_t>(8, uint32_t(config->_planner_blocks) / 2);
    const bool     deepOk  = queued >= deepMin && state_is(State::Cycle) && Job::active();
    while (segment_buffer_tail != segment_next_head) {  // Check if we need to fill the buffer.
        uint32_t used = (segment_buffer_head + seg_cap - segment_buffer_tail) % seg_cap;
        if (used >= uint32_t(Stepping::_segments - 1) && !(deepOk && seg_time_in - seg_time_out < seg_time_budget)) {
            break;
        }
        // Determine if we need to load a new planner block or if the block needs to be recomputed.
        if (pl_block == NULL) {
            // Query planner for a queued block
            if (sys.step_control.executeSysMotion) {
                pl_block = plan_get_system_motion_block();
            } else {
                pl_block = plan_get_current_block();
            }

            if (pl_block == NULL) {
                return;  // No planner blocks. Exit.
            }

            // Check if we need to only recompute the velocity profile or load a new block.
            bool    recalc         = prep.recalculate_flag.recalculate;
            uint8_t old_ramp_type  = prep.ramp_type;
            bool    old_s_on       = prep.s_on;
            uint8_t old_s_type     = prep.s_type;
            if (!recalc) {
                prep.start_state = prep.end_state;  // the previous block's end
            }
            if (prep.recalculate_flag.recalculate) {
                if (prep.recalculate_flag.parking) {
                    prep.recalculate_flag.recalculate = 0;
                } else {
                    prep.recalculate_flag = {};
                }
            } else {
                // Load the Bresenham stepping data for the block.
                prep.st_block_index = next_block_index(prep.st_block_index);
                // Prepare and copy Bresenham algorithm segment data from the new planner block, so that
                // when the segment buffer completes the planner block, it may be discarded when the
                // segment buffer finishes the prepped block, but the stepper ISR is still executing it.
                st_prep_block                 = &st_block_buffer[prep.st_block_index];
                st_prep_block->direction_bits = pl_block->direction_bits;
                auto n_axis                   = Axes::_numberAxis;

                // Bit-shift multiply all Bresenham data by the max AMASS level so that
                // we never divide beyond the original data anywhere in the algorithm.
                // If the original data is divided, we can lose a step from integer roundoff.
                for (axis_t axis = X_AXIS; axis < n_axis; axis++) {
                    st_prep_block->steps[axis] = pl_block->steps[axis] << maxAmassLevel;
                }
                st_prep_block->step_event_count = pl_block->step_event_count << maxAmassLevel;

                // Initialize segment buffer data for generating the segments.
                prep.steps_remaining  = (float)pl_block->step_event_count;
                prep.step_per_mm      = prep.steps_remaining / pl_block->millimeters;
                prep.req_mm_increment = REQ_MM_INCREMENT_SCALAR / prep.step_per_mm;
                prep.dt_remainder     = 0.0;  // Reset for new segment block
                if ((sys.step_control.executeHold) || prep.recalculate_flag.decelOverride) {
                    // New block loaded mid-hold. Override planner block entry speed to enforce deceleration.
                    prep.current_speed                  = prep.exit_speed;
                    pl_block->entry_speed_sqr           = prep.exit_speed * prep.exit_speed;
                    prep.recalculate_flag.decelOverride = 0;
                } else {
                    prep.current_speed = sqrtf(pl_block->entry_speed_sqr);
                }

                // prep.inv_rate is only used if is_pwm_rate_adjusted is true
                st_prep_block->is_pwm_rate_adjusted = false;  // set default value

                if (spindle->isRateAdjusted()) {
                    if (pl_block->spindle == SpindleState::Ccw) {
                        // Pre-compute inverse programmed rate to speed up PWM updating per step segment.
                        prep.inv_rate                       = 1.0f / pl_block->programmed_rate;
                        st_prep_block->is_pwm_rate_adjusted = true;
                    }
                }
            }
            /* ---------------------------------------------------------------------------------
             Compute the velocity profile of a new planner block based on its entry and exit
             speeds, or recompute the profile of a partially-completed planner block if the
             planner has updated it. For a commanded forced-deceleration, such as from a feed
             hold, override the planner velocities and decelerate to the target exit speed.
            */
            prep.mm_complete  = 0.0;  // Default velocity profile complete at 0.0mm from end of block.
            float inv_2_accel = 0.5f / pl_block->acceleration;
            if (sys.step_control.executeHold) {  // [Forced Deceleration to Zero Velocity]
                // Compute velocity profile parameters for a feed hold in-progress. This profile overrides
                // the planner block profile, enforcing a deceleration to zero speed.
                prep.ramp_type  = RAMP_DECEL;
                prep.s_on       = false;  // a feed hold stops along a straight ramp
                prep.s_decel_ok = false;
                // Compute decelerate distance relative to end of block.
                float decel_dist = pl_block->millimeters - inv_2_accel * pl_block->entry_speed_sqr;
                if (decel_dist < 0.0) {
                    // Deceleration through entire planner block. End of feed hold is not in this block.
                    prep.exit_speed = sqrtf(pl_block->entry_speed_sqr - 2 * pl_block->acceleration * pl_block->millimeters);
                } else {
                    prep.mm_complete = decel_dist;  // End of feed hold.
                    prep.exit_speed  = 0.0;
                }
            } else {  // [Normal Operation]
                // Compute or recompute velocity profile parameters of the prepped planner block.
                prep.ramp_type        = RAMP_ACCEL;  // Initialize as acceleration ramp.
                prep.accelerate_until = pl_block->millimeters;
                float exit_speed_sqr;
                float nominal_speed;
                if (sys.step_control.executeSysMotion) {
                    prep.exit_speed = exit_speed_sqr = 0.0;  // Enforce stop at end of system motion.
                } else {
                    exit_speed_sqr  = plan_get_exec_block_exit_speed_sqr();
                    prep.exit_speed = sqrtf(exit_speed_sqr);
                }

                nominal_speed            = plan_compute_profile_nominal_speed(pl_block);
                float nominal_speed_sqr  = nominal_speed * nominal_speed;
                float intersect_distance = 0.5f * (pl_block->millimeters + inv_2_accel * (pl_block->entry_speed_sqr - exit_speed_sqr));
                if (pl_block->entry_speed_sqr > nominal_speed_sqr) {  // Only occurs during override reductions.
                    prep.accelerate_until = pl_block->millimeters - inv_2_accel * (pl_block->entry_speed_sqr - nominal_speed_sqr);
                    if (prep.accelerate_until <= 0.0) {  // Deceleration-only.
                        prep.ramp_type = RAMP_DECEL;
                        // prep.decelerate_after = pl_block->millimeters;
                        // prep.maximum_speed = prep.current_speed;
                        // Compute override block exit speed since it doesn't match the planner exit speed.
                        prep.exit_speed = sqrtf(pl_block->entry_speed_sqr - 2 * pl_block->acceleration * pl_block->millimeters);
                        prep.recalculate_flag.decelOverride = 1;  // Flag to load next block as deceleration override.
                        // TODO: Determine correct handling of parameters in deceleration-only.
                        // Can be tricky since entry speed will be current speed, as in feed holds.
                        // Also, look into near-zero speed handling issues with this.
                    } else {
                        // Decelerate to cruise or cruise-decelerate types. Guaranteed to intersect updated plan.
                        prep.decelerate_after = inv_2_accel * (nominal_speed_sqr - exit_speed_sqr);
                        prep.maximum_speed    = nominal_speed;
                        prep.ramp_type        = RAMP_DECEL_OVERRIDE;
                    }
                } else if (intersect_distance > 0.0) {
                    if (intersect_distance < pl_block->millimeters) {  // Either trapezoid or triangle types
                        // NOTE: For acceleration-cruise and cruise-only types, following calculation will be 0.0.
                        prep.decelerate_after = inv_2_accel * (nominal_speed_sqr - exit_speed_sqr);
                        if (prep.decelerate_after < intersect_distance) {  // Trapezoid type
                            prep.maximum_speed = nominal_speed;
                            if (pl_block->entry_speed_sqr == nominal_speed_sqr) {
                                // Cruise-deceleration or cruise-only type.
                                prep.ramp_type = RAMP_CRUISE;
                            } else {
                                // Full-trapezoid or acceleration-cruise types
                                prep.accelerate_until -= inv_2_accel * (nominal_speed_sqr - pl_block->entry_speed_sqr);
                            }
                        } else {  // Triangle type
                            prep.accelerate_until = intersect_distance;
                            prep.decelerate_after = intersect_distance;
                            prep.maximum_speed    = sqrtf(2.0f * pl_block->acceleration * intersect_distance + exit_speed_sqr);
                        }
                    } else {  // Deceleration-only type
                        prep.ramp_type = RAMP_DECEL;
                        // prep.decelerate_after = pl_block->millimeters;
                        // prep.maximum_speed = prep.current_speed;
                    }
                } else {  // Acceleration-only type
                    prep.accelerate_until = 0.0;
                    prep.decelerate_after = 0.0;
                    prep.maximum_speed    = prep.exit_speed;
                }
                scurve_plan(recalc, old_ramp_type, old_s_on, old_s_type);
            }

            sys.step_control.updateSpindleSpeed = true;  // Force update whenever updating block.
        }

        // Initialize new segment
        volatile segment_t* prep_segment = &segment_buffer[segment_buffer_head];

        // Set new segment to point to the current segment data block.
        prep_segment->st_block_index = prep.st_block_index;

        /*------------------------------------------------------------------------------------
            Compute the average velocity of this new segment by determining the total distance
          traveled over the segment time DT_SEGMENT. The following code first attempts to create
          a full segment based on the current ramp conditions. If the segment time is incomplete
          when terminating at a ramp state change, the code will continue to loop through the
          progressing ramp states to fill the remaining segment execution time. However, if
          an incomplete segment terminates at the end of the velocity profile, the segment is
          considered completed despite having a truncated execution time less than DT_SEGMENT.
            The velocity profile is always assumed to progress through the ramp sequence:
          acceleration ramp, cruising state, and deceleration ramp. Each ramp's travel distance
          may range from zero to the length of the block. Velocity profiles can end either at
          the end of planner block (typical) or mid-block at the end of a forced deceleration,
          such as from a feed hold.
        */
        float dt_max   = DT_SEGMENT;                                // Maximum segment time
        float dt       = 0.0;                                       // Initialize segment time
        float time_var = dt_max;                                    // Time worker variable
        float mm_var;                                               // mm-Distance worker variable
        float speed_var;                                            // Speed worker variable
        float mm_remaining = pl_block->millimeters;                 // New segment distance from end of block.
        float minimum_mm   = mm_remaining - prep.req_mm_increment;  // Guarantee at least one step.

        if (minimum_mm < 0.0) {
            minimum_mm = 0.0;
        }
        bool  seg_shaped = false;                // an S-ramp shaped this segment ($Stepping/Trace)
        float seg_v0     = prep.current_speed;  // speed at the segment start

        do {
            switch (prep.ramp_type) {
                case RAMP_DECEL_OVERRIDE:
                    speed_var = pl_block->acceleration * time_var;
                    mm_var    = time_var * (prep.current_speed - 0.5f * speed_var);
                    mm_remaining -= mm_var;
                    if ((mm_remaining < prep.accelerate_until) || (mm_var <= 0)) {
                        // Cruise or cruise-deceleration types only for deceleration override.
                        mm_remaining       = prep.accelerate_until;  // NOTE: 0.0 at EOB
                        time_var           = 2.0f * (pl_block->millimeters - mm_remaining) / (prep.current_speed + prep.maximum_speed);
                        prep.ramp_type     = RAMP_CRUISE;
                        prep.current_speed = prep.maximum_speed;
                    } else {  // Mid-deceleration override ramp.
                        prep.current_speed -= speed_var;
                    }
                    break;
                case RAMP_ACCEL:
                    if (prep.s_on && prep.s_type == RAMP_ACCEL) {
                        seg_shaped = true;
                        float tn   = prep.s_ramp.t + time_var;
                        float mm = prep.s_ramp.mm0 - prep.s_ramp.distAt(tn);
                        if (tn >= prep.s_ramp.T || mm <= prep.accelerate_until) {
                            // End of the S-ramp: the same point and speed as the straight one
                            if (tn > prep.s_ramp.T) {
                                time_var = prep.s_ramp.T - prep.s_ramp.t;
                            }
                            mm_remaining       = prep.accelerate_until;
                            prep.current_speed = prep.maximum_speed;
                            prep.s_on          = false;
                            prep.ramp_type     = (mm_remaining <= prep.decelerate_after) ? RAMP_DECEL : RAMP_CRUISE;
                        } else {
                            prep.s_ramp.t      = tn;
                            mm_remaining       = mm;
                            prep.current_speed = prep.s_ramp.speedAt(tn);
                        }
                        break;
                    }
                    // NOTE: Acceleration ramp only computes during first do-while loop.
                    speed_var = pl_block->acceleration * time_var;
                    mm_remaining -= time_var * (prep.current_speed + 0.5f * speed_var);
                    if (mm_remaining < prep.accelerate_until) {  // End of acceleration ramp.
                        // Acceleration-cruise, acceleration-deceleration ramp junction, or end of block.
                        mm_remaining = prep.accelerate_until;  // NOTE: 0.0 at EOB
                        time_var     = 2.0f * (pl_block->millimeters - mm_remaining) / (prep.current_speed + prep.maximum_speed);
                        if (mm_remaining == prep.decelerate_after) {
                            prep.ramp_type = RAMP_DECEL;
                        } else {
                            prep.ramp_type = RAMP_CRUISE;
                        }
                        prep.current_speed = prep.maximum_speed;
                    } else {  // Acceleration only.
                        prep.current_speed += speed_var;
                    }
                    break;
                case RAMP_CRUISE:
                    // NOTE: mm_var used to retain the last mm_remaining for incomplete segment time_var calculations.
                    // NOTE: If maximum_speed*time_var value is too low, round-off can cause mm_var to not change. To
                    //   prevent this, simply enforce a minimum speed threshold in the planner.
                    mm_var = mm_remaining - prep.maximum_speed * time_var;
                    if (mm_var < prep.decelerate_after) {  // End of cruise.
                        // Cruise-deceleration junction or end of block.
                        time_var       = (mm_remaining - prep.decelerate_after) / prep.maximum_speed;
                        mm_remaining   = prep.decelerate_after;  // NOTE: 0.0 at EOB
                        prep.ramp_type = RAMP_DECEL;
                    } else {  // Cruising only.
                        mm_remaining = mm_var;
                    }
                    break;
                default:  // case RAMP_DECEL:
                    if (prep.s_decel_ok && !prep.s_on && !sys.step_control.executeHold) {
                        // A deceleration that starts here, from zero acceleration, and
                        // ends this block at its exit speed: shape it, if the distance
                        // left is the one the straight ramp needs (it always is, unless
                        // the plan changed underneath).
                        prep.s_decel_ok = false;
                        float need = (prep.current_speed * prep.current_speed - prep.exit_speed * prep.exit_speed) * (0.5f / pl_block->acceleration);
                        float have = mm_remaining - prep.mm_complete;
                        if (prep.current_speed > prep.exit_speed && fabsf(need - have) <= 0.002f * have + 0.0005f) {
                            prep.s_ramp.start(scurve_strength(), prep.current_speed, prep.exit_speed, pl_block->acceleration, mm_remaining);
                            prep.s_on    = true;
                            prep.s_type  = RAMP_DECEL;
                            prep.s_floor = 0.0f;
                        }
                    }
                    if (prep.s_on && prep.s_type == RAMP_DECEL) {
                        seg_shaped = true;
                        float tn   = prep.s_ramp.t + time_var;
                        float mm = prep.s_ramp.mm0 - prep.s_ramp.distAt(tn);
                        if (prep.s_floor > 0.0f && prep.s_ramp.speedAt(tn > prep.s_ramp.T ? prep.s_ramp.T : tn) <= prep.s_floor) {
                            // Down to the new exit speed: find when, then cruise to the block end
                            float lo = prep.s_ramp.t, hi = tn > prep.s_ramp.T ? prep.s_ramp.T : tn;
                            for (int i = 0; i < 24; ++i) {
                                float mid = 0.5f * (lo + hi);
                                if (prep.s_ramp.speedAt(mid) > prep.s_floor) {
                                    lo = mid;
                                } else {
                                    hi = mid;
                                }
                            }
                            time_var              = hi - prep.s_ramp.t;
                            mm_remaining          = prep.s_ramp.mm0 - prep.s_ramp.distAt(hi);
                            if (mm_remaining < prep.mm_complete) {
                                mm_remaining = prep.mm_complete;
                            }
                            prep.current_speed    = prep.s_floor;
                            prep.maximum_speed    = prep.s_floor;
                            prep.decelerate_after = prep.mm_complete;
                            prep.ramp_type        = RAMP_CRUISE;
                            prep.s_on             = false;
                            prep.s_floor          = 0.0f;
                            break;
                        }
                        if (tn >= prep.s_ramp.T || mm <= prep.mm_complete) {
                            if (tn > prep.s_ramp.T) {
                                time_var = prep.s_ramp.T - prep.s_ramp.t;
                            }
                            mm_remaining       = prep.mm_complete;
                            prep.current_speed = prep.exit_speed;
                            prep.s_on          = false;
                        } else {
                            prep.s_ramp.t      = tn;
                            mm_remaining       = mm;
                            prep.current_speed = prep.s_ramp.speedAt(tn);
                        }
                        break;
                    }
                    // NOTE: mm_var used as a misc worker variable to prevent errors when near zero speed.
                    speed_var = pl_block->acceleration * time_var;  // Used as delta speed (mm/min)
                    if (prep.current_speed > speed_var) {           // Check if at or below zero speed.
                        // Compute distance from end of segment to end of block.
                        mm_var = mm_remaining - time_var * (prep.current_speed - 0.5f * speed_var);  // (mm)
                        if (mm_var > prep.mm_complete) {                                             // Typical case. In deceleration ramp.
                            mm_remaining = mm_var;
                            prep.current_speed -= speed_var;
                            break;  // Segment complete. Exit switch-case statement. Continue do-while loop.
                        }
                    }
                    // Otherwise, at end of block or end of forced-deceleration.
                    time_var           = 2.0f * (mm_remaining - prep.mm_complete) / (prep.current_speed + prep.exit_speed);
                    mm_remaining       = prep.mm_complete;
                    prep.current_speed = prep.exit_speed;
            }

            dt += time_var;  // Add computed ramp time to total segment time.
            if (dt < dt_max) {
                time_var = dt_max - dt;  // **Incomplete** At ramp junction.
            } else {
                if (mm_remaining > minimum_mm) {  // Check for very slow segments with zero steps.
                    // Increase segment time to ensure at least one step in segment. Override and loop
                    // through distance calculations until minimum_mm or mm_complete.
                    dt_max += DT_SEGMENT;
                    time_var = dt_max - dt;
                } else {
                    break;  // **Complete** Exit loop. Segment execution time maxed.
                }
            }
        } while (mm_remaining > prep.mm_complete);  // **Complete** Exit loop. Profile complete.

        /* -----------------------------------------------------------------------------------
          Compute spindle speed PWM output for step segment
        */
        if (st_prep_block->is_pwm_rate_adjusted || sys.step_control.updateSpindleSpeed) {
            if (pl_block->spindle != SpindleState::Disable) {
                float speed = pl_block->spindle_speed;
                // NOTE: Feed and rapid overrides are independent of PWM value and do not alter laser power/rate.
                if (st_prep_block->is_pwm_rate_adjusted) {
                    speed *= (prep.current_speed * prep.inv_rate);
                    // log_debug("RPM " << rpm);
                    // log_debug("Rates CV " << prep.current_speed << " IV " << prep.inv_rate << " RPM " << rpm);
                }
                // If current_speed is zero, then may need to be rpm_min*(100/MAX_SPINDLE_SPEED_OVERRIDE)
                // but this would be instantaneous only and during a motion. May not matter at all.

                prep.current_spindle_speed = speed;
            } else {
                sys.set_spindle_speed(0);
                prep.current_spindle_speed = 0;
            }
            sys.step_control.updateSpindleSpeed = false;
        }
        prep_segment->spindle_speed     = prep.current_spindle_speed;
        prep_segment->spindle_dev_speed = spindle->mapSpeed(pl_block->spindle, prep.current_spindle_speed);  // Reload segment PWM value

        /* -----------------------------------------------------------------------------------
           Compute segment step rate, steps to execute, and apply necessary rate corrections.
           NOTE: Steps are computed by direct scalar conversion of the millimeter distance
           remaining in the block, rather than incrementally tallying the steps executed per
           segment. This helps in removing floating point round-off issues of several additions.
           However, since floats have only 7.2 significant digits, long moves with extremely
           high step counts can exceed the precision of floats, which can lead to lost steps.
           Fortunately, this scenario is highly unlikely and unrealistic in typical DIY CNC
           machines (i.e. exceeding 10 meters axis travel at 200 step/mm).
        */
        float step_dist_remaining    = prep.step_per_mm * mm_remaining;                       // Convert mm_remaining to steps
        float n_steps_remaining      = ceilf(step_dist_remaining);                            // Round-up current steps remaining
        float last_n_steps_remaining = ceilf(prep.steps_remaining);                           // Round-up last steps remaining
        prep_segment->n_step         = uint16_t(last_n_steps_remaining - n_steps_remaining);  // Compute number of steps to execute.

        // Bail if we are at the end of a feed hold and don't have a step to execute.
        if (prep_segment->n_step == 0) {
            if (sys.step_control.executeHold) {
                // Less than one step to decelerate to zero speed, but already very close. AMASS
                // requires full steps to execute. So, just bail.
                sys.step_control.endMotion = true;
                if (!(prep.recalculate_flag.parking)) {
                    prep.recalculate_flag.holdPartialBlock = 1;
                }
                return;  // Segment not generated, but current step data still retained.
            }
        }

        // Compute segment step rate. Since steps are integers and mm distances traveled are not,
        // the end of every segment can have a partial step of varying magnitudes that are not
        // executed, because the stepper ISR requires whole steps due to the AMASS algorithm. To
        // compensate, we track the time to execute the previous segment's partial step and simply
        // apply it with the partial step distance to the current segment, so that it minutely
        // adjusts the whole segment rate to keep step output exact. These rate adjustments are
        // typically very small and do not adversely effect performance, but ensures that the
        // system outputs the exact acceleration and velocity profiles computed by the planner.

        dt += prep.dt_remainder;  // Apply previous segment partial step execute time
        // dt is in minutes so inv_rate is in minutes
        float inv_rate = dt / (last_n_steps_remaining - step_dist_remaining);  // Compute adjusted step rate inverse

        MotionStats::segment(dt, prep_segment->n_step, pl_block->steps, pl_block->step_event_count, Axes::_numberAxis, prep.current_speed,
                             prep.current_speed > seg_v0 ? 'A' : prep.current_speed < seg_v0 ? 'D' : 'C', seg_shaped);

        // Compute CPU cycles per step for the prepped segment.
        // fStepperTimer is in units of timerTicks/sec, so the dimensional analysis is
        // timerTicks/sec * 60 sec/minute * minutes = timerTicks
        uint32_t timerTicks = uint32_t(ceilf((Machine::Stepping::fStepperTimer * 60) * inv_rate));  // (timerTicks/step)
        uint8_t  level;

        // Compute step timing and multi-axis smoothing level.
        for (level = 0; level < maxAmassLevel; level++) {
            if (timerTicks * amassFactor < Machine::Stepping::fStepperTimer) {
                break;
            }
            timerTicks >>= 1;
        }
        if (level == 0 && timerTicks < min_isr_ticks) {
            timerTicks = min_isr_ticks;  // faster than the engine can step: see min_isr_ticks
            // counted for the block's dominant axis (the one with the most steps)
            axis_t dom = X_AXIS;
            for (axis_t a = X_AXIS; a < Axes::_numberAxis; a++) {
                if (pl_block->steps[a] > pl_block->steps[dom]) {
                    dom = a;
                }
            }
            MotionStats::rateCapped(dom);
        }
        // The step event rate the ISR actually runs this segment at (timer
        // ticks are whole numbers, AMASS divides the events): $SST PEAK_SENT
        if (timerTicks) {
            float sentRate = float(Machine::Stepping::fStepperTimer) / (float(timerTicks > 0xffff ? 0xffff : timerTicks) * float(1u << level));
            MotionStats::segmentSent(sentRate, pl_block->steps, pl_block->step_event_count, Axes::_numberAxis);
        }
        prep_segment->amass_level = level;
        prep_segment->n_step <<= level;
        // isrPeriod is stored as 16 bits, so limit timerTicks to the
        // largest value that will fit in a uint16_t.
        prep_segment->isrPeriod = timerTicks > 0xffff ? 0xffff : timerTicks;

        // Segment complete! Increment segment buffer indices, so stepper ISR can immediately execute it.
        seg_time_in += uint32_t(prep_segment->n_step) * prep_segment->isrPeriod;
        auto lastseg        = segment_next_head;
        segment_next_head   = segment_next_head >= (seg_cap - 1) ? 0 : segment_next_head + 1;
        segment_buffer_head = lastseg;

        // Update the appropriate planner and segment data.
        pl_block->millimeters = mm_remaining;
        prep.steps_remaining  = n_steps_remaining;
        prep.dt_remainder     = (n_steps_remaining - step_dist_remaining) * inv_rate;
        // Check for exit conditions and flag to load next planner block.
        if (mm_remaining == prep.mm_complete) {
            // End of planner block or forced-termination. No more distance to be executed.
            if (mm_remaining > 0.0) {  // At end of forced-termination.
                // Reset prep parameters for resuming and then bail. Allow the stepper ISR to complete
                // the segment queue, where realtime protocol will set new state upon receiving the
                // cycle stop flag from the ISR. Prep_segment is blocked until then.
                sys.step_control.endMotion = true;
                if (!(prep.recalculate_flag.parking)) {
                    prep.recalculate_flag.holdPartialBlock = 1;
                }
                return;  // Bail!
            } else {     // End of planner block
                // The planner block is complete. All steps are set to be executed in the segment buffer.
                if (sys.step_control.executeSysMotion) {
                    sys.step_control.endMotion = true;
                    return;
                }
                pl_block = NULL;  // Set pointer to indicate check and load next planner block.
                plan_discard_current_block();
            }
        }
    }
}

// Called by realtime status reporting to fetch the current speed being executed. This value
// however is not exactly the current speed, but the speed computed in the last step segment
// in the segment buffer. It will always be behind by up to the number of segment blocks (-1)
// divided by the ACCELERATION TICKS PER SECOND in seconds.
float Stepper::get_realtime_rate() {
    switch (sys.state()) {
        case State::Cycle:
        case State::Homing:
        case State::Hold:
        case State::Jog:
        case State::SafetyDoor:
            return prep.current_speed;
        default:
            return 0.0f;
    }
}

// ---- Step interrupt trace kept across a crash restart (isr_trace.h)
#if __has_include(<esp_attr.h>)
#    include <esp_attr.h>
#endif
#ifndef __NOINIT_ATTR
#    define __NOINIT_ATTR
#endif
#if defined(ESP32) && __has_include("soc/assist_debug_reg.h")
#    include "soc/assist_debug_reg.h"
#    include "soc/rtc_cntl_reg.h"
#    include "soc/system_reg.h"
#    if defined(ASSIST_DEBUG_CORE_1_RCD_PDEBUGPC_REG) && defined(ASSIST_DEBUG_CORE_1_RCD_RECORDING_REG)
#        define ISR_TRACE_PC 1
#    endif
#endif
__NOINIT_ATTR IsrTrace isr_trace;

// The step interrupt's core (1) as the other core sees it (isr_trace.h)
static uint32_t core1_pc() {
#ifdef ISR_TRACE_PC
    return REG_READ(ASSIST_DEBUG_CORE_1_RCD_PDEBUGPC_REG);
#else
    return 0;
#endif
}
static uint32_t core1_stall_bits() {
    uint32_t b = 0;
#if defined(ISR_TRACE_PC) && defined(RTC_CNTL_SW_STALL_APPCPU_C0_M) && defined(RTC_CNTL_SW_STALL_APPCPU_C1_M)
    if (REG_READ(RTC_CNTL_OPTIONS0_REG) & RTC_CNTL_SW_STALL_APPCPU_C0_M) {
        b |= 1;
    }
    if (REG_READ(RTC_CNTL_SW_CPU_STALL_REG) & RTC_CNTL_SW_STALL_APPCPU_C1_M) {
        b |= 2;
    }
#endif
#if defined(ISR_TRACE_PC) && defined(SYSTEM_CONTROL_CORE_1_RUNSTALL)
    if (REG_GET_BIT(SYSTEM_CORE_1_CONTROL_0_REG, SYSTEM_CONTROL_CORE_1_RUNSTALL)) {
        b |= 4;
    }
#endif
    return b;
}
static IsrTrace        isr_prev;
static bool            isr_prev_valid = false;
static const uint32_t  ISR_TRACE_MAGIC = 0x49535254;  // "ISRT"

void isr_trace_boot() {
    isr_prev_valid = isr_trace.magic == ISR_TRACE_MAGIC;
    if (isr_prev_valid) {
        isr_prev = isr_trace;
    }
    memset((void*)&isr_trace, 0, sizeof(isr_trace));
    isr_trace.magic = ISR_TRACE_MAGIC;
#ifdef ISR_TRACE_PC
    // Core 1's program counter, readable from core 0 (debug assist recording)
    REG_WRITE(ASSIST_DEBUG_CORE_1_RCD_PDEBUGENABLE_REG, 1);
    REG_WRITE(ASSIST_DEBUG_CORE_1_RCD_RECORDING_REG, 1);
#endif
}

#ifdef ESP32
// Motion hang (5540ccd4, run 6): a job in Run, segments waiting, and the
// step interrupt never ran again after its first pass - no alarm, no
// error, the spindle running, forever. isr_trace_snapshot() (this core)
// notices it; the alarm itself is raised on the protocol task.
static uint32_t hang_count = 0;
static uint32_t hang_diag[12];  // timer registers [0..5], then the stepper's view
static void motion_hang_alarm() {
    const uint32_t* d = hang_diag;
    log_error("Motion stopped: the step interrupt has not run for " << d[6] << " ms with " << d[7] << " segment(s) waiting (state "
                                                                    << state_name() << ")");
    char b[200];
    snprintf(b, sizeof(b),
             "Step timer: count=%u alarm=%u config=0x%08x int_ena=0x%x raw=0x%x st=0x%x; awake=%u in_pass=%u calls=%u passes=%u",
             unsigned(d[0]), unsigned(d[1]), unsigned(d[2]), unsigned(d[3]), unsigned(d[4]), unsigned(d[5]), unsigned(d[8]),
             unsigned(d[9]), unsigned(d[10]), unsigned(d[11]));
    log_error(b);
    mc_critical(ExecAlarm::AbortCycle);  // stop: resuming blind would hide the cause
}
static const NoArgEvent motionHangEvent { motion_hang_alarm };

static void motion_hang_check(uint32_t now) {
    static uint32_t lastPasses = 0, lastCalls = 0, since = 0;
    static bool     fired      = false;
    uint32_t        p          = isr_trace.passes;
    uint32_t        c          = isr_calls;
    State           s          = sys.state();
    bool            moving     = s == State::Cycle || s == State::Jog || s == State::Homing;
    uint32_t        h = segment_buffer_head, t = segment_buffer_tail;
    uint32_t        waiting    = seg_cap ? (h + seg_cap - t) % seg_cap : 0;
    bool            work       = waiting || st.exec_segment != NULL;
    if (moving && work && !isr_trace.in_pass && p == lastPasses) {
        if (!since) {
            since = now;
        }
        // The slowest segment steps every ~3.3 ms: 250 ms is ~75 periods
        if (now - since >= 250 && !fired) {
            fired = true;
            hang_count++;
            stepTimerDiag(hang_diag);
            hang_diag[6]  = now - since;
            hang_diag[7]  = waiting;
            hang_diag[8]  = awake;
            hang_diag[9]  = isr_trace.in_pass;
            hang_diag[10] = c - lastCalls;  // entries in the hang (incl. not-awake exits)
            hang_diag[11] = p;
            protocol_send_event(&motionHangEvent);
        }
    } else {
        since      = 0;
        fired      = false;
        lastPasses = p;
        lastCalls  = c;
    }
}

#endif

// Step pulse check (rmt_engine_s3.cpp): the pulses counted at a STEP pin
// differ from the pulses the step ISR started there - a step lost or added
// at the pin. Stop, and say so: the position is not what the controller
// thinks any more.
static uint32_t pv_alarms = 0;
static void pulse_mismatch_alarm() {
    // Net counts: +1 per pulse with the DIR pin HIGH, -1 with it LOW. Off by
    // an even number with the same total: pulses taken in the wrong direction.
    log_error("Step pulse check: STEP output " << isr_trace.pv_ch << " counted " << isr_trace.pv_count << " net pulse(s) where "
                                               << isr_trace.pv_expect << " were started (+ DIR high, - DIR low) - position lost (state "
                                               << state_name() << ")");
    mc_critical(ExecAlarm::AbortCycle);
}
static const NoArgEvent pulseMismatchEvent { pulse_mismatch_alarm };

static void pulse_mismatch_check() {
    static uint32_t seen = 0;
    uint32_t        m    = isr_trace.pv_mismatch;
    if (m != seen) {
        seen = m;
        pv_alarms++;
        protocol_send_event(&pulseMismatchEvent);
    }
}

uint32_t pulse_mismatch_count() {
    return pv_alarms;
}

// Sustained step rate at each counted pin: the most pulses counted in one
// 100 ms window (isr_trace.pv_total, sampled on this core), x 10. Measured
// at the pins, so it is what the drives got - not what was planned.
static uint32_t pv_rate_max[4];
static uint32_t pv_rate_last[4];
static uint32_t pv_rate_ms = 0;
static void pulse_rate_sample(uint32_t now) {
    if (!isr_trace.pv_on) {
        return;
    }
    if (!pv_rate_ms) {
        pv_rate_ms = now;
        for (int ch = 0; ch < 4; ch++) {
            pv_rate_last[ch] = isr_trace.pv_total[ch];
        }
        return;
    }
    uint32_t dt = now - pv_rate_ms;
    if (dt < 100) {
        return;
    }
    for (int ch = 0; ch < 4; ch++) {
        uint32_t t    = isr_trace.pv_total[ch];
        uint32_t rate = uint32_t((uint64_t(t - pv_rate_last[ch]) * 1000) / dt);
        if (rate > pv_rate_max[ch]) {
            pv_rate_max[ch] = rate;
        }
        pv_rate_last[ch] = t;
    }
    pv_rate_ms = now;
}

void pulse_rate_reset() {
    for (int ch = 0; ch < 4; ch++) {
        pv_rate_max[ch] = 0;
    }
    pv_rate_ms = 0;
}

// $SST: per motor (X, Y, Y2, Z, A ...), whether its STEP pin is counted,
// mismatches, and (test builds) the sustained rate. "-" = not counted (no
// RMT channel / PCNT unit, or another engine).
const char* pulse_check_report() {
    static char b[300];
    std::string mm = "[STEP:PULSE_CHECK_MOTORS";
    std::string sr = "[STEP:SUSTAINED_100MS";
    bool        any = false;
    bool        rmt = Stepping::_engine && strcmp(Stepping::_engine->name, "RMT") == 0;
    for (axis_t a = X_AXIS; a < Axes::_numberAxis; a++) {
        for (motor_t m = 0; m < 2; m++) {
            int id = Stepping::stepPinId(a, m);
            if (id < 0) {
                continue;
            }
            std::string name = std::string(Axes::axisName(a)) + (m ? "2" : "");
            int         ch   = id - 100;
            bool        on   = rmt && ch >= 0 && ch < 4 && (isr_trace.pv_on & (1u << ch));
            mm += "," + name + "=" + (on ? std::to_string(isr_trace.pv_mismatch_ch[ch]) : std::string("-"));
            sr += "," + name + "=" + (on ? std::to_string(pv_rate_max[ch]) : std::string("-"));
            any = true;
        }
    }
    if (!any) {
        return "";
    }
    // PULSE_CHECK_MOTORS,<motor>=<mismatches>, "-" = that STEP pin is not counted
    std::string out = mm + "]\n";
#if DPC_STEP_DIAG
    out += sr + "]\n";
#endif
    snprintf(b, sizeof(b), "%s", out.c_str());
    return b;
}

uint32_t motion_hang_count() {
#ifdef ESP32
    return hang_count;
#else
    return 0;
#endif
}

void isr_trace_snapshot() {
#ifndef ESP32
    return;  // host builds: their tick count sleeps on every read
#endif
    uint32_t now = uint32_t(xTaskGetTickCount() * portTICK_PERIOD_MS);
#ifdef ESP32
    motion_hang_check(now);
#endif
    pulse_mismatch_check();
#if DPC_STEP_DIAG
    pulse_rate_sample(now);
#endif
    // A pass that does not end: the pass count stands still while a pass is
    // in progress. Seen from this core, so it is measured even while the
    // step interrupt's core is held (the interrupt watchdog fires at 300 ms).
    {
        static uint32_t lastPasses = 0, sameSince = 0;
        static bool     logged     = false;
        uint32_t        p          = isr_trace.passes;
        if (isr_trace.in_pass && p == lastPasses) {
            if (!sameSince) {
                sameSince = now;
            }
            uint32_t ms        = now - sameSince;
            isr_trace.stuck_ms = ms;
            if (ms >= 2) {  // sample the stuck core: where it is, and whether it is stalled
                uint32_t n = isr_trace.stuck_npc;
                if (n < 6) {
                    isr_trace.stuck_pc[n] = core1_pc();
                    isr_trace.stuck_npc   = n + 1;
                }
                isr_trace.stall_bits |= core1_stall_bits();
            }
            if (ms >= 2 && ms > isr_trace.stuck_max_ms) {
                isr_trace.stuck_max_ms = ms;
            }
            if (ms >= 20 && !logged) {
                logged = true;
                char pcs[64];
                snprintf(pcs, sizeof(pcs), "PC 0x%08x 0x%08x stall %u", unsigned(isr_trace.stuck_pc[0]), unsigned(core1_pc()),
                         unsigned(isr_trace.stall_bits));
                log_error("Step interrupt: one pass running for " << ms << " ms (pass " << p << "), " << pcs);
            }
        } else {
            if (sameSince && isr_trace.stuck_npc) {
                // a stuck pass that ended by itself: keep the samples only for the longest one
                if (isr_trace.stuck_ms < isr_trace.stuck_max_ms) {
                    isr_trace.stuck_npc  = 0;
                    isr_trace.stall_bits = 0;
                }
            }
            lastPasses         = p;
            sameSince          = 0;
            isr_trace.stuck_ms = 0;
            logged             = false;
        }
    }
    static uint32_t last = 0;
    if (now - last < 25) {
        return;
    }
    last                     = now;
    uint32_t i               = (isr_trace.snap_i + 1) & 1;
    isr_trace.snap_ms[i]     = now;
    isr_trace.snap_passes[i] = isr_trace.passes;
    isr_trace.snap_i         = i;
}

bool isr_trace_kept() { return isr_prev_valid; }

const char* isr_trace_live() {
    static char b[240];
    snprintf(b, sizeof(b),
             "[STEP:TRACE_PASSES=%u,BAD_PULSE_END=%u,B2B_MAX=%u,STUCK_MAX_MS=%u,MOTION_HANGS=%u]\n"
             "[STEP:PULSE_CHECK=%s,PULSE_CHECKS=%u,PULSE_MISMATCH=%u]\n",
             unsigned(isr_trace.passes), unsigned(isr_trace.bad_end), unsigned(isr_trace.b2b_max), unsigned(isr_trace.stuck_max_ms),
#ifdef ESP32
             unsigned(hang_count),
#else
             0u,
#endif
             isr_trace.pv_on ? "on" : "off", unsigned(isr_trace.pv_checks), unsigned(isr_trace.pv_mismatch));
    return b;
}

const char* isr_trace_report(int part) {
    static char b[200];
    if (!isr_prev_valid) {
        return "";
    }
    const IsrTrace& t = isr_prev;
    if (part == 0) {
        uint32_t i = t.snap_i & 1, j = i ^ 1;
        // passes in the last 25 ms snapshot, and after it (still stepping fast, or stuck in one pass)
        snprintf(b, sizeof(b), "ISR1 passes=%u last25ms=%u/%ums after=%u in_pass=%u stuck=%ums stuck_max=%ums",
                 unsigned(t.passes), unsigned(t.snap_passes[i] - t.snap_passes[j]), unsigned(t.snap_ms[i] - t.snap_ms[j]),
                 unsigned(t.passes - t.snap_passes[i]), unsigned(t.in_pass), unsigned(t.stuck_ms), unsigned(t.stuck_max_ms));
    } else if (part == 2) {
        int n = snprintf(b, sizeof(b), "ISR3 stuck PC:");
        for (uint32_t k = 0; k < t.stuck_npc && k < 6 && n < int(sizeof(b)) - 12; k++) {
            n += snprintf(b + n, sizeof(b) - n, " 0x%08x", unsigned(t.stuck_pc[k]));
        }
        snprintf(b + n, sizeof(b) - n, " stall=%u", unsigned(t.stall_bits));
    } else {
        snprintf(b, sizeof(b), "ISR2 end-entry=%d spin=%d period=%u stretch=%u b2b=%u/%u bad_end=%u/%d", int(t.pulse_end - t.entry),
                 int(t.spin_left), unsigned(t.period), unsigned(t.sat_extra), unsigned(t.b2b_run), unsigned(t.b2b_max),
                 unsigned(t.bad_end), int(t.bad_end_left));
    }
    return b;
}
