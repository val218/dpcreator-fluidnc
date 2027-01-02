// Copyright (c) 2021 -  Stefan de Bruijn
// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include <atomic>

#include "Configuration/Configurable.h"
#include <string>
#include "GCode.h"  // MaxUserDigitalPin MaxUserAnalogPin

namespace Machine {
    class UserOutputs : public Configuration::Configurable {
        uint32_t _current_value[MaxUserAnalogPin];
        std::string _keepOn;     // digital outputs that stay on at an alarm, E-stop and reset, e.g. "1 3"
        uint32_t _digitalState = 0;  // bit n: digital output n is on (status report |UO:)

    public:
        UserOutputs();

        Pin     _analogOutput[MaxUserAnalogPin];
        int32_t _analogFrequency[MaxUserAnalogPin];
        Pin     _digitalOutput[MaxUserDigitalPin];

        void init();
        // At an E-stop and a reset. Not the keep_on outputs, unless they are on an
        // I/O expander that was lost: it has switched them off already.
        void all_off(bool expander_lost = false);
        std::atomic<uint32_t> _allOffs { 0 };  // how often
        bool keepsOn(size_t io_num) const;
        void check_keep_on();
        int  keptOn() const;  // a keep_on output that is on now, -1: none

        void group(Configuration::HandlerBase& handler) override;
        bool setDigital(size_t io_num, bool isOn);
        bool setAnalogPercent(size_t io_num, float percent);
        uint32_t digitalState() const { return _digitalState; }

        virtual ~UserOutputs();
    };
}
