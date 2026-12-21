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
#include "JobCheck.h"     // the Prepare scan: size, CRC-32, lines
#include "Recovery.h"     // $Files/Protected
#include <ctime>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace {
    const char* DIR   = "/.dpc";
    const char* LOG   = "/.dpc/jobs.log";
    const char* STATS = "/.dpc/stats.txt";
    const char* JLOG  = "/.dpc/jobs_log.jsonl";
    const char* JTMP  = "/.dpc/jobs_log.tmp";
    constexpr size_t JLOG_MAX = 256 * 1024;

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

    int32_t     _tzMin = 0;     // the PC's offset from UTC ($Stats/Time=<unix>,<minutes>)
    uint32_t    _jobSize = 0, _jobCrc = 0, _jobLines = 0;
    bool        _jobScanned = false;

    uint32_t now_epoch() { return _epochAtBoot ? (uint32_t)(_epochAtBoot + millis() / 1000) : 0; }

    // "2026-12-18T14:10:00+02:00", or null when the time is not known
    std::string iso(uint32_t epoch) {
        if (!epoch) return "null";
        time_t    t = (time_t)epoch + (time_t)_tzMin * 60;
        struct tm tm;
        gmtime_r(&t, &tm);
        int  a = _tzMin < 0 ? -_tzMin : _tzMin;
        char b[40];
        snprintf(b, sizeof(b), "\"%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d\"", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                 tm.tm_hour, tm.tm_min, tm.tm_sec, _tzMin < 0 ? '-' : '+', a / 60, a % 60);
        return b;
    }

    // "jobs/door.nc": on the card, without /sd/ and the leading slash; JSON-escaped
    std::string log_name(const std::string& path) {
        std::string p = path;
        if (strncasecmp(p.c_str(), "/sd/", 4) == 0) p = p.substr(4);
        while (!p.empty() && p[0] == '/') p.erase(0, 1);
        std::string o;
        for (char c : p) {
            if (c == '"' || c == '\\') o += '\\';
            if ((unsigned char)c >= 0x20) o += c;
        }
        return o;
    }

    // Over JLOG_MAX: keep the newest half (whole lines), copied in small pieces
    // to a new file that then replaces it (job end, machine Idle).
    // The job-end writes run on the protocol task (loopTask, 8 KB), at the
    // bottom of its call chain: each step is its own small frame (noinline,
    // buffers static - only that task calls them). Inlined together they
    // left 648 bytes of that stack (bench 21 Dec 2026; 1948 in the soak).
    __attribute__((noinline)) void trim_jlog() {
        size_t sz = 0;
        {
            std::error_code ec;
            FluidPath       p { JLOG, SD, ec };
            if (ec) return;
            sz = (size_t)stdfs::file_size(p, ec);
            if (ec || sz <= JLOG_MAX) return;
        }
        bool ok = false;
        try {
            FileStream in(JLOG, "r", SD);
            FileStream  out(JTMP, "w", SD);
            static char buf[512];
            size_t     skipped = 0;
            bool       copying = false;
            int        n;
            while ((n = in.read(buf, sizeof(buf))) > 0) {
                int from = 0;
                if (!copying) {
                    if (skipped + n <= sz / 2) {
                        skipped += n;
                        continue;
                    }
                    from = (int)(sz / 2 > skipped ? sz / 2 - skipped : 0);
                    while (from < n && buf[from] != '\n') ++from;
                    skipped += n;
                    if (from >= n) continue;  // the line goes on in the next piece
                    ++from;                   // past the newline
                    copying = true;
                }
                if (n > from) out.write((const uint8_t*)buf + from, n - from);
            }
            ok = copying;
        } catch (...) {
            ok = false;
        }
        std::error_code ec;
        FluidPath       src { JTMP, SD, ec };
        if (ec) return;
        if (!ok) {
            stdfs::remove(src, ec);
            return;
        }
        FluidPath dst { JLOG, SD, ec };
        if (ec) return;
        stdfs::remove(dst, ec);
        stdfs::rename(src, dst, ec);
    }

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

    __attribute__((noinline)) void save() {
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

std::string stats_iso_now() {
    return iso(now_epoch());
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
    // the Prepare scan of this file: size, CRC-32 and line count for the job log
    {
        auto strip = [](const std::string& x) {
            std::string p = x;
            if (strncasecmp(p.c_str(), "/sd/", 4) == 0) p = p.substr(3);
            return p;
        };
        const JobCheck::Scan& sc = JobCheck::scan();
        _jobScanned = sc.done && strcasecmp(strip(JobCheck::scanned_path()).c_str(), strip(path).c_str()) == 0;
        _jobSize    = _jobScanned ? sc.bytes : 0;
        _jobCrc     = _jobScanned ? sc.crc : 0;
        _jobLines   = _jobScanned ? sc.lines : 0;
    }
    MotionStats::noteJob(true);
    Health::jobStart();
}

namespace {
    // jobs.log: "<start epoch>|<path>|<seconds>|<result>|<line>"
    __attribute__((noinline)) void append_text_log(const char* result, uint32_t line) {
        try {
            FileStream  f(LOG, "a", SD);
            static char b[300];
            int         n = snprintf(b, sizeof(b), "%u|%s|%u|%s|%u\n", (unsigned)_jobStartEpoch, _jobPath.c_str(),
                             (unsigned)((millis() - _jobStartMs) / 1000), result, (unsigned)line);
            f.write((const uint8_t*)b, std::min(n, (int)sizeof(b) - 1));
        } catch (...) {}
    }

    // jobs_log.jsonl: the same run for the file managers. Built by appending:
    // a chain of "+" keeps every temporary string on the stack until its end.
    __attribute__((noinline)) void append_jsonl(const char* result, uint32_t line) {
        try {
            uint32_t    endEpoch = now_epoch();
            bool        done     = strcmp(result, "done") == 0;
            std::string res      = done ? std::string("finished") : std::string(result);
            for (auto& ch : res) {
                if (ch == '"' || ch == '\\' || (unsigned char)ch < 0x20) ch = ' ';
            }
            int  pct = done ? 100 : (_jobLines ? (int)std::min<uint32_t>(99, (uint64_t)line * 100 / _jobLines) : -1);
            char num[24];
            std::string j;
            j.reserve(320);
            j += "{\"file\":\"";
            j += log_name(_jobPath);
            j += "\",\"size\":";
            snprintf(num, sizeof(num), "%u", (unsigned)_jobSize);
            j += num;
            j += ",\"crc32\":";
            if (_jobScanned) {
                snprintf(num, sizeof(num), "\"%08X\"", (unsigned)_jobCrc);
                j += num;
            } else {
                j += "null";
            }
            j += ",\"start\":";
            j += iso(_jobStartEpoch);
            j += ",\"end\":";
            j += iso(endEpoch);
            j += ",\"seconds\":";
            snprintf(num, sizeof(num), "%u", (unsigned)((millis() - _jobStartMs) / 1000));
            j += num;
            j += ",\"result\":\"";
            j += res;
            j += "\",\"line\":";
            snprintf(num, sizeof(num), "%u", (unsigned)line);
            j += num;
            j += ",\"lines\":";
            snprintf(num, sizeof(num), "%u", (unsigned)_jobLines);
            j += num;
            j += ",\"percent\":";
            if (pct < 0) {
                j += "null";
            } else {
                snprintf(num, sizeof(num), "%d", pct);
                j += num;
            }
            j += "}\n";
            FileStream f(JLOG, "a", SD);
            f.write((const uint8_t*)j.data(), j.size());
        } catch (...) {}
    }
}

void stats_job_end(const char* result, uint32_t line) {
    if (!_jobOn) return;
    _jobOn = false;
    MotionStats::noteJob(false);
    Health::jobEnd(result, line);
    _jobs  = _jobs + 1;
    if (sd_unavailable()) return;  // no card: the history line is skipped (the counters stay in RAM)
    make_dir();
    append_text_log(result, line);
    append_jsonl(result, line);
    trim_jlog();
    save();
}

bool stats_command(const char* line, Channel& channel) {
    if (strcasecmp(line, "$Files/Protected") == 0) {
        std::string p = recov_protected_file();
        if (!p.empty()) {
            std::string m = "[MSG:FileProtected:" + p + ":recovery]\r\n";
            channel.print(m.c_str());
        }
        channel.print("[MSG:FileProtectedEnd]\r\n");
        return true;
    }
    if (strncasecmp(line, "$Stats", 6) != 0) return false;
    const char* c = line + 6;
    if (!_loaded) load();
    if (*c == '\0') {
        report(channel);
        return true;
    }
    if (strncasecmp(c, "/Time=", 6) == 0) {
        long long   t     = atoll(c + 6);
        const char* comma = strchr(c + 6, ',');
        if (t > 1600000000LL) _epochAtBoot = t - (int64_t)(millis() / 1000);
        if (comma) {
            long tz = atol(comma + 1);
            if (tz >= -14 * 60 && tz <= 14 * 60) _tzMin = (int32_t)tz;
        }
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
