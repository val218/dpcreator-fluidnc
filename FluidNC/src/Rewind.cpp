// Rewind.cpp - see Rewind.h
#include "Rewind.h"
#include "RewindPath.h"
#include "ZAdjust.h"
#include "JobStops.h"
#include "WdTrace.h"

#include "Planner.h"
#include "Protocol.h"
#include "System.h"
#include "Stepper.h"
#include "State.h"
#include "Serial.h"
#include "GCode.h"
#include "Job.h"
#include "Machine/MachineConfig.h"
#include "Spindles/Spindle.h"

#include <Arduino.h>  // millis
#include <esp_heap_caps.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <algorithm>

namespace {
    RwRing   _ring;
    bool     _recReset = true;  // next job block clears the record

    RwPath   _path;
    bool     _active     = false;  // protocol task
    bool     _continuing = false;
    bool     _cancelling = false;
    float    _sCur = 0.0f, _zCur = 0.0f;
    steps_t  _holdSteps[MAX_N_AXIS];
    float    _hold[4] = {};
    int32_t  _lastLine = 0;
    uint32_t _lastRepMs = 0;

    // Requests from the command handler (polling task)
    volatile bool  _startReq = false, _contReq = false, _cancelReq = false;
    volatile float _sTarget = 0.0f, _zTarget = 0.0f;
    volatile float _len     = 0.0f;  // path length, for clamping requests
    volatile bool  _activePub = false;
    bool           _holdReq   = false;  // protocol task: Hold or the door while it moved

    plan_line_data_t _pd;

    constexpr float REWIND_MAX_FEED = 1500.0f;  // mm/min while going back / forward by hand
    constexpr float RAPID_FEED      = 1000.0f;  // rapids are retraced at this feed
    constexpr float Z_FEED          = 200.0f;   // Z height changes
    // While turning the wheel the moves are planned like a job's (one after the
    // other, without stopping at each one). The wheel's target may run ahead
    // of the tool by this much time of travel at the path's feed (at least
    // MIN_LEAD): enough to stay in motion between the pendant's messages
    // (150 ms), and the tool stops this soon after the wheel stops when it is
    // turned faster than the machine can follow.
    constexpr float LEAD_S   = 0.25f;
    constexpr float MIN_LEAD = 1.0f;
    volatile float  _sToolPub = 0.0f;      // where the tool is along the path (for the wheel and reports)
    volatile float  _leadPub  = MIN_LEAD;  // how far the target may be from it
    bool            _streaming = false;    // rewind moves in the planner: not recorded
    // How fast the wheel is turned (mm/min, from the last /Move requests). By
    // hand the tool goes at this pace (never above the path's feed), a little
    // behind the wheel (WHEEL_GAP_S of its travel), so it keeps moving between
    // the requests instead of racing to each new target and waiting there.
    volatile float  _wheelFeed = REWIND_MAX_FEED;
    constexpr float WHEEL_GAP_S = 0.2f;

    const char* state_name() {
        if (!_active) return "off";
        if (_continuing) return "continuing";
        if (_cancelling) return "returning";
        return "active";
    }

    void report(bool force = true) {
        if (!force && millis() - _lastRepMs < 150) return;
        _lastRepMs = millis();
        char m[112];
        float sTool = _sToolPub;
        snprintf(m, sizeof(m), "[MSG:Rewind:%s:%.3f:%+.3f:%d:%.3f]\r\n", state_name(), _active ? sTool : 0.0f,
                 _active ? _zCur : 0.0f, (int)(_active ? _path.lineAt(sTool) : 0), _active ? _path.length() : 0.0f);
        allChannels.print(m);
    }
    void report_err(const char* t) {
        char m[112];
        snprintf(m, sizeof(m), "[MSG:RewindErr:%s]\r\n", t);
        allChannels.print(m);
    }

    void motor_now(float* pos) {
        steps_t s[MAX_N_AXIS];
        get_steps(s);
        steps_to_motor_pos(pos, s);
    }

