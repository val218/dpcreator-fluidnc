// Copyright (c) 2023 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "UartChannel.h"

#include <atomic>
#include <mutex>
#include "LinkLog.h"  // the pendant link black box
#include "Driver/Console.h"
#include "Machine/MachineConfig.h"  // config
#include "Serial.h"                 // allChannels
#include "Report.h"                 // report_realtime_status
#include "ExpanderMonitor.h"
#include "Pins/ChannelPinDetail.h"
#include "JobStops.h"
#include "Protocol.h"         // feedHoldEvent, send_alarm()
#include "System.h"
#include "Driver/watchdog.h"  // feed_watchdog()

#ifndef CONFIG_ASYNC_TCP_PRIORITY
#    define CONFIG_ASYNC_TCP_PRIORITY 10  // platformio.ini sets it
#endif

extern TaskHandle_t pollingTask;  // Protocol.cpp: null until protocol_main_loop() starts it

namespace {
    // UART channels, registered during setup() (never deleted). The report
    // task reads the list only once the polling task runs, after setup(): no
    // lock and no copy there.
    constexpr int         MAX_REPORT_CHANNELS = 8;
    UartChannel*          _reportChannels[MAX_REPORT_CHANNELS];
    std::atomic<int>      _reportCount { 0 };
    std::mutex            _reportMx;  // registration and the task's creation
    TaskHandle_t          _reportTask = nullptr;

    constexpr UBaseType_t REPORT_TASK_PRIORITY = CONFIG_ASYNC_TCP_PRIORITY + 1;  // above the web server
    constexpr uint32_t    REPORT_TASK_STACK    = 3584;  // soak 22 Dec: 676 bytes left at 3072, steady
    constexpr TickType_t  REPORT_TASK_PERIOD   = pdMS_TO_TICKS(10);

    void report_task(void*) {
        TickType_t last = xTaskGetTickCount();
        while (true) {
            vTaskDelayUntil(&last, REPORT_TASK_PERIOD);
            // Not before the polling task runs: during setup() the R3 is not
            // started yet (see UartChannel::autoReport)
            if (!pollingTask) {
                continue;
            }
            int n = _reportCount.load();
            for (int i = 0; i < n; i++) {
                _reportChannels[i]->reportTick();
            }
        }
    }
}

UartChannel::UartChannel(objnum_t num, bool addCR) : Channel("uart_channel", num, addCR), _num(num) {
    _lineedit = new Lineedit(this, _line, Channel::maxLine - 1);
    _active   = false;
}

void UartChannel::init() {
    // Upstream FluidNC takes a negative report_interval_ms as "report while idle
    // too".  Here setReportInterval() takes it unsigned, so -100 would become a
    // huge interval and stop the reports - an IO expander's heartbeat, without
    // which it switches its outputs off.  Channels here always report while idle.
    if (_report_interval_ms < 0) {
        _report_interval_ms = -_report_interval_ms;
    }
    auto uart = config->_uarts[_uart_num];
    if (!uart) {
        log_error(name() << ": missing uart" << _uart_num);
    } else if (!uart->configured()) {
        log_error(name() << ": uart" << _uart_num << " failed configuration");
    } else {
        init(uart);
    }
    if (!uart || uart->_rxd_pin.undefined()) {
        _active = true;  // there will be no rx activity to set this true
    }
    setReportInterval(_report_interval_ms);
}
void UartChannel::init(Uart* uart) {
    if (!uart || !uart->configured()) {
        log_error(name() << ": cannot initialize with unconfigured UART");
        return;
    }
    _uart             = uart;
    _report_when_idle = true;
    allChannels.registration(this);
    {
        std::lock_guard<std::mutex> lk(_reportMx);
        int                         n = _reportCount.load();
        if (n < MAX_REPORT_CHANNELS) {
            _reportChannels[n] = this;
            _reportCount.store(n + 1);
        }
    }
    startReportTask();
    if (_report_interval_ms) {
        log_info(name() << " created at report interval: " << _report_interval_ms);
    } else {
        log_info(name() << " created");
    }
    sendGreeting();
    if (_uart_num || static_cast<Channel*>(this) != &Console) {  // an expander, also one on UART0 (J7)
        getExpanderId();
    }
}

