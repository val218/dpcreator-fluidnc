// Copyright (c) 2026 - dpCREATOR (val218); queued-RMT idea from Mitch Bradley's rmt_engine_queued_v4.cpp
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Queued RMT stepping engine for the ESP32-S3 (config: stepping/engine: RMT_Queued).
// EXPERIMENTAL - for testing with the R3 Monitor before any real use.
//
// The RMT hardware is the step clock. Each STEP pin gets one RMT TX channel
// (4 on the S3: X, Y, Z, A/Y2). Step events are computed a little ahead of
// time by the normal Stepper::pulse_func() and written into the channels'
// RMT memory as symbols; all channels play their symbols in lockstep (same
// durations, synchronised start), so every edge lands on its 0.1 us slot no
// matter how late the CPU is.
//
//   one step event = one symbol (or more for long intervals) per channel:
//     [ pulse: active if this channel steps, else idle ][ rest of the interval: idle ]
//
// Refills are driven by the general step timer (StepTimer), not by one
// interrupt per step: each refill runs pulse_func() for up to
// MAX_EVENTS_PER_REFILL events, until about MAX_AHEAD_US of motion is queued
// or the ring is full, then re-arms the timer for when about half of the
// queue has played out. A (re)start computes only FRESH_EVENTS events before
// the channels go, and tops up while they run. No RMT interrupt is used; the
// RMT status is polled.
//
// $SST adds a [STEP_QUEUE:...] line: STARVED (queue ran empty mid-motion,
// e.g. the CPU was held up longer than the queue's lead), LATE_APPENDS,
// REVERSALS (DIR restarts), DESYNC (channels did not stop together - must
// be 0), LONG_INTERVALS (intervals > ~36 ms, split across refills).
//
// A host-side simulation of this file against a model of the RMT lives in
// tools/rmt_queued_sim (./build.sh): run it after any change here.
//
// The RMT memory is used as a ring (wrap mode, 48 words per channel). The
// queue always ends with an end marker (duration 0): new symbols are written
// behind it, a new end marker after them, and only then is the old end marker
// replaced by the first new symbol - while the hardware is still at least
// SAFE_WRITE_US away from it. So the hardware can never read a stale symbol:
// if a refill comes too late, the channels just stop at the end marker and the
// next refill restarts them (a timing gap, never a wrong step).
//
// DIR pins are GPIOs and must not change while steps of the old direction are
// still queued. An event that changes a DIR pin is held back, the queue plays
// out, then the DIR pins change, dir_delay_us passes, and the channels restart
// with the held event. A direction reversal therefore costs dir_delay_us plus
// the restart time (a few us) on that one step.
//
// Things to know (test these with the R3 Monitor):
//   - Positions (Stepping::axis_steps) count a step when it is computed, up to
//     ~MAX_AHEAD_US before it reaches the pin. A stop (reset, limit, feedhold
//     end, probe) lets the queue play out, so the count and the pins agree
//     again afterwards; the machine just reacts up to ~1 ms later than with
//     Timed/RMT. A probe position can be up to ~1 ms of motion early.
//   - Rate-adjusted laser power (M4) is applied when a segment is computed,
//     i.e. up to ~1 ms early: use RMT or Timed for lasers.
//   - $SST pause / step spacing statistics do not apply (steps are computed in
//     bursts); Stepping::_batched turns them off.
//   - Only 4 STEP pins (the S3's 4 TX channels); a 5th is a config error.

#include "Driver/step_engine.h"
#include "Driver/fluidnc_gpio.h"
#include "Driver/delay_usecs.h"
#include "Driver/StepTimer.h"
#include "Platform.h"
#include "Assertion.h"

#include <sdkconfig.h>
#include <esp_attr.h>  // IRAM_ATTR
#include <soc/soc_caps.h>
#include <soc/rmt_struct.h>
#include <soc/gpio_sig_map.h>
#include <soc/system_struct.h>
#include <hal/rmt_ll.h>
#include <hal/rmt_types.h>
#include <esp_private/periph_ctrl.h>
#include <esp_rom_gpio.h>
#include <stdio.h>

#if !defined(CONFIG_IDF_TARGET_ESP32S3)
#    error "rmt_engine_queued_s3.cpp is for the ESP32-S3 only"
#endif

extern "C" volatile uint32_t RMTMEM[];

