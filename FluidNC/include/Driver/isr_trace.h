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
    volatile int32_t  spin_left;     // the last pulse-end spin: ticks it set out to wait
    volatile uint32_t stuck_ms;      // the other core: how long the current pass has been running (0 = not stuck)
    volatile uint32_t stuck_max_ms;  // the longest since boot (a pass that took >= 2 ms)
    // While a pass is stuck, the other core samples this core's program
    // counter (ESP32-S3 debug assist) and its stall bits: a frozen PC with a
    // stall bit set = the core was stalled from outside; a moving PC = where it loops
    volatile uint32_t stuck_pc[6];
    volatile uint32_t stuck_npc;
    volatile uint32_t stall_bits;    // bit0 RTC C0 stall, bit1 RTC C1 stall, bit2 SYSTEM run-stall (core 1)
    volatile uint32_t snap_i;        // the polling task's snapshots: uptime ms and passes
    volatile uint32_t snap_ms[2];
    volatile uint32_t snap_passes[2];
    // Step pulse check (RMT engine, ESP32-S3): a hardware counter (PCNT) on
    // each STEP pin counts the pulses that actually left the pin; the step
    // interrupt compares them with the pulses it started.
    volatile uint32_t pv_on;        // bit per RMT channel whose pin is counted
    volatile uint32_t pv_checks;    // comparisons made
    volatile uint32_t pv_mismatch;  // comparisons that did not match (each one is an alarm)
    volatile uint32_t pv_ch;        // the last mismatch: channel,
    volatile int32_t  pv_expect;    //   net pulses started (+1 with DIR HIGH, -1 LOW),
    volatile int32_t  pv_count;     //   net pulses counted at the pin
    volatile uint32_t pv_mismatch_ch[4];  // mismatches per RMT channel
    volatile uint32_t pv_total[4];        // pulses counted at each channel's pin since boot
};
extern IsrTrace isr_trace;

void        isr_trace_snapshot();       // polling task (other core), every pass: snapshots, a stuck pass
void        isr_trace_boot();           // at boot: keep the previous run's trace, start a new one
bool        isr_trace_kept();           // the previous run's trace survived the restart
const char* isr_trace_report(int part); // the previous run's trace, parts 0..2 ("" if none)
const char* isr_trace_live();           // this run: $SST line
uint32_t    motion_hang_count();        // motion-hang watchdog alarms since boot ($Health)
uint32_t    pulse_mismatch_count();     // step pulse check alarms since boot ($Health)
const char* pulse_check_report();       // $SST: per motor, which STEP pins are counted, mismatches, sustained rates
void        pulse_rate_reset();         // $Stepping/Stats=Reset: the sustained rates start again
const char* tick_wrap_set(const char* value);  // $Test/TickWrap[=passes]: set (0 = off) and report
