// Host-side simulation of rmt_engine_queued_s3.cpp against a model of the
// ESP32-S3 RMT (4 TX channels, 48-word rings, wrap, sync start, end markers),
// the general step timer (alarm, auto-reload, "==" match so a late re-arm
// is a stall) and a scripted Stepper::pulse_func().
//
// Checks: every requested step reaches its pin exactly once, with the right
// width, never early, all channels in lockstep, no stale RMT word ever read,
// DIR set >= dir_delay before a step and never during a pulse, no missed
// timer alarm.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include <random>
#include <string>

typedef int8_t pinnum_t;

// ---------------- simulated time ----------------
static const int64_t CPU_PER_US  = 240;
static const int64_t CPU_PER_RMT = 24;  // 10 MHz RMT tick
static const int64_t CPU_PER_TMR = 12;  // 20 MHz step timer tick
static int64_t       now         = 0;
static std::mt19937  rng(1);
static int           errors      = 0;
#define FAIL(...)                    \
    do {                             \
        if (errors < 20) {           \
            printf("  ERROR: ");     \
            printf(__VA_ARGS__);     \
            printf("\n");            \
        }                            \
        errors++;                    \
    } while (0)

extern "C" {
uint32_t ticks_per_us = CPU_PER_US;
int32_t  getCpuTicks() {
    now += 6;  // a few cycles per call
    return int32_t(now);
}
void delay_us(int32_t us) {
    now += us * CPU_PER_US;
}
void spinUntil(int32_t) {}
int32_t usToCpuTicks(int32_t us) {
    return us * CPU_PER_US;
}
int32_t usToEndTicks(int32_t us) {
    return int32_t(now) + us * CPU_PER_US;
}
}

// ---------------- RMT model ----------------
static const int N = 4, HW_RING = 48;
extern "C" volatile uint32_t RMTMEM[N * HW_RING];
volatile uint32_t            RMTMEM[N * HW_RING];
static bool                  fresh[N][HW_RING];
static int64_t               prefetch = 0;  // hardware reads a word this long before it plays

struct played_t {
    int64_t  t;
    uint32_t d0, d1;
    bool     l0, l1;
};
struct chan_t {
    bool                  running  = false;
    bool                  start_rq = false;
    int                   pos      = 0;
    int                   raddr    = 0;
    int64_t               next_t   = 0;
    std::vector<played_t> played;
    std::vector<int64_t>  stops;
};
static chan_t   ch[N];
static uint32_t raw = 0, sync_mask = 0;
static bool     sync_en = false;
static bool     inv[N]  = { false, true, false, false };  // channel 1: inverted STEP pin

void hw_advance(int64_t t) {
    for (int c = 0; c < N; c++) {
        auto& h = ch[c];
        while (h.running && h.next_t - prefetch <= t) {
            uint32_t w = RMTMEM[c * HW_RING + h.pos];
            if (!fresh[c][h.pos]) {
                FAIL("ch%d read a stale word at slot %d (t=%.2f us)", c, h.pos, h.next_t / 240.0);
            }
            fresh[c][h.pos] = false;
            uint32_t d0 = w & 0x7fff, l0 = (w >> 15) & 1, d1 = (w >> 16) & 0x7fff, l1 = w >> 31;
            h.raddr     = h.pos;
            if (d0 == 0) {
                h.running = false;
                raw |= 1u << c;
                h.stops.push_back(h.next_t);
                break;
            }
            if (d1 == 0) {
                FAIL("ch%d: symbol with an end marker in its second half", c);
            }
            h.played.push_back({ h.next_t, d0, d1, bool(l0), bool(l1) });
            h.next_t += int64_t(d0 + d1) * CPU_PER_RMT;
            h.pos = (h.pos + 1) % HW_RING;
        }
    }
}
void sim_hw_sync() {
    hw_advance(now);
}
uint32_t sim_int_raw() {
    return raw;
}
void sim_int_clr(uint32_t m) {
    raw &= ~m;
}
uint32_t sim_raddr(int c) {
    return ch[c].raddr;
}
void sim_sync_enable(bool e) {
    sync_en = e;
}
void sim_sync_clear() {
    sync_mask = 0;
}
void sim_sync_add(uint32_t m) {
    sync_mask |= m;
}
void sim_tx_reset_pointer(uint32_t c) {
    sim_hw_sync();
    if (ch[c].running) {
        FAIL("ch%u pointer reset while running", c);
    }
    ch[c].pos = 0;
}
void sim_tx_start(uint32_t c) {
    sim_hw_sync();
    if (ch[c].running) {
        FAIL("ch%u started while running", c);
    }
    ch[c].start_rq = true;
    bool all       = true;
    for (int i = 0; i < N; i++) {
        if ((sync_mask >> i) & 1) {
            all = all && ch[i].start_rq;
        }
    }
    if (sync_en && !all) {
        return;
    }
    for (int i = 0; i < N; i++) {
        if (ch[i].start_rq) {
            ch[i].start_rq = false;
            ch[i].running  = true;
            ch[i].raddr    = 0;
            ch[i].next_t   = now + 2;
        }
    }
}
void sim_tx_stop(uint32_t c) {
    ch[c].running = false;
}
void sim_wrap(uint32_t, bool) {}
void sim_mem_write(volatile uint32_t* p, uint32_t v) {
    sim_hw_sync();  // the hardware has read everything up to now
    int idx    = int(p - RMTMEM);
    *p         = v;
    fresh[idx / HW_RING][idx % HW_RING] = true;
}
#define RMT_MEM_WRITE(p, v) sim_mem_write((p), (v))

