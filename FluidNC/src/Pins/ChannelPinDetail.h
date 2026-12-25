// Copyright (c) 2023 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "PinDetail.h"
#include "PinOptionsParser.h"
#include "UartChannel.h"
#include "Logging.h"

namespace Pins {
    class ChannelPinDetail : public PinDetail {
    private:
        UartChannel*  _channel;
        PinAttributes _attributes;
        bool          _value = false;      // an output's state
        InputPin*     _input = nullptr;    // an input's InputPin, kept up to date by the expander's pin events
        int32_t       _hold  = -1;         // :hold (0) / :hold=S (1..65534 s): an IO16 1.3+ output keeps its state; -1 none
        uint32_t      _sent    = 0;        // output changes sent to the expander
        uint32_t      _skipped = 0;        // writes not sent: the output already had that state

    public:
        ChannelPinDetail(UartChannel* channel, pinnum_t index, const PinOptionsParser& options);

        PinCapabilities capabilities() const override;

        // I/O:
        void          write(bool high) override;
        bool          read() override;
        void          setAttr(PinAttributes value, uint32_t frequency = 0) override;
        PinAttributes getAttr() const override;
        void          setDuty(uint32_t duty) override;
        uint32_t      maxDuty() override;
        bool          sendCounts(uint32_t& sent, uint32_t& skipped) const override {
            sent    = _sent;
            skipped = _skipped;
            return true;
        }

        void registerEvent(InputPin* obj) override;

        ~ChannelPinDetail() override {}
    };
}
