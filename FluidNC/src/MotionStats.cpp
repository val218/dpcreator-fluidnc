// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "TimeStamp.h"
#include "MotionStats.h"
#include "Driver/step_diag.h"  // DPC_STEP_DIAG
#include "Settings.h"
#include "SettingsDefinitions.h"
#include "Logging.h"
#include "Stepping.h"
#include "Driver/step_engine.h"
#include "Driver/delay_usecs.h"  // ticks_per_us
#include "Machine/MachineConfig.h"
#include "string_util.h"

#include "Driver/isr_trace.h"    // isr_trace_live()
#include "WdTrace.h"             // wd_where(): what the watched loops were doing
#include "Recovery.h"            // recov_store_info(): where the record is kept

#include <Arduino.h>  // millis
#include <cstdio>
#include <cstring>
#ifdef ESP_PLATFORM
#    include <esp_timer.h>
#    include <freertos/FreeRTOS.h>
#    include <freertos/task.h>
#    include <esp_idf_version.h>
// FreeRTOS's current task per core (tasks.c); read from the ISR, no lock needed
// for a snapshot. ESP-IDF 5 calls it pxCurrentTCBs, ESP-IDF 4 pxCurrentTCB.
#    if ESP_IDF_VERSION_MAJOR >= 5
extern "C" void* volatile pxCurrentTCBs[];
#        define DPC_CURRENT_TCB pxCurrentTCBs
#    else
extern "C" void* volatile pxCurrentTCB[];
#        define DPC_CURRENT_TCB pxCurrentTCB
#    endif
#endif
#ifndef DRAM_ATTR
#    define DRAM_ATTR
#endif

namespace MotionStats {
    volatile uint32_t isr_max_ticks = 0;
    volatile uint8_t  pass_kind       = 0;
    volatile uint32_t isr_max_kind[3] = {};
    volatile uint64_t isr_sum_ticks = 0;
    volatile uint32_t isr_passes    = 0;
    volatile uint32_t underruns      = 0;
    volatile uint32_t isr_saturated  = 0;
    volatile uint32_t isr_idle_min   = 0xFFFFFFFF;
    volatile uint32_t axis_pulses[6] = {};
    volatile uint32_t late_max_ticks = 0;
    volatile uint32_t late_count     = 0;
    uint32_t          late_threshold = 24000;  // 100 us at 240 MHz; set from ticks_per_us in make_commands()
    volatile uint32_t min_spacing_ticks = 0xFFFFFFFF;
    volatile uint32_t rate_capped       = 0;
    // What $Stepping/Stats=Reset cleared, so $Health's totals run on
    uint32_t underruns_carry = 0, rate_capped_carry = 0;
    uint32_t underrunsTotal() { return underruns_carry + underruns; }
    uint32_t rateCappedTotal() { return rate_capped_carry + rate_capped; }
    float             min_period_us     = 0;
    uint32_t          rate_capped_axis[MAX_N_AXIS] {};  // per dominant axis ($SST RATE_CAPPED_AXIS)
    void rateCapped(axis_t axis) {
        rate_capped = rate_capped + 1;
        if (axis < MAX_N_AXIS) {
            rate_capped_axis[axis]++;
        }
    }
    void setMinPeriod(uint32_t ticks, uint32_t hz) { min_period_us = hz ? ticks * 1e6f / hz : 0; }
    volatile int32_t  last_rise         = 0;
    volatile bool     rise_valid        = false;

    // Step gaps ($SST GAPS / GAP lines)
    // Running counters, snapshotted per channel at each step rise
    volatile uint32_t gap_passes  = 0;  // ISR passes
    volatile uint32_t gap_stops   = 0;  // the step stream stopped (segment buffer empty)
    volatile uint32_t gap_blocks  = 0;  // new planner blocks started executing
    volatile uint8_t  gap_zadj    = 0;
    volatile uint32_t gap_zinj_ms = 0;
    uint32_t          gap_fast    = 72000;   // 300 us at 240 MHz; set from ticks_per_us in make_commands()
    uint32_t          gap_long    = 480000;  // 2 ms
    struct Gap {
        uint32_t ms;
        uint32_t gap;     // CPU ticks
        uint32_t prev;    // the interval before
        uint32_t passes;  // ISR passes in the gap
        uint32_t under;   // underruns counted so far (compare with the one before)
        int32_t  zinj;    // ms since the last added Z step, -1 none
        int32_t  rec;     // ms since the last recovery write started, -1 none
        uint16_t blocks;  // planner blocks started in the gap (>0: a planned path change, e.g. a corner)
        uint8_t  stopped; // the step stream stopped (segment buffer empty) in the gap
        uint8_t  zadj;    // added Z steps pending
        uint8_t  ch;      // 0..2: that axis alone (X, Y, Z), 3: any axis
        uint8_t  others;  // axes that stepped during the gap
        uint8_t  dirflip; // the axis came back in the other direction
    };
    // Channels: X, Y, Z each on its own (what the R3 Monitor times), and the
    // whole step stream
    constexpr int GAP_CH = 4;
    struct GapCh {
        int32_t  rise;
        uint32_t prev;    // the interval before the last rise, 0 = none
        uint32_t passes, stops, blocks;  // counters at the last rise
        uint8_t  others;  // axes seen stepping since the last rise
        uint8_t  dir;     // direction at the last rise
        uint8_t  cand;    // a gap is staged, waiting for the next interval
        Gap      stage;
    };
    DRAM_ATTR GapCh   gap_ch[GAP_CH];
    constexpr int     GAP_N = 16;
    DRAM_ATTR Gap     gap_ring[GAP_N];
    // Faults are kept in the ring; path gaps (corners, turnarounds: ~100
    // per raster carve) only counted, so they never push a fault out.
    volatile uint32_t gap_seq      = 0;  // faults
    volatile uint32_t gap_max      = 0;
    volatile uint32_t gap_path     = 0;
    volatile uint32_t gap_path_max = 0;

