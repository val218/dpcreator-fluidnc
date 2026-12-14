// dpCREATOR: "position not trusted" per axis (DpcPosition.h)
#include "DpcPosition.h"

#include "Machine/Axes.h"
#include "Settings.h"  // UserCommand, anyState
#include "Serial.h"    // allChannels
#include "Logging.h"
#include "Channel.h"

#include <atomic>
#include <mutex>

namespace DpcPosition {
    namespace {
        std::atomic<AxisMask> _lost { AxisMask(~AxisMask(0)) };  // power-up: every axis
        std::mutex            _mx;  // _since
        std::string           _since = "restart";

        AxisMask all_axes() { return AxisMask((AxisMask(1) << Machine::Axes::_numberAxis) - 1); }

        std::string letters(AxisMask m) {
            std::string s;
            for (axis_t a = X_AXIS; a < Machine::Axes::_numberAxis; a++) {
                if (bitnum_is_true(m, a)) {
                    s += Machine::Axes::axisName(a);
                }
            }
            return s;
        }

        void announce() {
            std::string m = "[MSG:DPC:PosLost:" + letters(_lost.load()) + "]\n";
            allChannels.print(m.c_str());
        }

        void change(AxisMask now) {
            AxisMask was = _lost.exchange(now);
            if ((was & all_axes()) != (now & all_axes())) {
                announce();
            }
        }

        std::string since() {
            std::lock_guard<std::mutex> lk(_mx);
            return _since;
        }

        Error cmdPosition(const char* value, AuthenticationLevel, Channel& out) {
            if (value && *value) {
                return Error::InvalidStatement;
            }
            std::string m = "[JSON:{\"lost\":\"" + lost_letters() + "\",\"since\":\"" + (lost_axes() ? since() : std::string()) + "\"}]\n";
            out.print(m.c_str());
            return Error::Ok;
        }

        Error cmdTrust(const char* value, AuthenticationLevel, Channel& out) {
            if (value && *value) {
                return Error::InvalidStatement;
            }
            if (lost_axes()) {
                log_info_to(out, "Position trusted by the operator on " << lost_letters());
            }
            trust();
            return Error::Ok;
        }
    }

    bool lost_by_alarm() { return lost_axes() && since() != "restart"; }

    void boot() {
        {
            std::lock_guard<std::mutex> lk(_mx);
            _since = "restart";
        }
        // Every axis, whatever the config has (it may not be loaded yet here):
        // lost_axes() keeps the configured ones. No message: nobody is
        // connected yet, $DPC/Position answers.
        _lost = ~AxisMask(0);
    }

    void lost(const char* why) {
        {
            std::lock_guard<std::mutex> lk(_mx);
            _since = why;
        }
        change(~AxisMask(0));
    }

    void found(AxisMask axes) { change(_lost.load() & ~axes); }

    void trust() { change(0); }

    AxisMask lost_axes() { return _lost.load() & all_axes(); }

    std::string lost_letters() { return letters(lost_axes()); }

    bool job_allowed(Channel& out) {
        AxisMask m = lost_axes();
        if (!m) {
            return true;
        }
        log_error_to(out,
                     "Position lost on " << letters(m) << " since the zero was set (" << since()
                                         << "). Home or set the zero again, or $DPC/Position/Trust to run anyway");
        return false;
    }

    void register_commands() {
        new UserCommand("DPP", "DPC/Position", cmdPosition, anyState);
        new UserCommand("DPT", "DPC/Position/Trust", cmdTrust, anyState);
    }
}