// Every write to RMT memory goes through this (a host-side simulation of the
// RMT hooks it to model the hardware reading the ring at the right times).
#ifndef RMT_MEM_WRITE
#    define RMT_MEM_WRITE(p, v) (*(p) = (v))
#endif

// ---- tuning ---------------------------------------------------------------
static const uint32_t MAX_AHEAD_US          = 1000;  // queue at most ~1 ms of motion
static const uint32_t MAX_EVENTS_PER_REFILL = 24;    // bounds one refill ISR's length
static const uint32_t MIN_REFILL_US         = 5;
static const uint32_t FRESH_EVENTS          = 2;    // events computed before a (re)start
static const uint32_t LEAD_TARGET_US        = 300;  // after a start, refill at once up to this lead
static const uint32_t MAX_REFILL_US         = 1000;
static const uint32_t SAFE_WRITE_US         = 4;  // never touch the end marker closer than this
static const uint32_t END_CATCH_US          = 2;  // poll this long after the expected end

// ---- hardware constants ---------------------------------------------------
static const uint32_t RMT_CLK_DIV      = 8;   // 80 MHz APB / 8 = 10 MHz
static const uint32_t RMT_HZ           = 10000000;
static const uint32_t N_CH             = SOC_RMT_TX_CANDIDATES_PER_GROUP;  // 4
static const uint32_t RING             = SOC_RMT_MEM_WORDS_PER_CHANNEL;    // 48
static const uint32_t MAX_SYM_PER_EVENT = 6;
static const uint32_t MAX_DUR          = 32767;  // 15-bit symbol duration
static const int32_t  RMT_ID           = 100;    // step "pin" ids handed to Stepping: 100..103

// ---- configuration ----------------------------------------------------------
static uint32_t _pulse_delay_us;
static uint32_t _pulse_ticks;  // RMT ticks
static uint32_t _dir_delay_us;
static uint32_t _ftimer;  // step timer Hz (StepTimer, 20 MHz)
static bool (*_pulse_func)(void) = nullptr;
static uint32_t _n_ch            = 0;
static bool     _inv[N_CH];
static uint32_t _ch_mask = 0;

// ---- the event being built by the current pulse_func() call ----------------
static const uint32_t MAX_DIRS = 16;
struct dir_write_t {
    pinnum_t pin;
    bool     level;
};
static uint32_t    _ev_mask;  // channels that step
static uint32_t    _ev_ndir;
static dir_write_t _ev_dir[MAX_DIRS];

// interval to the next event, from set_timer_ticks() (step timer ticks)
static volatile uint32_t _period = 1000;
static uint32_t          _period_div = 2;  // step timer ticks per RMT tick (20 MHz / 10 MHz)
static uint32_t          _period_rem = 0;  // conversion remainder (no drift)

// ---- a batch of symbols waiting to be written (per symbol: d0, d1, channel mask for level0)
struct sym_t {
    uint16_t d0, d1;
    uint8_t  mask;  // channels whose level0 is active (step)
};
static sym_t    _batch[RING];
static uint32_t _batch_n;
static uint32_t _batch_ticks;  // RMT ticks in the batch (<= 47 * 65534)

// A batch that could not be appended in time (hardware too close to the end
// marker): sent first at the next (re)start.
static bool _carry = false;

// An event held back because it changes DIR pins
static bool        _held = false;
static sym_t       _held_sym[MAX_SYM_PER_EVENT];
static uint32_t    _held_n;
static uint32_t    _held_ticks;
static uint32_t    _held_ndir;
static dir_write_t _held_dir[MAX_DIRS];

// ---- ring / run state ------------------------------------------------------
static volatile bool _running     = false;  // channels transmitting
static volatile bool _gen_active  = false;  // Stepper wants steps (pulse_func not yet false)
static volatile bool _timer_idle  = true;   // refill timer stopped
static uint32_t      _eof_slot    = 0;      // ring index of the end marker
static int32_t       _t_end       = 0;      // CPU tick when the end marker is reached

// Statistics (for $SST later / debugging)
static volatile uint32_t _stat_underruns  = 0;  // an append came too late: channels stopped, restarted
static volatile uint32_t _stat_starved    = 0;  // the queue ran empty mid-motion (refill late, e.g. a CPU stall)
static volatile uint32_t _stat_reversals  = 0;  // DIR barriers
static volatile uint32_t _stat_desync     = 0;  // channels did not stop together (must stay 0)
static volatile uint32_t _stat_long       = 0;  // intervals split across refills (> ~36 ms)