    // The last segment-buffer underruns, for $SST: when, against the job's
    // start/end and the last recovery / stats writes, and what was queued
    struct Under {
        uint32_t ms;
        int32_t  line;    // line number of the block being prepared (-1: none)
        uint16_t queued;  // planner blocks waiting
        bool     prep;    // segment preparation was inside a block
        // Taken when the underrun happened (ms before it; -1 = none yet):
        int32_t  rec;     // the last recovery-record write started
        int32_t  slow;    // the last slow one (>= SLOW_WRITE_MS: LittleFS cleanup)
        int32_t  stats;   // the last SD hour-counter write
        int32_t  job;     // the job started
    };
    constexpr int     UNDER_N = 16;
    DRAM_ATTR Under   under_ring[UNDER_N];
    volatile uint32_t under_seq = 0;
    volatile uint32_t job_start_ms = 0, job_end_ms = 0, rec_write_ms = 0, stats_write_ms = 0;
    // Recovery-record writes: how long they take. A slow one is LittleFS
    // compacting its metadata block (an erase) - what the step buffer has to
    // ride out.
    const uint32_t    SLOW_WRITE_MS   = 20;
    volatile uint32_t slow_write_ms   = 0;  // when the last slow write started
    volatile uint32_t rec_write_max   = 0;  // longest write, ms (reset with the stats)
    volatile uint32_t rec_write_slow  = 0;  // slow writes (reset with the stats)
    volatile uint32_t rec_write_count = 0;

    static inline uint32_t IRAM_ATTR now_ms() {
#ifdef ESP_PLATFORM
        return uint32_t(esp_timer_get_time() / 1000);
#else
        return millis();
#endif
    }

    static inline int32_t IRAM_ATTR ago(uint32_t now, uint32_t t) { return t && now >= t ? int32_t(now - t) : -1; }

