// Recovery.cpp - see Recovery.h
#include "Recovery.h"
#include "ResumeScan.h"
#include "Rewind.h"
#include "Stats.h"

#include "Job.h"
#include "InputFile.h"
#include "FileStream.h"
#include "FluidPath.h"
#include "Macro.h"
#include "Planner.h"
#include "State.h"
#include "Alarm.h"
#include "Limit.h"
#include "Serial.h"
#include "Logging.h"
#include "Machine/MachineConfig.h"
#include "Machine/Homing.h"
#include "Machine/Axes.h"
#include "Driver/watchdog.h"

#include <Arduino.h>  // millis
#include "MotionStats.h"  // $Recovery/Save
#include "Stepper.h"      // buffered_us(): defer the periodic write
#include <mutex>
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <algorithm>

namespace {
    enum class St { None, Running, Interrupted, Scanning, Resuming };

    struct Record {
        St          st     = St::None;
        std::string path;           // /sd/...
        uint32_t    line   = 0;     // last line seen executing
        std::string reason;         // why it stopped
        uint32_t    retract = 0;    // suggested restart lines
        uint32_t    tool    = 0;
    };
    Record                _r;
    Channel*              _file = nullptr;           // the job's file channel while it runs
    std::atomic<Channel*> _eof { nullptr };          // set when a job source reached its end
    uint32_t              _savedLine  = 0;
    uint32_t              _lastSaveMs = 0;
    bool                  _holdSaved  = false;

    // Scanner (restart points / resume) - advanced from recov_poll()
    struct Scan {
        bool       active  = false;
        bool       resume  = false;  // false: restart points only
        bool       dry     = false;
        uint32_t   target  = 0;      // resume: line to continue from; points: stop line
        InputFile* f       = nullptr;
        ResumeScan rs;
    };
    Scan  _scan;
    Macro _resumeMacro { "resume" };

    // On the local filesystem, in a folder of its own: LittleFS keeps a
    // folder's entries in one metadata block and now and then compacts it (an
    // erase plus a copy of every entry). In the root that block also holds the
    // WebUI files, config.yaml and the uploaded jobs, so the compaction that
    // the record's 5-second rewrites keep triggering was slow (176-264 ms
    // measured on the R3) - long enough to empty the step segment buffer. In
    // its own folder the block holds just the record.
    const char* REC_DIR      = "/.rec";
    const char* REC_FILE     = "/.rec/recovery.txt";
    const char* OLD_REC_FILE = "recovery.txt";  // before Dec 2026: read once, then removed

    const char* st_name(St s) {
        switch (s) {
            case St::Interrupted: return "interrupted";
            case St::Scanning: return "scanning";
            case St::Resuming: return "resuming";
            case St::Running: return "running";
            default: return "none";
        }
    }

    // Can the job be continued now? alarm -> unlock ($X); unhomed -> home ($H);
    // busy -> wait for Idle; ok. Sent with every report and when it changes,
    // so the screens can offer Unlock / Home right in the recovery dialog.
    // Position trust (Recovery.h): axes that must be homed again before a
    // resume; a machine without homing needs the operator's $Job/Zeroed instead.
    const uint32_t        ALL_HOMING = 0xFFFFFFFFu;  // "every axis that homes" (config may load later)
    std::atomic<uint32_t> _needHome { ALL_HOMING };
    std::atomic<bool>     _posLost { true };  // power-up: the machine may have been moved
    uint32_t homing_axes() { return Machine::Axes::homingMask; }
    bool     position_ok() { return !_posLost.load(); }

    const char* ready_name() {
        if (state_is(State::Alarm) || state_is(State::ConfigAlarm) || state_is(State::Critical)) return "alarm";
        if (Machine::Homing::unhomed_axes()) return "unhomed";
        if (!position_ok()) return homing_axes() ? "unhomed" : "rezero";
        if (!state_is(State::Idle)) return "busy";
        return "ok";
    }
    const char* _readySent = "";
    void report_ready() {
        _readySent = ready_name();
        char m[48];
        snprintf(m, sizeof(m), "[MSG:RecoveryReady:%s]\r\n", _readySent);
        allChannels.print(m);
    }

