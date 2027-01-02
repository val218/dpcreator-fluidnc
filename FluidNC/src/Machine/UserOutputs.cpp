// Copyright (c) 2021 -  Stefan de Bruijn
// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "UserOutputs.h"
#include <cstdlib>  // strtoul
#include "Config.h"  // log_*
#include "Modbus/ModbusBus.h"

namespace Machine {
    UserOutputs::UserOutputs() {
        for (int i = 0; i < MaxUserAnalogPin; ++i) {
            _analogFrequency[i] = 5000;
        }
    }
    UserOutputs::~UserOutputs() {}

    void UserOutputs::init() {
        check_keep_on();
        for (int i = 0; i < MaxUserDigitalPin; ++i) {
            Pin& pin = _digitalOutput[i];
            if (pin.defined()) {
                pin.setAttr(Pin::Attr::Output);
                pin.off();
                log_info("User Digital Output: " << i << " on Pin:" << pin.name());
            }
        }

        for (int i = 0; i < MaxUserAnalogPin; ++i) {
            Pin&    pin = _analogOutput[i];
            if (pin.defined()) {
                pin.setAttr(Pin::Attr::PWM, _analogFrequency[i]);
                pin.setDuty(0);
                log_info("User Analog Output: " << i << " on Pin:" << pin.name() << " Freq:" << _analogFrequency[i] << "Hz");
            }
        }
    }

    // A number nobody has, or a typing mistake: the owner would believe that the
    // vacuum is safe.
    void UserOutputs::check_keep_on() {
        for (const char* p = _keepOn.c_str(); *p;) {
            if (*p == ' ' || *p == ',') {
                ++p;
                continue;
            }
            char*         e;
            unsigned long n = *p >= '0' && *p <= '9' ? strtoul(p, &e, 10) : MaxUserDigitalPin;
            if (n >= MaxUserDigitalPin || (*e && *e != ' ' && *e != ',')) {
                log_config_error("user_outputs/keep_on: \"" << _keepOn << "\" - numbers of digital outputs, 0 to " << int(MaxUserDigitalPin) - 1
                                                            << ", separated by spaces");
                return;
            }
            uint32_t sent, skipped;
            if (_digitalOutput[n].undefined()) {
                log_config_error("user_outputs/keep_on: " << int(n) << " has no digital" << int(n) << "_pin");
            } else if (_digitalOutput[n].sendCounts(sent, skipped)) {
                log_warn("user_outputs/keep_on: " << int(n) << " is on an IO16: the E-stop takes its 24 V, it does NOT stay on then");
            }
            p = e;
        }
    }

    bool UserOutputs::keepsOn(size_t io_num) const {
        const char* p = _keepOn.c_str();
        while (*p) {
            if (*p < '0' || *p > '9') {
                ++p;
                continue;
            }
            char*         e;
            unsigned long v = strtoul(p, &e, 10);
            if (v == io_num) {
                return true;
            }
            p = e;
        }
        return false;
    }

    int UserOutputs::keptOn() const {
        for (size_t n = 0; n < MaxUserDigitalPin; n++) {
            if (((_digitalState >> n) & 1) && keepsOn(n)) {
                return int(n);
            }
        }
        return -1;
    }

    void UserOutputs::all_off(bool expander_lost) {
        for (size_t io_num = 0; io_num < MaxUserDigitalPin; io_num++) {
            uint32_t sent, skipped;
            // One that an IO16 did not take (its E-stop loop was open) is forgotten
            // here: it must not go on by itself later (T-r3-041 d).
            if (keepsOn(io_num) && !_digitalOutput[io_num].heldBack() && !(expander_lost && _digitalOutput[io_num].sendCounts(sent, skipped))) {
                continue;
            }
            setDigital(io_num, false);
        }
        for (size_t io_num = 0; io_num < MaxUserAnalogPin; io_num++) {
            setAnalogPercent(io_num, 0);
            if (_analogOutput[io_num].undefined()) {
                Modbus::Bus::analog_out(int(io_num), 0);  // a Modbus module's analog output (aoutN: index)
            }
        }
        _allOffs++;  // the follow rules look again: a light must come back (T-r3-043 b)
    }

    bool UserOutputs::setDigital(size_t io_num, bool isOn) {
        Pin& pin = _digitalOutput[io_num];
        if (pin.undefined()) {
            return !isOn;  // It is okay to turn off an undefined pin, for safety
        }
        pin.synchronousWrite(isOn);
        if (isOn) {
            _digitalState |= 1u << io_num;
        } else {
            _digitalState &= ~(1u << io_num);
        }
        return true;
    }