    // A single "system motion" (as for safety-door parking): the held job and
    // its planner stay untouched. Blocks until the move is done.
    void move_to(const float p[4], float feed) {
        if (protocol_stopped()) return;
        float target[MAX_N_AXIS];
        motor_now(target);
        auto n = std::min<int>(Axes::_numberAxis, 4);
        for (int i = 0; i < n; ++i) target[i] = p[i];

        plan_block_t* b = plan_get_current_block();  // the held job's block: keep its spindle / coolant
        memset(&_pd, 0, sizeof(_pd));
        _pd.feed_rate              = std::max(10.0f, feed);
        _pd.motion.systemMotion    = 1;
        _pd.motion.noFeedOverride  = 1;
        _pd.spindle                = b ? b->spindle : gc_state.modal.spindle;
        _pd.spindle_speed          = b ? b->spindle_speed : gc_state.spindle_speed;
        _pd.coolant                = b ? b->coolant : gc_state.modal.coolant;
        _pd.line_number            = 0;

        if (plan_buffer_line(target, &_pd)) {
            sys.step_control.executeSysMotion = true;
            sys.step_control.endMotion        = false;  // run it although a feed hold is active
            Stepper::parking_setup_buffer();
            Stepper::prep_buffer();
            Stepper::wake_up();
            do {
                protocol_exec_rt_system();
                if (protocol_stopped()) return;
            } while (sys.step_control.executeSysMotion);
            Stepper::parking_restore_buffer();
        } else {
            sys.step_control.executeSysMotion = false;  // zero length
            protocol_exec_rt_system();
        }
    }

    // By hand: the wheel's pace, a little faster or slower to keep the tool
    // WHEEL_GAP_S behind the wheel's target
    float hand_feed(float target) {
        float vw  = std::max(0.5f, _wheelFeed / 60.0f);  // mm/s
        float gap = std::fabs(target - _sToolPub);
        float g   = std::max(0.5f, vw * WHEEL_GAP_S);
        float k   = std::max(0.6f, std::min(1.6f, 1.0f + (gap - g) / (vw * 0.3f)));
        return std::max(30.0f, vw * k * 60.0f);
    }

    float path_feed(float a, float b, float hand) {
        float feed = _path.feedAt((a + b) * 0.5f);
        if (feed <= 0.0f) feed = RAPID_FEED;
        if (!_continuing) feed = std::min(feed, REWIND_MAX_FEED);  // by hand: never faster than this
        if (!_continuing && !_cancelling) feed = std::min(feed, hand);
        return feed;
    }

    float lead_at(float s) {
        float feed = _path.feedAt(s);
        if (feed <= 0.0f) feed = RAPID_FEED;
        feed = std::min(feed, REWIND_MAX_FEED);
        return std::max(MIN_LEAD, feed / 60.0f * LEAD_S);
    }

    void set_tool(float s) {
        _sToolPub = s;
        _leadPub  = lead_at(s);
    }

    // The point of the path nearest to the motors, between a and b
    float nearest_s(float a, float b) {
        float now[MAX_N_AXIS];
        motor_now(now);
        if (a > b) std::swap(a, b);
        auto  dist = [&](float s) {
            float p[4];
            _path.at(s, p);
            float d = 0.0f;
            p[2] += _zCur;
            for (int i = 0; i < 3 && i < (int)Axes::_numberAxis; ++i) d += (p[i] - now[i]) * (p[i] - now[i]);
            return d;
        };
        int   n     = std::max(1, std::min(400, (int)((b - a) / 0.02f)));
        float best  = a, bestD = dist(a);
        for (int i = 1; i <= n; ++i) {
            float s = a + (b - a) * i / n;
            float d = dist(s);
            if (d < bestD) { bestD = d; best = s; }
        }
        return best;
    }

