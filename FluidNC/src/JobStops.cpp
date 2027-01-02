// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val). See JobStops.h.
#include "JobStops.h"

#include "Channel.h"
#include "GCode.h"  // gc_state
#include "Job.h"
#include "Limit.h"  // limitsMaxPosition
#include "Logging.h"
#include "Machine/Homing.h"
#include "Machine/MachineConfig.h"
#include "Planner.h"
#include "Protocol.h"
#include "Recovery.h"  // recov_cutting
#include "Rewind.h"
#include "Settings.h"
#include "Serial.h"  // allChannels
#include "Spindles/Spindle.h"
#include "State.h"
#include "Stepper.h"
#include "System.h"
#include "ZAdjust.h"

#include <Arduino.h>  // millis
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <strings.h>

extern const enum_opt_t onoffOptions;

namespace JobStops {
    namespace {
        EnumSetting*      _m0 = nullptr;
        std::atomic<bool> _m1 { false };
    }
    static IntSetting *_liftStop = nullptr, *_liftFault = nullptr, *_liftRate = nullptr, *_liftDriveRate = nullptr;

    void make_settings() {
        _m0        = new EnumSetting("M0 stops spindle and coolant, Start brings them back", EXTENDED, WG, NULL, "M0/Spindle", 1, &onoffOptions);
        _liftStop  = new IntSetting("Lift Z at a Stop, mm (0 = off)", EXTENDED, WG, NULL, "Lift/Stop", 5, 0, 100);
        _liftFault = new IntSetting("Lift Z when a fault holds the job, mm (0 = off)", EXTENDED, WG, NULL, "Lift/Fault", 5, 0, 100);
        _liftRate  = new IntSetting("Speed of the Z lift, mm/min", EXTENDED, WG, NULL, "Lift/Rate", 800, 10, 10000);
        _liftDriveRate =
            new IntSetting("Speed of the Z lift with the spindle standing, mm/min", EXTENDED, WG, NULL, "Lift/StandRate", 300, 10, 10000);
    }

    bool m0_spindle() { return !_m0 || _m0->get(); }
    bool m1() { return _m1; }

    bool command(const char* line, Channel& out) {
        if (strncasecmp(line, "$Job/M1", 7) != 0 || (line[7] && line[7] != '=')) {
            return false;
        }
        if (line[7] == '=') {
            const bool on = !strcmp(line + 8, "1") || !strcasecmp(line + 8, "ON");
            if (!on && strcmp(line + 8, "0") && strcasecmp(line + 8, "OFF")) {
                log_error_to(out, "Use $Job/M1=1 or $Job/M1=0");
                return true;
            }
            _m1 = on;
            allChannels.print(on ? "[MSG:M1:on]\r\n" : "[MSG:M1:off]\r\n");
        } else {
            out.print(_m1 ? "[MSG:M1:on]\r\n" : "[MSG:M1:off]\r\n");
        }
        return true;
    }
}

namespace Lift {
    namespace {
        enum St : uint8_t { None, Asked, Up, Down };
        std::atomic<uint8_t>  _st { None };
        std::atomic<uint32_t> _askedMs { 0 };
        std::atomic<Why>      _why { Why::Stop };
        std::atomic<bool>     _stay { false };  // Hold came while it went down
        std::atomic<bool>     _downNext { false };  // Start came while it went up
        float                 _fromZ = 0;  // motor position of the cut, where Start lowers to
        constexpr uint32_t    ASK_MS = 8000;  // the hold never came: forget it

        void motor_now(float* pos) {
            steps_t s[MAX_N_AXIS];
            get_steps(s);
            steps_to_motor_pos(pos, s);
        }

        float rate() { return float((_why.load() == Why::Drive ? JobStops::_liftDriveRate : JobStops::_liftRate)->get()); }

        // How far up Z may go; 0 = not at all
        float height() {
            const float want = float((_why.load() == Why::Stop ? JobStops::_liftStop : JobStops::_liftFault)->get());
            if (want <= 0 || Machine::Axes::_numberAxis <= Z_AXIS || !spindle || spindle->burns()) {
                return 0;
            }
            auto homing = Machine::Axes::_axis[Z_AXIS]->_homing;
            if (homing && bitnum_is_true(Machine::Axes::homingMask, Z_AXIS) && !homing->_positiveDirection) {
                return 0;  // Z homes downwards: up is not where the free space is
            }
            if (Machine::Axes::posLimitMask & Machine::Axes::axes_to_motors(1u << Z_AXIS)) {
                return 0;  // on its top switch
            }
            if (bitnum_is_false(Machine::Homing::homed_since_boot(), Z_AXIS)) {
                return want;
            }
            const float room = limitsMaxPosition(Z_AXIS) - get_mpos()[Z_AXIS] - 0.05f;
            return std::min(want, std::max(0.0f, room));
        }