#include "soc/system_struct.h"
sim_system_t SYSTEM;
#include "soc/rmt_struct.h"
rmt_dev_t RMT;

// ---------------- GPIO (DIR pins 10..13) ----------------
struct dirw_t {
    int64_t t;
    int     axis;
    bool    level;
};
static std::vector<dirw_t> dirlog;
extern "C" void gpio_write(pinnum_t pin, bool v) {
    if (pin >= 10 && pin < 10 + N) {
        dirlog.push_back({ now, pin - 10, v });
    }
}

// ---------------- step timer model ----------------
static bool (*tmr_cb)(void) = nullptr;
static bool     tmr_on      = false;
static int64_t  tmr_alarm_at;  // absolute time of the next alarm
static int64_t  tmr_reload_at;  // when the counter last reloaded (alarm time)
static uint32_t tmr_period = 10;
static int64_t  lat_max = 5 * CPU_PER_US, stall_every = 0, stall_len = 0;
static int      fires = 0;

uint32_t stepTimerInit(bool (*cb)(void)) {
    tmr_cb = cb;
    return 20000000;
}
void stepTimerStart() {
    tmr_on        = true;
    tmr_period    = 10;
    tmr_reload_at = now;
    tmr_alarm_at  = now + 10 * CPU_PER_TMR;
}
void stepTimerSetTicks(uint32_t t) {
    tmr_period = t;
}
void stepTimerStop() {
    tmr_on = false;
}
uint32_t stepTimerCount() {
    return uint32_t((now - tmr_reload_at) / CPU_PER_TMR);
}

// ---------------- the engine under test ----------------
#include <vector>
#include "Driver/step_engine.h"
std::vector<step_engine_t*> step_engines;
uint32_t                    step_pulse_ns = 0;
#include "rmt_engine_queued_s3.cpp"

// ---------------- scripted pulse_func ----------------
struct ev_t {
    uint32_t mask;      // axes that step
    uint32_t dirs;      // dir level per axis in effect for this event
    uint32_t period;    // timer ticks to the next event
    int64_t  ideal;     // ideal time relative to motion start (cpu ticks)
    int      motion;    // which motion it belongs to
};
static std::vector<ev_t> script, emitted;
static size_t            sp       = 0;
static uint32_t          cur_dirs = 0;
static bool              first    = true;
static int64_t           pf_cost  = 2 * CPU_PER_US;
static bool              last_steps_on_false = false;
static size_t            stop_at  = SIZE_MAX;  // a reset: pulse_func returns false here

static bool sim_pulse_func() {
    now += pf_cost / 2 + rng() % (pf_cost / 2 + 1);
    if (sp >= script.size() || sp == stop_at) {
        if (sp == stop_at) {
            stop_at = SIZE_MAX;
            script.resize(sp);  // the rest is never run
        }
        return false;
    }
    ev_t e = script[sp++];
    // Stepping::step(): DIR first (all axes the first time), then STEP
    uint32_t changed = first ? 0xF : (e.dirs ^ cur_dirs);
    first            = false;
    for (int a = 0; a < N; a++) {
        if ((changed >> a) & 1) {
            engine.set_dir_pin(10 + a, (e.dirs >> a) & 1);
        }
    }
    if (changed) {
        engine.finish_dir();
    }
    cur_dirs = e.dirs;
    engine.start_step();
    for (int a = 0; a < N; a++) {
        if ((e.mask >> a) & 1) {
            engine.set_step_pin(100 + a, !inv[a]);
        }
    }
    engine.finish_step();
    engine.set_timer_ticks(e.period);
    engine.start_unstep();
    emitted.push_back(e);
    bool more = sp < script.size();
    if (!more && !last_steps_on_false) {
        return true;  // one more call returns false with no event
    }
    return more;
}