    void IRAM_ATTR underrunEvent(int32_t line, uint32_t queued, bool prep) {
        Under& u = under_ring[under_seq % UNDER_N];
        u.ms     = now_ms();
        u.rec    = ago(u.ms, rec_write_ms);
        u.slow   = ago(u.ms, slow_write_ms);
        u.stats  = ago(u.ms, stats_write_ms);
        u.job    = ago(u.ms, job_start_ms);
        u.line   = line;
        u.queued = uint16_t(queued > 0xffff ? 0xffff : queued);
        u.prep   = prep;
        under_seq = under_seq + 1;
    }
    // One channel stepped at time t (mask: all axes stepping in this pass)
    static inline void IRAM_ATTR gapRise(int ch, int32_t t, uint8_t mask, uint8_t dir) {
        GapCh&   c = gap_ch[ch];
        uint32_t g = uint32_t(t - c.rise);
        if (c.cand) {
            c.cand = 0;
            if (g < gap_fast) {  // fast again: a pause, keep it
                // A path gap: a new move started, another axis kept going and
                // the stream never stopped. A stall stops every axis, so it is
                // a fault even across a block boundary; so is any AXIS=ANY gap.
                if (c.stage.blocks && c.stage.others && !c.stage.stopped) {
                    gap_path = gap_path + 1;
                    if (c.stage.gap > gap_path_max) {
                        gap_path_max = c.stage.gap;
                    }
                } else {
                    gap_ring[gap_seq % GAP_N] = c.stage;
                    if (c.stage.gap > gap_max) {
                        gap_max = c.stage.gap;
                    }
                    gap_seq = gap_seq + 1;
                }
            }
        }
        if (c.prev && c.prev < gap_fast && g > gap_long && g < 250 * gap_long) {
            Gap& e   = c.stage;
            e.ms     = now_ms();
            e.gap    = g;
            e.prev   = c.prev;
            e.passes = gap_passes - c.passes;
            e.under  = underruns;
            e.zinj   = ago(e.ms, gap_zinj_ms);
            e.rec    = ago(e.ms, rec_write_ms);
            uint32_t b = gap_blocks - c.blocks;
            e.blocks   = uint16_t(b > 0xffff ? 0xffff : b);
            e.stopped  = gap_stops != c.stops;
            e.zadj     = gap_zadj;
            e.ch       = uint8_t(ch);
            e.others   = c.others & (ch < 3 ? ~uint8_t(1u << ch) : 0xff);
            e.dirflip  = ch < 3 ? ((c.dir ^ dir) >> ch) & 1 : 0;
            c.cand     = 1;
        }
        c.prev   = g;
        c.rise   = t;
        c.passes = gap_passes;
        c.stops  = gap_stops;
        c.blocks = gap_blocks;
        c.others = 0;
        c.dir    = dir;
    }
    void IRAM_ATTR isrTime(uint32_t ticks) {
        if (ticks > isr_max_ticks) {
            isr_max_ticks = ticks;
        }
        uint8_t k = pass_kind;
        k         = (k & PASS_DIR) ? 1 : (k & PASS_SEG) ? 2 : 0;
        if (ticks > isr_max_kind[k]) {
            isr_max_kind[k] = ticks;
        }
        pass_kind     = 0;
        isr_sum_ticks = isr_sum_ticks + ticks;
        isr_passes    = isr_passes + 1;
        gap_passes    = gap_passes + 1;
    }
    void IRAM_ATTR stepRise(int32_t t, uint8_t mask, uint8_t dir) {
        if (rise_valid) {
            uint32_t d = uint32_t(t - last_rise);
            if (d < min_spacing_ticks) {
                min_spacing_ticks = d;
            }
        }
        last_rise  = t;
        rise_valid = true;
        for (int ch = 0; ch < 3; ch++) {
            if (mask & (1u << ch)) {
                gapRise(ch, t, mask, dir);
            } else {
                gap_ch[ch].others |= mask;
            }
        }
        gapRise(3, t, mask, dir);
    }
    void IRAM_ATTR zadjInjected() { gap_zinj_ms = stamp_ms(now_ms()); }
    // The line of the first underrun at or after ms, -1 none (in the last 16)
    int32_t firstUnderrunLine(uint32_t ms) {
        uint32_t n = under_seq, k = n < uint32_t(UNDER_N) ? n : uint32_t(UNDER_N);
        for (uint32_t i = n - k; i != n; ++i) {
            const Under& u = under_ring[i % UNDER_N];
            if (u.ms >= ms) {
                return u.line;
            }
        }
        return -1;
    }
    void noteJob(bool start) { (start ? job_start_ms : job_end_ms) = now_ms(); }
    void noteRecoveryWrite(uint32_t start_ms, uint32_t dur_ms) {
        rec_write_ms    = start_ms ? start_ms : 1;
        rec_write_count = rec_write_count + 1;
        if (dur_ms > rec_write_max) {
            rec_write_max = dur_ms;
        }
        if (dur_ms >= SLOW_WRITE_MS) {
            slow_write_ms  = rec_write_ms;
            rec_write_slow = rec_write_slow + 1;
        }
    }
    uint32_t nowMs() { return now_ms(); }
    void noteStatsWrite() { stats_write_ms = now_ms(); }

    // The last late step-ISR entries (over 100 us), for $SST
    struct Late {
        uint32_t    ms;        // time since boot
        uint32_t    late;      // CPU ticks
        uint8_t     core;
        void*       task;      // the task running on that core when the ISR got in
        const char* proto;     // the protocol task's mark (WdTrace)
        const char* poll;      // the polling task's mark
    };
    constexpr int     LATE_N = 16;
    DRAM_ATTR Late    late_ring[LATE_N];
    volatile uint32_t late_seq = 0;  // events recorded (the ring keeps the last LATE_N)

    void IRAM_ATTR lateEvent(uint32_t late_ticks) {
        Late& e = late_ring[late_seq % LATE_N];
        e.late  = late_ticks;
#ifdef ESP_PLATFORM
        e.ms   = uint32_t(esp_timer_get_time() / 1000);
        e.core = uint8_t(xPortGetCoreID());
        e.task = DPC_CURRENT_TCB[e.core];
#else
        e.ms   = 0;
        e.core = 0;
        e.task = nullptr;
#endif
        e.proto  = wd_where(WD_PROTO);
        e.poll   = wd_where(WD_POLL);
        late_seq = late_seq + 1;
    }

    namespace {
        EnumSetting*       scurve = nullptr;
        EnumSetting*       recSave = nullptr;
        IntSetting*        recInterval = nullptr;
        // at least this many ISR passes before the average counts as measured
        const uint32_t     MEASURED_PASSES = 20000;
        const enum_opt_t   scurveOptions = { { "Off", 0 }, { "Light", 1 }, { "Full", 2 } };

        // Peaks since the last reset (segment generator, one task)
        float peak_events = 0;
        float peak_axis[MAX_N_AXIS] = {};
        float sent_events = 0;  // what the step ISR was actually given (after RATE_CAPPED)
        float sent_axis[MAX_N_AXIS] = {};

