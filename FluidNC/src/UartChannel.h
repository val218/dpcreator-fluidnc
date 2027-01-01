// Copyright (c) 2023 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "Uart.h"
#include "Channel.h"
#include "lineedit.h"
#include <mutex>

class ExpanderMonitor;

namespace Pins { class ChannelPinDetail; }

class UartChannel : public Channel, public Configuration::Configurable {
private:
    Lineedit* _lineedit;
    Uart*     _uart = nullptr;
    // One write() goes out whole: with \n -> \r\n it is sent in 80-byte
    // pieces, and another task's line could land between them.
    std::recursive_mutex _write_mx;

    uint32_t _uart_num           = 0;
    int32_t  _report_interval_ms = 0;
    uint32_t _last_greeting_ms   = 0;

    // Set once a complete line or an expander ID arrives.  A received byte is
    // not enough: line noise at power-up produces those.
    bool _peer_spoke = false;

    // Link-presence detection (PendantLink). Only *recognisable* peer traffic
    // counts: the pendant's status poll (XON immediately followed by '?') or a
    // complete command line. A floating/unplugged RX pin produces noise bytes,
    // which are counted separately so noise never looks like a pendant.
    volatile uint32_t _last_rx_ms   = 0;  // last recognised peer activity
    volatile uint32_t _last_tx_ms   = 0;
    volatile bool     _rx_seen      = false;
    volatile uint32_t _xon_ms       = 0;
    volatile uint32_t _pings        = 0;
    volatile uint32_t _lines        = 0;
    volatile uint32_t _noise        = 0;  // bytes that no FluidNC peer sends
    volatile uint32_t _rx_bytes     = 0;
    bool              note_rx(int c);  // true: a byte no pendant sends (noise)

    // Pendant guard (uart_channel1 only): bytes that arrive in a burst of
    // line noise - the pendant's boot ROM log at 115200 baud, a cable being
    // plugged in - are dropped instead of being taken as realtime commands
    // (feed hold, safety door, reset, macros...).
    bool              _rt_guard        = false;
    volatile uint32_t _quarantine_until = 0;
    volatile uint32_t _rx_dropped      = 0;
    bool              _trace           = false;  // echo pendant lines to the other channels

    // The UART0 console after config.yaml gave UART0 to a uart_channel (J7
    // expander): it neither reads nor writes any more.
    bool _released = false;

    // DPC-UP/1 update of the device on this UART (DpcUp/DpcUpdate.cpp): the
    // update task reads and writes the UART itself, FluidNC neither reads nor
    // writes it meanwhile.
    volatile bool _detached = false;
    // $Pendant/Type=None: the port is neither read nor written (PendantLink.h)
    volatile bool _ignored = false;
    bool          off() const { return _released || _detached || _ignored; }

    static constexpr int _ack_timeout = 2000;

    objnum_t         _num = 0;
    bool             _expander_expected = false;  // config.yaml has a pin on it
    std::string      _expander_id;          // the ID reply of an expander on this channel, "" if none
    uint32_t         _rptLastMs = 0, _rptMaxGap = 0, _rptGaps1s = 0;
    ExpanderMonitor* _monitor = nullptr;    // a dpCREATOR IO expander's live state
    std::vector<std::string>             _setup;    // the pin lines it took, in order
    std::vector<Pins::ChannelPinDetail*> _pins_on;  // config.yaml's pins on it
    std::atomic<uint16_t>                _crc { 0xFFFF };
    bool                                 _mon2      = false;  // fw 1.4+: fingerprint and sticky flags
    bool                                 _estopGate = false;  // fw 1.3.1+: drops an "on" while its E-stop is open
    std::atomic<bool>                    _lost { false };
    std::atomic<bool>                    _restoring { false };
    // polling task only
    uint32_t _wFrames = 0, _wSilent = 0, _wLast = 0, _wSince = 0;
    uint8_t  _wBad   = 0;
    bool     _wArmed = false, _wWasOff = false;

    void watch(uint32_t now);
    void fault(const std::string& why);
    bool setUp();
    void expanderRestarted() override;
    // Its ID ends with " TEST": the R3 Monitor, which plays the IO16 and also
    // sends commands and G-code on this port. A real IO16 never does.
    bool             _expander_test = false;
    Peer             peer() const override {
        return !_monitor ? Peer::Any : _expander_test ? Peer::ExpanderCommands : Peer::Expander;
    }

public:
    uint32_t last_rx_ms() const { return _last_rx_ms; }
    uint32_t last_tx_ms() const { return _last_tx_ms; }
    bool     rx_seen() const { return _rx_seen; }
    uint32_t pings() const { return _pings; }
    uint32_t lines() const { return _lines; }
    uint32_t noise() const { return _noise; }
    uint32_t rx_bytes() const { return _rx_bytes; }
    uint32_t rx_dropped() const { return _rx_dropped; }
    uint32_t peer_dropped() const { return _peerDropped; }
    void     set_rt_guard(bool on);
    void     set_trace(bool on) { _trace = on; }
    void     release();  // stop using the UART for good (the console handing UART0 to config.yaml)
    void     detach(bool on) { _detached = on; }  // DPC-UP/1 update: the UART belongs to the update task
    bool     detached() const { return _detached; }
    void     set_ignored(bool on);
    bool     trace() const { return _trace; }

    UartChannel(objnum_t num, bool addCR = false);

    void init() override;
    void init(Uart* uart);

    void handle() override;
    void queueInput(const char* buf, size_t len);
    void sendGreeting();