void UartChannel::sendGreeting() {
    // Tell the channel listener that FluidNC has restarted.
    // The initial newline clears out any garbage characters that might have
    // resulted from the UART initialization and turn-on
    print("\n");
    out("RST", "MSG:");
    _last_greeting_ms = millis();
}

static const uint32_t greeting_repeat_ms = 1000;

// A device that powers up with FluidNC is often not listening yet when init()
// sends the greeting, and an idle machine sends nothing after it.  If the
// device waits for data before talking, neither side ever starts.  Repeat the
// greeting, with a status report, until a complete line arrives.
void UartChannel::release() {
    _released = true;
    allChannels.deregistration(this);
}

void UartChannel::handle() {
    if (off()) {
        return;
    }
    if (_peer_spoke || !_report_interval_ms || _uart->_rxd_pin.undefined()) {
        return;
    }
    if ((millis() - _last_greeting_ms) < greeting_repeat_ms) {
        return;
    }
    sendGreeting();
    report_realtime_status(*this);
}

// An expander answers the ID query immediately; bound the wait so that a
// device that keeps transmitting cannot stall startup.
static const uint32_t expander_id_timeout_ms = 100;

// With a pin of config.yaml on this channel there must be an expander. It gets
// its 24 V together with the R3 and may start slower; one question and 100 ms
// were not enough: the pin set-up then ended the start and locked the machine
// (bench 27 Dec 2026, R3 Monitor as IO16). Ask again until it answers.
static const uint32_t expander_start_ms = 6000;
static const uint32_t expander_ask_ms   = 250;

static const char*  expander_prefix = "(EXP,";
static const size_t prefix_len      = 5;

void UartChannel::getExpanderId() {
    out("ID", "EXP:");

    // A read can return a partial reply - at 9600 baud the expander's answer
    // takes longer than one read timeout - so accumulate until the reply is
    // complete, or until it is clear that this is not an expander answering.
    char     buf[128];
    size_t   len            = 0;
    bool     maybe_expander = true;
    uint32_t start          = millis();
    uint32_t asked          = start;
    uint32_t limit          = _expander_expected ? expander_start_ms : expander_id_timeout_ms;
    while ((millis() - start) < limit) {
        size_t got = _uart->timedReadBytes(buf + len, sizeof(buf) - 1 - len, 10);
        if (!got) {
            if (_expander_expected && (millis() - asked) >= expander_ask_ms) {
                len   = 0;
                asked = millis();
                out("ID", "EXP:");
            }
            continue;
        }
        len += got;
        buf[len] = '\0';

        // An IO16 that kept its power while the R3 restarted goes on sending its
        // input changes and state frames, so the answer can stand behind other
        // bytes. Taken from the first byte on, it was never recognized then: the
        // R3 ran for the rest of the day without the IO16's state and faults and
        // said nothing (bench 28 Dec 2026).
        if (_expander_expected) {
            size_t at = 0;
            while (at < len && strncmp(buf + at, expander_prefix, std::min(len - at, prefix_len)) != 0) {
                ++at;
            }
            len -= at;
            memmove(buf, buf + at, len + 1);
            if (!len) {
                // still ask again: a device that never stops sending would keep us here
                if ((millis() - asked) >= expander_ask_ms) {
                    asked = millis();
                    out("ID", "EXP:");
                }
                continue;
            }
        }

        if (maybe_expander) {
            size_t matchable = len < prefix_len ? len : prefix_len;
            maybe_expander   = strncmp(buf, expander_prefix, matchable) == 0;
        }
        if (maybe_expander) {
            auto pos = len >= prefix_len ? strrchr(buf, ')') : nullptr;
            if (pos) {
                *pos = '\0';
                if (char* next = strstr(buf, ")(EXP,")) {
                    *next = '\0';  // answers to more than one question
                }
                print("ok\n");
                log_info("IO Expander " << &buf[prefix_len]);
                _peer_spoke  = true;
                _expander_id = &buf[prefix_len];
                if (asked != start) {  // answers to the earlier questions
                    log_info("IO Expander started " << (millis() - start) << " ms after the first question");
                    char     rest[64];
                    uint32_t from = millis();
                    while ((millis() - from) < 1000 && _uart->timedReadBytes(rest, sizeof(rest), 100)) {}
                }
                startMonitor();
                return;
            }
            // Still a possible prefix of a reply.  Wait for the rest, unless
            // there is no room left, in which case it is not one.
            if (len < sizeof(buf) - 1) {
                continue;
            }
            maybe_expander = false;
        }

        // What an expander sends while it starts (its restart message would be
        // an Expander Reset alarm) is no input.
        if (_expander_expected) {
            len            = 0;
            maybe_expander = true;
            continue;
        }

        // Not an expander reply, so it belongs to whatever else is on the port,
        // typically a pendant's opening message.  These reads bypass pollLine(),
        // so pass the bytes to the normal input path instead of dropping them.
        queueInput(buf, len);
        len = 0;
        // Anything that follows could still be the expander's reply, so start
        // classifying again from the next read.
        maybe_expander = true;
    }
    // Timed out part way through something that still looked like a reply.  It
    // was not one, so it is input like any other.
    if (!_expander_expected) {
        queueInput(buf, len);
        return;
    }
    // Never start without a word: the pins may even be accepted afterwards, but
    // nobody would watch the expander.
    log_config_error("The I/O expander (IO16) on " << name() << " does not answer - check its power and cable, then restart");
}