        // Trace of segment speeds
        struct TraceItem {
            float    ms;     // segment end, from the first traced segment
            float    speed;  // mm/min at the segment end
            char     ramp;
            bool     shaped;
        };
        const int     TRACE_N = 1000;
        TraceItem*    trace   = nullptr;
        volatile int  trace_n = -1;  // -1 off, else items recorded
        float         trace_t = 0;

        const char* engineName() { return Machine::Stepping::_engine ? Machine::Stepping::_engine->name : "?"; }

        void reset() {
            peak_events = 0;
            sent_events = 0;
            for (auto& p : sent_axis) {
                p = 0;
            }
            for (auto& p : peak_axis) {
                p = 0;
            }
            isr_max_ticks  = 0;
            for (auto& m : isr_max_kind) {
                m = 0;
            }
            isr_sum_ticks  = 0;
            isr_passes     = 0;
            underruns_carry += underruns;
            rate_capped_carry += rate_capped;
            underruns         = 0;
            isr_saturated     = 0;
            isr_idle_min      = 0xFFFFFFFF;
            late_max_ticks    = 0;
            late_count        = 0;
            late_seq          = 0;
            under_seq         = 0;
            rec_write_max     = 0;
            rec_write_slow    = 0;
            rec_write_count   = 0;
            recov_store_reset_stats();
            rate_capped       = 0;
            for (auto& c : rate_capped_axis) {
                c = 0;
            }
            pulse_rate_reset();
            min_spacing_ticks = 0xFFFFFFFF;
            gap_seq           = 0;
            gap_max           = 0;
            gap_path          = 0;
            gap_path_max      = 0;
            for (auto& g : gap_ch) {
                g.prev = 0;
                g.cand = 0;
            }
            for (auto& p : axis_pulses) {
                p = 0;
            }
        }