// ---------------- run ----------------
static int64_t run_until_idle(int64_t limit) {
    int64_t t0 = now;
    while (tmr_on && now - t0 < limit) {
        // jump to the alarm, plus interrupt latency
        if (now < tmr_alarm_at) {
            now = tmr_alarm_at;
        }
        int64_t lat = rng() % (lat_max + 1);
        if (stall_every && (rng() % stall_every) == 0) {
            lat += stall_len;
        }
        int64_t alarm = tmr_alarm_at;
        tmr_reload_at = alarm;  // auto-reload: the counter restarts at the alarm
        now += lat;
        fires++;
        bool again = tmr_cb();
        if (!again) {
            tmr_on = false;
            break;
        }
        // auto-reload at the alarm: the counter restarted at `alarm`; the
        // alarm is re-armed now. "==" match: if the counter already passed
        // the new alarm value, the alarm is missed (stall).
        int64_t next = alarm + int64_t(tmr_period) * CPU_PER_TMR;
        if (now >= next) {
            FAIL("timer alarm missed: re-armed %.1f us after it was due (period %u ticks)", (now - next) / 240.0, tmr_period);
            next = now + 1;  // keep going to find more problems
        }
        tmr_alarm_at = next;
    }
    return now - t0;
}

static void make_motion(int motion, int n, uint32_t pmin, uint32_t pmax, int rev_every, uint32_t mask_bias) {
    uint32_t dirs = script.empty() ? 0 : script.back().dirs;
    for (int i = 0; i < n; i++) {
        ev_t e;
        e.motion = motion;
        e.mask   = (rng() % 100 < mask_bias) ? (rng() & 0xF) : 0;
        if (rev_every && rng() % rev_every == 0) {
            dirs ^= 1u << (rng() % N);
        }
        e.dirs   = dirs;
        e.period = pmin + rng() % (pmax - pmin + 1);
        // Stepper never asks for less than 2 * pulse + 3 us (min_isr_ticks)
        uint32_t min_period = 2 * 2 * _pulse_ticks + 3 * 20;
        if (e.period < min_period) e.period = min_period;
        e.ideal  = 0;
        script.push_back(e);
    }
}

struct result_t {
    int    underruns, reversals, desync, clamped;
    double max_late_us;
};

