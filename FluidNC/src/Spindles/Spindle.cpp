// Copyright (c) 2020 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
    A Base class for spindles and spindle like things such as lasers
*/
#include "Spindle.h"
#include "../ToolLib.h"
#include <strings.h>

#include "System.h"  //sys.spindle_speed_ovr
#include "Protocol.h"  // protocol_outputs_locked()

#include <cctype>
#include <cstdlib>

Spindles::Spindle* spindle = nullptr;

std::atomic<Spindles::Spindle*> spindle_isr { nullptr };

namespace Spindles {
    // ========================= Spindle ==================================

    bool Spindle::_no_wait = false;

    std::atomic<bool> Spindle::isr_hands_off { false };

    void Spindle::setHandsOff(bool off) {
        if (spindle_isr.load() == this) {  // another spindle's pins are not the ISR's
            isr_hands_off = off && !isRateAdjusted();
        }
    }

    void Spindle::setState(SpindleState state, uint32_t speed) {
        if (state != SpindleState::Disable && protocol_outputs_locked()) {
            log_debug(name() << ": stays off, alarm or E-stop");
            return;
        }
        if (state != SpindleState::Disable && _spinup_missing) {
            log_error(name() << ": not started, spinup_ms is missing in config.yaml");
            return;  // G-code and Prepare refuse it before; nobody else may either
        }
        // before the pins: a step in between must not write them back
        setHandsOff(state == SpindleState::Disable);
        // applyState() waits for the spindle, and handles events meanwhile. An
        // override key in that time came back in here with the parser's old M3:
        // behind M5 the spindle was on again and the parser had it off. It only
        // stores its value now (protocol_do_spindle_override), and that counts here.
        Percent ovr;
        ++_changing;
        do {
            ovr = sys.spindle_speed_ovr();
            applyState(state, speed);
        } while (state != SpindleState::Disable && ovr != sys.spindle_speed_ovr() && !isr_hands_off && !protocol_stopped() &&
                 !state_is(State::SafetyDoor) && !state_is(State::Sleep));
        --_changing;
    }

    int Spindle::_changing = 0;

    void Spindle::offNow() {
        setHandsOff(true);
        _no_wait = true;
        applyState(SpindleState::Disable, 0);
        _no_wait = false;
    }

    void Spindle::init_atc() {
        auto atcs = ATCs::ATCFactory::objects();
        _atc_name = string_util::trim(_atc_name);
        for (auto a : atcs) {
            if (_atc_name == a->name()) {
                _atc      = a;
                _atc_info = " atc:" + _atc_name;
                return;
            }
        }
        if (!_atc_name.empty()) {
            _atc_info = " atc: '" + _atc_name + "' not found";
        } else if (!_m6_macro._gcode.empty()) {
            _atc_info = " with m6_macro";
        }
    }

    void Spindle::publishToIsr(Spindle* s) {
        s->_isr_fn = s->isr_speed_fn();
        isr_hands_off = false;  // that was the other one's
        spindle_isr.store(s, std::memory_order_release);
    }

    void Spindle::switchSpindle(uint32_t new_tool, SpindleList spindles, Spindle*& spindle, bool& stop_spindle, bool& new_spindle) {
        // A spindle that lists the tool exactly (tools:) wins; otherwise the
        // spindle whose tool number is closest to and below the new tool number,
        // among the spindles without a tools: list.
        Spindle* candidate = nullptr;
        // dpCREATOR: a tool in the SD tool list belongs to the spindle it names
        if (const char* listed = toollib_spindle_for(new_tool)) {
            for (auto s : spindles) {
                if (strcasecmp(s->name(), listed) == 0) {
                    candidate = s;
                    break;
                }
            }
        }
        for (auto s : spindles) {
            if (candidate) {
                break;
            }
            if (s->ownsTool(new_tool)) {
                candidate = s;
                break;
            }
        }
        // Named by a list: that one. (Until 26 Dec 2026 the tool_num rule below
        // still ran for a tool of the SD list: T2 on the Huanyang (tool_num 0)
        // went to the PWM output (tool_num 1).)
        const bool named = candidate != nullptr;
        for (auto s : spindles) {
            if (named) {
                break;
            }
            if (s->hasToolList()) {
                continue;
            }
            if (s->_tool <= new_tool && (!candidate || candidate->_tool < s->_tool)) {
                candidate = s;
            }
        }
        if (candidate) {
            if (spindle != nullptr) {
                spindle->stop();      // stop the current spindle
                stop_spindle = true;  // used to stop the next spindle
            }
            if (candidate != spindle) {  // we are changing spindles
                gc_state.selected_tool = new_tool;
                spindle                = candidate;
                new_spindle            = true;
                log_info("Changed to spindle:" << spindle->name());
            }
            // Hand candidate to the step ISR: its own thunk first, then the one
            // pointer the ISR reads. Also when spindle already pointed at
            // candidate by another path (MachineConfig's precautionary
            // assignment), so the ISR always drives the selected spindle.
            publishToIsr(candidate);
        } else {
            if (spindle == nullptr) {
                if (spindles.size() == 0) {
                    log_error("No spindles are defined");
                    return;
                }
                spindle = spindles[0];
                publishToIsr(spindle);
            }
        }
    }