    bool UserOutputs::setAnalogPercent(size_t io_num, float percent) {
        Pin& pin = _analogOutput[io_num];

        // look for errors, but ignore if turning off to prevent mass turn off from generating errors
        if (pin.undefined()) {
            return percent == 0.0;
        }

        // The 0.5 rounds to the nearest duty unit
        uint32_t duty = uint32_t(((percent * pin.maxDuty()) / 100.0f) + 0.5);
        if (_current_value[io_num] == duty) {
            return true;
        }

        _current_value[io_num] = duty;

        pin.setDuty(duty);

        return true;
    }

    void UserOutputs::group(Configuration::HandlerBase& handler) {
        // General-purpose spare output pins for M62-M65/$ commands and macros, independent
        // of any axis/spindle/coolant feature. Exactly 4 analog + 16 digital slots -- a fixed
        // array size (MaxUserAnalogPin/MaxUserDigitalPin), not extensible via config.

        // @config analog0_pin
        // @default NO_PIN
        // @pin_attributes pwm
        // Analog (PWM) output slot 0.
        handler.item("analog0_pin", _analogOutput[0]);

        // @config analog1_pin
        // @default NO_PIN
        // @pin_attributes pwm
        // Analog (PWM) output slot 1.
        handler.item("analog1_pin", _analogOutput[1]);

        // @config analog2_pin
        // @default NO_PIN
        // @pin_attributes pwm
        // Analog (PWM) output slot 2.
        handler.item("analog2_pin", _analogOutput[2]);

        // @config analog3_pin
        // @default NO_PIN
        // @pin_attributes pwm
        // Analog (PWM) output slot 3.
        handler.item("analog3_pin", _analogOutput[3]);

        // @config analog0_hz
        // @default 5000
        // PWM frequency for analog output slot 0.
        handler.item("analog0_hz", _analogFrequency[0], 1, 20000000);

        // @config analog1_hz
        // @default 5000
        // PWM frequency for analog output slot 1.
        handler.item("analog1_hz", _analogFrequency[1], 1, 20000000);

        // @config analog2_hz
        // @default 5000
        // PWM frequency for analog output slot 2.
        handler.item("analog2_hz", _analogFrequency[2], 1, 20000000);

        // @config analog3_hz
        // @default 5000
        // PWM frequency for analog output slot 3.
        handler.item("analog3_hz", _analogFrequency[3], 1, 20000000);

        // @config keep_on
        // @default ""
        // @default_note empty
        // @tuning per-machine
        // dpCREATOR: numbers of digital outputs that hold the work, separated by
        // spaces, e.g. keep_on: 1 for a vacuum table on digital1_pin. Such an output
        // keeps its state at an alarm, the E-stop and a reset, so that the part does
        // not come loose under a cutter that still turns. It goes off by M65,
        // $Output/Set=<n>,0 or a rule of automation.json, and when the R3 loses its
        // power. Not for an output on an IO16: the E-stop takes away its 24 V.
        handler.item("keep_on", _keepOn, 0, 64);

        // @config digital0_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 0.
        handler.item("digital0_pin", _digitalOutput[0]);

        // @config digital1_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 1.
        handler.item("digital1_pin", _digitalOutput[1]);

        // @config digital2_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 2.
        handler.item("digital2_pin", _digitalOutput[2]);

        // @config digital3_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 3.
        handler.item("digital3_pin", _digitalOutput[3]);

        // @config digital4_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 4.
        handler.item("digital4_pin", _digitalOutput[4]);

        // @config digital5_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 5.
        handler.item("digital5_pin", _digitalOutput[5]);

        // @config digital6_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 6.
        handler.item("digital6_pin", _digitalOutput[6]);

        // @config digital7_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 7.
        handler.item("digital7_pin", _digitalOutput[7]);

        // @config digital8_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 8.
        handler.item("digital8_pin", _digitalOutput[8]);

        // @config digital9_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 9.
        handler.item("digital9_pin", _digitalOutput[9]);

        // @config digital10_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 10.
        handler.item("digital10_pin", _digitalOutput[10]);

        // @config digital11_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 11.
        handler.item("digital11_pin", _digitalOutput[11]);

        // @config digital12_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 12.
        handler.item("digital12_pin", _digitalOutput[12]);

        // @config digital13_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 13.
        handler.item("digital13_pin", _digitalOutput[13]);

        // @config digital14_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 14.
        handler.item("digital14_pin", _digitalOutput[14]);

        // @config digital15_pin
        // @default NO_PIN
        // @pin_attributes output
        // Digital output slot 15.
        handler.item("digital15_pin", _digitalOutput[15]);
    }
}