    // Along the path toward _sTarget with the moves planned in a row (like a
    // job's: no stop at each move, corners at the junction speed), on a planner
    // buffer of its own so the held job's blocks stay as they are. Takes new
    // wheel targets while moving; returns once the tool has stopped (target
    // reached, or Z / Continue / Cancel asked for).
    void stream() {
        plan_block_t* jb = plan_get_current_block();  // the held job's block: keep its spindle / coolant
        memset(&_pd, 0, sizeof(_pd));
        _pd.motion.noFeedOverride = 1;
        _pd.spindle               = jb ? jb->spindle : gc_state.modal.spindle;
        _pd.spindle_speed         = jb ? jb->spindle_speed : gc_state.spindle_speed;
        _pd.coolant               = jb ? jb->coolant : gc_state.modal.coolant;

        float target[MAX_N_AXIS];
        motor_now(target);  // axes past A stay where they are

        _streaming = true;
        Stepper::rewind_save();
        plan_rewind_begin();
        sys.step_control.endMotion = false;  // run although the feed hold is on

        float sStart = _sCur, sQ = _sCur;
        int   dir    = 0;
        bool  broken = false;
        int32_t line = _path.lineAt(_sCur);
        for (;;) {
            bool  more = state_is(State::Hold) && Job::active() && !_cancelReq && !_contReq && !_holdReq &&
                        std::fabs(_zTarget - _zCur) <= 1e-4f;
            float st   = std::max(0.0f, std::min((float)_sTarget, _path.length()));
            if (more) {
                float hand = hand_feed(st);
                while (std::fabs(st - sQ) > 1e-5f && !plan_check_full_buffer()) {
                    float next = _path.nextStop(sQ, st);  // the next corner, or the target
                    float p[4];
                    _path.at(next, p);
                    p[2] += _zCur;
                    auto n = std::min<int>(Axes::_numberAxis, 4);
                    for (int i = 0; i < n; ++i) target[i] = p[i];
                    _pd.feed_rate = std::max(10.0f, path_feed(sQ, next, hand));
                    plan_buffer_line(target, &_pd);  // false: less than a step, nothing to run
                    dir = next > sQ ? 1 : -1;
                    sQ  = next;
                }
            }
            if (plan_get_current_block() && !Stepper::running()) {
                if (sys.step_control.endMotion) {  // rewind_hold() stopped it
                    broken = true;
                    break;
                }
                Stepper::prep_buffer();
                Stepper::wake_up();
            }
            wd_mark(WD_PROTO, "rewind: moving");
            protocol_exec_rt_system();  // fills the segment buffer (Hold)
            if (protocol_stopped()) break;

            float s = sQ - dir * plan_queued_mm();
            set_tool(std::max(0.0f, std::min(s, _path.length())));
            // At most every 150 ms while moving: a line change used to force
            // a report, and on 1 mm moves that was a message every few ms on
            // every channel while the rewind's segment buffer is shallow.
            int32_t ln = _path.lineAt(_sToolPub);
            report(false);
            line = ln;

            bool waiting = more && std::fabs(st - sQ) > 1e-5f;
            if (!plan_get_current_block() && !Stepper::running() && !waiting) {
                protocol_exec_rt_system();  // its cycle stop, while still on the rewind planner
                break;
            }
        }
        if (broken) {
            Stepper::go_idle();
        }
        _streaming = false;
        if (sys.abort()) return;  // rewind_reset() put the planner back; the reset clears the rest
        if (protocol_stopped()) {  // an alarm: the rest of these moves must not run
            rewind_reset();
            return;
        }
        const float left = plan_queued_mm();  // not done yet
        Stepper::rewind_restore();
        plan_rewind_end();
        sys.step_control.endMotion = true;  // nothing of the job is prepared while it is held
        if (broken) {
            // Back onto the path where the tool stopped
            sys.step_control.executeHold = false;
            // (only near where the planner says: the path may come by here twice)
            const float s = sQ - dir * left, lo = std::min(sStart, sQ), hi = std::max(sStart, sQ);
            sQ = nearest_s(std::max(lo, std::min(hi, s - 0.5f)), std::max(lo, std::min(hi, s + 0.5f)));
            float p[4];
            _path.at(sQ, p);
            p[2] += _zCur;
            move_to(p, Z_FEED);
        }
        _sCur = sQ;
        if (_holdReq) {  // stays here, rewound: Start goes on
            _holdReq    = false;
            _continuing = _cancelling = false;
            _sTarget    = _sCur;
        }
        set_tool(_sCur);
        report();
        _lastLine = _path.lineAt(_sCur);
    }

    void stop(bool resume) {
        _active = _activePub = false;
        _continuing = _cancelling = false;
        _len = 0.0f;
        zadj_freeze(false);
        report();
        if (resume) protocol_send_event(&cycleStartEvent);  // not taken by rewind any more: resumes the job
    }

    void start() {
        if (_active) { report(); return; }
        if (Lift::up()) { report_err("the tool is lifted - Start lowers it and cuts on"); return; }
        if (!Job::active()) { report_err("no job running"); return; }
        if (!state_is(State::Hold) || !sys.suspend().bit.holdComplete) { report_err("wait until the machine stopped (Hold)"); return; }
        if (spindle->isRateAdjusted()) { report_err("not in laser mode"); return; }
        if (_ring.count() == 0) { report_err("nothing recorded for this job"); return; }

        get_steps(_holdSteps);
        float now[MAX_N_AXIS];
        steps_to_motor_pos(now, _holdSteps);
        for (int i = 0; i < 4; ++i) _hold[i] = i < (int)Axes::_numberAxis ? now[i] : 0.0f;

        // The recorded ends have no live Z adjust in them; the tool has.
        _path.build(_ring, plan_blocks_queued(), _hold, zadj_shown(), _ring.capacity() + 1);
        if (_path.length() < 0.01f) { report_err("nothing to rewind here"); return; }

        zadj_freeze(true);  // no added steps while the tool is moved here
        _sCur = 0.0f; _zCur = 0.0f;
        _sTarget = 0.0f; _zTarget = 0.0f;
        _len = _path.length();
        set_tool(0.0f);
        _continuing = _cancelling = false;
        _active = _activePub = true;
        _lastLine = 0;
        report();
    }

