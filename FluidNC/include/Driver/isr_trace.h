// What the step interrupt was doing, kept across a crash restart (.noinit RAM:
// not cleared by a panic / watchdog restart, cleared by a power cycle).
//
// The interrupt-watchdog restarts at the rate cap (R3 Monitor, 1ac07409 and
// 4593d258: streamed back-and-forth on Y at F6000) all stopped with the step
// interrupt in the pulse-width spin. That fits two different causes:
//   - the step interrupt ran back to back for 300 ms (the core never got to
//     its tick): the pass count kept rising fast until the crash;
//   - one pass never ended (a pulse end time far ahead): the pass count
//     stopped rising, and pulse_end - entry is huge.
// The polling task (the other core) snapshots the pass count every 25 ms, so
// the report after the restart tells which.
#pragma once
#include <cstdint>

struct IsrTrace {
    uint32_t          magic;
    volatile uint32_t passes;        // step interrupt passes since boot
    volatile int32_t  entry;         // cycle count at the last pass's entry (the interrupt's core)
    volatile int32_t  pulse_end;     // the pulse end it set (same clock)
    volatile uint32_t in_pass;       // 1 while a pass runs
    volatile uint32_t period;        // timer ticks of the running segment (with the guard's stretch)
    volatile uint32_t sat_extra;     // the guard's stretch, timer ticks
    volatile uint32_t b2b_run;       // passes in a row with almost no time between them
    volatile uint32_t b2b_max;       // the longest such run since boot
    volatile uint32_t bad_end;       // pulse-end spins skipped: the end was not within one pulse
    volatile int32_t  bad_end_left;  // the last one: ticks it would have waited
    volatile uint32_t snap_i;        // the polling task's snapshots: uptime ms and passes
    volatile uint32_t snap_ms[2];
    volatile uint32_t snap_passes[2];
};
extern IsrTrace isr_trace;

void        isr_trace_snapshot();       // polling task, every pass (takes one every 25 ms)
void        isr_trace_boot();           // at boot: keep the previous run's trace, start a new one
const char* isr_trace_report();         // the previous run's trace as one line ("" if none)