// 32-bit math only: a 64-bit divide would call libgcc, which may be in flash.
static inline int32_t IRAM_ATTR rmtToCpu(uint32_t rmt_ticks) {
    return int32_t(rmt_ticks * ticks_per_us / (RMT_HZ / 1000000));  // <= 3.1M * 240 fits
}
static inline uint32_t IRAM_ATTR cpuToRmt(int32_t cpu_ticks) {
    return cpu_ticks > 0 ? uint32_t(cpu_ticks) / ticks_per_us * (RMT_HZ / 1000000) : 0;
}
template <typename T>
static inline void IRAM_ATTR copy(T* dst, const T* src, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = src[i];
    }
}
static inline int32_t IRAM_ATTR usToCpu(uint32_t us) {
    return int32_t(us * ticks_per_us);
}

static inline volatile uint32_t* IRAM_ATTR mem(uint32_t ch, uint32_t slot) {
    return &RMTMEM[ch * RING + slot];
}

static inline uint32_t IRAM_ATTR sym_word(const sym_t& s, uint32_t ch) {
    rmt_symbol_word_t w;
    w.val       = 0;
    w.duration0 = s.d0;
    w.level0    = ((s.mask >> ch) & 1) ? !_inv[ch] : _inv[ch];
    w.duration1 = s.d1;
    w.level1    = _inv[ch];
    return w.val;
}

static inline void IRAM_ATTR write_slot(uint32_t slot, const sym_t& s) {
    for (uint32_t ch = 0; ch < _n_ch; ch++) {
        RMT_MEM_WRITE(mem(ch, slot), sym_word(s, ch));
    }
}
static inline void IRAM_ATTR write_eof(uint32_t slot) {
    for (uint32_t ch = 0; ch < _n_ch; ch++) {
        RMT_MEM_WRITE(mem(ch, slot), 0);
    }
}

// Interrupts of every level off (a few us at most)
static inline uint32_t IRAM_ATTR irq_off() {
#ifdef __XTENSA__
    uint32_t ps;
    __asm__ __volatile__("rsil %0, 15" : "=r"(ps)::"memory");
    return ps;
#else
    return 0;  // host simulation
#endif
}
static inline void IRAM_ATTR irq_restore(uint32_t ps) {
#ifdef __XTENSA__
    __asm__ __volatile__("wsr.ps %0\n rsync" ::"r"(ps) : "memory");
#endif
}

// ---- event -> symbols ------------------------------------------------------

// Idle time still owed by the last event (its interval was longer than
// MAX_SYM_PER_EVENT symbols): written as filler symbols before the next event,
// across refills if need be. Never 1 (a filler needs >= 2 ticks).
static uint32_t _pending_idle = 0;

// One filler symbol (both halves idle) from `rest` RMT ticks (rest >= 2).
static inline sym_t IRAM_ATTR filler(uint32_t& rest) {
    uint32_t a = rest - 1 > MAX_DUR ? MAX_DUR : rest - 1;
    rest -= a;
    uint32_t b = rest > MAX_DUR ? MAX_DUR : rest;
    rest -= b;
    if (rest == 1) {
        b--;
        rest++;
    }
    return { uint16_t(a), uint16_t(b), 0 };
}

// Symbols for one event: `mask` channels step now, the next event follows
// after `interval` RMT ticks. Returns the number of symbols
// (1..MAX_SYM_PER_EVENT); time that does not fit goes to _pending_idle.
static uint32_t IRAM_ATTR make_event(uint32_t mask, uint32_t interval, sym_t* out, uint32_t& used_ticks) {
    uint32_t min_iv = _pulse_ticks + 1;
    if (interval < min_iv) {
        interval = min_iv;
    }

    uint32_t n    = 0;
    uint32_t rest = interval - _pulse_ticks;
    uint32_t d1   = rest > MAX_DUR ? MAX_DUR : rest;
    rest -= d1;
    if (rest == 1) {  // a filler needs >= 2 ticks (both halves >= 1)
        d1--;
        rest++;
    }
    out[n++]   = { uint16_t(_pulse_ticks), uint16_t(d1), uint8_t(mask) };
    used_ticks = _pulse_ticks + d1;
    while (rest && n < MAX_SYM_PER_EVENT) {
        uint32_t before = rest;
        out[n++]        = filler(rest);
        used_ticks += before - rest;
    }
    if (rest) {
        _pending_idle = rest;
        _stat_long++;
    }
    return n;
}

