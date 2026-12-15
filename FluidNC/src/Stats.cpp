// Stats.cpp - see Stats.h
#include "Health.h"  // $Health: job start / end
#include "Stats.h"

#include "FileStream.h"
#include "FluidPath.h"
#include "Serial.h"
#include "Channel.h"
#include "State.h"
#include "GCode.h"

#include <Arduino.h>  // millis
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <strings.h>
#include "MotionStats.h"  // underrun ring: job start/end, SD writes
#include <algorithm>
#include <atomic>
#include <mutex>

namespace {
    const char* DIR   = "/.dpc";
    const char* LOG   = "/.dpc/jobs.log";
    const char* STATS = "/.dpc/stats.txt";

    // seconds, counted by the polling task (whole-second steps from millis)
    volatile uint32_t _run = 0, _spindle = 0, _service = 0, _jobs = 0;
    uint32_t          _lastTick  = 0;
    uint32_t          _msRun     = 0, _msSpin = 0;
    volatile bool     _dirty     = false;
    volatile uint32_t _lastSave  = 0;
    std::atomic<bool> _loaded { false };  // set by the protocol task once the card was read
    std::mutex        _saveMx;            // save(): polling task (every 5 min) and protocol task (job end)

    int64_t     _epochAtBoot = 0;  // unix time at millis() == 0, 0 = unknown
    std::string _jobPath;
    uint32_t    _jobStartMs = 0;
    uint32_t    _jobStartEpoch = 0;
    bool        _jobOn = false;

    uint32_t now_epoch() { return _epochAtBoot ? (uint32_t)(_epochAtBoot + millis() / 1000) : 0; }

    void make_dir() {
        std::error_code ec;
        FluidPath       p { DIR, SD, ec };
        if (!ec) stdfs::create_directory(p, ec);
    }

    // Adds the stored totals to what was counted since boot: with no card at
    // boot (or one put in later, $SD/Mount) the hours run meanwhile are not
    // lost, and a card that could not be read never gets its totals
    // overwritten by a save of the counts since boot.
    void load() {
        if (sd_unavailable()) return;  // no card: fail fast, no exception per protocol pass
        try {
            FileStream f(STATS, "r", SD);
            char       b[160] = {};
            int        n      = f.read(b, sizeof(b) - 1);
            if (n > 0) {
                b[n]     = '\0';
                auto get = [&](const char* k) -> uint32_t {
                    const char* p = strstr(b, k);
                    return p ? (uint32_t)strtoul(p + strlen(k), nullptr, 10) : 0;
                };
                _run     = _run + get("run=");
                _spindle = _spindle + get("spindle=");
                _service = _service + get("service=");
                _jobs    = _jobs + get("jobs=");
            }
        } catch (const ErrorException&) {
            // The card is there, the file is not (yet): start from zero
        } catch (...) {
            return;  // the card did not mount: not loaded, try when it is back
        }
        _loaded = true;  // after reading: the polling task saves only from then on
    }

    void save() {
        if (sd_unavailable()) return;  // no card: nothing to do, and no wait
        std::lock_guard<std::mutex> lk(_saveMx);
        make_dir();
        try {
            MotionStats::noteStatsWrite();
            FileStream f(STATS, "w", SD);
            char       b[160];
            int        n = snprintf(b, sizeof(b), "run=%u spindle=%u service=%u jobs=%u\n", (unsigned)_run, (unsigned)_spindle,
                             (unsigned)_service, (unsigned)_jobs);
            f.write((const uint8_t*)b, n);
            _dirty    = false;
            _lastSave = millis();
        } catch (...) {}
    }

    void report(Channel& out) {
        char m[120];
        snprintf(m, sizeof(m), "[MSG:Stats:run=%u:spindle=%u:service=%u:jobs=%u]\r\n", (unsigned)_run, (unsigned)_spindle,
                 (unsigned)_service, (unsigned)_jobs);
        out.print(m);
    }
}

void stats_init() {
    _lastTick = millis();
}

void stats_poll() {
    uint32_t now = millis();
    uint32_t dt  = now - _lastTick;
    if (dt < 200) return;
    _lastTick = now;
    if (dt > 5000) return;  // stalled / just started: do not count
    if (_loaded && _dirty && now - _lastSave > 300000) save();  // every 5 minutes while counting (no card: returns at once)
    if (state_is(State::Cycle)) {
        _msRun += dt;
        if (_msRun >= 1000) { _run = _run + _msRun / 1000; _msRun %= 1000; _dirty = true; }
    }
    if (gc_state.modal.spindle != SpindleState::Disable && !state_is(State::Alarm) && !state_is(State::Idle)) {
        _msSpin += dt;
        if (_msSpin >= 1000) {
            uint32_t s = _msSpin / 1000;
            _msSpin %= 1000;
            _spindle = _spindle + s;
            _service = _service + s;
            _dirty   = true;
        }
    }
}

void stats_save_if_due() {
    if (!_loaded) load();  // first pass after boot (SD is mounted by then)
    // The 5-minute save is done by the polling task (stats_poll()): an SD
    // write here, on the task that fills the step segment buffer, could let
    // the buffer run empty during a job (R3 Monitor, Dec 2026).
}

void stats_job_start(const std::string& path) {
    if (!_loaded) load();
    _jobPath       = path;
    _jobStartMs    = millis();
    _jobStartEpoch = now_epoch();
    _jobOn         = true;
    MotionStats::noteJob(true);
    Health::jobStart();
}

void stats_job_end(const char* result, uint32_t line) {
    if (!_jobOn) return;
    _jobOn = false;
    MotionStats::noteJob(false);
    Health::jobEnd(result, line);
    _jobs  = _jobs + 1;
    if (sd_unavailable()) return;  // no card: the history line is skipped (the counters stay in RAM)
    make_dir();
    try {
        FileStream f(LOG, "a", SD);
        char       b[300];
        int        n = snprintf(b, sizeof(b), "%u|%s|%u|%s|%u\n", (unsigned)_jobStartEpoch, _jobPath.c_str(),
                         (unsigned)((millis() - _jobStartMs) / 1000), result, (unsigned)line);
        f.write((const uint8_t*)b, std::min(n, (int)sizeof(b) - 1));
    } catch (...) {}
    save();
}

bool stats_command(const char* line, Channel& channel) {
    if (strncasecmp(line, "$Stats", 6) != 0) return false;
    const char* c = line + 6;
    if (!_loaded) load();
    if (*c == '\0') {
        report(channel);
        return true;
    }
    if (strncasecmp(c, "/Time=", 6) == 0) {
        long long t = atoll(c + 6);
        if (t > 1600000000LL) _epochAtBoot = t - (int64_t)(millis() / 1000);
        return true;
    }
    if (strcasecmp(c, "/ResetService") == 0) {
        _service = 0;
        _dirty   = true;
        _lastSave = 0;  // write soon
        allChannels.print("[MSG:StatsInfo:spindle service counter reset]\r\n");
        report(channel);
        return true;
    }
    return false;
}