// A dpCREATOR IO expander reports its live I/O state when asked to with
// [EXP:MON=1] (see ExpanderMonitor.h).  It sends no ACK for MON or STATE, so
// these do not disturb setAttr()'s ACK counting.  Stock expanders never get it.
static const char dpcreator_io_prefix[] = "dpCREATOR IO";

void UartChannel::startMonitor() {
    if (_monitor || _expander_id.compare(0, sizeof(dpcreator_io_prefix) - 1, dpcreator_io_prefix) != 0) {
        return;
    }
    static const std::string test = " TEST";
    _expander_test = _expander_id.size() > test.size() && _expander_id.compare(_expander_id.size() - test.size(), test.size(), test) == 0;
    // No software flow control with an IO16: a stray 0x11 switched it on, and
    // after a stray 0x13 nothing was sent to it any more (see read())
    _uart->forceXon();
    _uart->setSwFlowControl(false, 0, 0);
    _monitor = new ExpanderMonitor(int(_num), _expander_id);
    ExpanderMonitor::all().push_back(_monitor);
    _mon2      = expanderAtLeast(1, 4, 0);
    _estopGate = expanderAtLeast(1, 3, 1);
    out(_mon2 ? "MON=2" : "MON=1", "EXP:");
}

// ---- Watching the expander. Until T-r3-035 / T-r3-039 a job went on when the
// IO16 went silent: its limits, door and vacuum inputs kept their last value.
// After a restart of the IO16 a Ctrl-X cleared the alarm although nothing had
// set its pins up again, and the job ran with dead inputs and outputs.

static std::atomic<bool> _expanderAlarm { false };  // ALARM:16 was raised for what is lost now

extern TaskHandle_t pollingTask;  // Protocol.cpp
// One for the polling task (rules, status lights), one for everybody else: a
// light that was kept back just then must not hide a kept-back M8
static std::atomic<int> _heldPins[2] { { -1 }, { -1 } };  // channel number * 64 + index

static std::atomic<int>& held_pin() {
    return _heldPins[xTaskGetCurrentTaskHandle() == pollingTask ? 1 : 0];
}

void UartChannel::heldBack(int index) {
    held_pin() = int(_num) * 64 + index;
}

std::string UartChannel::takeHeldBack() {
    const int p = held_pin().exchange(-1), i = p & 63;
    if (p < 0) {
        return "";
    }
    return std::string(i >= 32 ? "slave " : "") + "OUT" + std::to_string((i & 15) + 1) + " on uart_channel" + std::to_string(p >> 6);
}