static void IRAM_ATTR apply_dirs(const dir_write_t* d, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        gpio_write(d[i].pin, d[i].level);
    }
    if (n && _dir_delay_us) {
        delay_us(_dir_delay_us);
    }
}

// ---- generation ------------------------------------------------------------

// What one pulse_func() call costs (CPU ticks): a max that decays, so one
// call that was interrupted does not slow generation down for good.
static int32_t _pf_cost = 0;

// Run pulse_func() for more events into _batch: at most `room` symbols and
// `max_events` events, until `ahead_ticks` (RMT ticks already queued) + batch
// reaches MAX_AHEAD_US, and - if `has_deadline` - only while one more call
// still ends before `deadline` (CPU ticks).
// `dir_now`: a DIR change in the first event may be applied right away (the
// channels are stopped and nothing is queued yet).
static void IRAM_ATTR generate(uint32_t room, uint32_t ahead_ticks, bool dir_now, uint32_t max_events, bool has_deadline, int32_t deadline) {
    const uint32_t max_ahead = MAX_AHEAD_US * (RMT_HZ / 1000000);
    uint32_t       events    = 0;

    while (_gen_active && !_held && events < max_events && _batch_n + MAX_SYM_PER_EVENT <= room && ahead_ticks + _batch_ticks < max_ahead &&
           (!has_deadline || deadline - getCpuTicks() > 2 * _pf_cost + usToCpu(2))) {
        if (_pending_idle) {
            // the rest of a long interval first
            uint32_t before        = _pending_idle;
            _batch[_batch_n++]     = filler(_pending_idle);
            _batch_ticks += before - _pending_idle;
            continue;
        }
        _ev_mask    = 0;
        _ev_ndir    = 0;
        int32_t t0  = getCpuTicks();
        bool    more = _pulse_func();
        int32_t dt  = getCpuTicks() - t0;
        _pf_cost    = dt > _pf_cost ? dt : _pf_cost - (_pf_cost >> 6);
        events++;

        // The interval after this event: the timer period in effect after
        // pulse_func() (a new segment sets it after its step() call)
        uint32_t num = _period + _period_rem;
        uint32_t iv  = num / _period_div;
        _period_rem  = num % _period_div;

        bool has_event = more || _ev_mask || _ev_ndir;
        if (!more) {
            _gen_active = false;
        }
        if (!has_event) {
            break;
        }

        sym_t    s[MAX_SYM_PER_EVENT];
        uint32_t used;
        uint32_t n = make_event(_ev_mask, iv, s, used);

        if (_ev_ndir) {
            if (dir_now && _batch_n == 0) {
                apply_dirs(_ev_dir, _ev_ndir);
            } else {
                // Hold it until the queue has played out
                _held = true;
                copy(_held_sym, s, n);
                _held_n     = n;
                _held_ticks = used;
                _held_ndir  = _ev_ndir;
                copy(_held_dir, _ev_dir, _ev_ndir);
                _stat_reversals++;
                break;
            }
        }
        copy(&_batch[_batch_n], s, n);
        _batch_n += n;
        _batch_ticks += used;
        if (!_gen_active) {
            _pending_idle = 0;  // idle time after the last event does not matter
        }
    }
}

// ---- (re)start and append --------------------------------------------------

static void IRAM_ATTR start_channels() {
    uint32_t ps = irq_off();
    for (uint32_t ch = 0; ch < _n_ch; ch++) {
        rmt_ll_tx_reset_pointer(&RMT, ch);
    }
    rmt_ll_tx_reset_channels_clock_div(&RMT, _ch_mask);  // phase-align the dividers
    for (uint32_t ch = 0; ch < _n_ch; ch++) {
        rmt_ll_tx_start(&RMT, ch);  // with tx_sim, all start together after the last one
    }
    irq_restore(ps);
}