        Error stats(const char* value, AuthenticationLevel auth_level, Channel& out) {
            if (value && *value) {
                if (string_util::equal_ignore_case(value, "reset")) {
                    reset();
                    log_info_to(out, "Stepping statistics reset");
                    return Error::Ok;
                }
                return Error::InvalidValue;
            }
            char     b[320];
            bool        measured     = false;
            const char* limit_from   = "theory";
            uint32_t    engine_limit = engineLimit(&measured, &limit_from);
            // ENGINE_LIMIT: what the engine manages - the theory (pulse and
            // direction times) until enough ISR passes are measured, then the
            // lower of the theory and 85 % of 1e6 / ISR_AVG_US. LIMIT_FROM says which.
            // DIAG=0: a customer build, without the step ISR's measurements
            // (ISR timing, late entries, pulses, step spacing, gaps)
            snprintf(b, sizeof(b), "[STEP:ENGINE=%s,PULSE_US=%u,DIR_US=%u,ENGINE_LIMIT=%u,THEORY_LIMIT=%u,LIMIT_FROM=%s,SCURVE=%s,PULSE_NS=%u,DIAG=%d]\n",
                     engineName(), unsigned(Machine::Stepping::_pulseUsecs), unsigned(Machine::Stepping::_directionDelayUsecs),
                     unsigned(engine_limit), unsigned(Machine::Stepping::maxPulsesPerSec()), limit_from,
                     scurveMode() == 2 ? "Full" : scurveMode() == 1 ? "Light" : "Off", unsigned(Machine::Stepping::pulseNs()),
                     int(DPC_STEP_DIAG));
            out.print(b);
            if (step_engine_stats) {
                if (auto es = step_engine_stats()) {
                    out.print(es);  // [STEP_QUEUE:...] (RMT_Queued)
                }
            }

            // The stepper ISR runs once per step event (more often at low rates,
            // with AMASS): its longest pass bounds the step event rate.
            uint32_t passes = isr_passes, maxt = isr_max_ticks;
            uint64_t sum    = isr_sum_ticks;
            float    tpu    = ticks_per_us ? float(ticks_per_us) : 1.0f;
            if (!DPC_STEP_DIAG) {
                // nothing measured in a customer build
            } else if (passes) {
                float    max_us    = maxt / tpu, avg_us = float(double(sum) / passes) / tpu;
                uint32_t isr_limit = max_us > 0 ? uint32_t(1000000.0f / max_us) : 0;
                snprintf(b, sizeof(b), "[STEP:ISR_MAX_US=%.2f,ISR_AVG_US=%.2f,ISR_PASSES=%u,ISR_LIMIT=%u]\n", max_us, avg_us,
                         unsigned(passes), unsigned(isr_limit));
            } else {
                snprintf(b, sizeof(b), "[STEP:ISR_MAX_US=-,ISR_PASSES=0]\n");
            }
            if (DPC_STEP_DIAG) {
                out.print(b);
                // The longest pass by what it did: changed a DIR pin (includes the
                // DIR setup time on engines that wait it out), loaded a new
                // segment, or only stepped.
                snprintf(b, sizeof(b), "[STEP:ISR_MAX_DIR_US=%.2f,ISR_MAX_SEG_US=%.2f,ISR_MAX_STEP_US=%.2f]\n", isr_max_kind[1] / tpu,
                         isr_max_kind[2] / tpu, isr_max_kind[0] / tpu);
                out.print(b);
            }

            // Pauses in the step stream: segment buffer underruns (the steps
            // stop until the segment generator catches up) and late ISR entries
            // (the step timer interrupt held off). Both should stay 0.
            if (DPC_STEP_DIAG) {
                snprintf(b, sizeof(b), "[STEP:UNDERRUNS=%u,ISR_LATE_MAX_US=%.1f,ISR_LATE_OVER_100US=%u,RECOVERY_SAVE=%s]\n", unsigned(underruns),
                         late_max_ticks / tpu, unsigned(late_count), recoverySaves() ? "ON" : "OFF");
            } else {
                snprintf(b, sizeof(b), "[STEP:UNDERRUNS=%u,RECOVERY_SAVE=%s]\n", unsigned(underruns), recoverySaves() ? "ON" : "OFF");
            }
            out.print(b);

            // The motion core's headroom while stepping: IDLE_MIN_US = the least
            // average time left between two ISR passes over a window of 32
            // (interrupt exit and entry included); SATURATED = times that fell
            // under 2 us and the guard stretched the period (without the guard
            // the interrupt watchdog restarts the board). Should stay 0.
            if (DPC_STEP_DIAG && isr_idle_min != 0xFFFFFFFF) {
                snprintf(b, sizeof(b), "[STEP:ISR_SATURATED=%u,IDLE_MIN_US=%.2f]\n", unsigned(isr_saturated), isr_idle_min / tpu);
            } else {
                snprintf(b, sizeof(b), "[STEP:ISR_SATURATED=%u,IDLE_MIN_US=-]\n", unsigned(isr_saturated));
            }
            out.print(b);
            // Since boot (isr_trace.h): pulse-end spins skipped, the longest
            // back-to-back run, the longest pass seen from the other core
            out.print(isr_trace_live());

            // The firmware's own shortest step spacing (rising edge to rising
            // edge, any step output); 2 x PULSE_US or more is expected.
            // The last underruns: ms since boot, since the job started (JOB) or
            // before it ended (-END), since the last recovery write (REC) and SD
            // hour-counter write (STATS); -1 = none yet.
            {
                uint32_t n = under_seq;
                uint32_t k = n < uint32_t(UNDER_N) ? n : uint32_t(UNDER_N);
                for (uint32_t i = n - k; i != n; ++i) {
                    Under u   = under_ring[i % UNDER_N];
                    long  end = job_end_ms > job_start_ms && job_end_ms >= u.ms ? long(job_end_ms - u.ms) : -1L;
                    snprintf(b, sizeof(b), "[STEP:UNDERRUN=%u,MS=%u,JOB=%ld,END=%ld,REC=%ld,CLEAN=%ld,STATS=%ld,LINE=%ld,QUEUED=%u,PREP=%u]\n",
                             unsigned(i + 1), unsigned(u.ms), long(u.job), end, long(u.rec), long(u.slow), long(u.stats), long(u.line),
                             unsigned(u.queued), unsigned(u.prep));
                    out.print(b);
                }
                // Recovery-record writes since the reset: how many, how many slow
                // (LittleFS cleanup, >= 20 ms), and the longest
                snprintf(b, sizeof(b), "[STEP:REC_WRITES=%u,SLOW=%u,MAX_MS=%u,INTERVAL_S=%u]\n", unsigned(rec_write_count),
                         unsigned(rec_write_slow), unsigned(rec_write_max), unsigned(recoveryIntervalMs() / 1000));
                out.print(b);
                // Where the record is kept: the recovery partition (saves of
                // well under 1 ms; FREE_KB of erased room, erased while the
                // machine stands still; FORCED = erases a save had to wait for,
                // STRETCH = interval factor while room runs low) or the file.
                RecStoreInfo ri;
                recov_store_info(ri);
                if (ri.partition) {
                    snprintf(b, sizeof(b), "[STEP:REC_STORE=partition,SIZE_KB=%u,FREE_KB=%u,ERASES=%u,FORCED=%u,STRETCH=%u,LAST_US=%u,MAX_US=%u]\n",
                             unsigned(ri.sizeKb), unsigned(ri.freeKb), unsigned(ri.erases), unsigned(ri.forcedErases),
                             unsigned(ri.stretch), unsigned(ri.lastUs), unsigned(ri.maxUs));
                } else {
                    snprintf(b, sizeof(b), "[STEP:REC_STORE=file]\n");
                }
                out.print(b);
            }

            // Segments stretched because they asked for more than the engine can
            // step safely (above 1e6 / MIN_PERIOD_US steps/s): that motion ran slower.
            snprintf(b, sizeof(b), "[STEP:RATE_CAPPED=%u,MIN_PERIOD_US=%.2f,CAP_RATE=%u]\n", unsigned(rate_capped), min_period_us,
                     unsigned(min_period_us > 0 ? 1e6f / min_period_us : 0));
            out.print(b);
            {
                // The capped segments by their dominant axis (the one with the most steps)
                std::string ca = "[STEP:RATE_CAPPED_AXIS";
                for (axis_t a = X_AXIS; a < Axes::_numberAxis; ++a) {
                    ca += std::string(",") + Axes::axisName(a) + "=" + std::to_string(rate_capped_axis[a]);
                }
                out.print((ca + "]\n").c_str());
            }
            out.print(pulse_check_report());
            if (!DPC_STEP_DIAG) {
                // the rest are the step ISR's measurements
            } else {
            if (min_spacing_ticks != 0xFFFFFFFF) {
                snprintf(b, sizeof(b), "[STEP:MIN_STEP_SPACING_US=%.2f]\n", min_spacing_ticks / tpu);
                out.print(b);
            }
            // Step pulses the firmware sent per axis since the stats reset, both
            // directions (Y2 gets Y's), for comparing with the pulses counted at
            // the drivers (R3 Monitor): the same job must give the same counts
            // on every engine.
            snprintf(b, sizeof(b), "[STEP:PULSES,X=%u,Y=%u,Z=%u,A=%u]\n", unsigned(axis_pulses[0]), unsigned(axis_pulses[1]),
                     unsigned(axis_pulses[2]), unsigned(axis_pulses[3]));
            out.print(b);

            // The last late ISR entries: when (ms since boot), how late, the
            // core, the task that was running there, where the protocol and
            // polling loops were. A steady interval points at the culprit.
            uint32_t n = late_seq;
            uint32_t k = n < uint32_t(LATE_N) ? n : uint32_t(LATE_N);
            for (uint32_t i = n - k; i != n; ++i) {
                Late e = late_ring[i % LATE_N];
                char task[20] = "-";
#ifdef ESP_PLATFORM
                if (e.task) {
                    const char* nm = pcTaskGetName(static_cast<TaskHandle_t>(e.task));
                    int         j  = 0;
                    for (; nm && j < 16 && nm[j] >= 0x20 && nm[j] < 0x7f; ++j) {
                        task[j] = nm[j];
                    }
                    task[j ? j : 1] = '\0';
                }
#endif
                snprintf(b, sizeof(b), "[STEP:LATE=%u,MS=%u,US=%.0f,CORE=%u,TASK=%s,PROTO=%s,POLL=%s]\n", unsigned(i + 1), unsigned(e.ms),
                         e.late / tpu, unsigned(e.core), task, e.proto ? e.proto : "-", e.poll ? e.poll : "-");
                out.print(b);
            }

            // Step gaps: steps < 300 us apart, then nothing for > 2 ms, then
            // fast again (the R3 Monitor's "pause"), on X, Y, Z each alone and
            // on the whole stream (AXIS=ANY). OTHERS = axes that stepped in the
            // gap, BLOCKS = planner blocks started in it (>0: the path changed
            // there, e.g. a corner), DIRFLIP = the axis came back reversed,
            // PASSES = ISR passes in the gap (0: the ISR did not run),
            // STOPPED = the segment buffer ran empty in it, UNDER = underruns
            // counted by then, ZADJ = added Z steps pending, ZINJ / REC = ms
            // since the last added Z step / recovery write.
            {
                uint32_t n = gap_seq;
                // GAPS_PATH: the path changed in the gap (BLOCKS>=1, other
                // axes kept stepping, not STOPPED: a corner or turnaround;
                // count only). GAPS_FAULT: everything else (an axis stopped
                // inside one move, or the whole stream stopped); the last 16
                // follow as GAP lines.
                snprintf(b, sizeof(b), "[STEP:GAPS_PATH=%u,GAPS_PATH_MAX_US=%.0f,GAPS_FAULT=%u,GAPS_FAULT_MAX_US=%.0f]\n", unsigned(gap_path),
                         gap_path_max / tpu, unsigned(n), gap_max / tpu);
                out.print(b);
                uint32_t k = n < uint32_t(GAP_N) ? n : uint32_t(GAP_N);
                for (uint32_t i = n - k; i != n; ++i) {
                    Gap e = gap_ring[i % GAP_N];
                    long job = ago(e.ms, job_start_ms);
                    char others[4] = { 0 };
                    int  o         = 0;
                    for (int a = 0; a < 3; a++) {
                        if (e.others & (1u << a)) {
                            others[o++] = "XYZ"[a];
                        }
                    }
                    if (!o) {
                        others[0] = '-';
                    }
                    snprintf(b, sizeof(b),
                             "[STEP:GAP=%u,AXIS=%s,MS=%u,JOB=%ld,US=%.0f,PREV_US=%.1f,OTHERS=%s,BLOCKS=%u,DIRFLIP=%u,PASSES=%u,STOPPED=%u,UNDER=%u,ZADJ=%u,ZINJ=%ld,REC=%ld]\n",
                             unsigned(i + 1), e.ch == 0 ? "X" : e.ch == 1 ? "Y" : e.ch == 2 ? "Z" : "ANY", unsigned(e.ms), job, e.gap / tpu,
                             e.prev / tpu, others, unsigned(e.blocks), unsigned(e.dirflip), unsigned(e.passes), unsigned(e.stopped),
                             unsigned(e.under), unsigned(e.zadj), long(e.zinj), long(e.rec));
                    out.print(b);
                }
            }
            }  // DPC_STEP_DIAG

            // Measured peaks, and what each axis needs at its max_rate_mm_per_min
            auto n_axis = Axes::_numberAxis;
            std::string peak = "[STEP:PEAK=" + std::to_string(uint32_t(peak_events));
            std::string need = "[STEP:NEED";
            for (axis_t a = X_AXIS; a < n_axis; ++a) {
                auto ax = config->_axes->_axis[a];
                peak += std::string(",") + Axes::axisName(a) + "=" + std::to_string(uint32_t(peak_axis[a]));
                uint32_t n = uint32_t(ax->_stepsPerMm * ax->_maxRate / 60.0f);
                need += std::string(",") + Axes::axisName(a) + "=" + std::to_string(n);
            }
            out.print((peak + "]\n").c_str());
            // The rates actually stepped: lower than PEAK when segments were capped
            std::string sent = "[STEP:PEAK_SENT=" + std::to_string(uint32_t(sent_events));
            for (axis_t a = X_AXIS; a < n_axis; ++a) {
                sent += std::string(",") + Axes::axisName(a) + "=" + std::to_string(uint32_t(sent_axis[a]));
            }
            out.print((sent + "]\n").c_str());
            out.print((need + "]\n").c_str());
            return Error::Ok;
        }