bool UartChannel::loopOpen() const {
    for (auto p : _pins_on) {
        if (p->isOutput() && !outputAllowed(p->index())) {
            return true;
        }
    }
    return false;
}

std::string UartChannel::openLoop() {
    for (int i = 0; i < _reportCount.load(); i++) {
        if (_reportChannels[i]->loopOpen()) {
            return _reportChannels[i]->name();
        }
    }
    return "";
}

bool UartChannel::outputAllowed(int index) const {
    if (!_estopGate || !_monitor || !_monitor->valid()) {
        return true;
    }
    return _monitor->estopClosed(index >= 32);
}

void UartChannel::fault(const std::string& why) {
    if (_lost.exchange(true)) {
        return;
    }
    log_error("I/O expander (IO16) on " << name() << ": " << why << ". A reset sets it up again");
}

// PinRST comes at its start, when its E-stop or a missing link switched an
// output off, and when its slave is gone.
void UartChannel::expanderRestarted() {
    if (_restoring) {
        return;  // setUp() sees it in _ackwait and in the frames
    }
    if (_setup.empty()) {
        Channel::expanderRestarted();
        return;
    }
    fault("it restarted, or switched an output off (E-stop, no link)");
}

void UartChannel::watch(uint32_t now) {
    // Time counts only while this task runs: when it was busy for a second the
    // frames wait in the UART, they are not missing.
    const uint32_t dt = std::min<uint32_t>(now - _wLast, 50);
    _wLast            = now;
    if (!_monitor || _setup.empty() || _lost || _restoring) {
        _wSilent = 0;
        return;
    }
    if (off() || allChannels.held() == this) {  // an update of the device, or an upload on this port
        _wWasOff = _wWasOff || _detached;
        _wSilent = 0;
        return;
    }
    if (_wWasOff) {
        _wWasOff = false;
        fault("it was updated and restarted");
        return;
    }
    if (!_wSince) {
        _wSince = now ? now : 1;
    }
    const uint32_t frames = _monitor->frames();
    if (frames == _wFrames) {
        const uint32_t was = _wSilent;
        _wSilent += dt;
        // One damaged frame is no lost IO16: the next comes a second later, too
        // late for the limit below. So ask for one, three times, before it.
        for (uint32_t at : { 1100, 1230, 1360 }) {
            if (was < at && _wSilent >= at) {
                out("STATE", "EXP:");
            }
        }
        const uint32_t limit = !_wFrames ? 5000 : _mon2 ? 1500 : 3000;  // it sends one at least every second
        if (_wSilent > limit) {
            fault("no data from it. Check its cable and power");
        }
        return;
    }
    _wFrames = frames;
    _wSilent = 0;

    if (_mon2) {
        const uint8_t sticky = _monitor->sticky();
        const bool    bad    = sticky || _monitor->fingerprint() != int(_crc.load());
        // Frames from before the last pin was set up can still be waiting
        if (!bad || now - _wSince > 3000) {
            _wArmed = true;
        }
        // Two in a row: a single wrong byte on the cable is no lost setup
        _wBad = bad && _wArmed ? _wBad + 1 : 0;
        if (_wBad >= 2) {
            fault(sticky & 1   ? "it restarted"
                  : sticky & 2 ? "the second IO16 behind it restarted or is gone"
                  : sticky & 4 ? "it switched an output off (E-stop, no link)"
                               : "its setup is not the one from config.yaml");
            return;
        }
        if (bad) {
            return;
        }
    }
    const bool slave = _monitor->slave() == 2;
    for (auto p : _pins_on) {
        const int i = p->index();
        if (!p->isOutput() || i < 16 || (i >= 32 && (i < 48 || !slave))) {
            continue;
        }
        const bool seen = i < 32 ? (_monitor->outputs() >> (i - 16)) & 1 : (_monitor->slaveOutputs() >> (i - 48)) & 1;
        switch (p->compare(seen, _monitor->estopClosed(i >= 32), _monitor->lastMs())) {
            case Pins::ChannelPinDetail::Seen::Fine:
                break;
            case Pins::ChannelPinDetail::Seen::Resent:
                log_warn("I/O expander on " << name() << ": output " << (i & 15) + 1 << " did not follow, sent again");
                break;
            case Pins::ChannelPinDetail::Seen::Wrong:
                fault("output " + std::to_string((i & 15) + 1) + " does not follow");
                return;
        }
    }
}

