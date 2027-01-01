// Copyright (c) 2021 -  Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "Config.h"
#include "PinAttributes.h"
#include "PinOptionsParser.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

class InputPin;

namespace Pins {

    // Implementation details of pins.
    class PinDetail {
    public:
        std::string _name;
        pinnum_t    _index    = INVALID_PINNUM;
        bool        _inverted = false;

        PinDetail(pinnum_t index) : _index(index) {}
        PinDetail(const PinDetail& o)            = delete;
        PinDetail(PinDetail&& o)                 = delete;
        PinDetail& operator=(const PinDetail& o) = delete;
        PinDetail& operator=(PinDetail&& o)      = delete;

        virtual PinCapabilities capabilities() const = 0;

        // I/O:
        virtual void          write(bool high) = 0;
        virtual void          synchronousWrite(bool high);
        virtual void          setDuty(uint32_t duty) {};
        virtual uint32_t      maxDuty() { return 0; }
        virtual bool          read()                                               = 0;
        virtual void          setAttr(PinAttributes value, uint32_t frequency = 0) = 0;
        virtual PinAttributes getAttr() const                                      = 0;

        virtual int8_t driveStrength() { return -1; }

        // dpCREATOR: an IO expander output's changes sent, and writes skipped
        // because the output already had that state ($Expander/State OUTSENT=)
        virtual bool heldBack() const { return false; }  // wanted on, but an expander does not take it now
        virtual bool sendCounts(uint32_t& sent, uint32_t& skipped) const { return false; }

        virtual bool canStep() { return false; }

        // Too slow for step, direction and limit/homing switches (a Modbus extender pin).
        virtual bool slow() const { return false; }

        virtual void registerEvent(InputPin* obj);
        virtual void disarm();
        virtual void rearm();

        const char* name() { return _name.c_str(); }

        inline pinnum_t number() const { return _index; }

        virtual ~PinDetail() {}
    };
}