// Channels stopped: build a new queue from slot 0 and start.
static void IRAM_ATTR fresh_start() {
    uint32_t n     = 0;
    uint32_t ticks = 0;

    if (_carry) {
        // Steps computed for an append that came too late: they go first.
        // A held DIR change (if any) waits for the next restart.
        for (uint32_t i = 0; i < _batch_n; i++) {
            write_slot(n++, _batch[i]);
        }
        ticks    = _batch_ticks;
        _carry   = false;
        _batch_n = 0;
    } else {
        if (_held) {
            apply_dirs(_held_dir, _held_ndir);
            for (uint32_t i = 0; i < _held_n; i++) {
                write_slot(n++, _held_sym[i]);
            }
            ticks = _held_ticks;
            _held = false;
        }
        _batch_n     = 0;
        _batch_ticks = 0;
        // Only a couple of events before starting: the rest is appended
        // while the channels already run (refill() right after this).
        generate(RING - 1 - n, ticks, n == 0, FRESH_EVENTS, false, 0);
        for (uint32_t i = 0; i < _batch_n; i++) {
            write_slot(n++, _batch[i]);
        }
        ticks += _batch_ticks;
        _batch_n = 0;
    }

    if (n == 0) {
        return;  // nothing to send
    }
    write_eof(n);
    _eof_slot = n;
    start_channels();
    _t_end   = getCpuTicks() + rmtToCpu(ticks);
    _running = true;
}

// Channels running: queue more behind the end marker. Returns the number of
// RMT ticks added (0: nothing added).
static uint32_t IRAM_ATTR append(uint32_t max_events) {
    // Free slots behind the end marker, up to where the hardware reads now
    // (keep one slot of margin).
    uint32_t raddr = RMT.chnstatus[0].mem_raddr_ex_chn % RING;
    uint32_t dist  = (raddr + RING - _eof_slot) % RING;  // slots from the end marker to the reader
    if (dist == 0) {
        return 0;  // reader is at the end marker: about to stop, restart then
    }
    uint32_t room = dist - 1;  // slots eof+1 .. raddr-1
    room          = room > 1 ? room - 1 : 0;
    // room counts slots for symbols 2..n and the new end marker; symbol 1 goes into the old end marker's slot
    if (room == 0) {
        return 0;
    }

    uint32_t ahead = cpuToRmt(_t_end - getCpuTicks());

    // Generate only while the batch can still be committed before the
    // hardware reaches the end marker.
    _batch_n     = 0;
    _batch_ticks = 0;
    generate(room, ahead, false, max_events, true, _t_end - usToCpu(SAFE_WRITE_US));
    if (_batch_n == 0) {
        return 0;
    }

    // symbols 2..n at eof+1.., then the new end marker
    uint32_t slot = _eof_slot;
    for (uint32_t i = 1; i < _batch_n; i++) {
        slot = (slot + 1) % RING;
        write_slot(slot, _batch[i]);
    }
    uint32_t new_eof = (slot + 1) % RING;
    write_eof(new_eof);

    // Now replace the old end marker with symbol 1 - only if the hardware is
    // still far enough from it. Otherwise it stops there and the batch is
    // sent at the restart.
    uint32_t ps = irq_off();
    if (_t_end - getCpuTicks() > usToCpu(SAFE_WRITE_US)) {
        write_slot(_eof_slot, _batch[0]);
        irq_restore(ps);
        _eof_slot = new_eof;
        _t_end += rmtToCpu(_batch_ticks);
        _batch_n = 0;
        return _batch_ticks;
    }
    irq_restore(ps);
    _carry = true;
    _stat_underruns++;
    return 0;
}

// ---- the refill "ISR" (StepTimer callback) ----------------------------------