// Something is lost: slow down first, so that the position is kept, then lock.
static void stop_for_expander(uint32_t now) {
    static uint32_t since = 0;
    if (!UartChannel::expanderLost()) {
        since = 0;
        return;
    }
    if (_expanderAlarm) {
        return;
    }
    const bool holding = state_is(State::Hold) && (!sys.suspend().bit.holdComplete || Lift::busy());
    if (state_is(State::Cycle) || state_is(State::Jog) || holding) {
        if (!since) {
            since = now ? now : 1;
            if (!holding) {
                protocol_send_event(state_is(State::Jog) ? &motionCancelEvent : &feedHoldEvent);
                Lift::request(Lift::Why::Fault);
            }
        }
        if (now - since < 5000) {
            return;
        }
    }
    since          = 0;
    _expanderAlarm = true;
    send_alarm(ExecAlarm::ExpanderReset);
}

void UartChannel::watchExpanders() {
    const uint32_t now = millis();
    for (int i = 0; i < _reportCount.load(); i++) {
        _reportChannels[i]->watch(now);
    }
    if (!state_is(State::Starting)) {
        stop_for_expander(now);
    }
}

bool UartChannel::expanderLost() {
    for (int i = 0; i < _reportCount.load(); i++) {
        if (_reportChannels[i]->_lost) {
            return true;
        }
    }
    return false;
}

bool UartChannel::setUp() {
    _restoring = true;
    bool ok    = !off();
    if (ok) {
        out("RST", "MSG:");  // drops what is left of the old setup, all outputs off
        for (auto p : _pins_on) {
            p->lost();
        }
        for (auto& line : _setup) {
            if (protocol_estop_now() || !sendAcked(line, 200)) {
                ok = false;
                break;
            }
        }
    }
    if (ok && _monitor) {
        out(_mon2 ? "MON=2" : "MON=1", "EXP:");
        // Believe it only when it says so itself
        uint32_t frames = _monitor->frames();
        ok              = false;
        for (uint32_t start = millis(); !ok && millis() - start < 2500 && !protocol_estop_now();) {
            feed_watchdog();
            delay_ms(5);
            if (_monitor->frames() != frames) {
                ok = !_mon2 || (_monitor->sticky() == 0 && _monitor->fingerprint() == int(_crc.load()));
            }
        }
    }
    if (ok) {
        log_info("I/O expander (IO16) on " << name() << " is set up again");
        _wFrames = _monitor ? _monitor->frames() : 0;
        _wBad    = 0;
        _lost    = false;
    } else {
        log_error("I/O expander (IO16) on " << name() << " could not be set up again. Check its cable and power, then reset");
    }
    _restoring = false;
    return ok;
}

bool UartChannel::setUpAgain() {
    bool ok = true;
    for (int i = 0; i < _reportCount.load(); i++) {
        if (_reportChannels[i]->_lost && !_reportChannels[i]->setUp()) {
            ok = false;
        }
    }
    if (ok) {
        _expanderAlarm = false;
    }
    return ok;
}

void UartChannel::resumeOutputs() {
    for (int i = 0; i < _reportCount.load(); i++) {
        for (auto p : _reportChannels[i]->_pins_on) {
            p->resume();
        }
    }
}

bool UartChannel::expanderFrame(uint32_t cp) {
    if (!_monitor) {
        return false;
    }
    _monitor->feed(cp, millis());
    return true;
}