    void report() {
        St s = _r.st == St::Running ? St::None : _r.st;  // a running job is not "recovery"
        std::string reason = _r.reason;
        std::replace(reason.begin(), reason.end(), ':', ' ');
        char head[96];
        snprintf(head, sizeof(head), "[MSG:Recovery:%s:%u:%u:%u:", st_name(s), (unsigned)_r.line, (unsigned)_r.retract,
                 (unsigned)_r.tool);
        std::string m = head + reason + ":" + (s == St::None ? std::string() : _r.path) + "]\r\n";
        allChannels.print(m.c_str());
        if (s == St::Interrupted) report_ready();
    }
    void report_err(const char* text) {
        std::string m = std::string("[MSG:RecoveryErr:") + text + "]\r\n";
        allChannels.print(m.c_str());
    }

    // The periodic record (every 5 s while a job runs) is written by the
    // polling task (recov_flush()), not on the protocol task: the protocol task
    // also fills the step segment buffer, and a LittleFS write (open, truncate,
    // write, close, now and then a block erase) kept it away long enough for
    // the buffer to run empty - a pause in the step stream (R3 Monitor, Dec
    // 2026). State changes (start, hold, end, commands) are written at once, as
    // before; _wMx is held for every write, so the newest record always wins.
    std::mutex        _wMx;
    char              _wBuf[400];
    int               _wLen = 0;
    uint32_t          _wSeq = 0;            // periodic records handed over (under _wMx)
    uint32_t          _wDone = 0;           // ... written or superseded (under _wMx)
    std::atomic<bool> _writerUp { false };  // the polling task runs recov_flush()

    void make_rec_dir() {
        static bool made = false;
        if (made) {
            return;
        }
        std::error_code ec;
        FluidPath       d { REC_DIR, LocalFS, ec };
        if (!ec) {
            stdfs::create_directories(d, ec);
            FluidPath old { OLD_REC_FILE, LocalFS, ec };
            if (!ec && stdfs::exists(old, ec)) {
                stdfs::remove(old, ec);  // the record lives in REC_DIR from now on
            }
        }
        made = true;
    }

    void write_file(const char* buf, int n) {
        make_rec_dir();
        uint32_t t0 = MotionStats::nowMs();
        try {
            FileStream f(REC_FILE, "w", LocalFS);
            f.write((const uint8_t*)buf, n);
        } catch (...) {}
        MotionStats::noteRecoveryWrite(t0, MotionStats::nowMs() - t0);  // after close: the commit is in it
    }

    int format(char* buf, size_t cap) {
        St  s = (_r.st == St::Scanning || _r.st == St::Resuming) ? St::Interrupted : _r.st;
        int n = snprintf(buf, cap, "REC1\n%s\n%u\n%s\n%s\n", st_name(s), (unsigned)_r.line, _r.reason.c_str(), _r.path.c_str());
        return std::max(0, std::min(n, (int)cap - 1));
    }

    // A state change: written now (waits for a periodic write under way).
    void save() {
        _savedLine  = _r.line;
        _lastSaveMs = millis();
        char buf[400];
        int  n = format(buf, sizeof(buf));
        std::lock_guard<std::mutex> lk(_wMx);
        _wDone = _wSeq;  // a periodic record not written yet: this one is newer
        write_file(buf, n);
    }

    // The periodic progress record: handed to the polling task.
    void save_later() {
        if (!_writerUp.load()) {
            save();
            return;
        }
        std::unique_lock<std::mutex> lk(_wMx, std::try_to_lock);
        if (!lk.owns_lock()) {
            return;  // a write is under way: next pass
        }
        _savedLine  = _r.line;
        _lastSaveMs = millis();
        _wLen       = format(_wBuf, sizeof(_wBuf));
        _wSeq++;
    }

    void load() {
        // the record's folder first, then where older firmware kept it
        std::error_code ec;
        FluidPath       cur { REC_FILE, LocalFS, ec };
        const char*     file = (!ec && stdfs::exists(cur, ec)) ? REC_FILE : OLD_REC_FILE;
        try {
            FileStream f(file, "r", LocalFS);
            char       buf[400] = {};
            int        n        = f.read(buf, sizeof(buf) - 1);
            if (n <= 0) return;
            buf[n] = '\0';
            char* save;
            char* tag   = strtok_r(buf, "\n", &save);
            char* st    = strtok_r(nullptr, "\n", &save);
            char* line  = strtok_r(nullptr, "\n", &save);
            char* why   = strtok_r(nullptr, "\n", &save);
            char* path  = strtok_r(nullptr, "\n", &save);
            if (!tag || strcmp(tag, "REC1") || !st || !line || !why || !path) return;
            if (!strcmp(st, "running")) {
                // The controller restarted while the job ran: power loss or a crash.
                _r.st     = St::Interrupted;
                _r.reason = "power off / restart";
            } else if (!strcmp(st, "interrupted")) {
                _r.st     = St::Interrupted;
                _r.reason = why;
            } else {
                return;
            }
            _r.line = strtoul(line, nullptr, 10);
            _r.path = path;
        } catch (...) {}
    }