        // As a parking move: the held job and its planner stay untouched.
        // False: a reset or an alarm came.
        bool move_z(float z, float feed) {
            if (protocol_stopped()) {
                return false;
            }
            float target[MAX_N_AXIS];
            motor_now(target);
            target[Z_AXIS] = z;
            plan_block_t*    b = plan_get_current_block();  // its spindle and coolant go on
            plan_line_data_t pd;
            memset(&pd, 0, sizeof(pd));
            pd.feed_rate             = feed;
            pd.motion.systemMotion   = 1;
            pd.motion.noFeedOverride = 1;
            pd.spindle               = b ? b->spindle : gc_state.modal.spindle;
            pd.spindle_speed         = b ? b->spindle_speed : gc_state.spindle_speed;
            pd.coolant               = b ? b->coolant : gc_state.modal.coolant;
            if (!plan_buffer_line(target, &pd)) {
                sys.step_control.executeSysMotion = false;  // nothing to do
                return true;
            }
            sys.step_control.executeSysMotion = true;
            sys.step_control.endMotion        = false;  // run it although a feed hold is active
            Stepper::parking_setup_buffer();
            Stepper::prep_buffer();
            Stepper::wake_up();
            do {
                protocol_exec_rt_system();
                if (protocol_stopped()) {
                    return false;
                }
            } while (sys.step_control.executeSysMotion);
            Stepper::parking_restore_buffer();
            return true;
        }
    }

    void request(Why why) {
        if (!recov_cutting() || rewind_active() || _st != None) {
            return;
        }
        _why     = why;
        _askedMs = millis();
        _st      = Asked;
    }

    bool busy() {
        if (_st == Asked && millis() - _askedMs > ASK_MS && !sys.step_control.executeSysMotion) {
            _st = None;
        }
        return _st == Asked;
    }

    bool up() { return _st == Up || _st == Down; }

    void stay() {
        _stay     = true;
        _downNext = false;
    }

    bool moving() { return _st == Asked && sys.step_control.executeSysMotion; }

    void ask_down() {
        _stay = false;
        if (_st == Up) {
            _st = Down;
        } else if (moving() && _why.load() != Why::Stop) {
            _downNext = true;
        }
    }

    void suspend_poll() {
        if (_st == Down) {
            if (!move_z(_fromZ, rate())) {
                forget();
                return;
            }
            log_info("Lift: back at the cut");
            forget();
            allChannels.print("[MSG:Lift:off]\r\n");
            if (!_stay.exchange(false)) {
                protocol_send_event(&cycleStartEvent);
            }
            return;
        }
        if (!busy()) {
            return;
        }
        const float h = recov_cutting() && !rewind_active() ? height() : 0;
        float       from[MAX_N_AXIS];
        motor_now(from);
        if (h < 0.05f) {
            _st = None;
            return;
        }
        _fromZ = from[Z_AXIS];
        zadj_freeze(true);  // no added steps until the tool is back
        if (!move_z(_fromZ + h, rate())) {
            forget();
            return;
        }
        char m[48];
        snprintf(m, sizeof(m), "[MSG:Lift:up:%.2f]\r\n", h);
        allChannels.print(m);
        log_info("Lift: Z up " << h << " mm" << (_why.load() == Why::Stop ? "" : ", Start lowers it again first"));
        _st = _downNext.exchange(false) ? Down : Up;
    }

    void forget() {
        _downNext = false;
        if (_st.exchange(None) != None) {
            zadj_freeze(false);
        }
    }

    bool now() {
        if (!recov_cutting() || rewind_active() || !state_is(State::Idle)) {
            return true;
        }
        _why          = Why::Fault;
        const float h = height();
        if (h < 0.05f) {
            return true;
        }
        float target[MAX_N_AXIS];
        motor_now(target);
        target[Z_AXIS] += h;
        plan_line_data_t pd;
        memset(&pd, 0, sizeof(pd));
        pd.feed_rate             = rate();
        pd.motion.noFeedOverride = 1;
        pd.spindle               = gc_state.modal.spindle;
        pd.spindle_speed         = gc_state.spindle_speed;
        pd.coolant               = gc_state.modal.coolant;
        if (plan_buffer_line(target, &pd) && !protocol_sync_ok()) {
            return false;
        }
        gc_sync_position();
        log_info("Lift: Z up " << h << " mm");
        return true;
    }
}
