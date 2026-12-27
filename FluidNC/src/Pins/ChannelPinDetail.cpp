// Copyright (c) 2023 -  MitchBradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "ChannelPinDetail.h"
#include "Machine/InputPin.h"

namespace Pins {
    ChannelPinDetail::ChannelPinDetail(UartChannel* channel, pinnum_t index, const PinOptionsParser& options) :
        PinDetail(index), _channel(channel) {
        // @pin_namespace uart_channel<n>
        _channel->expectExpander();
        _name = _channel->name();
        _name += ".";
        _name += std::to_string(index);

        for (auto opt : options) {
            if (opt.is("pu")) {
                setAttr(PinAttributes::PullUp);
                _name += ":pu";
            } else if (opt.is("pd")) {
                setAttr(PinAttributes::PullDown);
                _name += ":pd";
            } else if (opt.is("low")) {
                setAttr(PinAttributes::ActiveLow);
                _name += ":low";
            } else if (opt.is("high")) {
                // Default: Active HIGH.
            } else if (opt.is("hold")) {
                // dpCREATOR IO16 1.3+: this output keeps its state when the status
                // reports stop (contracts r3-io16.md); hold=S for S seconds (1..65534)
                if (opt.value().empty()) {
                    _hold = 0;
                    _name += ":hold";
                } else {
                    int32_t v = opt.iValue();
                    if (v >= 1 && v <= 65534) {
                        _hold = v;
                        _name += ":hold=" + std::to_string(v);
                    }
                }
            }
        }
    }

    PinCapabilities ChannelPinDetail::capabilities() const {
        return PinCapabilities::Output | PinCapabilities::Input | PinCapabilities::PWM | PinCapabilities::Void;
    }

    void IRAM_ATTR ChannelPinDetail::write(bool high) {
        if (high == _value) {
            ++_skipped;
            return;
        }
        _value = high;
        ++_sent;
        //        _channel->write(high ? 0xC5 : 0xC4);
        //        _channel->write(0x80 + _index);
        _channel->writeUTF8(_index + (high ? Channel::PinHighFirst : Channel::PinLowFirst));
    }
    uint32_t ChannelPinDetail::maxDuty() {
        return 1000;
    }
    void IRAM_ATTR ChannelPinDetail::setDuty(uint32_t duty) {
        _channel->writeUTF8(0x10000 + (_index << 10) + duty);
    }

    bool ChannelPinDetail::read() {
        // An input's state arrives as pin events (Channel::pin_event ->
        // InputPin::trigger), so the InputPin has it; _value only follows
        // write().  Before, read() of an expander input was always false:
        // M66 L1-L4 never saw the input change.
        return _input ? _input->get() : _value;
    }
    void ChannelPinDetail::setAttr(PinAttributes attr, uint32_t frequency) {
        _attributes = _attributes | attr;

        std::string s = "io.";
        s += std::to_string(_index);
        s += "=";
        if (_attributes.has(Pins::PinAttributes::PWM)) {
            s += "pwm,frequency=";
            s += std::to_string(frequency);
        } else if (_attributes.has(Pins::PinAttributes::Input)) {
            s += "in";
            if (_attributes.has(Pins::PinAttributes::PullUp)) {
                s += ",pu";
            }
            if (_attributes.has(Pins::PinAttributes::PullDown)) {
                s += ",pd";
            }
        } else if (_attributes.has(Pins::PinAttributes::Output)) {
            s += "out";
        } else {
            return;
        }
        if (_attributes.has(Pins::PinAttributes::ActiveLow)) {
            s += ",low";
        }
        // only an IO16 1.3.0+ knows it; stock expanders NAK unknown options
        if (_hold >= 0 && !_attributes.has(Pins::PinAttributes::Input) && _channel->expanderAtLeast(1, 3, 0)) {
            s += _hold ? ",hold=" + std::to_string(_hold) : std::string(",hold");
        }

        // The second parameter is used to maintain a list of pin values in the Channel
        Assert(_channel->setAttr(_index, _attributes.has(Pins::PinAttributes::Input) ? &this->_value : nullptr, s),
               "The I/O expander (IO16) on %s does not answer, or refused %s - check its power and cable, then restart",
               _channel->name(),
               s.c_str());
    }
    PinAttributes ChannelPinDetail::getAttr() const {
        return _attributes;
    }

    void ChannelPinDetail::registerEvent(InputPin* obj) {
        _input = obj;
        _channel->registerEvent(_index, obj);
    }
}