    void scan_stop() {
        delete _scan.f;
        _scan = Scan();
    }

    bool scan_start(bool resume, uint32_t target, bool dry) {
        scan_stop();
        try {
            _scan.f = new InputFile(SD, _r.path.c_str());
        } catch (...) {
            _scan.f = nullptr;
        }
        if (!_scan.f) {
            report_err("cannot open the job file");
            return false;
        }
        _scan.active = true;
        _scan.resume = resume;
        _scan.dry    = dry;
        _scan.target = target;
        return true;
    }

    void addf(std::string& g, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void addf(std::string& g, const char* fmt, ...) {
        char    b[96];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(b, sizeof(b), fmt, ap);
        va_end(ap);
        g += b;
        g += '\n';
    }

    // Commands that put the machine where the file had it just before line
    // `target`, then (unless dry) start spindle / coolant and lower the tool.
    std::string preamble(const ResumeScan& s, bool dry) {
        std::string g;
        float safeZ = limitsMaxPosition(Z_AXIS) - 0.5f;
        addf(g, "G21");  // positions below are in mm; the file's units are restored at the end
        addf(g, "G90");
        addf(g, "%s", s.wcs.c_str());
        addf(g, "G%d", s.plane);
        addf(g, "M5");
        addf(g, "M9");
        addf(g, "G53 G0 Z%.3f", safeZ);  // lift first - never turn on or move sideways in the part
        if (s.known[0] && s.known[1]) {
            if (s.known[3] && config->_axes->_numberAxis > 3) addf(g, "G0 X%.4f Y%.4f A%.4f", s.pos[0], s.pos[1], s.pos[3]);
            else addf(g, "G0 X%.4f Y%.4f", s.pos[0], s.pos[1]);
        }
        if (dry) return g;
        if ((s.spindle == 3 || s.spindle == 4) && s.speed > 0) {
            addf(g, "M%d S%.0f", s.spindle, s.speed);
            addf(g, "G4 P2");  // spin up
        }
        if (s.mist) addf(g, "M7");
        if (s.flood) addf(g, "M8");
        float feed_mm = s.inch ? s.feed * 25.4f : s.feed;
        // Lower only over the restart point; if X/Y are not known the file's
        // next move starts from safe height.
        if (s.known[0] && s.known[1] && s.known[2]) {
            float plunge = feed_mm > 0 ? std::min(feed_mm, 500.0f) : 300.0f;
            addf(g, "G0 Z%.4f", s.pos[2] + 3.0f);
            addf(g, "G1 Z%.4f F%.1f", s.pos[2], plunge);
        }
        // The file's next lines may rely on the modal motion: set it with a
        // zero-length move (relative X0).
        if (s.motion == 1) {
            if (feed_mm > 0) addf(g, "G91 G1 X0 F%.1f", feed_mm);
            else addf(g, "G91 G1 X0 F300");  // G1 needs a feed
        }
        else if (s.motion == 0) addf(g, "G91 G0 X0");
        addf(g, "%s", s.absolute ? "G90" : "G91");
        if (s.inch) {
            addf(g, "G20");
            if (s.feed > 0) addf(g, "F%.3f", s.feed);
        } else if (s.feed > 0) {
            addf(g, "F%.1f", s.feed);
        }
        return g;
    }

    void scan_finish() {
        ResumeScan& s = _scan.rs;
        if (!_scan.resume) {
            // Restart points before the stop line; "the line after" is where to continue.
            _r.retract = (s.lastRetract && s.lastRetract + 1 < _r.line) ? s.lastRetract + 1 : 0;
            _r.tool    = (s.lastToolLine && s.lastToolLine + 1 < _r.line) ? s.lastToolLine + 1 : 0;
            _r.st      = St::Interrupted;
            scan_stop();
            report();
            return;
        }
        if (!state_is(State::Idle)) {
            report_err("machine is not Idle");
            _r.st = St::Interrupted;
            scan_stop();
            report();
            return;
        }
        std::string g = preamble(s, _scan.dry);
        if (_scan.dry) {
            scan_stop();
            _r.st = St::Interrupted;
            _resumeMacro.set(g);
            _resumeMacro.run(nullptr);
            allChannels.print("[MSG:RecoveryInfo:dry run - moving to the start point at safe height]\r\n");
            report();
            return;
        }
        if ((s.motion == 2 || s.motion == 3)) {
            allChannels.print("[MSG:RecoveryInfo:the line continues an arc - check the first move]\r\n");
        }
        InputFile*  f    = _scan.f;
        std::string path = _r.path;
        uint32_t    line = _scan.target;
        _scan.f          = nullptr;
        scan_stop();
        // The file continues at `line`; the preamble runs first (on top of it).
        recov_job_start(f, path);
        _r.line = line;
        Job::nest(f, nullptr, nullptr);
        _resumeMacro.set(g);
        _resumeMacro.run(nullptr);
        char m[128];
        snprintf(m, sizeof(m), "[MSG:RecoveryInfo:continuing from line %u]\r\n", (unsigned)line);
        allChannels.print(m);
        report();  // recovery is over: "none" (the job runs)
    }

    // Read lines for up to ~15 ms.
    void scan_step() {
        if (!_scan.active) return;
        const uint32_t until = _scan.resume ? _scan.target - 1 : _scan.target;  // lines to read
        const uint32_t t0    = millis();
        char           buf[256];
        while (_scan.rs.line < until) {
            Error e = _scan.f->readLine(buf, sizeof(buf) - 1);
            if (e == Error::Eof) break;
            if (e != Error::Ok) {
                report_err("cannot read the job file");
                _r.st = St::Interrupted;
                scan_stop();
                report();
                return;
            }
            _scan.rs.feed_line(buf);
            if ((_scan.rs.line & 255) == 0) {
                feed_watchdog();
                if (millis() - t0 > 15) return;
            }
        }
        if (_scan.resume && _scan.rs.line < until) {
            report_err("the file has fewer lines than that");
            _r.st = St::Interrupted;
            scan_stop();
            report();
            return;
        }
        scan_finish();
    }
}

// A LittleFS write stops segment preparation for as long as the flash is
// busy (now and then a block erase, tens of ms); the step ISR keeps going on
// what is buffered. So while the machine moves, the periodic record waits
// until the segment buffer holds at least REC_MIN_BUFFERED_US of motion -
// at most REC_MAX_DEFER_MS, then it is written anyway (R3 Monitor, Dec 2026:
// the remaining stress-job pauses all came with recovery saves on).
static const uint32_t REC_MIN_BUFFERED_US = 80000;
static const uint32_t REC_MAX_DEFER_MS    = 20000;

void recov_flush() {
    _writerUp = true;
    static uint32_t pendingSince = 0;
    std::lock_guard<std::mutex> lk(_wMx);
    if (_wSeq == _wDone) {
        pendingSince = 0;
        return;
    }
    uint32_t now = millis();
    if (!pendingSince) {
        pendingSince = now | 1;
    }
    if (state_is(State::Cycle) && Stepper::buffered_us() < REC_MIN_BUFFERED_US && now - pendingSince < REC_MAX_DEFER_MS) {
        return;  // not enough motion buffered to ride out the flash write
    }
    write_file(_wBuf, _wLen);
    _wDone       = _wSeq;
    pendingSince = 0;
}

void recov_init() {
    recov_position_lost();  // power-up: the machine may have been moved while off
    load();
    if (_r.st == St::Interrupted) {
        save();  // "running" -> "interrupted"
        report();
    }
}

void recov_job_start(Channel* file, const std::string& path) {
    if (Job::active()) return;  // a file run from inside a job: the outer job is tracked
    rewind_job_start();         // a new job: its own path to rewind
    stats_job_start(path);      // job history
    _r          = Record();
    _r.st       = St::Running;
    _r.path     = path;
    _file       = file;
    _eof        = nullptr;
    _holdSaved  = false;
    save();
}

void recov_job_eof(Channel* ch) {
    _eof = ch;
}

void recov_poll() {
    if (_r.st == St::Running) {
        if (Job::active()) {
            if (Job::channel() == _file) {
                plan_block_t* b = plan_get_current_block();
                if (b && b->line_number > 0) _r.line = b->line_number;
            }
            // $Recovery/Save=OFF: no flash writes while the job runs (A/B test of
            // step-stream pauses). The start and the end are still recorded.
            const bool saves = MotionStats::recoverySaves();
            bool       hold  = state_is(State::Hold);
            if (hold && !_holdSaved) {
                _holdSaved = true;
                if (saves) save();
            } else if (!hold) {
                _holdSaved = false;
            }
            if (saves && _r.line != _savedLine && millis() - _lastSaveMs > MotionStats::recoveryIntervalMs()) save_later();
        } else if (_eof == _file) {
            // Reached the end of the file: finished, nothing to recover.
            stats_job_end("done", _r.line);
            _r    = Record();
            _file = nullptr;
            save();
        } else {
            _r.st     = St::Interrupted;
            _r.reason = state_is(State::Alarm) ? std::string("alarm ") + std::to_string((int)lastAlarm) : "stopped";
            stats_job_end(_r.reason.c_str(), _r.line);
            _file     = nullptr;
            save();
            report();
        }
        return;
    }
    if (_r.st == St::Scanning || _r.st == St::Resuming) scan_step();
    if (_r.st == St::Interrupted && strcmp(ready_name(), _readySent) != 0) report_ready();
}

bool recov_command(const char* line) {
    if (strncasecmp(line, "$Job/", 5) != 0) return false;
    const char* cmd = line + 5;
    if (strcasecmp(cmd, "Recovery") == 0) {
        report();
        return true;
    }
    if (strcasecmp(cmd, "Zeroed") == 0) {
        if (homing_axes()) {
            report_err("this machine homes - press Home");
        } else if (!state_is(State::Idle)) {
            report_err("the machine must be Idle");
        } else {
            _posLost = false;
            log_info("Recovery: the operator confirmed the zero");
        }
        report_ready();
        return true;
    }
    if (strcasecmp(cmd, "Discard") == 0) {
        scan_stop();
        _r = Record();
        save();
        report();
        return true;
    }
    if (strcasecmp(cmd, "Points") == 0) {
        if (_r.st != St::Interrupted) { report(); return true; }
        if (scan_start(false, _r.line, false)) {
            _r.st = St::Scanning;
            report();
        }
        return true;
    }
    // Run a file from a line: an "interrupted" record at that line, so the
    // WebUI / pendant recovery screens offer the restart choices (last retract,
    // start of the tool, the line), Dry run and Resume - same safe sequence.
    if (strncasecmp(cmd, "RunFrom=", 8) == 0) {
        if (Job::active() || _r.st == St::Scanning || _r.st == St::Resuming) {
            report_err("a job is running");
            return true;
        }
        char*    end;
        uint32_t ln = strtoul(cmd + 8, &end, 10);
        if (ln < 1 || *end != ':' || !end[1]) {
            report_err("use $Job/RunFrom=<line>:<file>");
            return true;
        }
        std::string path = end + 1;
        if (path[0] != '/') path = "/" + path;
        if (strncasecmp(path.c_str(), "/sd/", 4) != 0) path = "/sd" + path;
        scan_stop();
        _r        = Record();
        _r.st     = St::Interrupted;
        _r.path   = path;
        _r.line   = ln;
        _r.reason = "run from line " + std::to_string(ln);
        save();
        report();
        return true;
    }
    if (strncasecmp(cmd, "Resume=", 7) == 0) {
        if (_r.st != St::Interrupted) { report_err("no interrupted job"); return true; }
        if (!state_is(State::Idle)) {
            report_err(state_is(State::Alarm) ? "machine is in alarm - press Unlock (or Home)" : "machine must be Idle");
            report_ready();
            return true;
        }
        if (Machine::Homing::unhomed_axes() || (!position_ok() && homing_axes())) {
            report_err("home the machine first - press Home");
            report_ready();
            return true;
        }
        if (!position_ok()) {
            report_err("position lost: set X/Y/Z zero again, then confirm");
            report_ready();
            return true;
        }
        char*    end;
        uint32_t ln  = strtoul(cmd + 7, &end, 10);
        bool     dry = *end == ':' && strncasecmp(end + 1, "dry", 3) == 0;
        if (ln < 1) { report_err("bad line number"); return true; }
        if (scan_start(true, ln, dry)) {
            _r.st = St::Resuming;
            report();
        }
        return true;
    }
    return false;
}

void recov_position_lost() {
    _needHome = ALL_HOMING;
    _posLost  = true;
}

void recov_axes_homed(uint32_t axes) {
    uint32_t need = (_needHome.load() == ALL_HOMING ? homing_axes() : _needHome.load()) & ~axes;
    _needHome     = need;
    // all the axes that home are homed again (homing since the loss, or since power-up)
    if (homing_axes() && !need && !(Machine::Homing::unhomed_axes() & homing_axes())) _posLost = false;
}

bool recov_pending() {
    return _r.st != St::None;  // interrupted, being worked on, or a job running
}