bool UartChannel::expanderAtLeast(int major, int minor, int patch) const {
    if (_expander_id.compare(0, sizeof(dpcreator_io_prefix) - 1, dpcreator_io_prefix) != 0) {
        return false;
    }
    auto v = _expander_id.find(" v");
    if (v == std::string::npos) {
        return false;
    }
    int a = 0, b = 0, c = 0;
    if (sscanf(_expander_id.c_str() + v + 2, "%d.%d.%d", &a, &b, &c) < 2) {
        return false;
    }
    if (a != major) return a > major;
    if (b != minor) return b > minor;
    return c >= patch;
}

void UartChannel::startReportTask() {
    std::lock_guard<std::mutex> lk(_reportMx);
    if (_reportTask) {
        return;
    }
    if (xTaskCreatePinnedToCore(report_task, "uart_rpt", REPORT_TASK_STACK, nullptr, REPORT_TASK_PRIORITY, &_reportTask,
                                SUPPORT_TASK_CORE) != pdPASS) {
        _reportTask = nullptr;
        log_error("UART report task not started: status reports stay on the polling task");
        return;
    }
    // Its reports go to the UART at once, not through the polling task's queue
    Channel::setDirectOutputTask(_reportTask);
}

bool UartChannel::reportTaskRunning() {
    return _reportTask != nullptr;
}

// Called by the polling task at the end of pollLine(). With the report task
// running, the reports of this channel come from there instead.
void UartChannel::autoReport() {
    if (reportTaskRunning()) {
        return;
    }
    if (!_monitor) {
        Channel::autoReport();
        return;
    }
    // Not before the polling task runs. During setup() the pin set-up polls
    // this channel for each ACK, and that sent a status report; the next one
    // came when the polling task started, after the rest of the start-up
    // (bench 21 Dec 2026: RPTGAP=6188 ms at every boot). An IO16 1.3+ that
    // arms its 1 s report check on the first report would switch its outputs
    // off and send PinRST (an Expander Reset alarm).
    if (!pollingTask) {
        return;
    }
    reportTick();
}

void UartChannel::reportTick() {
    if (!_active || !_uart) {  // as pollLine(): a channel that never heard from its peer gets no reports
        return;
    }
    // Held by a binary transfer ($Xmodem/Receive on this port): a report would
    // corrupt it. None goes out - and none is counted as sent, so the silence
    // shows in RPTGAP / RPTGAP1S as the expander sees it (bench 22 Dec 2026:
    // 3.4 s without a report during an upload, RPTGAP said 82 ms).
    if (allChannels.held() == this) {
        return;
    }
    if (!_monitor) {
        Channel::autoReport();
        return;
    }
    TickType_t before = _lastReportTick;
    Channel::autoReport();
    if (_lastReportTick != before) {  // a status report went to the expander
        uint32_t now = millis();
        if (_rptLastMs) {
            uint32_t gap = now - _rptLastMs;
            if (gap > _rptMaxGap) _rptMaxGap = gap;
            if (gap >= 1000) ++_rptGaps1s;
        }
        _rptLastMs = now;
    }
}

uint32_t UartChannel::reportGapMax(bool reset) {
    uint32_t g = _rptMaxGap;
    if (reset) _rptMaxGap = 0;
    return g;
}

void UartChannel::requestState() {
    if (_monitor) {
        out("STATE", "EXP:");
    }
}

void UartChannel::queueInput(const char* buf, size_t len) {
    if (!len) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        queue_push(static_cast<uint8_t>(buf[i]));
    }
    _active = true;
}

size_t UartChannel::write(uint8_t c) {
    if (off() || !_uart) {
        return 1;
    }
    _last_tx_ms = millis();
    return _uart->write(c);
}

