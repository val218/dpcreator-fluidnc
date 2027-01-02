// Recovery.cpp - see Recovery.h
#include "TimeStamp.h"
#include "Recovery.h"
#include "ResumeScan.h"
#include "JobSetup.h"
#include "ToolLen.h"
#include "ToolMemory.h"
#include "JobCheck.h"  // spindle_for_tool()
#include "Spindles/Spindle.h"
#include "ToolLib.h"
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
#include "DpcPosition.h"
#include "Settings.h"  // coords[] (safe lift)
#include "GCode.h"     // gc_state
#include "Machine/Axes.h"
#include "Driver/watchdog.h"

#include <Arduino.h>  // millis
#include "MotionStats.h"  // $Recovery/Save
#include "Stepper.h"      // buffered_us(): defer the periodic write
#include "Protocol.h"     // protocol_restart_count(): a stop while the last moves run
#include "RecStore.h"     // the record in a partition of its own
#include "Driver/recflash.h"
#include <mutex>
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <vector>

namespace {
    enum class St { None, Running, Interrupted, Scanning, Resuming };

    struct Record {
        St          st     = St::None;
        std::string path;           // /sd/...
        uint32_t    line   = 0;     // last line seen executing
        std::string reason;         // why it stopped
        uint32_t    retract = 0;    // suggested restart lines
        uint32_t    tool    = 0;
        // The job started on a machine with homing whose axes were not all
        // homed since boot: its work offsets are relative to wherever the
        // machine was at power-up. After a power cut, homing puts the machine
        // coordinates somewhere else, so the operator sets the work zero again
        // ($Job/Zeroed) before a resume - homing alone is not enough.
        bool        unhomed = false;
        int         wait = -1;  // stopped at `line` for this tool, to be put in by hand (M6)
        JobSetup    setup;  // what was set before the first line; the tool in the spindle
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
        bool       confirm = false;  // resume: the tool the job waited for is in
        uint32_t   target  = 0;      // resume: line to continue from; points: stop line
        InputFile* f       = nullptr;
        ResumeScan rs;
    };
    Scan  _scan;
    Macro _resumeMacro { "resume" };

    uint32_t _startRestarts = 0;           // protocol_restart_count() at the job's start
    bool     _cutOff        = false;       // the record says "running": the power went
    int      _endTool       = -1;          // the job is ending: it waits for this tool ...
    uint32_t _endLine       = 0;           // ... and goes on here
    std::atomic<uint32_t> _losses { 0 };   // recov_position_lost() calls
    uint32_t _startLosses   = 0;           // ... at the job's start
    std::atomic<bool> _waitTrust { false };  // nothing moved the machine since the job stopped (for a tool, or by a soft stop)
    bool     _waitSent      = false;       // the screens show a ToolWait
    bool     _toolDirty     = false;       // the tool or its length changed: not saved yet

    // The tool in use. Never told by M6 / M61: the active spindle's own number.
    int gc_tool() { return gc_state.current_tool >= 0 ? int(gc_state.current_tool) : spindle ? int(spindle->_tool) : 0; }

    // What is set up now, for a job that starts now
    JobSetup setup_now() {
        JobSetup j;
        j.valid    = true;
        j.tool     = gc_tool();
        j.wcs      = int(gc_state.modal.coord_select) - int(CoordIndex::G54);
        j.inch     = gc_state.modal.units == Units::Inches;
        j.relative = gc_state.modal.distance == Distance::Incremental;
        j.plane    = gc_state.modal.plane_select == Plane::XY ? 17 : gc_state.modal.plane_select == Plane::ZX ? 18 : 19;
        j.feed     = j.inch ? gc_state.feed_rate / 25.4f : gc_state.feed_rate;
        j.speed    = gc_state.spindle_speed;
        j.spindle  = gc_state.modal.spindle == SpindleState::Cw ? 3 : gc_state.modal.spindle == SpindleState::Ccw ? 4 : 5;
        j.mist     = gc_state.modal.coolant.Mist;
        j.flood    = gc_state.modal.coolant.Flood;
        j.now_tool = j.tool;
        for (int i = 0; i < 3; i++) j.tlo[i] = i < int(Axes::_numberAxis) ? gc_state.tool_length_offset[i] : 0.0f;
        return j;
    }

    const char* REC_FILE = "recovery.txt";  // on the local filesystem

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
    bool     need_zero();  // the interrupted job ran unhomed (Record::unhomed): $Job/Zeroed first

    // Stopped for a tool by hand, or by a soft stop that ended without an
    // alarm: position and zeros are those the job ran with, homed or not, as
    // long as nothing was lost since. (An Abort on a machine without homing
    // said "position lost, set the zero again" although it was kept.)
    bool wait_trusted() { return _waitTrust.load(); }