    bool Spindle::hasToolList() {
        for (char c : _tools_str) {
            if (isdigit((unsigned char)c)) {
                return true;
            }
        }
        return false;
    }

    bool Spindle::ownsTool(uint32_t tool) {
        const char* p = _tools_str.c_str();
        while (*p) {
            if (!isdigit((unsigned char)*p)) {
                ++p;
                continue;
            }
            char*         e;
            unsigned long v = strtoul(p, &e, 10);
            if (v == tool) {
                return true;
            }
            p = e;
        }
        return false;
    }

    bool Spindle::isRateAdjusted() {
        return false;  // default for basic spindle is false
    }

    void Spindle::setupSpeeds(uint32_t max_dev_speed) {
        size_t nsegments = _speeds.size() - 1;
        if (nsegments < 1) {
            return;
        }
        size_t i;

        SpindleSpeed offset;
        uint32_t     scaler;

        // For additional segments we compute a scaler that is the slope
        // of the segment and an offset that is the starting Y (typically
        // PWM value) for the segment.
        for (i = 0; i < nsegments; i++) {
            offset            = _speeds[i].percent / 100.0 * max_dev_speed;
            _speeds[i].offset = offset;

            float deltaPercent = (_speeds[i + 1].percent - _speeds[i].percent) / 100.0f;
            float deltaRPM     = _speeds[i + 1].speed - _speeds[i].speed;
            float scale        = deltaRPM == 0.0f ? 0.0f : (deltaPercent / deltaRPM);
            scale *= max_dev_speed;

            // float scale = deltaPercent * max_dev_speed;
            scaler           = uint32_t(scale * 65536);  //  computation is done in fixed point with 16 fractional bits.
            _speeds[i].scale = scaler;
        }

        // The final scaler is 0, with the offset equal to the ending offset
        offset            = SpindleSpeed(_speeds[nsegments].percent / 100.0f * float(max_dev_speed));
        _speeds[i].offset = offset;
        scaler            = 0;
        _speeds[i].scale  = scaler;
    }

    void Spindle::check_spinup() {
        const bool missing = !_delays_read || _spinup_ms == SPINUP_MISSING;
        if (missing) {
            _spinup_ms = 0;
        }
        if (measuresSpeed()) {
            return;
        }
        _spinup_missing = missing;
        if (missing) {
            log_warn(name() << ": spinup_ms is missing, M3 and M4 are refused. Write the ms your spindle needs to come up to speed, or 0 for a laser");
        } else if (!_spinup_ms) {
            log_warn(name() << ": spinup_ms is 0, a job cuts without waiting for the spindle");
        }
    }

    void Spindle::afterParse() {
        if (_speeds.size() && !maxSpeed()) {
            log_error("Speed map max speed is 0. Using default");
            _speeds.clear();
        }
    }

    void Spindle::linearSpeeds(SpindleSpeed maxSpeed, float maxPercent) {
        _speeds.clear();
        _speeds.push_back({ 0, 0.0f });
        _speeds.push_back({ maxSpeed, maxPercent });
    }

    void Spindle::shelfSpeeds(SpindleSpeed min, SpindleSpeed max) {
        float minPercent = 100.0f * min / max;
        _speeds.clear();
        _speeds.push_back({ 0, 0.0f });
        _speeds.push_back({ 0, minPercent });
        if (min) {
            _speeds.push_back({ min, minPercent });
        }
        _speeds.push_back({ max, 100.0f });
    }

    // pre_select is generally ignored except for machines that need to get a tool ready
    // set_tool is just used to tell the atc what is already installed.
    bool Spindle::tool_change(uint32_t tool_number, bool pre_select, bool set_tool, Channel* channel) {
        if (_atc != NULL) {
            log_info(_name << " spindle changed to tool:" << tool_number << " using " << _atc_name);
            return _atc->tool_change(tool_number, pre_select, set_tool, channel);
        }
        if (!_m6_macro.get().empty()) {
            if (pre_select) {
                return false;
            }
            _last_tool = tool_number;
            if (set_tool) {
                return false;
            }
            // The last line runs only when the macro came to its end: a change
            // that failed or was stopped halfway leaves the old tool.
            std::string g = _m6_macro.get();
            while (!g.empty() && (g.back() == '&' || isspace(uint8_t(g.back())))) g.pop_back();
            _m6_run.set(g + "\n#<_current_tool>=" + std::to_string(tool_number));
            return _m6_run.run(channel, true);
        }

        return false;
    }