static void check(const char* name) {
    hw_advance(now + 100000000);  // let the hardware finish
    // Ideal times per motion: cumulative intervals in RMT ticks (same
    // rounding as the engine: timer ticks / 2 with carry)
    std::vector<int64_t> ideal(emitted.size());
    int64_t              t = 0;
    uint32_t             rem = 0;
    int                  cur_motion = -1;
    for (size_t i = 0; i < emitted.size(); i++) {
        if (emitted[i].motion != cur_motion) {
            cur_motion = emitted[i].motion;
            t          = 0;
            rem        = 0;
        }
        ideal[i]    = t;
        uint32_t nm = emitted[i].period + rem;
        uint32_t iv = nm / 2;
        rem         = nm % 2;
        uint32_t min_iv = _pulse_ticks + 1;
        if (iv < min_iv) iv = min_iv;
        t += int64_t(iv) * CPU_PER_RMT;
    }

    // Lockstep: all channels play the same durations at the same times
    for (int c = 1; c < N; c++) {
        if (ch[c].played.size() != ch[0].played.size()) {
            FAIL("ch%d played %zu symbols, ch0 %zu", c, ch[c].played.size(), ch[0].played.size());
            continue;
        }
        for (size_t i = 0; i < ch[0].played.size(); i++) {
            auto &a = ch[0].played[i], &b = ch[c].played[i];
            if (a.t != b.t || a.d0 != b.d0 || a.d1 != b.d1) {
                FAIL("ch%d symbol %zu differs from ch0 (t %.2f/%.2f us)", c, i, b.t / 240.0, a.t / 240.0);
                break;
            }
        }
    }

    // Steps per channel, in order, vs the events that stepped that channel
    double max_late = 0;
    for (int c = 0; c < N; c++) {
        std::vector<played_t> edges;
        for (auto& p : ch[c].played) {
            if (p.l1 != inv[c]) {
                FAIL("ch%d: level1 is not idle", c);
            }
            if (p.l0 != inv[c]) {
                edges.push_back(p);
                if (p.d0 != _pulse_ticks) {
                    FAIL("ch%d: pulse %u ticks, expected %u", c, p.d0, _pulse_ticks);
                }
            }
        }
        std::vector<size_t> evs;
        for (size_t i = 0; i < emitted.size(); i++) {
            if ((emitted[i].mask >> c) & 1) {
                evs.push_back(i);
            }
        }
        if (edges.size() != evs.size()) {
            FAIL("ch%d: %zu steps on the pin, %zu requested", c, edges.size(), evs.size());
            continue;
        }
        // Timing: relative to the previous step of the same motion, never early;
        // equal unless a restart (DIR change / underrun) came between.
        for (size_t k = 1; k < edges.size(); k++) {
            if (emitted[evs[k]].motion != emitted[evs[k - 1]].motion) {
                continue;
            }
            int64_t want = ideal[evs[k]] - ideal[evs[k - 1]];
            int64_t got  = edges[k].t - edges[k - 1].t;
            if (got < want) {
                FAIL("ch%d step %zu early by %.2f us", c, k, (want - got) / 240.0);
            }
            if (got - want > 0) {
                max_late = std::max(max_late, (got - want) / 240.0);
            }
            if (got - (int64_t)edges[k - 1].d0 * CPU_PER_RMT < (int64_t)_pulse_ticks * CPU_PER_RMT) {
                FAIL("ch%d LOW time too short before step %zu", c, k);
            }
        }
        // DIR at each step: right level, set >= dir_delay before, never during a pulse
        for (size_t k = 0; k < edges.size(); k++) {
            bool    want  = (emitted[evs[k]].dirs >> c) & 1;
            bool    found = false;
            bool    lvl   = false;
            int64_t wt    = 0;
            for (auto& d : dirlog) {
                if (d.axis == c && d.t <= edges[k].t) {
                    found = true;
                    lvl   = d.level;
                    wt    = d.t;
                }
            }
            if (!found || lvl != want) {
                FAIL("ch%d step %zu: DIR %d, expected %d", c, k, lvl, want);
            } else if (edges[k].t - wt < int64_t(_dir_delay_us) * CPU_PER_US) {
                FAIL("ch%d step %zu: DIR set only %.2f us before", c, k, (edges[k].t - wt) / 240.0);
            }
        }
        for (auto& d : dirlog) {
            if (d.axis != c) continue;
            for (auto& e : edges) {
                if (d.t >= e.t && d.t < e.t + int64_t(e.d0) * CPU_PER_RMT) {
                    FAIL("ch%d DIR changed during a step pulse", c);
                }
            }
        }
    }
    size_t steps = 0;
    for (auto& e : emitted) steps += __builtin_popcount(e.mask);
    printf("%-34s events %6zu steps %7zu refills %6d | starved %4u late %4u reversals %4u desync %u long %u | max late %7.2f us | %s\n",
           name, emitted.size(), steps, fires, _stat_starved, _stat_underruns, _stat_reversals, _stat_desync, _stat_long, max_late,
           errors ? "FAIL" : "ok");
}

static void reset_all(uint32_t seed) {
    rng.seed(seed);
    now = 0;
    for (auto& c : ch) c = chan_t();
    raw = 0;
    for (auto& r : fresh) for (auto& f : r) f = false;
    dirlog.clear();
    script.clear();
    emitted.clear();
    sp = 0; first = true; cur_dirs = 0; fires = 0; errors = 0;
    stop_at = SIZE_MAX;
    // engine state
    _running = false; _gen_active = false; _timer_idle = true; _held = false; _carry = false;
    _batch_n = 0; _eof_slot = 0; _period_rem = 0;
    _stat_starved = _stat_underruns = _stat_reversals = _stat_desync = _stat_long = 0;
}

static bool engine_ready = false;
static void setup(uint32_t pulse_ns, uint32_t dir_us) {
    step_pulse_ns = pulse_ns;
    uint32_t f;
    engine.init(dir_us, 4, f, sim_pulse_func);
    if (!engine_ready) {
        for (int c = 0; c < N; c++) engine.init_step_pin(c + 1, inv[c]);
        engine_ready = true;
    }
}