        // $Test/TickWrap=N: move the cycle counter to a wrap every N step
        // passes (0 = off), $Test/TickWrap: the counts (Stepper.cpp)
        Error tickWrapCmd(const char* value, AuthenticationLevel auth_level, Channel& out) {
            out.print(tick_wrap_set(value));
            return Error::Ok;
        }

        Error traceCmd(const char* value, AuthenticationLevel auth_level, Channel& out) {
            if (value && *value) {
                if (string_util::equal_ignore_case(value, "on")) {
                    if (!trace) {
                        trace = new TraceItem[TRACE_N];
                    }
                    trace_t = 0;
                    trace_n = 0;
                    log_info_to(out, "Stepping trace: recording the next " << TRACE_N << " segments");
                    return Error::Ok;
                }
                if (string_util::equal_ignore_case(value, "off")) {
                    trace_n = -1;
                    return Error::Ok;
                }
                return Error::InvalidValue;
            }
            int n = trace_n;
            if (n <= 0 || !trace) {
                log_info_to(out, "Stepping trace: empty ($Stepping/Trace=On, then move)");
                return Error::Ok;
            }
            char b[64];
            for (int i = 0; i < n; ++i) {
                snprintf(b, sizeof(b), "[TRACE:%.1f,%.1f,%c%s]\n", trace[i].ms, trace[i].speed, trace[i].ramp, trace[i].shaped ? "S" : "");
                out.print(b);
            }
            return Error::Ok;
        }
    }

