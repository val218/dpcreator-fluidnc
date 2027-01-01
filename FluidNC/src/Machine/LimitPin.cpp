// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Machine/EventPin.h"
#include "Machine/Axes.h"
#include "Machine/MachineConfig.h"  // config

#include "Limit.h"
#include "Planner.h"  // plan_get_current_block()
#include "Protocol.h"  // protocol_send_event_from_ISR()
#include "MotionControl.h"  // probing

extern const ArgEvent probeEvent;  // Probe.cpp

namespace Machine {
    int8_t LimitPin::_came[MAX_N_AXIS]   = {};
    float  LimitPin::_cameAt[MAX_N_AXIS] = {};

    LimitPin::LimitPin(axis_t axis, motor_t motor, int8_t direction, bool& pHardLimits) :
        EventPin(&limitEvent, ExecAlarm::HardLimit, "Limit"), _axis(axis), _motorNum(motor), _pHardLimits(pHardLimits) {
        const char* sDir;
        // Select one or two bitmask variables to receive the switch data
        switch (direction) {
            case 1:
                _posLimits = &Axes::posLimitMask;
                _negLimits = nullptr;
                sDir       = "Pos";
                break;
            case -1:
                _posLimits = nullptr;
                _negLimits = &Axes::negLimitMask;
                sDir       = "Neg";
                break;
            case 0:
                _posLimits = &Axes::posLimitMask;
                _negLimits = &Axes::negLimitMask;
                sDir       = "All";
                break;
            default:  // invalid
                _negLimits   = nullptr;
                _posLimits   = nullptr;
                _pHardLimits = false;
                sDir         = nullptr;
                break;
        }

        // Set a bitmap with bits to represent the axis and which motors are affected
        // The bitmap looks like CBAZYX..cbazyx where motor0 motors are in the lower bits
        _bitmask = 1 << Axes::motor_bit(axis, motor);
        _legend  = Axes::motorMaskToNames(_bitmask);
        _legend += " ";
        _legend += sDir;
        _legend += " Limit";
    }

    void LimitPin::init() {
        if (defined() && slow()) {
            log_config_error(legend() << ": limit and homing switches can't be Modbus extender pins (too slow for homing)");
            return;
        }
        _pLimited = Stepping::limit_var(_axis, _motorNum);
        EventPin::init();
    }

    void LimitPin::trigger(bool active) {
        // A probe move on the shared probe / limit input: the touch is the
        // probe's, on either edge (G38.4/5 wait for the release), and must not
        // stop the motor as a limit would
        bool asProbe = _alsoProbe && probing;
        if (active && !asProbe) {
            if (Homing::approach()) {
                // Prevent spamming with rapid-fire events if motion
                // stops right at the switch activation threshold
                disarm();
            }
            if (Homing::approach() || (!state_is(State::Homing) && _pHardLimits)) {
                if (_pLimited != nullptr) {
                    *_pLimited = active;
                }
                if (_pExtraLimited != nullptr) {
                    *_pExtraLimited = active;
                }
            }
        }
        if (active && !asProbe && !get()) {  // a new touch: the move that made it
            // The contact bounces on the way out, or the axis comes back after a
            // few mm: still the same end of the axis (T-r3-041 c). Homing sets
            // the position anew and starts afresh.
            plan_block_t* b   = plan_get_current_block();
            const float   at  = get_mpos()[_axis];
            const bool    old = !state_is(State::Homing) && _came[_axis] && fabsf(at - _cameAt[_axis]) < 5.0f;
            if (!old) _cameAt[_axis] = at;
            if (!old) _came[_axis]    = state_is(State::Homing) || !b || !b->steps[_axis] ? 0 : bitnum_is_true(b->direction_bits, _axis) ? -1 : 1;
        }
        if (active) {
            if (_posLimits != nullptr) {
                set_bits(*_posLimits, _bitmask);
            }
            if (_negLimits != nullptr) {
                set_bits(*_negLimits, _bitmask);
            }
        } else {
            if (_pLimited != nullptr) {
                *_pLimited = active;
            }
            if (_pExtraLimited != nullptr) {
                *_pExtraLimited = active;
            }
            if (_posLimits != nullptr) {
                clear_bits(*_posLimits, _bitmask);
            }
            if (_negLimits != nullptr) {
                clear_bits(*_negLimits, _bitmask);
            }
        }
        if (asProbe) {
            InputPin::trigger(active);  // the pin's state, for get()
            protocol_send_event(&probeEvent, this);
            return;
        }
        EventPin::trigger(active);
    }

    // Make this switch act like an axis level switch. Both motors will report the same
    // This should be called from a higher level object, that has the logic to figure out
    // if this belongs to a dual motor, single switch axis
    void LimitPin::makeDualMask() {
        _bitmask = Axes::axes_to_motors(Axes::motors_to_axes(_bitmask));
    }

    void LimitPin::setExtraMotorLimit(axis_t axis, motor_t motorNum) {
        _pExtraLimited = Stepping::limit_var(axis, motorNum);
    }
}