int main() {
    int total = 0;
    auto scenario = [&](const char* name, uint32_t seed, auto body) {
        reset_all(seed);
        body();
        check(name);
        total += errors;
    };

    // timer ticks are 20 MHz: 134 ticks = 6.7 us (~150 kHz)
    scenario("150 kHz, rare reversals", 1, [] {
        setup(2800, 5); lat_max = 3 * CPU_PER_US; stall_every = 0; pf_cost = 2 * CPU_PER_US; prefetch = 0;
        make_motion(0, 20000, 120, 160, 2000, 100);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
    });
    scenario("50 kHz, reversal every ~20 events", 2, [] {
        setup(0, 5); lat_max = 5 * CPU_PER_US; pf_cost = 3 * CPU_PER_US;
        make_motion(0, 20000, 380, 420, 20, 100);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
    });
    scenario("slow: 1..9 ms intervals (fillers)", 3, [] {
        setup(0, 5); lat_max = 5 * CPU_PER_US;
        make_motion(0, 400, 20000, 180000, 30, 100);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
    });
    scenario("very long intervals (clamp)", 4, [] {
        setup(0, 5);
        make_motion(0, 50, 400000, 900000, 0, 100);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
    });
    scenario("stalls 50..400 us (underruns)", 5, [] {
        setup(2800, 5); lat_max = 5 * CPU_PER_US; stall_every = 15; stall_len = 400 * CPU_PER_US; pf_cost = 2 * CPU_PER_US;
        make_motion(0, 30000, 150, 300, 200, 100);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
        stall_every = 0;
    });
    scenario("hardware prefetch 2 us", 6, [] {
        setup(0, 5); lat_max = 5 * CPU_PER_US; prefetch = 2 * CPU_PER_US;
        make_motion(0, 20000, 200, 600, 50, 100);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
        prefetch = 0;
    });
    scenario("restart while draining (2 moves)", 7, [] {
        setup(0, 5); lat_max = 3 * CPU_PER_US;
        make_motion(0, 3000, 200, 400, 100, 100);
        engine.start_timer();
        // run until the stepper has asked for everything, then start a 2nd move
        while (tmr_on && sp < script.size()) {
            int64_t keep = now; run_until_idle(50 * CPU_PER_US); if (now == keep) break;
        }
        // finish pulse_func(false) of move 1, then wake up again while draining
        int64_t limit = now + 300 * CPU_PER_US;
        while (tmr_on && _gen_active && now < limit) run_until_idle(10 * CPU_PER_US);
        make_motion(1, 3000, 200, 400, 100, 100);
        engine.start_timer();
        run_until_idle(INT64_MAX / 4);
    });
    scenario("reset mid-move (pulse_func false)", 8, [] {
        setup(0, 5); lat_max = 3 * CPU_PER_US;
        make_motion(0, 10000, 150, 400, 100, 100);
        stop_at = 5123;
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
    });
    scenario("final call steps and returns false", 9, [] {
        setup(0, 5); last_steps_on_false = true;
        make_motion(0, 5000, 200, 400, 100, 100);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
        last_steps_on_false = false;
    });
    scenario("idle events (no steps), long latency", 10, [] {
        setup(0, 0); lat_max = 15 * CPU_PER_US;
        make_motion(0, 20000, 200, 2000, 40, 30);
        engine.start_timer(); run_until_idle(INT64_MAX / 4);
    });
    for (uint32_t seed = 100; seed < 130; seed++) {
        char name[64];
        snprintf(name, sizeof(name), "random mix seed %u", seed);
        scenario(name, seed, [seed] {
            setup((seed % 3) ? 0 : 2500 + 100 * (seed % 7), seed % 6);
            lat_max     = (1 + seed % 20) * CPU_PER_US;
            stall_every = (seed % 4 == 0) ? 40 : 0;
            stall_len   = (50 + 10 * (seed % 30)) * CPU_PER_US;
            prefetch    = (seed % 5 == 0) ? CPU_PER_US : 0;
            pf_cost     = (1 + seed % 4) * CPU_PER_US;
            uint32_t pmin = 120 + 40 * (seed % 5) + uint32_t(2 * pf_cost / CPU_PER_US * 20);
            make_motion(0, 8000, pmin, pmin * (1 + seed % 8), 1 + seed % 60, 40 + seed % 60);
            engine.start_timer(); run_until_idle(INT64_MAX / 4);
            stall_every = 0; prefetch = 0;
        });
    }
    printf("\nTOTAL ERRORS: %d\n", total);
    return total ? 1 : 0;
}