    const char* ready_name() {
        if (state_is(State::Alarm) || state_is(State::ConfigAlarm) || state_is(State::Critical)) return "alarm";
        if (!wait_trusted()) {
            if (Machine::Homing::unhomed_axes()) return "unhomed";
            if (!position_ok()) return homing_axes() ? "unhomed" : "rezero";
            if (need_zero()) return "rezero";
        }
        if (DpcPosition::lost_axes()) return "rezero";  // an axis without homing lost its position (DpcPosition.h)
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

    void tool_wait_msg(int tool, uint32_t line) {
        _waitSent = tool >= 0;
        if (tool < 0) {
            allChannels.print("[MSG:ToolWait:none]\r\n");
            return;
        }
        auto*       sp   = JobCheck::spindle_for_tool(uint32_t(tool));
        std::string desc = toollib_name(uint32_t(tool));
        std::replace(desc.begin(), desc.end(), ']', ')');
        std::string m = "[MSG:ToolWait:" + std::to_string(tool) + ":" + std::to_string(line) + ":" + (sp ? sp->name() : "") + ":" + desc + "]\r\n";
        allChannels.print(m.c_str());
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
        if (_r.wait >= 0 && s != St::None) {
            tool_wait_msg(_r.wait, _r.line);
            ToolLen::wait_report(false);
        } else if (_waitSent) {
            tool_wait_msg(-1, 0);
        }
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

    // The record's home: the "jobrec" flash partition (RecStore.h) when the
    // partition table has one - a save then only programs erased flash, well
    // under 1 ms, and erasing waits until the machine stands still. Without it
    // (8 MB layout, or a board updated over the network only, whose table is
    // unchanged) the record stays in recovery.txt on the local file system.
    RecStore _store;
    bool     _useStore   = false;
    uint32_t _saveMaxUs  = 0;  // longest save into the partition (erase included, if one was needed)
    uint32_t _saveLastUs = 0;
    uint32_t _forcedErases = 0;  // erases a save had to wait for (no erased room left)

    void write_file(const char* buf, int n) {
        uint32_t t0 = MotionStats::nowMs();
        try {
            FileStream f(REC_FILE, "w", LocalFS);
            f.write((const uint8_t*)buf, n);
        } catch (...) {}
        MotionStats::noteRecoveryWrite(t0, MotionStats::nowMs() - t0);  // after close: the commit is in it
    }

    // Into the partition; erases first only when no erased room is left
    // (normally the idle eraser in recov_flush() keeps room ready). A partition
    // that cannot take the record any more: back to the file, so nothing is lost.
    void write_record(const char* buf, int n) {
        if (!_useStore) {
            write_file(buf, n);
            return;
        }
        uint32_t t0 = MotionStats::nowMs();
        uint32_t u0 = micros();
        if (!_store.fits(uint32_t(n))) {
            _forcedErases++;
            _store.erase_one();
        }
        bool ok     = _store.append(buf, uint32_t(n));
        _saveLastUs = micros() - u0;
        _saveMaxUs  = std::max(_saveMaxUs, _saveLastUs);
        MotionStats::noteRecoveryWrite(t0, MotionStats::nowMs() - t0);
        if (!ok) {
            log_error("Recovery: the recovery partition does not take the record; using the file system");
            _useStore = false;
            write_file(buf, n);
        }
    }

    int format(char* buf, size_t cap) {
        St  s = (_r.st == St::Scanning || _r.st == St::Resuming) ? St::Interrupted : _r.st;
        // A sixth field (Dec 2026) after the path; firmware before it reads
        // five fields and ignores the rest.
        int n = snprintf(buf, cap, "REC1\n%s\n%u\n%s\n%s\nhomed=%d\n", st_name(s), (unsigned)_r.line, _r.reason.c_str(),
                         _r.path.c_str(), _r.unhomed ? 0 : 1);
        n = std::max(0, std::min(n, (int)cap - 1));
        // A seventh: "setup=..." (JobSetup.h). All of it, or none.
        char t[160];
        int  m = _r.setup.format(t, sizeof(t));
        if (m > 0 && m < int(sizeof(t)) && n + m < int(cap)) {
            memcpy(buf + n, t, size_t(m) + 1);
            n += m;
        }
        if (_r.wait >= 0) {  // "wait=<tool>"
            m = snprintf(t, sizeof(t), "wait=%d\n", _r.wait);
            if (n + m < int(cap)) {
                memcpy(buf + n, t, size_t(m) + 1);
                n += m;
            }
        }
        return n;
    }

    // The file the record keeps, for the file guards on other tasks.
    std::mutex  _protMx;
    std::string _protPath;  // "/sd/..." lower case, empty = none
    void publish_protected() {
        std::string p;
        if (_r.st != St::None && !_r.path.empty()) {
            p = _r.path;
            if (p.compare(0, 4, "/sd/") != 0) p = "/sd" + std::string(p[0] == '/' ? "" : "/") + p;
            for (auto& c : p) c = (char)tolower((unsigned char)c);
        }
        std::lock_guard<std::mutex> lk(_protMx);
        _protPath = p;
    }

    // A state change: written now (waits for a periodic write under way).
    void save() {
        publish_protected();
        _savedLine  = _r.line;
        _lastSaveMs = millis();
        char buf[400];
        int  n = format(buf, sizeof(buf));
        std::lock_guard<std::mutex> lk(_wMx);
        _wDone = _wSeq;  // a periodic record not written yet: this one is newer
        write_record(buf, n);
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

    // A record as saved: "REC1\n<state>\n<line>\n<reason>\n<path>\n". The
    // fields are split at every newline, empty ones included: a job that is
    // running has no reason yet, and before Dec 2026 strtok_r() skipped that
    // empty field, so the record of a job cut off by a power loss was not
    // recognised and nothing was offered for recovery.
    bool parse(char* buf) {
        char* f[5] = {};
        char* p    = buf;
        for (int i = 0; i < 5; i++) {
            char* nl = strchr(p, '\n');
            if (!nl) {
                return false;
            }
            *nl  = '\0';
            f[i] = p;
            p    = nl + 1;
        }
        const char *tag = f[0], *st = f[1], *line = f[2], *why = f[3], *path = f[4];
        if (strcmp(tag, "REC1") || !*path) {
            return false;
        }
        if (!strcmp(st, "running")) {
            // The controller restarted while the job ran: power loss or a crash.
            _r.st     = St::Interrupted;
            _r.reason = "power off / restart";
            _cutOff   = true;
        } else if (!strcmp(st, "interrupted")) {
            _r.st     = St::Interrupted;
            _r.reason = why;
        } else {
            return false;
        }
        _r.line    = strtoul(line, nullptr, 10);
        _r.path    = path;
        _r.unhomed = strncmp(p, "homed=0", 7) == 0;  // optional sixth field (records before Dec 2026 have none)
        _r.setup.parse(p);
        if (const char* w = strstr(p, "wait="); w && _r.st == St::Interrupted && !_cutOff) {
            _r.wait = atoi(w + 5);
            _r.tool = _r.line;  // the only place to go on
        }
        return true;
    }

    bool read_file(std::string& out) {
        try {
            FileStream f(REC_FILE, "r", LocalFS);
            char       buf[400] = {};
            int        n        = f.read(buf, sizeof(buf) - 1);
            if (n <= 0) {
                return false;
            }
            out.assign(buf, n);
            return true;
        } catch (...) {}
        return false;
    }

    void remove_file() {
        std::error_code ec;
        FluidPath       fp { REC_FILE, LocalFS, ec };
        if (!ec) {
            stdfs::remove(fp, ec);
        }
    }

    void load() {
        std::string rec;
        if (_useStore) {
            // recovery.txt next to the partition: written by firmware without
            // partition support, so newer than anything in the partition (this
            // firmware removes it once moved). Move it into the partition.
            if (read_file(rec)) {
                // At boot the machine stands still: erasing now is harmless
                // (a freshly flashed partition holds old file system blocks).
                if (!_store.fits(uint32_t(rec.size()))) {
                    _store.erase_one();
                }
                if (_store.append(rec.data(), uint32_t(rec.size()))) {
                    remove_file();
                    log_info("Recovery: record moved from recovery.txt into the recovery partition");
                }
            } else {
                _store.latest(rec);
            }
        } else {
            read_file(rec);
        }
        if (rec.empty()) {
            return;
        }
        std::vector<char> buf(rec.begin(), rec.end());
        buf.push_back('\0');
        parse(buf.data());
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
        _scan.rs.start(_r.setup);  // the file continues what was set up before it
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

    // Machine Z to travel at. idx: the work area (0..8), if Z is not homed.
    float safe_z(int idx) {
        float safeZ = limitsMaxPosition(Z_AXIS) - 0.5f;
        if (!bitnum_is_true(Machine::Homing::homed_since_boot(), Z_AXIS)) {
            // Z not homed (a machine without homing; Z unhomed): the top of the
            // travel is not known - G53 near Z max is only relative to the
            // height at power-up, and could be below the tool. 10 mm above the
            // work Z zero of the file's WCS (just set again: $Job/Zeroed), never
            // down from where the tool is.
            float wco[MAX_N_AXIS] = {};
            if (coords[CoordIndex::G54 + idx]) coords[CoordIndex::G54 + idx]->get(wco);  // G59.1-3: only with more axes
            float zeroZ = wco[Z_AXIS] + gc_state.coord_offset[Z_AXIS] + gc_state.tool_length_offset[Z_AXIS];
            safeZ       = Machine::Homing::lift_mpos_z(zeroZ, safeZ);
        }
        return safeZ;
    }

    // Commands that put the machine where the file had it just before line
    // `target`, then (unless dry) start spindle / coolant and lower the tool.
    // `select`: "M61 Q<n>" when the line needs another spindle than the selected one.
    std::string preamble(const ResumeScan& s, bool dry, const std::string& select) {
        std::string g;
        const float safeZ = safe_z(JobSetup::wcs_index(s.wcs.c_str()));
        addf(g, "G21");  // positions below are in mm; the file's units are restored at the end
        addf(g, "G90");
        addf(g, "%s", s.wcs.c_str());
        addf(g, "G%d", s.plane);
        addf(g, "M5");
        addf(g, "M9");
        addf(g, "G53 G0 Z%.3f", safeZ);  // lift first - never turn on or move sideways in the part
        if (!select.empty()) addf(g, "%s", select.c_str());  // before X Y: a spindle can have its own offset
        if (s.known[0] && s.known[1]) {
            if (s.known[3] && config->_axes->_numberAxis > 3) addf(g, "G0 X%.4f Y%.4f A%.4f", s.pos[0], s.pos[1], s.pos[3]);
            else addf(g, "G0 X%.4f Y%.4f", s.pos[0], s.pos[1]);
        }
        if (dry) return g;
        if (s.tool >= 0 && s.loaded >= 0 && s.tool != s.loaded) addf(g, "T%d", s.tool);  // picked for the next M6
        // Also with S0: the file only writes S from here on, and without its
        // M3 the output stayed off to the end of the job (bench, 26 Dec 2026:
        // a laser file, M3 S0 on line 6).
        const bool  on    = s.spindle == 3 || s.spindle == 4;
        const bool  laser = spindle && spindle->isRateAdjusted();
        char        run[40];
        snprintf(run, sizeof(run), "M%d S%.0f", s.spindle, s.speed);
        if (on && !laser) {
            addf(g, "%s", run);
            if (s.speed > 0) addf(g, "G4 P2");  // spin up
        } else if (!on && s.speed > 0) {
            addf(g, "S%.0f", s.speed);  // for an M3 further on without its own S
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
        if (on && laser) addf(g, "%s", run);  // only at the start point: no beam on the way there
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
            _r.retract = _r.wait < 0 && (s.lastRetract && s.lastRetract + 1 < _r.line) ? s.lastRetract + 1 : 0;
            _r.tool    = _r.wait >= 0 ? _r.line : (s.lastToolLine && s.lastToolLine + 1 < _r.line) ? s.lastToolLine + 1 : 0;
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
        // The tool the file has in use at this line, and the one in the spindle.
        // They differ when the operator picks a line before a tool change.
        std::string select;
        const int   have    = gc_tool();
        const bool  confirm = _scan.confirm;  // it waited for this tool: Resume says that it is in
        // Its length is saved, but the Z0 of the file's work area is that of a tool without one
        if (ToolLen::use(s.loaded >= 0 ? s.loaded : have, JobSetup::wcs_index(s.wcs.c_str())) == ToolLen::Use::Zero) {
            char e[130];
            snprintf(e, sizeof(e), "the Z0 of %s was set with a tool without a saved length: set Z0 with T%d first", s.wcs.c_str(),
                     s.loaded >= 0 ? s.loaded : have);
            report_err(e);
            _r.st = St::Interrupted;
            scan_stop();
            report();
            return;
        }
        if (s.loaded >= 0) {
            Spindles::Spindle* need = JobCheck::spindle_for_tool(uint32_t(s.loaded));
            const int           in   = ToolMemory::tool_in(need);  // each spindle has its own
            if (!confirm && in == ToolMemory::EMPTY) {
                char e[120];
                snprintf(e, sizeof(e), "line %u needs T%d, but the spindle is empty - put T%d in and select it first", (unsigned)_scan.target,
                         s.loaded, s.loaded);
                report_err(e);
                _r.st = St::Interrupted;
                scan_stop();
                report();
                return;
            }
            if (!confirm && s.loaded != in && in > 0) {
                char e[150];
                snprintf(e, sizeof(e), "line %u needs T%d, but T%d is in the spindle - change to T%d first, or pick a line after the tool change",
                         (unsigned)_scan.target, s.loaded, in, s.loaded);
                report_err(e);
                _r.st = St::Interrupted;
                scan_stop();
                report();
                return;
            }
            if (s.loaded != (need ? in : have) || (need && need != spindle)) select = "M61 Q" + std::to_string(s.loaded);
            // At once: a stop before the M61 has run must not bring the old one back
            if (confirm && !_scan.dry) {
                ToolMemory::put_in(need, s.loaded);
                ToolLen::sync();
            }
        }
        std::string g = preamble(s, _scan.dry, select);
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
        const int   tool = s.loaded >= 0 ? s.loaded : have;
        auto        spin = JobCheck::spindle_for_tool(uint32_t(tool));
        if (_r.setup.valid) ToolMemory::set_work_area(_r.setup.wcs);  // not the one the job left active
        const JobSetup setup = _r.setup;  // stopped again: still what the first start had
        _scan.f              = nullptr;
        scan_stop();
        // The file continues at `line`; the preamble runs first (on top of it).
        recov_job_start(f, path);
        if (setup.valid) {
            JobSetup now = _r.setup;
            _r.setup     = setup;
            _r.setup.now_tool = now.now_tool;
            memcpy(_r.setup.tlo, now.tlo, sizeof(now.tlo));
        }
        _r.line    = line;
        _toolDirty = true;
        Job::nest(f, nullptr, nullptr);
        _resumeMacro.set(g);
        _resumeMacro.run(nullptr);
        char m[128];
        snprintf(m, sizeof(m), "[MSG:RecoveryInfo:continuing from line %u with T%d %s]\r\n", (unsigned)line, tool, spin ? spin->label() : "");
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

// The save interval ($Recovery/Interval), stretched while the partition's
// erased room runs low (a long job without a stop to erase in): x2 below half
// free, x4 below a quarter, x8 below an eighth (RecStore::interval_factor()).
static uint32_t recov_interval_ms() {
    uint32_t ms = MotionStats::recoveryIntervalMs();
    return _useStore ? ms * _store.interval_factor() : ms;
}

// Is the machine standing still, with nothing about to move? Then a sector
// erase of the recovery partition (25-300 ms with the flash cache off) cannot
// starve the step stream: nothing is being stepped. A jog or a job sent
// meanwhile just starts that much later.
static bool still_for(uint32_t ms) {
    static uint32_t since = 0;
    bool still = (state_is(State::Idle) || state_is(State::Alarm) || state_is(State::Critical) || state_is(State::ConfigAlarm) || state_is(State::Sleep)) &&
                 !Job::active() && plan_queued_blocks() == 0 && Stepper::buffered_us() == 0;
    uint32_t now = millis();
    if (!still) {
        since = 0;
        return false;
    }
    if (!since) {
        since = stamp_ms(now);
    }
    return now - since >= ms;
}

static const uint32_t ERASE_STILL_MS = 1000;  // standing still this long before erasing
static const uint32_t ERASE_GAP_MS   = 100;   // between two erases: the R3 stays responsive

void recov_flush() {
    _writerUp = true;
    static uint32_t pendingSince = 0;
    static uint32_t lastErase    = 0;
    const bool still = still_for(ERASE_STILL_MS);  // every pass, so "since when" stays current
    std::lock_guard<std::mutex> lk(_wMx);
    uint32_t now = millis();
    if (_wSeq == _wDone) {
        pendingSince = 0;
        // Nothing to save: erase used sectors of the partition ahead of time,
        // one per pass, only while the machine stands still.
        if (_useStore && still && now - lastErase >= ERASE_GAP_MS && _store.has_dirty()) {
            _store.erase_one();
            lastErase = millis();
        }
        return;
    }
    if (!pendingSince) {
        pendingSince = stamp_ms(now);
    }
    // A save into erased partition flash takes well under a millisecond: no
    // need to wait. A save that needs an erase first (no erased room left) or
    // goes to the file system waits for enough buffered motion, as before.
    bool slow = !_useStore || !_store.fits(uint32_t(_wLen));
    if (slow && state_is(State::Cycle) && Stepper::buffered_us() < REC_MIN_BUFFERED_US && now - pendingSince < REC_MAX_DEFER_MS) {
        return;  // not enough motion buffered to ride out the flash write
    }
    write_record(_wBuf, _wLen);
    _wDone       = _wSeq;
    pendingSince = 0;
}

bool recov_protects(const std::string& path) {
    std::string p = path;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    if (p.compare(0, 4, "/sd/") != 0 && p != "/sd") p = "/sd" + std::string(!p.empty() && p[0] == '/' ? "" : "/") + p;
    for (auto& c : p) c = (char)tolower((unsigned char)c);
    std::lock_guard<std::mutex> lk(_protMx);
    if (_protPath.empty()) return false;
    if (p == _protPath) return true;
    return _protPath.compare(0, p.size() + 1, p + "/") == 0;  // a folder that holds it
}

std::string recov_protected_file() {
    std::lock_guard<std::mutex> lk(_protMx);
    return _protPath;
}

void recov_init() {
    recov_position_lost();  // power-up: the machine may have been moved while off
    RecFlash* f = recflash_open();
    _useStore   = f && _store.begin(f);
    if (_useStore) {
        log_info("Recovery: record in the jobrec partition (" << _store.pages() / 4 << " KB, " << _store.free_pages() / 4
                                                                << " KB erased)");
    }
    load();
    publish_protected();
    if (_r.st == St::Interrupted) {
        if (_cutOff && _r.setup.valid) ToolMemory::from_job(_r.setup.now_tool, _r.setup.tlo);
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
    _r.unhomed  = (homing_axes() & ~Machine::Homing::homed_since_boot()) != 0;
    _r.setup    = setup_now();
    _startRestarts = protocol_restart_count();
    gc_program_begin();
    _toolDirty     = false;
    _endTool       = -1;
    _startLosses   = _losses.load();
    _waitTrust     = false;
    _file       = file;
    _eof        = nullptr;
    _holdSaved  = false;
    save();
}

// The file was read to its end, but up to a planner-full of its moves are
// still to run (seconds of motion). The job ends when they have run out;
// a reset or an alarm before that interrupts it like any other stop.
static std::atomic<uint32_t> _eofRestarts { 0 };

void recov_job_eof(Channel* ch) {
    _eofRestarts = protocol_restart_count();
    _eof         = ch;
}

// The motion of a job that has no more lines to send: still running?
static bool last_moves_running() {
    return state_is(State::Cycle) || state_is(State::Hold) || state_is(State::SafetyDoor) || plan_get_current_block() != nullptr ||
           Stepper::buffered_us() != 0;
}

// The running job's progress record: at a hold, and every interval
static void progress_save() {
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
    if (saves && _r.line != _savedLine && millis() - _lastSaveMs > recov_interval_ms()) save_later();
}

// The tool in the spindle and its length, as they change (M6, G43.1). Not
// after a reset: that cleared them before this pass sees the job as stopped.
static void track_tool() {
    if (protocol_restart_count() != _startRestarts) return;
    JobSetup n = setup_now();
    if (!_r.setup.same_now(n.now_tool, n.tlo)) {
        _r.setup.now_tool = n.now_tool;
        memcpy(_r.setup.tlo, n.tlo, sizeof(n.tlo));
        _toolDirty = true;
    }
    if (_toolDirty && MotionStats::recoverySaves()) {
        const uint32_t seq = _wSeq;
        save_later();
        if (_wSeq != seq || !_writerUp.load()) _toolDirty = false;
    }
}

bool recov_tool_wait(int tool) {
    if (_r.st != St::Running || !_file || Job::channel() != _file || _r.path.compare(0, SD.prefix.size(), SD.prefix) != 0) return false;
    _endTool = tool;
    _endLine = uint32_t(_file->lineNumber()) + 1;  // the rest of the M6 line too: the scan reads it (ResumeScan)
    _file->end();
    return true;
}

int recov_wait_tool() {
    return _r.st == St::None || _r.st == St::Running ? -1 : _r.wait;
}

bool recov_tool_pending() {
    return _endTool >= 0;
}

void recov_tool_hold(int tool) {
    tool_wait_msg(tool, 0);
}

// The job ended at an M6 for a tool the operator puts in: kept like an
// interrupted job, Z lifted, the machine free to jog and to set Z0.
static void stopped_for_tool() {
    const int      tool = _endTool;
    const uint32_t line = _endLine;
    _endTool            = -1;
    _r.st               = St::Interrupted;
    _r.wait             = tool;
    _r.line = _r.tool = line;
    _r.retract        = 0;
    const float before = safe_z(int(gc_state.modal.coord_select) - int(CoordIndex::G54));  // of the tool still in
    ToolLen::sync();  // from here on it is the length of the tool that is put in
    const bool saved = ToolLen::use(tool, -1) == ToolLen::Use::Take;
    _r.reason         = "tool change - put in T" + std::to_string(tool) + (saved ? ", Resume" : ", set Z0, Resume");
    stats_job_end("tool change", line);
    _file = nullptr;
    save();
    _waitTrust = _losses.load() == _startLosses;
    report();
    if (state_is(State::Idle)) {
        std::string g, select;
        addf(g, "G21");
        // The spindle that gets the tool, with what is in it now: Z0 is set
        // with that spindle's offset_mm, not the laser's next to it.
        auto* need = JobCheck::spindle_for_tool(uint32_t(tool));
        if (need && need != spindle) {
            const int in = ToolMemory::tool_in(need) == -1 ? int(need->_tool) : ToolMemory::tool_in(need);
            if (in == ToolMemory::EMPTY) {
                gc_select_spindle(need);
            } else if (JobCheck::spindle_for_tool(uint32_t(in)) == need) select = "M61 Q" + std::to_string(in);
        }
        addf(g, "G53 G0 Z%.3f", std::max(before, safe_z(int(gc_state.modal.coord_select) - int(CoordIndex::G54))));
        if (!select.empty()) addf(g, "%s", select.c_str());
        if (gc_state.modal.units == Units::Inches) addf(g, "G20");
        _resumeMacro.set(g);
        _resumeMacro.run(nullptr);
    }
}

static std::atomic<uint32_t> _jobsDone { 0 };
uint32_t                     recov_jobs_done() { return _jobsDone; }

void recov_poll() {
    if (_r.st == St::Running) {
        if (_endTool >= 0 && (protocol_restart_count() != _startRestarts || state_is(State::Alarm) || state_is(State::Critical))) {
            _endTool = -1;  // a reset or an alarm came first: stopped like any other job
        }
        if (Job::active()) {
            // While a rewind is active the job stays held where it was: the
            // planner then holds the rewind's own moves (their line numbers
            // went back and forth), and a save during them - a flash write,
            // the motion core's code stalls ~2-3 ms - starved the rewind's
            // shallow segment buffer (aaa58221 overnight: pauses of 0.45-6 ms
            // in 5 of 5 hold/rewind runs with recovery ON). The hold itself was
            // saved when it began; nothing changes until the job resumes.
            if (rewind_active()) {
                return;
            }
            if (Job::channel() == _file) {
                plan_block_t* b = plan_get_current_block();
                if (b && b->line_number > 0) {
                    _r.line = b->line_number;
                } else if (!b && Stepper::buffered_us() == 0) {
                    // Lines that do not blend (a laser's S on every line, dwells):
                    // each has run when we look, so the record stayed at the start.
                    // Everything up to the line now read has run.
                    _r.line = std::max(_r.line, uint32_t(_file->lineNumber()));
                }
            }
            track_tool();
            progress_save();
        } else if (_endTool >= 0) {
            stopped_for_tool();
        } else if (_eof == _file && protocol_restart_count() == _eofRestarts.load() && !state_is(State::Alarm) &&
                   !state_is(State::Critical) && last_moves_running()) {
            // Read to the end, the last moves still run: the job goes on (its
            // record, the protected file and the job log wait for them). The SD
            // writes of the job's end must not run now either: this task fills
            // the step buffer (bench, 21 Dec 2026: an underrun 142 ms into a
            // 7-line job, when its end was logged as the first move ran).
            plan_block_t* b = plan_get_current_block();
            if (b && b->line_number > 0) _r.line = b->line_number;
            progress_save();
        } else if (_eof == _file && protocol_restart_count() == _eofRestarts.load() && !state_is(State::Alarm) &&
                   !state_is(State::Critical)) {
            // Reached the end of the file and its last move ran out: finished.
            // A laser file without M5 / M30 left the beam on at full power with
            // the machine standing still (T-r3-034 g). The same for a router
            // spindle, the coolant and the file's modes: the end of a job counts
            // as M30 (T-r3-044 c). Not for macros (/.dpc/): M3 is what some do.
            if (_r.path.find("/.dpc/") == std::string::npos && state_is(State::Idle)) {
                if (gc_program_end()) {
                    log_info("The file has no M2 / M30: ended as with M30");
                }
            } else if (spindle && spindle->isRateAdjusted() && gc_state.modal.spindle != SpindleState::Disable) {
                spindle->stop();
                gc_state.modal.spindle = SpindleState::Disable;
                gc_ovr_changed();
                log_warn("The job ended without M5: laser switched off");
            }
            stats_job_end("done", _r.line);
            if (_r.path.find("/.dpc/") == std::string::npos) _jobsDone++;
            _r    = Record();
            _file = nullptr;
            save();
        } else {
            _r.st     = St::Interrupted;
            _r.reason = state_is(State::Alarm) ? std::string("alarm ") + std::to_string((int)lastAlarm) : "stopped";
            stats_job_end(_r.reason.c_str(), _r.line);
            _file      = nullptr;
            _waitTrust = _r.reason == "stopped" && state_is(State::Idle) && _losses.load() == _startLosses;
            if (!_r.line) _r.line = 1;  // stopped before its first move: from the start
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
        if (homing_axes() && !need_zero() && !DpcPosition::lost_axes()) {
            report_err("this machine homes - press Home");
        } else if (homing_axes() && (Machine::Homing::unhomed_axes() || !position_ok())) {
            report_err("home the machine first, then set X/Y/Z zero again and confirm");
        } else if (!state_is(State::Idle)) {
            report_err("the machine must be Idle");
        } else {
            _posLost   = false;
            _r.unhomed = false;  // in RAM only: after another restart, home and zero again
            DpcPosition::trust();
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
        _r.setup  = setup_now();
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
        if (!wait_trusted() && (Machine::Homing::unhomed_axes() || (!position_ok() && homing_axes()))) {
            report_err("home the machine first - press Home");
            report_ready();
            return true;
        }
        if (!ToolMemory::restored()) {
            report_err("the tool is being selected again - press Resume once more");
            return true;
        }
        if (!wait_trusted() && (!position_ok() || need_zero())) {
            report_err(need_zero() ? "the job ran before the machine was homed: set X/Y/Z zero again, then confirm"
                                   : "position lost: set X/Y/Z zero again, then confirm");
            report_ready();
            return true;
        }
        if (DpcPosition::lost_axes()) {
            std::string m = "position lost on " + DpcPosition::lost_letters() + ": set the zero again, then confirm";
            report_err(m.c_str());
            report_ready();
            return true;
        }
        char*    end;
        uint32_t ln  = strtoul(cmd + 7, &end, 10);
        bool     dry = *end == ':' && strncasecmp(end + 1, "dry", 3) == 0;
        if (ln < 1) { report_err("bad line number"); return true; }
        const bool confirm = _r.wait >= 0 && ln == _r.line;
        if (_r.wait >= 0 && !confirm && ToolMemory::tool_in(JobCheck::spindle_for_tool(uint32_t(_r.wait))) != _r.wait) {
            char e[110];
            snprintf(e, sizeof(e), "the job waits for T%d - put it in and continue from line %u", _r.wait, (unsigned)_r.line);
            report_err(e);
            return true;
        }
        if (scan_start(true, ln, dry)) {
            _scan.confirm = confirm;
            _r.st = St::Resuming;
            report();
        }
        return true;
    }
    return false;
}

namespace {
    bool need_zero() { return _r.unhomed && homing_axes() && _r.st != St::Running; }
}

namespace {
    std::atomic<bool> _clampLost { true };  // power-up: not homed in this session
}

void recov_position_lost() {
    _losses++;
    _waitTrust = false;
    _needHome  = ALL_HOMING;
    _posLost   = true;
    _clampLost = true;
}

void recov_clamp_lost() {
    _losses++;
    _waitTrust = false;  // an alarm, motors off: it may have been moved
    _needHome  = ALL_HOMING;
    _clampLost = true;
}

const char* recov_clamp_gate() {
    if (!homing_axes()) return "nohoming";
    if (_clampLost.load() || (Machine::Homing::unhomed_axes() & homing_axes())) return "unhomed";
    return "ok";
}

void recov_axes_homed(uint32_t axes) {
    if (_r.unhomed) _waitTrust = false;  // homing moved the zeros of a job that ran unhomed
    uint32_t need = (_needHome.load() == ALL_HOMING ? homing_axes() : _needHome.load()) & ~axes;
    _needHome     = need;
    // all the axes that home are homed again (homing since the loss, or since power-up)
    if (homing_axes() && !need && !(Machine::Homing::unhomed_axes() & homing_axes())) {
        _posLost   = false;
        _clampLost = false;
    }
}

bool recov_cutting() {
    Channel* jc = Job::channel();
    return _r.st == St::Running && _file && (!jc || jc == _file) && _r.path.find("/.dpc/") == std::string::npos;
}

bool recov_pending() {
    return _r.st != St::None;  // interrupted, being worked on, or a job running
}

void recov_store_info(RecStoreInfo& i) {
    i.partition    = _useStore;
    i.freeKb       = _useStore ? _store.free_pages() / 4 : 0;
    i.sizeKb       = _useStore ? _store.pages() / 4 : 0;
    i.erases       = _useStore ? _store.erases() : 0;
    i.forcedErases = _forcedErases;
    i.stretch      = _useStore ? _store.interval_factor() : 1;
    i.lastUs       = _saveLastUs;
    i.maxUs        = _saveMaxUs;
}

void recov_store_reset_stats() {
    _saveMaxUs = 0;
}