    // Print methods (Stream inherits from Print)
    size_t write(uint8_t c) override;
    size_t write(const uint8_t* buf, size_t len) override;

    // Stream methods (Channel inherits from Stream)
    int peek(void) override;
    int available(void) override;
    int read() override;

    // Channel methods
    int      rx_buffer_available() override;
    void     flushRx() override;
    size_t   timedReadBytes(char* buffer, size_t length, TickType_t timeout) override;
    size_t   timedReadBytes(uint8_t* buffer, size_t length, TickType_t timeout) { return timedReadBytes((char*)buffer, length, timeout); };
    bool     realtimeOkay(char c) override;
    bool     lineComplete(char* line, char c) override;
    uint32_t uart_num() { return _uart_num; }
    Uart*    uart() { return _uart; }

    bool setAttr(pinnum_t index, bool* valuep, const std::string& s);
    bool sendAcked(const std::string& s, uint32_t timeout_ms);  // [EXP:<s>], true on ACK

    void out(const std::string& s, const char* tag) override;
    void out_acked(const std::string& s, const char* tag) override;

    void beginJSON(const char* json_tag) override;
    void endJSON(const char* json_tag) override;

    void getExpanderId();

    objnum_t           num() const { return _num; }
    const std::string& expander_id() const { return _expander_id; }

    // A pin in config.yaml is on this channel: init() then waits for the expander
    void expectExpander() { _expander_expected = true; }
    ExpanderMonitor*   monitor() { return _monitor; }

    // ---- the expander's setup, watched (contracts r3-io16.md, Setup check)
    void addPin(Pins::ChannelPinDetail* p) { _pins_on.push_back(p); }
    // An "on" that was kept back, by this task, since the last call: "OUT3 on
    // uart_channel2"; "" when all went out.
    static std::string takeHeldBack();
    void heldBack(int index);
    bool loopOpen() const;  // its E-stop input is open and it has outputs here
    static std::string openLoop();  // the name of such an expander, or ""
    bool outputAllowed(int index) const;  // false: its E-stop input is open, an "on" would be dropped
    int  ownFingerprint() const { return _mon2 ? int(_crc.load()) : -1; }

    // Polling task: silent, restarted, another setup, an output that does not
    // follow -> the machine stops and ALARM:16 comes.
    static void watchExpanders();
    static bool expanderLost();      // one of them has to be set up again
    static bool setUpAgain();        // main task, at a reset: true when all run their setup again
    static void resumeOutputs();     // after it: outputs that are still wanted on
    // A dpCREATOR IO16 at this firmware version or newer ("dpCREATOR IO16 v1.3.0")
    bool expanderAtLeast(int major, int minor, int patch) const;
    // Status reports to a monitored expander: the longest gap between two (ms),
    // since the last call with reset, and how many gaps of 1 s or more since boot.
    // An IO16 1.3+ switches its outputs off after 1 s without one.
    uint32_t reportGapMax(bool reset);
    uint32_t reportGaps1s() const { return _rptGaps1s; }
    void     autoReport() override;

    // dpCREATOR: the status reports of UART channels (IO16, pendant, R3
    // Monitor) come from a task of their own, above the web server's priority
    // on the same core. The polling task (priority 1) got no CPU while the web
    // server streamed the 1.8 MB WebUI page: 1.3 s without a report per page
    // load, 3.5 s for three (bench 21 Dec 2026) - an IO16 1.3+ switches its
    // outputs off after 1 s, and the pendant's DRO froze.
    void        reportTick();             // the report task: one look at this channel
    static void startReportTask();        // once, when the first UART channel is created
    static bool reportTaskRunning();
    bool               expanderFrame(uint32_t cp) override;
    void               startMonitor();  // [EXP:MON=1] to a dpCREATOR IO expander
    void               requestState();  // [EXP:STATE]: one frame now

    void registerEvent(pinnum_t pinnum, InputPin* obj);

    // Configuration methods
    void group(Configuration::HandlerBase& handler) override {
        // @config report_interval_ms
        // @default 0
        // @default_note off
        // @tuning per-machine
        // Interval, in milliseconds, at which a status report is proactively pushed to this
        // channel, whether or not the machine is moving -- useful for driving a DRO without
        // it having to poll. Also marks the channel as one that expects to be spoken to, so
        // the startup greeting is repeated until the device answers. 0 disables proactive
        // reporting. A negative value (upstream's "report while idle too") is taken as
        // its absolute value: channels here always report while idle. Keeping it at 0
        // or in roughly the 50-5000 range is recommended to avoid overloading the
        // processor with reports.
        handler.item("report_interval_ms", _report_interval_ms, -60000, 60000);

        // @config uart_num
        // @default 0
        // @tuning per-machine
        // Which previously-defined top-level uartN: section this channel runs over.
        handler.item("uart_num", _uart_num);

        // @config message_level
        // @default Verbose
        // @ignore_drift MsgLevelVerbose is the enum value for "Verbose", not a plain literal
        // Limits which log messages are sent to this channel, ordered from least to most
        // verbose: None < Error < Warn < Info < Debug < Verbose. Only messages at or below
        // the chosen verbosity are sent -- e.g. Info sends None/Error/Warn/Info messages but
        // holds back Debug/Verbose ones. Useful for a display/pendant that doesn't want to
        // parse messages it has no use for. The global $Message/Level setting is an
        // additional filter on top of this one; a message must pass both to reach this
        // channel.
        handler.item("message_level", _message_level, messageLevels2);
    }
};