    void finish() {
        steps_t now[MAX_N_AXIS];
        get_steps(now);
        auto n = Axes::_numberAxis;
        for (axis_t a = X_AXIS; a < n; ++a) {
            if (a == Z_AXIS) continue;
            if (std::labs((long)(now[a] - _holdSteps[a])) > 1) {
                report_err("not back at the hold point - not resuming");
                _continuing = _cancelling = false;
                report();
                return;
            }
        }
        int32_t dz = n > Z_AXIS ? (int32_t)(now[Z_AXIS] - _holdSteps[Z_AXIS]) : 0;
        if (_continuing) {
            zadj_add_steps(dz);  // the new height stays for the rest of the job
            stop(true);
        } else {
            stop(false);  // Cancel: at the hold point, job still in Hold
        }
    }
}

// ── Boot / recording (protocol task) ─────────────────────────────────────────
void rewind_init() {
    int      cap = 8192;  // ~ 256 KB in PSRAM: many metres of short moves
    RwEntry* buf = (RwEntry*)heap_caps_malloc(sizeof(RwEntry) * cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        cap = 256;  // no PSRAM (ESP32 WROOM-32): a short history, 8 KB of internal RAM
        buf = (RwEntry*)malloc(sizeof(RwEntry) * cap);
    }
    if (buf) _ring.init(buf, cap);
}

void rewind_job_start() {
    _ring.clear();
    _recReset = false;
}

void rewind_record(const float* target, const plan_line_data_t* pl) {
    if (pl->motion.systemMotion || pl->is_jog || _streaming) return;
    if (!Job::active()) {  // MDI moves are not part of a job's path
        _recReset = true;
        return;
    }
    if (_recReset) {
        _ring.clear();
        _recReset = false;
    }
    RwEntry e;
    auto    n = std::min<int>(Axes::_numberAxis, 4);
    for (int i = 0; i < 4; ++i) e.p[i] = i < n ? target[i] : 0.0f;
    e.feed    = (pl->motion.rapidMotion || pl->motion.inverseTime) ? 0.0f : pl->feed_rate;
    e.speed   = (float)pl->spindle_speed;
    e.line    = pl->line_number;
    e.spindle = (uint8_t)pl->spindle;
    _ring.push(e);
}

// ── Motion (protocol task, Hold suspend loop) ────────────────────────────────
void rewind_suspend_poll() {
    if (_startReq) {
        _startReq = false;
        start();
    }
    if (!_active) return;
    if (!Job::active() || !state_is(State::Hold)) {  // job gone (reset, alarm)
        stop(false);
        return;
    }
    if (_cancelReq) {
        _cancelReq  = false;
        _cancelling = true;
        _continuing = false;
        _zTarget    = 0.0f;
        _sTarget    = 0.0f;
        report();
    }
    if (_contReq) {
        _contReq    = false;
        _continuing = true;
        _sTarget    = 0.0f;
        report();
    }

    float zt = _zTarget;
    float st = std::max(0.0f, std::min((float)_sTarget, _path.length()));
    // Height first, where the tool is
    if (std::fabs(zt - _zCur) > 1e-4f) {
        float p[4];
        _path.at(_sCur, p);
        p[2] += zt;
        move_to(p, Z_FEED);
        _zCur = zt;
        report(false);
        return;
    }
    if (std::fabs(st - _sCur) > 1e-5f) {
        stream();
        return;
    }
    if ((_continuing || _cancelling) && _sCur <= 1e-5f && std::fabs(_zCur - zt) <= 1e-4f) {
        finish();
    }
}

void rewind_hold() {
    if (!_active) return;
    _contReq = _cancelReq = false;
    if (_streaming) {
        _holdReq = true;
        if (Stepper::running() && !sys.step_control.executeHold) {
            sys.step_control = {};
            Stepper::update_plan_block_parameters();
            sys.step_control.executeHold = true;
        }
    } else {
        _continuing = _cancelling = false;
        _sTarget = _sCur;
        _zTarget = _zCur;
    }
}

