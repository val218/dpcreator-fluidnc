// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
#include "SoftStop.h"
#include "JobStops.h"
#include "Protocol.h"
#include "System.h"
#include "Logging.h"
#include "Job.h"
#include <Arduino.h>  // millis()
#include <atomic>

namespace {
std::atomic<bool>     _pending { false };
std::atomic<uint32_t> _t0 { 0 };
constexpr uint32_t    LIMIT_MS = 20000;
std::atomic<bool>     _lifted { false };
}  // namespace

void soft_stop_request(const char* who) {
    // Idle for a moment inside a job (between moves that do not blend, a dwell,
    // a spindle or laser change): the next move may start before a reset is
    // taken, and that ended in alarm 3 with the position lost. Hold here too.
    if (state_is(State::Cycle) || (state_is(State::Idle) && Job::active())) {
        if (!_pending) {
            _t0      = millis();
            _lifted  = false;
            _pending = true;
            log_info("Stop (" << who << "): slowing down to a halt, then reset - the position is kept");
        }
        protocol_send_event(&feedHoldEvent);
        return;
    }
    if (state_is(State::Hold)) {
        if (!_pending) {
            _t0      = millis();
            _lifted  = false;
            _pending = true;
            log_info("Stop (" << who << "): held - reset when it stands still, the position is kept");
        }
        return;  // soft_stop_poll() resets at Hold:0
    }
    if (state_is(State::Jog)) {
        protocol_send_event(&motionCancelEvent);
        return;
    }
    // Idle, Alarm, Homing (fails as with Ctrl-X), anything else: as Ctrl-X.
    _pending = false;
    protocol_send_event(&rtResetEvent);
}

void soft_stop_poll() {
    if (!_pending) return;
    if (state_is(State::Hold) && sys.suspend().bit.holdComplete) {
        if (!_lifted) {  // Z out of the material first, the spindle still turning
            _lifted = true;
            Lift::request(Lift::Why::Stop);
        }
        if (Lift::busy()) return;
        _pending = false;
        log_info("Stop: the machine stands still - reset, no alarm");
        protocol_send_event(&rtResetEvent);
        return;
    }
    if (state_is(State::Idle)) {
        if (millis() - _t0 < 1000) return;  // the hold is still in the queue
        _pending = false;
        if (Job::active()) protocol_send_event(&rtResetEvent);
        return;
    }
    if (!state_is(State::Hold) && !state_is(State::Cycle)) {
        _pending = false;  // something else took over (an alarm, the E-stop, a reset)
        return;
    }
    if (millis() - _t0 > LIMIT_MS) {
        _pending = false;
        log_warn("Stop: not standing still after 20 s - reset now (the position may be lost)");
        protocol_send_event(&rtResetEvent);
    }
}

bool soft_stop_pending() { return _pending; }