static bool IRAM_ATTR refill() {
    if (_running) {
        uint32_t done = RMT.int_raw.val & _ch_mask;  // TX_DONE raw bits 0..3
        if (done) {
            if (done != _ch_mask) {
                // Channels must stop together: give the others a moment
                delay_us(1);
                if ((RMT.int_raw.val & _ch_mask) != _ch_mask) {
                    _stat_desync++;
                }
            }
            RMT.int_clr.val = _ch_mask;
            _running        = false;
            if (_gen_active && !_held && !_carry) {
                _stat_starved++;  // stopped although more motion was coming
            }
        }
    }

    if (!_running) {
        if (_carry || _held || _gen_active) {
            fresh_start();
        }
        if (!_running) {
            // Idle. Re-check _gen_active after marking idle (start_timer() race).
            _timer_idle = true;
            __sync_synchronize();
            if (!_gen_active) {
                return false;  // the step timer stops
            }
            _timer_idle = false;
            fresh_start();
            if (!_running) {
                _timer_idle = true;
                return false;
            }
        }
    }
    if (_running) {
        // Top up: repeatedly, while the lead is short (just after a start)
        uint32_t events = 0;
        while (_gen_active && !_held && !_carry && events < MAX_EVENTS_PER_REFILL) {
            uint32_t added = append(MAX_EVENTS_PER_REFILL - events);
            if (!added) {
                break;
            }
            events += FRESH_EVENTS;  // at least; bounds the loop
            if (_t_end - getCpuTicks() > usToCpu(LEAD_TARGET_US)) {
                break;
            }
        }
    }

    // Next refill
    int32_t left = _t_end - getCpuTicks();
    int32_t next;
    if (_gen_active && !_held && !_carry) {
        next = left / 2;
        if (next < usToCpu(MIN_REFILL_US)) {
            next = usToCpu(MIN_REFILL_US);
        }
        if (next > usToCpu(MAX_REFILL_US)) {
            next = usToCpu(MAX_REFILL_US);
        }
    } else {
        // Only the end matters now
        next = (left > 0 ? left : 0) + usToCpu(END_CATCH_US);
    }
    // The alarm value counts from the last alarm (auto-reload), and this
    // refill may have run longer than `next`: add what has already elapsed,
    // so the new alarm is never in the past (a missed alarm would stop the
    // refills - and the motion - until the 54-bit counter wrapped).
    uint32_t timer_ticks = uint32_t(next) / ticks_per_us * (_ftimer / 1000000);
    stepTimerSetTicks(stepTimerCount() + (timer_ticks ? timer_ticks : 1));
    return true;
}

// $SST: one extra line while this engine is in use (MotionStats.cpp)
const char* step_engine_stats() {
    if (_n_ch == 0) {
        return nullptr;  // another engine is in use
    }
    static char b[160];
    snprintf(b,
             sizeof(b),
             "[STEP_QUEUE:STARVED=%u,LATE_APPENDS=%u,REVERSALS=%u,DESYNC=%u,LONG_INTERVALS=%u,AHEAD_US=%u]\n",
             unsigned(_stat_starved),
             unsigned(_stat_underruns),
             unsigned(_stat_reversals),
             unsigned(_stat_desync),
             unsigned(_stat_long),
             unsigned(MAX_AHEAD_US));
    return b;
}

// ---- step_engine interface -------------------------------------------------

static void rmt_group_init() {
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    if (!SYSTEM.perip_clk_en0.rmt_clk_en) {
        PERIPH_RCC_ATOMIC() {
            rmt_ll_enable_bus_clock(0, true);
            rmt_ll_reset_register(0);
        }
    }
    rmt_ll_enable_periph_clock(&RMT, true);
    rmt_ll_mem_force_power_on(&RMT);
    rmt_ll_set_group_clock_src(&RMT, 0, RMT_CLK_SRC_APB, 1, 1, 0);
    rmt_ll_enable_group_clock(&RMT, true);
    rmt_ll_enable_mem_access_nonfifo(&RMT, true);
    rmt_ll_enable_interrupt(&RMT, 0xFFFFFFFF, false);  // polled, no RMT interrupt
    rmt_ll_clear_interrupt_status(&RMT, 0xFFFFFFFF);
    rmt_ll_tx_enable_sync(&RMT, true);
    rmt_ll_tx_clear_sync_group(&RMT);
}

static uint32_t init_engine(uint32_t dir_delay_us, uint32_t pulse_delay_us, uint32_t& frequency, bool (*callback)(void)) {
    _pulse_func = callback;
    _ftimer     = stepTimerInit(refill);  // the timer runs refill(), not pulse_func()
    frequency   = _ftimer;                // what Stepper uses for segment periods
    Assert(_ftimer % RMT_HZ == 0, "RMT_Queued: step timer %u Hz is not a multiple of 10 MHz", unsigned(_ftimer));
    _period_div = _ftimer / RMT_HZ;

    if (pulse_delay_us < 1) {
        pulse_delay_us = 1;
    }
    _dir_delay_us   = dir_delay_us;
    _pulse_delay_us = pulse_delay_us;
    uint32_t ns     = pulse_delay_us * 1000;
    if (step_pulse_ns) {
        ns = step_pulse_ns < 500 ? 500 : step_pulse_ns;
    }
    _pulse_ticks = (ns * (RMT_HZ / 1000000) + 999) / 1000;

    rmt_group_init();
    return _pulse_delay_us;
}