bool rewind_cycle_start() {
    if (!_active) return false;
    _contReq = true;  // cycle start while rewound = Continue (re-cut, then resume)
    return true;
}

void rewind_reset() {
    plan_rewind_end();  // a reset while the rewind's moves ran
    Stepper::rewind_forget();
    _streaming = false;
    if (_active) {
        _active = _activePub = false;
        _continuing = _cancelling = false;
        zadj_freeze(false);
    }
    _startReq = _contReq = _cancelReq = _holdReq = false;
}

bool rewind_active() { return _activePub; }
bool rewind_moving() { return _streaming; }

// ── Commands (any task) ──────────────────────────────────────────────────────
// The wheel's pace from the /Move requests of the last ~0.5 s (polling task)
static void wheel_rate(float mm) {
    static uint32_t t[4] = {};  // newest first
    static float    d[4] = {};
    static int      n    = 0;
    uint32_t        now  = millis();
    if (n > 0 && now - t[0] > 500) n = 0;  // the wheel was still: starting again
    for (int i = 3; i > 0; --i) { t[i] = t[i - 1]; d[i] = d[i - 1]; }
    t[0] = now;
    d[0] = mm;
    n    = std::min(n + 1, 4);
    int      k   = n;
    float    sum = 0.0f;  // the requests after the oldest one, over the time since it
    for (int i = 0; i < k - 1; ++i) sum += d[i];
    uint32_t t0  = t[k - 1];
    float feed;
    if (k < 2 || now - t0 < 20) {
        feed = mm / 0.15f * 60.0f;  // the first request: as if one came every 150 ms (the pendant)
    } else {
        feed = sum / ((now - t0) / 1000.0f) * 60.0f;
    }
    _wheelFeed = std::max(30.0f, std::min(feed, REWIND_MAX_FEED));
}

bool rewind_command(const char* line, Channel& channel) {
    if (strncasecmp(line, "$Rewind", 7) != 0) return false;
    const char* c = line + 7;
    if (*c == '\0') {
        char m[112];
        snprintf(m, sizeof(m), "[MSG:Rewind:%s:%.3f:%+.3f:0:%.3f]\r\n", _activePub ? "active" : "off", (float)_sTarget,
                 (float)_zTarget, (float)_len);
        channel.print(m);
        return true;
    }
    if (strcasecmp(c, "/Start") == 0) {
        if (!Job::active() || !state_is(State::Hold)) {
            report_err("only in Hold while a job runs");
            return true;
        }
        _startReq = true;  // taken by the Hold loop
        return true;
    }
    if (!_activePub) {
        report_err("rewind is not active - Hold, then Rewind");
        return true;
    }
    if (strncasecmp(c, "/Move=", 6) == 0) {
        float mm = strtof(c + 6, nullptr);
        if (!std::isfinite(mm) || std::fabs(mm) > 50.0f) {
            report_err("bad distance");
            return true;
        }
        // - = back along the path (larger "back" distance), at most the lead
        // ahead of where the tool is
        wheel_rate(std::fabs(mm));
        float cur  = _sToolPub;
        float lead = _leadPub;
        float s    = _sTarget - mm;
        s          = std::max(cur - lead, std::min(s, cur + lead));
        _sTarget  = std::max(0.0f, std::min(s, (float)_len));
        return true;
    }
    if (strncasecmp(c, "/Z=", 3) == 0) {
        float mm = strtof(c + 3, nullptr);
        float z  = _zTarget + mm;
        float lim = zadj_limit() - std::fabs(zadj_requested());
        if (!std::isfinite(z) || std::fabs(mm) > 0.5f) {
            report_err("at most 0.5 mm per step");
            return true;
        }
        if (std::fabs(z) > lim + 1e-4f) {
            report_err("Z adjust limit reached");
            z = z > 0 ? lim : -lim;
        }
        _zTarget = std::round(z * 1000.0f) / 1000.0f;
        return true;
    }
    if (strcasecmp(c, "/Continue") == 0) {
        protocol_send_event(&cycleStartEvent);  // the same checks as Start: drive, IO16, spindle stopped by hand
        return true;
    }
    if (strcasecmp(c, "/Cancel") == 0) {
        _cancelReq = true;
        return true;
    }
    report_err("use $Rewind/Start, /Move=-0.5, /Z=+0.05, /Continue, /Cancel");
    return true;
}