    int  scurveMode() { return scurve ? scurve->get() : 0; }
    bool     recoverySaves() { return !recSave || recSave->get() != 0; }
    uint32_t recoveryIntervalMs() { return uint32_t(recInterval ? recInterval->get() : 5) * 1000u; }

    // The rate the planner lets the engine run at (CAP_RATE): the shortest
    // step ISR period (Stepper.cpp: Timed's margin, RMT's RMT_PASS_NS).
    uint32_t capRate() { return min_period_us > 0 ? uint32_t(1e6f / min_period_us) : 0; }

    // What the engine really does: the lowest of the theory (pulse and
    // direction times), the measured ISR (once enough passes are measured)
    // and the planner's cap. *from says which ("theory", "measured", "cap").
    uint32_t engineLimit(bool* measured, const char** from) {
        uint32_t    theory = Machine::Stepping::_engine ? Machine::Stepping::maxPulsesPerSec() : 0;
        uint32_t    passes = isr_passes;
        uint64_t    sum    = isr_sum_ticks;
        bool        m      = false;
        uint32_t    lim    = theory;
        const char* f      = "theory";
        if (passes >= MEASURED_PASSES && sum && ticks_per_us) {
            float    avg_us = float(double(sum) / passes) / float(ticks_per_us);
            uint32_t meas   = avg_us > 0 ? uint32_t(0.85f * 1000000.0f / avg_us) : 0;
            if (meas && (!lim || meas < lim)) {
                lim = meas;
                f   = "measured";
            }
            m = true;
        }
        uint32_t cap = capRate();
        if (cap && (!lim || cap < lim)) {
            lim = cap;
            f   = "cap";
        }
        if (measured) {
            *measured = m;
        }
        if (from) {
            *from = f;
        }
        return lim;
    }

    // Axes whose max_rate_mm_per_min needs more steps/s than engineLimit():
    // their G0 and top feeds run capped ($Health OVERCAP, Y)
    static AxisMask over_mask = 0;
    AxisMask        overCapAxes() { return over_mask; }