static uint32_t init_step_pin(pinnum_t step_pin, bool step_inverted) {
    Assert(_n_ch < N_CH, "RMT_Queued: the ESP32-S3 has only %d RMT channels for STEP pins", int(N_CH));

    rmt_group_init();
    uint32_t ch = _n_ch++;
    _inv[ch]    = step_inverted;
    _ch_mask |= 1u << ch;

    rmt_ll_tx_stop(&RMT, ch);
    rmt_ll_tx_set_channel_clock_div(&RMT, ch, RMT_CLK_DIV);
    rmt_ll_tx_set_mem_blocks(&RMT, ch, 1);
    rmt_ll_tx_enable_loop(&RMT, ch, false);
    rmt_ll_tx_enable_wrap(&RMT, ch, true);  // the memory block is a ring
    rmt_ll_tx_enable_carrier_modulation(&RMT, ch, false);
    rmt_ll_tx_fix_idle_level(&RMT, ch, step_inverted ? 1 : 0, true);
    rmt_ll_tx_reset_pointer(&RMT, ch);
    RMT.chnconf0[ch].conf_update_chn = 1;
    *mem(ch, 0)                      = 0;  // end marker
    rmt_ll_tx_sync_group_add_channels(&RMT, 1u << ch);

    gpio_write(step_pin, step_inverted);
    esp_rom_gpio_connect_out_signal(step_pin, RMT_SIG_OUT0_IDX + ch, false, false);
    return RMT_ID + ch;
}

static void IRAM_ATTR set_dir_pin(pinnum_t pin, bool level) {
    if (_ev_ndir < MAX_DIRS) {
        _ev_dir[_ev_ndir++] = { pin, level };
    }
}

static void IRAM_ATTR finish_dir() {}
static void IRAM_ATTR start_step() {}

static void IRAM_ATTR set_step_pin(pinnum_t id, bool level) {
    uint32_t ch = uint32_t(id - RMT_ID);
    if (ch < N_CH && level != _inv[ch]) {
        _ev_mask |= 1u << ch;
    }
}

static void IRAM_ATTR finish_step() {}

static bool IRAM_ATTR start_unstep() {
    return true;  // the RMT ends the pulses
}

static void IRAM_ATTR finish_unstep() {}

static uint32_t max_pulses_per_sec() {
    return RMT_HZ / (2 * _pulse_ticks);
}

static void IRAM_ATTR set_timer_ticks(uint32_t ticks) {
    _period = ticks;  // the interval to the next event; the timer does refills
}

static void IRAM_ATTR start_timer() {
    _period_rem = 0;  // a new motion: no rounding carried over (generation is idle now)
    __sync_synchronize();
    _gen_active = true;
    __sync_synchronize();
    if (_timer_idle) {
        _timer_idle = false;
        stepTimerStart();  // refill() runs very soon
    }
}

// Nothing calls Stepping::stopTimer() today; if something does, stop at once
// (positions may then be ahead of the pins by the queued steps).
static void IRAM_ATTR stop_timer() {
    stepTimerStop();
    for (uint32_t ch = 0; ch < _n_ch; ch++) {
        rmt_ll_tx_stop(&RMT, ch);
    }
    RMT.int_clr.val = _ch_mask;
    _running        = false;
    _gen_active     = false;
    _held           = false;
    _carry          = false;
    _pending_idle   = 0;
    _batch_n        = 0;
    _timer_idle     = true;
}

// clang-format off
static step_engine_t engine = {
    "RMT_Queued",
    init_engine,
    init_step_pin,
    set_dir_pin,
    finish_dir,
    start_step,
    set_step_pin,
    finish_step,
    start_unstep,
    finish_unstep,
    max_pulses_per_sec,
    set_timer_ticks,
    start_timer,
    stop_timer,
    NULL
};

REGISTER_STEP_ENGINE(RMT_Queued, &engine);