    uint32_t Spindle::maxSpeed() {
        if (_speeds.size() == 0) {
            return 0;
        } else {
            return _speeds[_speeds.size() - 1].speed;
        }
    }

    uint32_t IRAM_ATTR Spindle::mapSpeed(SpindleState state, SpindleSpeed speed) {
        speed = speed * sys.spindle_speed_ovr() / 100;
        sys.set_spindle_speed(speed);
        if (state == SpindleState::Disable) {  // Halt or set spindle direction and speed.
            if (_zero_speed_with_disable) {
                sys.set_spindle_speed(0);
                return 0;
            }
        }
        if (_speeds.size() == 0) {
            return 0;
        }
        if (speed < _speeds[0].speed) {
            return _speeds[0].offset;
        }
        if (speed == 0) {
            return _speeds[0].offset;
        }
        size_t num_segments = _speeds.size() - 1;
        size_t i;
        for (i = 0; i < num_segments; i++) {
            if (speed < _speeds[i + 1].speed) {
                break;
            }
        }

        // if the offset is that max value of uint32, then the offset was never set. therefore, bypass the mapping process
        if (_speeds[i].offset == -1) {
            return speed;
        }

        uint32_t dev_speed = _speeds[i].offset;

        // If the requested speed is greater than the maximum map speed,
        // i will be equal to num_segements, in which case we just return
        // the maximum dev_speed.

        // Otherwise, we interpolate by applying the segment scale factor
        // to the segment offset .
        if (i < num_segments) {
            dev_speed += uint32_t((((speed - _speeds[i].speed) * uint64_t(_speeds[i].scale)) >> 16));
        }

        // log_debug("rpm " << speed << " speed " << dev_speed); // This will spew quite a bit of data on your output
        return dev_speed;
    }
    void Spindle::spindleDelay(SpindleState state, SpindleSpeed speed, SpindleState from) {
        uint32_t       up = 0, down = 0;
        const uint32_t start = fixedSpeed() || (!speed && turnsAtZero()) ? maxSpeed() : speed;
        switch (state) {
            case SpindleState::Unknown:
                // Unknown is only used for an initializer value,
                // never as a new target state.
                break;
            case SpindleState::Disable:
                switch (from) {
                    case SpindleState::Unknown:
                        down = maxSpeed();
                        break;
                    case SpindleState::Disable:
                        break;
                    case SpindleState::Cw:
                    case SpindleState::Ccw:
                        down = _current_speed;
                        break;
                }
                break;
            case SpindleState::Cw:
                switch (from) {
                    case SpindleState::Unknown:
                        down = maxSpeed();
                        // fall through
                    case SpindleState::Disable:
                        up = start;
                        break;
                    case SpindleState::Cw:
                        if (speed > _current_speed) {
                            up = speed - _current_speed;
                        } else {
                            down = _current_speed - speed;
                        }
                        break;
                    case SpindleState::Ccw:
                        down = _current_speed;
                        up   = start;
                        break;
                }
                break;
            case SpindleState::Ccw:
                switch (from) {
                    case SpindleState::Unknown:
                        down = maxSpeed();
                        // fall through
                    case SpindleState::Disable:
                        up = start;
                        break;
                    case SpindleState::Cw:
                        down = _current_speed;
                        up   = start;
                        break;
                    case SpindleState::Ccw:
                        if (speed > _current_speed) {
                            up = speed - _current_speed;
                        } else {
                            down = _current_speed - speed;
                        }
                        break;
                }
                break;
        }
        // Before the waits: an alarm or a reset during them switches the spindle
        // off, and that must stand. Written after them, the next M3 took it for
        // running and did not wait for the spin-up (T-r3-034 h).
        _current_state = state;
        _current_speed = speed;
        if (_no_wait) {
            return;
        }

        int32_t dwell = 0;
        if (down) {
            dwell = (down < maxSpeed() ? uint64_t(_spindown_ms) * down / maxSpeed() : _spindown_ms);
            log_debug("Spin down delay ms:" << dwell);
            dwell_ms((uint32_t)dwell, DwellMode::SysSuspend);
        }
        if (up) {
            dwell = (up < maxSpeed() ? uint64_t(_spinup_ms) * up / maxSpeed() : _spinup_ms);
            log_debug("Spin up delay ms:" << dwell);
            dwell_ms((uint32_t)dwell, DwellMode::SysSuspend);
        }
    }
}