    void poll() {
        static uint32_t lastCheck = 0, lastSig = 0;
        static bool     wasMeasured = false;
        uint32_t        now         = millis();
        if (lastSig && now - lastCheck < 1000) {
            return;  // once a second
        }
        lastCheck = now;
        if (!config || !config->_axes || !Machine::Stepping::_engine) {
            return;
        }
        // What the check depends on: pulse / direction times and each axis's need
        auto     n_axis = Axes::_numberAxis;
        uint32_t need[MAX_N_AXIS] {};
        uint32_t sig = 2166136261u ^ Machine::Stepping::pulseNs() ^ (Machine::Stepping::_directionDelayUsecs << 16);
        for (axis_t a = X_AXIS; a < n_axis && a < MAX_N_AXIS; ++a) {
            auto ax = config->_axes->_axis[a];
            need[a] = ax ? uint32_t(ax->_stepsPerMm * ax->_maxRate / 60.0f) : 0;
            sig     = (sig ^ need[a]) * 16777619u;
        }
        sig |= 1;
        bool        measured = false;
        const char* from     = "theory";
        uint32_t    limit    = engineLimit(&measured, &from);
        sig                  = (sig ^ limit) * 16777619u | 1;  // the cap is known only after Stepper::init()
        // checked at boot, after a setting change, and when the limit becomes measured
        if (sig == lastSig && measured == wasMeasured) {
            return;
        }
        lastSig     = sig;
        wasMeasured = measured;
        AxisMask over = 0;
        for (axis_t a = X_AXIS; a < n_axis && a < MAX_N_AXIS; ++a) {
            if (limit && need[a] > limit) {
                set_bitnum(over, a);
                auto     ax  = config->_axes->_axis[a];
                uint32_t mmm = ax && ax->_stepsPerMm > 0 ? uint32_t(limit * 60.0f / ax->_stepsPerMm) : 0;
                log_warn("Stepping: " << Axes::axisName(a) << " max_rate_mm_per_min needs " << need[a] << " steps/s, the " << engineName()
                                      << " step engine runs at most " << limit << " (" << from << "): its moves are capped to about "
                                      << mmm << " mm/min - lower max_rate_mm_per_min or steps_per_mm");
            }
        }
        over_mask = over;
    }

    void make_settings() {
        // S-shaped acceleration ramps: Light = half way (peak acceleration 1.25 x), Full (peak 1.5 x).
        scurve = new EnumSetting("S-curve acceleration", EXTENDED, WG, NULL, "Stepping/SCurve", 0, &scurveOptions);
        // Job recovery writes the running line to flash every 5 s and at a hold.
        // OFF stops those writes while a job runs (A/B test for step-stream pauses).
        recSave = new EnumSetting("Job recovery saves while a job runs", EXTENDED, WG, NULL, "Recovery/Save", 1, &onoffOptions);
        // Seconds between the periodic recovery saves while a job runs. Every
        // ~28 saves LittleFS compacts the record's metadata block (an erase):
        // fewer saves, fewer of those stalls; a power cut loses up to this much.
        recInterval = new IntSetting("Seconds between job recovery saves", EXTENDED, WG, NULL, "Recovery/Interval", 5, 1, 600);
    }

    void make_commands() {
        if (ticks_per_us) {
            late_threshold = 100 * ticks_per_us;
            gap_fast       = 300 * ticks_per_us;
            gap_long       = 2000 * ticks_per_us;
        }
        new ReportCommand("SST", "Stepping/Stats", stats, anyState);
        new ReportCommand("STR", "Stepping/Trace", traceCmd, anyState);
        new UserCommand("TW", "Test/TickWrap", tickWrapCmd, anyState);
    }

    void segmentSent(float rate, const uint32_t* axis_steps, uint32_t event_count, int n_axis) {
        if (rate > 0 && event_count) {
            if (rate > sent_events) {
                sent_events = rate;
            }
            for (int a = 0; a < n_axis && a < MAX_N_AXIS; ++a) {
                float r = rate * float(axis_steps[a]) / float(event_count);
                if (r > sent_axis[a]) {
                    sent_axis[a] = r;
                }
            }
        }
    }

    void segment(float dt_min, uint32_t n_events, const uint32_t* axis_steps, uint32_t event_count, int n_axis, float speed, char ramp,
                 bool shaped) {
        if (dt_min > 0 && n_events && event_count) {
            float rate = n_events / (dt_min * 60.0f);
            if (rate > peak_events) {
                peak_events = rate;
            }
            for (int a = 0; a < n_axis && a < MAX_N_AXIS; ++a) {
                float r = rate * float(axis_steps[a]) / float(event_count);
                if (r > peak_axis[a]) {
                    peak_axis[a] = r;
                }
            }
        }
        int n = trace_n;
        if (n >= 0 && n < TRACE_N && trace) {
            trace_t += dt_min * 60000.0f;
            trace[n] = { trace_t, speed, ramp, shaped };
            trace_n  = n + 1;
        }
    }
}

void motion_stats_commands() {
    MotionStats::make_commands();
}