size_t UartChannel::write(const uint8_t* buffer, size_t length) {
    if (off() || !_uart) {  // no uartN section: a pin on this channel is a config error, not a crash
        return length;
    }
    _last_tx_ms = millis();
    std::lock_guard<std::recursive_mutex> lock(_write_mx);  // the whole line, not 80-byte pieces of it
    if (_rt_guard && length && buffer[0] != '<') {
        linklog_add("OUT", reinterpret_cast<const char*>(buffer), length);  // the pendant's black box (not status reports)
    }
    // Replace \n with \r\n
    if (_addCR) {
        size_t rem      = length;
        char   lastchar = '\0';
        size_t j        = 0;
        while (rem) {
            const int bufsize = 80;
            uint8_t   modbuf[bufsize];
            // bufsize-1 in case the last character is \n
            size_t k = 0;
            while (rem && k < (bufsize - 1)) {
                char c = buffer[j++];
                if (c == '\n' && lastchar != '\r') {
                    modbuf[k++] = '\r';
                }
                lastchar    = c;
                modbuf[k++] = c;
                --rem;
            }
            _uart->write(modbuf, k);
        }
        return length;
    } else {
        return _uart->write(buffer, length);
    }
}

int UartChannel::available() {
    if (off()) {
        return 0;
    }
    return _uart->available();
}

int UartChannel::peek() {
    if (off()) {
        return -1;
    }
    return _uart->peek();
}

int UartChannel::rx_buffer_available() {
    if (off()) {
        return 0;
    }
    return _uart->rx_buffer_available();
}

bool UartChannel::realtimeOkay(char c) {
    return _lineedit->realtime(c);
}

bool UartChannel::note_rx(int c) {
    uint32_t now = millis();
    ++_rx_bytes;
    if (c == 0x11) {
        _xon_ms = now;
    } else if (c == '?' && (now - _xon_ms) < 50) {
        ++_pings;
        _last_rx_ms = now;
        _rx_seen    = true;
    }
    // What a pendant sends: printable text, line ends, XON/XOFF, Ctrl-X,
    // Ctrl-L, and single-byte realtime commands (jog cancel, overrides,
    // coolant toggles), the soft stop 0x8B (SoftStop.h) and the JSON ack 0xB2.
    // A byte missing here is dropped as noise, with 300 ms after it: the
    // pendant's job Stop (0x8B) did nothing until it was added.
    bool plausible = (c >= 0x20 && c < 0x7f) || c == '\r' || c == '\n' || c == '\t' || c == 0x11 || c == 0x13 || c == 0x18 ||
                     c == 0x0c || c == 0x85 || c == 0x8b || (c >= 0x90 && c <= 0x9e) || c == 0xa0 || c == 0xa1 || c == 0xb2;
    if (!plausible) {
        ++_noise;
    }
    return !plausible;
}

bool UartChannel::lineComplete(char* line, char c) {
    if (_lineedit->step(c)) {
        ++_lines;
        _last_rx_ms = millis();
        _rx_seen    = true;
        _peer_spoke     = true;
        _linelen        = _lineedit->finish();
        _line[_linelen] = '\0';
        // From an IO16 come only "(EXP,...)" and "[DPC:...]": anything else is noise
        if (peer() == Peer::Expander && _linelen && _line[0] != '(' && _line[0] != '[') {
            ++_peerDropped;
            _linelen = 0;
            return false;
        }
        strcpy(line, _line);
        if (_rt_guard) {
            linklog_add("IN", _line, _linelen);
        }
        if (_trace) {
            std::string t = "[MSG:PND> ";
            t += _line;
            t += "]\r\n";
            allChannels.print_except(t.c_str(), this);
        }
        _linelen = 0;
        return true;
    }
    return false;
}

int UartChannel::read() {
    if (off()) {
        return -1;
    }
    int c;
    for (;;) {
        c = _uart->read();
        if (c < 0) {
            return c;
        }
        bool noise = note_rx(c);
        if (!_rt_guard) {
            break;
        }
        uint32_t now = millis();
        if (noise) {
            // Drop the rest of the burst too: some of its bytes look like
            // realtime commands ('!', 0x18...).
            if ((int32_t)(_quarantine_until - now) <= 0) {
                char m[24];
                int  n = snprintf(m, sizeof(m), "noise 0x%02x, 300 ms dropped", c & 0xff);
                linklog_add("IN", m, n);
            }
            _quarantine_until = now + 300;
        }
        if (noise || (int32_t)(_quarantine_until - now) > 0) {
            ++_rx_dropped;
            continue;
        }
        if (c == 0x18 || c == '!' || c == '~' || c >= 0x80) {  // realtime commands (not '?' / XON polls)
            char m[12];
            int  n = snprintf(m, sizeof(m), "RT 0x%02x", c & 0xff);
            linklog_add("IN", m, n);
        }
        break;
    }
    if (c == 0x11) {
        // 0x11 is XON.  If we receive that, it is a request to use software flow control
        // 0 0 means use default values from uart.cpp
        // Not on the TabUI pendant: it never throttles us (it buffers in RAM),
        // and with flow control on, one 0x13 (XOFF) from line noise - pendant
        // reboot, cable plugged in - paused our transmitter for good: writes
        // to this UART then block forever and take the polling task, and with
        // it every channel, down ("board stops responding").
        if (!_rt_guard && !_monitor) {
            _uart->setSwFlowControl(true, 0, 0);
        }
        return -1;
    }
    return c;
}

