// Copyright (c) 2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Jog.h"

#include "Machine/MachineConfig.h"
#include "MotionControl.h"  // mc_linear
#include "Stepper.h"        // st_prep_buffer, st_wake_up
#include "Limit.h"          // constrainToSoftLimits()

#include "DpcPosition.h"
#include <algorithm>
#include <atomic>
#include "Settings.h"     // IntSetting
#include "Channel.h"
#include "RealtimeCmd.h"  // execute_realtime_command
#include "Logging.h"
#include "System.h"       // state_is
#include <cstring>  // strncasecmp
#include <strings.h>

AxisMask jog_blind_axes() {
    const AxisMask lost = DpcPosition::lost_axes();
    AxisMask       r    = 0;
    for (axis_t axis = X_AXIS; lost && axis < Axes::_numberAxis; axis++) {
        auto a = Axes::_axis[axis];
        if (bitnum_is_true(lost, axis) && a->_softLimits && a->_homing) {
            set_bitnum(r, axis);
        }
    }
    return r;
}

// Sets up valid jog motion received from g-code parser, checks for soft-limits, and executes the jog.
// cancelledInflight will be set to true if was not added to parser due to a cancelJog.
Error jog_execute(plan_line_data_t* pl_data, parser_block_t* gc_block, bool* cancelledInflight) {
    config->_kinematics->constrain_jog(gc_block->values.xyz, pl_data, gc_state.position);

    // Initialize planner data struct for jogging motions.
    // NOTE: Spindle and coolant are allowed to fully function with overrides during a jog.
    pl_data->feed_rate             = gc_block->values.f;
    pl_data->motion.noFeedOverride = 1;
    pl_data->is_jog                = true;
    pl_data->line_number           = gc_block->values.n;

    // Standing on a hard limit switch (after a reset): only away from it. A
    // switch for both ends (limit_all_pin) does not say which one it is: the
    // move that hit it does. Not known after a power-on: then both ways.
    for (axis_t axis = X_AXIS; axis < Axes::_numberAxis; axis++) {
        const float     d    = gc_block->values.xyz[axis] - gc_state.position[axis];
        const MotorMask m    = Axes::axes_to_motors(1u << axis);
        const bool      pos  = Axes::posLimitMask & m, neg = Axes::negLimitMask & m;
        bool            hard = false;
        for (auto motor : Axes::_axis[axis]->_motors) {
            hard = hard || (motor && motor->_hardLimits);
        }
        const int       came = pos && neg ? Machine::LimitPin::cameFrom(axis) : pos ? 1 : neg ? -1 : 0;
        if (hard && came * d > 0) {
            log_error("Jog refused: " << Axes::axisName(axis) << " stands on its limit switch, jog the other way");
            return Error::TravelExceeded;
        }
    }

    // No limit stops it where the position is not known: slowly
    for (axis_t axis = X_AXIS; axis < Axes::_numberAxis; axis++) {
        if (gc_block->values.xyz[axis] != gc_state.position[axis] && bitnum_is_true(jog_blind_axes(), axis)) {
            pl_data->feed_rate = std::min(pl_data->feed_rate, BLIND_JOG_SPEED);
        }
    }

    if (!mc_linear(gc_block->values.xyz, pl_data, gc_state.position)) {
        return Error::JogCancelled;
    }

    // The motion will be initiated by the cycle start mechanism
    return Error::Ok;
}

// ── dpCREATOR: jog lines after a jog cancel (Jog.h) ─────────────────────────
namespace {
    std::atomic<uint32_t> _cancels { 0 };      // jog cancels so far
    std::atomic<Channel*> _dropCh { nullptr };  // the channel that cancelled
    std::atomic<int32_t>  _dropLines { 0 };    // its lines received before the cancel, not seen yet

    bool is_jog(const char* line) {
        while (*line == ' ' || *line == '\t') {
            ++line;
        }
        return strncasecmp(line, "$J=", 3) == 0;
    }
}

// The sender of this jog signals that it is there (jog keep-alive, below)
static std::atomic<uint32_t> _askTick { 0 };    // its last "?" during this jog, 0 = none
static std::atomic<bool>     _armed { false };  // two of them in time: going quiet means something

static void jog_disarm() {
    _armed   = false;
    _askTick = 0;
}

void jog_cancel_received(Channel& channel) {
    jog_disarm();  // the held jog is over; a step right after it has no signal
    _dropLines = int32_t(channel.lines_received());
    _dropCh    = &channel;
    _cancels++;
}

bool jog_drop_received(Channel& channel, const char* line) {
    if (_dropCh.load() != &channel || _dropLines.load() <= 0) {
        return false;
    }
    _dropLines--;
    return is_jog(line);
}

uint32_t jog_cancel_number() { return _cancels.load(); }

bool jog_drop_queued(uint32_t number, const char* line) { return number != _cancels.load() && is_jog(line); }

// ── dpCREATOR: jog keep-alive (Jog.h) ───────────────────────────────────────
namespace {
    IntSetting*           _keepAlive = nullptr;
    std::atomic<Channel*> _jogCh { nullptr };
    std::atomic<uint32_t> _jogTick { 0 };    // the jog started, or its sender was last heard
    std::atomic<uint32_t> _startTick { 0 };  // the jog line was planned
    constexpr int32_t     KEEPALIVE_MS = 500;
    constexpr int32_t     SIGNAL_MS    = 250;  // clients signal every 150 ms; ordinary status polls are slower
}

void jog_make_settings() {
    _keepAlive = new IntSetting("Jog keep-alive ms (0 = off): stop a held jog when its sender goes quiet", EXTENDED, WG, NULL,
                                "Jog/KeepAlive", KEEPALIVE_MS, 0, 10000);
}

void jog_started(Channel& channel) {
    channel.take_rx_seen();
    // The pendant's wheel sends one short jog after the other: the signal goes
    // on through them. After a pause, or from another sender, it starts anew.
    if (_jogCh.load() != &channel) {
        jog_disarm();
    }
    uint32_t now = uint32_t(xTaskGetTickCount());
    _jogTick     = now;
    _startTick   = now;
    _jogCh       = &channel;
}

void jog_status_request(Channel& channel) {
    if (_jogCh.load() != &channel || !_keepAlive) {
        return;
    }
    uint32_t now  = uint32_t(xTaskGetTickCount()) | 1;  // 0 = none yet
    uint32_t last = _askTick.exchange(now);
    if (last && int32_t(now - last) <= int32_t(pdMS_TO_TICKS(SIGNAL_MS))) {
        _armed = true;
    }
}

void jog_keepalive_poll() {
    if (!_keepAlive || _keepAlive->get() <= 0) {
        return;
    }
    Channel* ch = _jogCh.load();
    if (!ch) {
        return;
    }
    uint32_t now = uint32_t(xTaskGetTickCount());
    if (!state_is(State::Jog)) {
        // The jog line is planned before the state turns to Jog: not over
        // until it has had time to start.
        if (int32_t(now - _startTick.load()) > int32_t(pdMS_TO_TICKS(500))) {
            _jogCh = nullptr;  // the jog is over
        }
        return;
    }
    if (ch->take_rx_seen()) {
        _jogTick = now;  // heard from it
        return;
    }
    if (_armed.load() && int32_t(now - _jogTick.load()) > int32_t(pdMS_TO_TICKS(_keepAlive->get()))) {
        _jogCh = nullptr;
        log_warn("Jog stopped: nothing from " << ch->name() << " for " << _keepAlive->get() << " ms ($Jog/KeepAlive)");
        execute_realtime_command(Cmd::JogCancel, *ch);
    }
}
