// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Live I/O state of a dpCREATOR IO expander (IO16) on a uart_channel.
//
// After [EXP:MON=1] the expander sends a frame on every change (at most every
// 20 ms) and once a second: U+A000 + (index << 8) + byte,
//   index 0 = IN1-8, 1 = IN9-16, 2 = OUT1-8, 3 = OUT9-16 (bit 0 = lowest number)
//   index 5 = faults (IO16 fw 1.2+, optional)
//   index 6..11 = a slave IO16 behind this one (fw 1.2+, only with a slave):
//             6 IN1-8, 7 IN9-16, 8 OUT1-8, 9 OUT9-16, 10 faults, 11 flags
//   index 12, 13 = setup fingerprint, low / high byte, 14 = sticky flags (fw
//             1.4+, after [EXP:MON=2])
//   index 4 = flags (bit0 output rail on, bit1 configured, bit2 status reports
//             arriving, bit3 config error, bit6 slave detected, bit7 slave
//             answering) - always last, so it publishes.
// Sent order: 0 1 2 3 5 6 7 8 9 10 11 12 13 14 4 (contracts r3-io16.md, Master / slave).
//
// This file is pure logic (no FreeRTOS, no channel) so the unit tests can use it.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

class ExpanderMonitor {
public:
    static constexpr uint32_t FrameFirst = 0xA000;
    static constexpr uint32_t FrameLast  = 0xAEFF;
    static constexpr uint32_t OfflineMs  = 3000;  // no frame for this long: shown as offline

    static bool isFrame(uint32_t cp) { return cp >= FrameFirst && cp <= FrameLast; }

    ExpanderMonitor(int channel, const std::string& id) : _channel(channel), _id(id) {}

    // One frame codepoint.  Returns true when it completed a frame that changed
    // the snapshot (or was the first one).
    bool feed(uint32_t cp, uint32_t now_ms);

    bool     valid() const { return _valid.load(); }
    bool     online(uint32_t now_ms) const;
    uint16_t inputs() const { return uint16_t(_io.load() & 0xffff); }
    uint16_t outputs() const { return uint16_t(_io.load() >> 16); }
    uint8_t  flags() const { return _flags.load(); }
    int      faults() const { return _faults.load(); }        // -1: the expander sends none (fw < 1.2)
    // A slave IO16 behind this one: 0 none, 1 detected but not answering, 2 answering
    int      slave() const { return _slave.load(); }
    uint16_t slaveInputs() const { return uint16_t(_sio.load() & 0xffff); }
    uint16_t slaveOutputs() const { return uint16_t(_sio.load() >> 16); }
    uint8_t  slaveFlags() const { return _sflags.load(); }
    uint8_t  slaveFaults() const { return _sfaults.load(); }
    uint32_t seq() const { return _seq.load(); }
    uint32_t frames() const { return _frames.load(); }    // whole frames since the start
    uint32_t lastMs() const { return _last_ms.load(); }   // when the last one came
    int      fingerprint() const { return _fp.load(); }   // -1: none (fw < 1.4)
    uint8_t  sticky() const { return _sticky.load(); }
    bool     estopClosed(bool slave) const { return ((slave ? _sflags.load() : _flags.load()) & 0x10) != 0; }

    // CRC-16/CCITT-FALSE, the fingerprint of the setup lines
    static uint16_t crc16(uint16_t crc, const std::string& s);
    int      channel() const { return _channel; }

    const std::string& id() const { return _id; }

    // "2,00A1,0003,07", or "2,-" when offline / no frame yet. With a faults byte
    // ",<faults>" follows; with a slave "/<in>,<out>,<flags>,<faults>", or "/-"
    // when the slave is detected but not answering.
    std::string field(uint32_t now_ms) const;
    // "[EXP:2,ID=...,IN=00A1,OUT=0003,FLAGS=07]" (OFFLINE instead of IN/OUT/FLAGS),
    // ",FAULT=.." with a faults byte, ",SLAVE=<slaveId>,SIN=..,SOUT=..,SFLAGS=..,SFAULT=.."
    // with a slave (",SLAVE=<slaveId>,SOFFLINE" when it does not answer). extra goes
    // before the closing ']'.
    std::string stateLine(uint32_t now_ms, const std::string& slaveId = "", const std::string& extra = "") const;

    // All monitored expanders, in the order they were registered.
    static std::vector<ExpanderMonitor*>& all();
    // The |EXP: status field value: the expanders' fields joined by ';'; "" when none.
    static std::string reportField(uint32_t now_ms);
    // Changes whenever reportField() would change (a new snapshot, going offline).
    static uint32_t reportVersion(uint32_t now_ms);

private:
    int         _channel;
    std::string _id;

    uint8_t  _buf[15] = {};
    uint16_t _got     = 0;  // bit n: _buf[n] received since the last publish

    std::atomic<uint32_t> _io { 0 };  // inputs | outputs << 16
    std::atomic<uint8_t>  _flags { 0 };
    std::atomic<int>      _faults { -1 };
    std::atomic<int>      _slave { 0 };
    std::atomic<uint32_t> _sio { 0 };  // slave inputs | outputs << 16
    std::atomic<uint8_t>  _sflags { 0 };
    std::atomic<uint8_t>  _sfaults { 0 };
    std::atomic<uint32_t> _last_ms { 0 };
    std::atomic<bool>     _valid { false };
    std::atomic<uint32_t> _seq { 0 };
    std::atomic<uint32_t> _frames { 0 };
    std::atomic<int>      _fp { -1 };
    std::atomic<uint8_t>  _sticky { 0 };
};

// "uart_channel2.16:low" -> "2.16"; false for any other pin name.
bool expander_pin_id(const char* pin_name, std::string& id);