void UartChannel::set_ignored(bool on) {
    if (on == _ignored) {
        return;
    }
    _ignored = on;
    if (!on) {
        flushRx();  // what waited in the driver meanwhile is old: never run it
    }
}

void UartChannel::set_rt_guard(bool on) {
    if (on && !_rt_guard && _uart) {
        // Release a transmitter an XOFF may already have paused, then turn
        // flow control off (in this order: force-XON touches the flow-control
        // enable bit, so it must not be the last word).
        _uart->forceXon();
        _uart->setSwFlowControl(false, 0, 0);
    }
    _rt_guard = on;
}

void UartChannel::flushRx() {
    if (off()) {
        return;
    }
    _uart->flushRx();
    Channel::flushRx();
}

size_t UartChannel::timedReadBytes(char* buffer, size_t length, TickType_t timeout) {
    size_t remlen = length;

    // It is likely that _queue will be empty because timedReadBytes() is only
    // used in situations where the UART is not receiving GCode commands
    // and Grbl realtime characters.
    uint8_t queued = 0;
    while (remlen && try_pop_queued_byte(queued)) {
        *buffer++ = queued;
        --remlen;
    }

    auto thislen = off() ? 0 : _uart->timedReadBytes(buffer, remlen, timeout);
    remlen -= thislen;

    return length - remlen;
}

void UartChannel::out(const std::string& s, const char* tag) {
    log_stream(*this, "[" << tag << s);
}

void UartChannel::out_acked(const std::string& s, const char* tag) {
    log_stream(*this, "[" << tag << s);
}

void UartChannel::beginJSON(const char* json_tag) {
    //    out_acked(json_tag, "JSONBEGIN:");
}
void UartChannel::endJSON(const char* json_tag) {
    //    out_acked(json_tag, "JSONEND:");
}

void UartChannel::registerEvent(pinnum_t pinnum, InputPin* obj) {
    Channel::registerEvent(pinnum, obj);  // Establish the handler function first
    _uart->registerInputPin(pinnum, obj);
}

bool UartChannel::setAttr(pinnum_t index, bool* value, const std::string& attrString) {
    if (!sendAcked(attrString, 75)) {
        return false;
    }
    _setup.push_back(attrString);
    _crc = ExpanderMonitor::crc16(_crc, "[EXP:" + attrString + "]");
    return true;
}


// Sends [EXP:<s>] and waits up to about timeout_ms for the expander's ACK
// (true) or NAK (false).  At startup and on the polling task this polls the
// channel itself; on any other task the polling task reads the answer, and
// polling here as well would have two tasks decoding the same bytes.
bool UartChannel::sendAcked(const std::string& s, uint32_t timeout_ms) {
    if (!_uart) {
        return false;
    }
    const bool poll_here = !pollingTask || xTaskGetCurrentTaskHandle() == pollingTask;
    _ackwait             = 1;
    out(s, "EXP:");
    for (uint32_t i = 0; i < timeout_ms; i++) {
        if (poll_here) {
            pollLine(nullptr);
        }
        if (_ackwait < 1) {
            return _ackwait == 0;
        }
        delay_ms(1);
    }
    _ackwait = 0;
    log_error("IO Expander is unresponsive");
    return false;
}
