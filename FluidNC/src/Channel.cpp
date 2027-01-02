// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Channel.h"
#include "Driver/Console.h"
#include "Report.h"                 // report_gcode_modes
#include "Machine/MachineConfig.h"  // config
#include "ExpanderMonitor.h"
#include "RealtimeCmd.h"            // execute_realtime_command
#include "Limit.h"
#include "Logging.h"
#include "Job.h"
#include "Protocol.h"  // poll_task_drain_one_message()
#include "State.h"     // state_is: no waiting for log room while moving
#include <atomic>
#include <cstring>
#include <string>
#include <string_view>
#include <algorithm>

namespace {
    constexpr TickType_t message_queue_retry_ticks = 10;
    constexpr uint32_t   message_queue_max_retries = 25;

    std::atomic<uint32_t> log_dropped { 0 };

    bool enqueue_log_message(LogMessage& msg) {
        if (!message_queue) {
            return false;
        }

        // With the queue full (128 waiting) a log call used to wait up to
        // 25 x 10 ticks. On the protocol task during a job that is 250 ms
        // without planning - the moves run dry. While the machine is not
        // at rest nobody waits: one try, and a message that does not fit is
        // dropped, counted and reported (log_messages_dropped()).
        bool     at_rest = state_is(State::Idle) || state_is(State::Alarm) || state_is(State::Critical) || state_is(State::ConfigAlarm) || state_is(State::Sleep);
        uint32_t tries   = at_rest ? message_queue_max_retries : 1;
        TickType_t wait  = at_rest ? message_queue_retry_ticks : 0;

        for (uint32_t attempt = 0; attempt < tries; ++attempt) {
            if (xQueueSend(message_queue, &msg, wait)) {
                return true;
            }
            // If this is the polling task, it is also the drainer: blocking on
            // the queue it is supposed to empty would deadlock.  Ship one
            // queued message ourselves to make room, then retry immediately.
            if (poll_task_drain_one_message()) {
                if (xQueueSend(message_queue, &msg, 0)) {
                    return true;
                }
            }
        }

        log_dropped.fetch_add(1);
        return false;
    }
}

uint32_t log_messages_dropped() {
    return log_dropped.load();
}

Channel::Channel(const std::string& name, bool addCR) : _name(name), _linelen(0), _addCR(addCR) {}
Channel::Channel(const char* name, bool addCR) : _name(name), _linelen(0), _addCR(addCR) {}
Channel::Channel(const char* name, objnum_t num, bool addCR) : _name(name) {
    _name += std::to_string(num);
    _linelen = 0;
    _addCR   = addCR;
}

bool Channel::try_acquire_log_ref() {
    if (_closing.load(std::memory_order_acquire)) {
        return false;
    }

    _queued_log_refs.fetch_add(1, std::memory_order_acq_rel);
    if (_closing.load(std::memory_order_acquire)) {
        _queued_log_refs.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }

    return true;
}

void Channel::release_log_ref() {
    _queued_log_refs.fetch_sub(1, std::memory_order_acq_rel);
}

bool Channel::try_acquire_processing_ref() {
    if (_closing.load(std::memory_order_acquire)) {
        return false;
    }

    _processing_refs.fetch_add(1, std::memory_order_acq_rel);
    if (_closing.load(std::memory_order_acquire)) {
        _processing_refs.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }

    return true;
}

void Channel::release_processing_ref() {
    _processing_refs.fetch_sub(1, std::memory_order_acq_rel);
}

void Channel::begin_closing() {
    _closing.store(true, std::memory_order_release);
}

bool Channel::is_closing() const {
    return _closing.load(std::memory_order_acquire);
}

uint32_t Channel::pending_log_refs() const {
    return _queued_log_refs.load(std::memory_order_acquire);
}

uint32_t Channel::pending_processing_refs() const {
    return _processing_refs.load(std::memory_order_acquire);
}

void Channel::pause() {
    _paused = true;
}

void Channel::resume() {
    _paused = false;
}

void Channel::seeResets() {
    const uint32_t n = protocol_reset_count();
    if (_resetsSeen.exchange(n) == n) {
        return;
    }
    xSemaphoreTake(_queue_mutex, portMAX_DELAY);
    while (_queue.size()) {
        _queue.pop();
    }
    _queue_newlines      = 0;
    _queue_lastCR        = false;
    _pop_lastCR          = false;
    _queue_at_line_start = true;
    _queue_discarding    = false;
    xSemaphoreGive(_queue_mutex);
}

void Channel::flushRx() {
    _linelen   = 0;
    _lastWasCR = false;
    xSemaphoreTake(_queue_mutex, portMAX_DELAY);
    while (_queue.size()) {
        _queue.pop();
    }
    _queue_newlines        = 0;
    _queue_lastCR          = false;
    _pop_lastCR            = false;
    _queue_at_line_start   = true;
    _queue_discarding      = false;
    _queue_overflow_logged = false;
    xSemaphoreGive(_queue_mutex);
    // System-wide safety net, not the primary mechanism (see pollLine()'s
    // comment on _pending_ack for that): this channel's outstanding line, if
    // any, is moot after a reset -- whatever would have eventually acked it
    // is gone too. Called via allChannels.flushRx() from
    // protocol_do_soft_restart(), so any channel that somehow ended up
    // pending-ack-gated survives at most until the next reset regardless of
    // how it got that way.
    _pending_ack.store(false, std::memory_order_release);
}

// Enqueue one non-realtime byte.  Drop policy is whole-line: if a new line
// starts while _queue is already at _queue_limit, the whole line is discarded
// through its newline.  A line already in progress finishes, so _queue never
// holds a partial line.  Worst-case size is _queue_limit + one maxLine line.
void Channel::discard_input(uint32_t quiet_ms, const char* why) {
    _discardWhy = why;
    _discardLastMs.store(millis());
    _discardPacketMs.store(millis());
    _discardCount.store(0);
    _discardStart.store(true);
    _discardQuietMs.store(quiet_ms ? quiet_ms : 1);
}

void Channel::queue_push(uint8_t byte) {
    if (discard_byte(byte)) {
        return;
    }
    bool is_newline = byte == '\n' || byte == '\r';
    bool log_now    = false;

    xSemaphoreTake(_queue_mutex, portMAX_DELAY);
    if (_queue_discarding) {
        if (is_newline) {
            _queue_discarding    = false;  // over-limit line consumed; re-check at the next one
            _queue_at_line_start = true;
        }
    } else if (_queue_at_line_start && _queue.size() >= _queue_limit) {
        // No room for another line.  A newline here is an empty line - drop it
        // and stay at a line boundary so the next line gets a fresh check;
        // otherwise discard the whole incoming line through its newline.
        if (!is_newline) {
            _queue_discarding    = true;
            _queue_at_line_start = false;
        }
        log_now                = !_queue_overflow_logged;
        _queue_overflow_logged = true;
    } else {
        _queue.push(byte);
        _queue_at_line_start = is_newline;
        if (byte == '\r' || (byte == '\n' && !_queue_lastCR)) {
            _queue_newlines++;  // a line end as lineComplete() sees it: CR, LF or CR-LF
        }
        _queue_lastCR = byte == '\r';
    }
    xSemaphoreGive(_queue_mutex);

    if (log_now) {
        log_debug("Input queue full on " << _name << "; dropping lines");
    }
}

size_t Channel::queued_bytes() const {
    xSemaphoreTake(_queue_mutex, portMAX_DELAY);
    auto size = _queue.size();
    xSemaphoreGive(_queue_mutex);
    return size;
}

size_t Channel::lines_received() const {
    xSemaphoreTake(_queue_mutex, portMAX_DELAY);
    size_t n = _queue_newlines + (_queue_at_line_start ? 0 : 1);
    xSemaphoreGive(_queue_mutex);
    return n + (_linelen ? 1 : 0);
}

bool Channel::try_pop_queued_byte(uint8_t& byte) {
    xSemaphoreTake(_queue_mutex, portMAX_DELAY);
    if (_queue.empty()) {
        xSemaphoreGive(_queue_mutex);
        return false;
    }
    byte = _queue.front();
    _queue.pop();
    if ((byte == '\r' || (byte == '\n' && !_pop_lastCR)) && _queue_newlines) {
        _queue_newlines--;
    }
    _pop_lastCR = byte == '\r';
    if (_queue.empty()) {
        _queue_newlines        = 0;
        // Fully drained: reset framing state and re-arm the overflow warning.
        _queue_at_line_start   = true;
        _queue_discarding      = false;
        _queue_overflow_logged = false;
    }
    xSemaphoreGive(_queue_mutex);
    return true;
}

bool Channel::lineComplete(char* line, char ch) {
    // The objective here is to treat any of CR, LF, or CR-LF
    // as a single line ending.  When we see CR, we immediately
    // complete the line, setting a flag to say that the last
    // character was CR.  When we see LF, if the last character
    // was CR, we ignore the LF because the line has already
    // been completed, otherwise we complete the line.
    if (ch == '\n') {
        if (_lastWasCR) {
            _lastWasCR = false;
            return false;
        }
        // if (_discarding) {
        //     _linelen = 0;
        //     _discarding = false;
        //     return nullptr;
        // }

        // Return the complete line
        _line[_linelen] = '\0';
        strcpy(line, _line);
        _linelen = 0;
        return true;
    }
    _lastWasCR = ch == '\r';
    if (_lastWasCR) {
        // Return the complete line
        _line[_linelen] = '\0';
        strcpy(line, _line);
        _linelen = 0;
        return true;
    }
    if (ch == '\b') {
        // Simple editing for interactive input - backspace erases
        if (_linelen) {
            --_linelen;
        }
        return false;
    }
    if (_linelen < (Channel::maxLine - 1)) {
        _line[_linelen++] = ch;
    } else {
        //  report_status_message(Error::Overflow, this);
        // _linelen = 0;
        // Probably should discard the rest of the line too.
        // _discarding = true;
    }
    return false;
}

uint32_t Channel::setReportInterval(uint32_t ms) {
    uint32_t actual = ms;
    if (actual) {
        actual = std::max(actual, uint32_t(50));
    }
    _reportInterval = actual;
    _nextReportTime = int32_t(xTaskGetTickCount());
    _lastTool       = 255;  // Force GCodeState report
    return actual;
}
static bool motionState() {
    return state_is(State::Cycle) || state_is(State::Homing) || state_is(State::Jog);
}

void Channel::autoReportGCodeState() {
    // When moving, we suppress $G reports in which the only change is the motion mode
    // (e.g. G0/G1/G2/G3 changes) because rapid-fire motion mode changes are fairly common.
    // We would rather not issue a $G report after every GCode line.
    // Similarly, F and S values can change rapidly, especially in laser programs.
    // F and S values are also reported in ? status reports, so they will show up
    // at the chosen periodic rate there.
    if (motionState()) {
        // Force the compare to succeed if the only change is the motion mode
        _lastModal.motion = gc_state.modal.motion;
    }
    if (memcmp(&_lastModal, &gc_state.modal, sizeof(_lastModal)) || _lastTool != gc_state.selected_tool ||
        (!motionState() && (_lastSpindleSpeed != gc_state.spindle_speed || _lastFeedRate != gc_state.feed_rate))) {
        report_gcode_modes(*this);
        memcpy(&_lastModal, &gc_state.modal, sizeof(_lastModal));
        _lastTool         = gc_state.selected_tool;
        _lastSpindleSpeed = gc_state.spindle_speed;
        _lastFeedRate     = gc_state.feed_rate;
    }
}
void Channel::autoReport() {
    if (_reportInterval) {
        const char* stateName = state_name();
        const bool  due       = (motionState() || _report_when_idle) && (int32_t(xTaskGetTickCount()) - _nextReportTime) >= 0;
        const bool  event     = _reportOvr || _reportWco || _reportState || _lastPinString != report_pin_string ||
                         (_lastJobActive != Job::active()) || _lastExpVersion != expander_report_version();
        // Events (a state change above all) report at once, but not more than
        // every REPORT_EVENT_MIN_MS: short handwheel jogs flipped Jog/Idle
        // dozens of times a second and every flip sent a report to every
        // channel, flooding the WebSocket. A held-back event stays pending
        // and goes out within that time, so the last state is always sent.
        const bool spaced = (int32_t(xTaskGetTickCount()) - _lastReportTick) >= (int32_t)pdMS_TO_TICKS(REPORT_EVENT_MIN_MS);
        if (due || (event && spaced)) {
            _lastReportTick = xTaskGetTickCount();
            _reportState = false;
            if (_reportOvr) {
                report_ovr_counter = 0;
                _reportOvr         = false;
            }
            if (_reportWco) {
                report_wco_counter = 0;
                _reportWco         = false;
            }
            _lastPinString = report_pin_string;
            _lastJobActive = Job::active();
            _lastExpVersion = expander_report_version();

            _nextReportTime = xTaskGetTickCount() + _reportInterval;
            report_realtime_status(*this);
        }
        if (_reportNgc != CoordIndex::End) {
            report_ngc_coord(_reportNgc, *this);
            _reportNgc = CoordIndex::End;
        }
        autoReportGCodeState();
    }
}

std::map<int, InputPin*> Channel::_virtual_pins;

void Channel::pin_event(pinnum_t pinnum, bool active) {
    InputPin* input_pin = nullptr;
    if (auto it = _pins.find(pinnum); it != _pins.end()) {
        input_pin = it->second;
    } else if (auto it = _virtual_pins.find(pinnum); it != _virtual_pins.end()) {
        input_pin = it->second;
    }
    if (input_pin) {
        protocol_send_event(active ? &pinActiveEvent : &pinInactiveEvent, input_pin);
    } else {
        log_error("Unregistered event from channel pin " << (int)pinnum);
    }
}

void Channel::handleRealtimeCharacter(uint8_t ch) {
    uint32_t cmd = 0;

    if ((ch & 0xf8) == 0xf8) {
        // 0xf8-0xff are not valid UTF-8 byte but can appear under some
        // glitch conditions.
        return;
    }
    const Peer who = peer();
    if (who != Peer::Any) {
        // An IO16 sends its inputs and its state as characters of 2 and 3 bytes.
        // With one byte lost (its power goes off, noise on the cable) the others
        // were taken as single GRBL commands: safety door, reset alarm, a macro,
        // soft stop, overrides - 71 % of its state characters without their
        // first byte (bench 29 Dec 2026: Door when the IO16 lost its power).
        if (_utf8.idle() && ch >= 0x80 && ch < 0xc0) {
            ++_peerDropped;
            return;
        }
        int r = _utf8.decode(ch, cmd);
        if (r == -1) {  // the last character was cut: this byte may start the next one
            ++_peerDropped;
            if (ch >= 0x80 && ch < 0xc0) return;
            r = _utf8.decode(ch, cmd);
        }
        if (r != 1) return;
        const bool io = cmd == PinACK || cmd == PinNAK || cmd == PinRST || (cmd >= PinLowFirst && cmd < PinHighLast) ||
                        ExpanderMonitor::isFrame(cmd);
        if (!io && who != Peer::ExpanderCommands) {
            ++_peerDropped;
            return;
        }
    }
    int res = who == Peer::Any ? _utf8.decode(ch, cmd) : 1;
    if (res == -1) {
        // This can be caused by line noise on an unpowered pendant
        log_debug("UTF8 decoding error " << to_hex(ch) << " " << to_hex(cmd));
        _active = false;
        return;
    }
    if (res == 0) {
        return;
    }
    // Otherwise res==1 and we have decoded a sequence so proceed

    _active = true;
    if (cmd == PinACK) {
        _ackwait = 0;
        return;
    }
    if (cmd == PinNAK) {
        log_verbose("NAK");
        _ackwait = -1;
        return;
    }
    if (cmd == PinRST) {
        _ackwait = -1;
        expanderRestarted();
        return;
    }
    if (cmd >= PinLowFirst && cmd < PinLowLast) {
        pin_event(cmd - PinLowFirst, false);
        return;
    }
    if (cmd >= PinHighFirst && cmd < PinHighLast) {
        pin_event(cmd - PinHighFirst, true);
        return;
    }
    if (ExpanderMonitor::isFrame(cmd) && expanderFrame(cmd)) {
        return;
    }
    execute_realtime_command(static_cast<Cmd>(cmd), *this);
}

void Channel::push(uint8_t byte) {
    _rxSeen.store(true, std::memory_order_relaxed);  // dpCREATOR: jog keep-alive (Jog.h)
    if (discard_byte(byte)) {
        return;
    }
    if (is_realtime_command(byte)) {
        handleRealtimeCharacter(byte);
    } else {
        queue_push(byte);
    }
}
static int  _cnt = 10;
Error       Channel::pollLine(char* line) {
    if (_paused) {
        return Error::Ok;
    }
    // While the line most recently returned is still awaiting ack() (see
    // _pending_ack's declaration), behave as though called with line ==
    // nullptr regardless of what the caller actually passed: realtime
    // characters still work below, but no new line is completed -- other
    // bytes queue in _queue instead, to be consumed once the ack arrives and
    // this channel is polled with a real buffer again.
    char* effective_line = _pending_ack.load(std::memory_order_acquire) ? nullptr : line;
    handle();
    if (_discardQuietMs.load(std::memory_order_relaxed)) {
        if (_discardStart.exchange(false)) {
            flushRx();  // a line half read from it goes too
            log_warn(name() << ": binary data (" << _discardWhy << ") - its input is thrown away until it stops");
        }
        int32_t c;
        while ((c = read()) >= 0) {
            discard_byte(c);
        }
        uint32_t now = millis();
        // Until quiet - or, when what keeps coming has no XMODEM packet start
        // in it for DISCARD_MAX_MS, until then (an IO16 on this port)
        if (now - _discardLastMs.load() < _discardQuietMs.load() && now - _discardPacketMs.load() < DISCARD_MAX_MS) {
            return Error::NoData;
        }
        _discardQuietMs.store(0);
        flushRx();
        log_warn(name() << ": " << _discardCount.load() << " bytes thrown away; read as commands again");
        return Error::NoData;
    }
    while (1) {
        if (_cnt) {
            --_cnt;
        }
        int32_t ch = -1;
        uint8_t queued = 0;
        if (effective_line && try_pop_queued_byte(queued)) {
            ch = queued;
        } else {
            ch = read();
            if (ch < 0) {
                break;
            }
            _rxSeen.store(true, std::memory_order_relaxed);  // dpCREATOR: jog keep-alive (Jog.h)
        }
        _active = true;
        if (realtimeOkay(ch) && is_realtime_command(ch)) {
            handleRealtimeCharacter((uint8_t)ch);
            continue;
        }
        if (!effective_line) {
            queue_push((uint8_t)ch);
            continue;
        }
        // Fall through if line is non-null and it is not a realtime character

        if (_cnt) {
            --_cnt;
        }

        // SOH / STX at the start of a line: an XMODEM packet with no transfer
        // running (a held channel is not polled). No command starts with
        // them; the text inside the packets would run as G-code.
        // Not from an IO16: it sends no files, and its inputs would be cut off.
        if ((ch == 0x01 || ch == 0x02) && _linelen == 0 && peer() != Peer::Expander) {
            discard_input(XMODEM_QUIET_MS, "an XMODEM packet without a transfer");
            return Error::NoData;
        }

        if (lineComplete(effective_line, ch)) {
            _pending_ack.store(true, std::memory_order_release);
            return Error::Ok;
        }
    }
    if (_active) {
        autoReport();
    }
    return Error::NoData;
}

void Channel::out(const char* s, const char* tag) {
    sendLine(MsgLevelNone, s);
}

void Channel::out(const std::string& s, const char* tag) {
    sendLine(MsgLevelNone, s);
}

void Channel::out_acked(const std::string& s, const char* tag) {
    out(s, tag);
}

void Channel::ready() {}

void Channel::expanderRestarted() {
    send_alarm(ExecAlarm::ExpanderReset);
}

void Channel::registerEvent(pinnum_t pinnum, InputPin* obj) {
    _pins[pinnum] = obj;
}

void Channel::registerVirtualPin(pinnum_t pinnum, InputPin* obj) {
    _virtual_pins[pinnum] = obj;
}

void Channel::ack(Error status) {
    _pending_ack.store(false, std::memory_order_release);
    if (status == Error::Ok) {
        sendLine(MsgLevelNone, "ok");
        return;
    }
    // With verbose errors, the message text is displayed instead of the number.
    // Grbl 0.9 used to display the text, while Grbl 1.1 switched to the number.
    // Many senders support both formats.
    {
        LogStream msg(*this, "error:");
        msg << static_cast<int>(status);
    }
    if (config->_verboseErrors) {
        log_error_to(*this, errorString(status));
    }
}

void Channel::print_msg(MsgLevel level, const char* msg) {
    if (_message_level >= level) {
        // One write for the line and its newline. Two writes let a line that
        // another task printed at that moment (a broadcast [MSG:...], a $Health
        // answer) land between them: "ok[MSG:Prepared:none:]". The pendant then
        // never saw its "ok", its command queue waited for good, and Prepare,
        // Run, Stop and Discard on it did nothing (bench, 20 Dec 2026).
        size_t n = strlen(msg);
        char   b[192];
        if (n + 1 <= sizeof(b)) {
            memcpy(b, msg, n);
            b[n] = '\n';
            write(reinterpret_cast<const uint8_t*>(b), n + 1);
        } else {
            std::string s(msg, n);
            s += '\n';
            write(reinterpret_cast<const uint8_t*>(s.data()), s.size());
        }
    }
}

// This overload is used primarily with fixed string
// values.  It sends a pointer to the string whose
// memory does not need to be reclaimed later.
// This is the most efficient form, but it only works
// with fixed messages.
std::atomic<TaskHandle_t> Channel::_directOutputTask { nullptr };

void Channel::sendLine(MsgLevel level, const char* line) {
    if (directOutput()) {
        if (!_closing.load(std::memory_order_acquire)) {
            print_msg(level, line);
        }
        return;
    }
    if (outputTask && try_acquire_log_ref()) {
        LogMessage msg { this, (void*)line, level, false };
        if (!enqueue_log_message(msg)) {
            release_log_ref();
        }
    } else {
        if (!_closing.load(std::memory_order_acquire)) {
            print_msg(level, line);
        }
    }
}

// This overload is used primarily with log_*() where
// a std::string is dynamically allocated with "new",
// and then extended to construct the message.  Its
// pointer is sent to the output task, which sends
// the message to the output channel and then "delete"s
// the pointer to reclaim the memory.
// This form has intermediate efficiency, as the string
// is allocated once and freed once.
void Channel::sendLine(MsgLevel level, const std::string* line) {
    if (directOutput()) {
        if (!_closing.load(std::memory_order_acquire)) {
            print_msg(level, line->c_str());
        }
        delete line;
        return;
    }
    if (outputTask && try_acquire_log_ref()) {
        LogMessage msg { this, (void*)line, level, true };
        if (!enqueue_log_message(msg)) {
            release_log_ref();
            delete line;
        }
    } else {
        if (!_closing.load(std::memory_order_acquire)) {
            print_msg(level, line->c_str());
        }
        delete line;
    }
}

// This overload is used for many miscellaneous messages
// where the std::string is allocated in a code block and
// then extended with various information.  This send_line()
// copies that string to a newly allocated one and sends that
// via the std::string* version of send_line().  The original
// string is freed by the caller sometime after send_line()
// returns, while the new string is freed by the output task
// after the message is forwarded to the output channel.
// This is the least efficient form, requiring two strings
// to be allocated and freed, with an intermediate copy.
// It is used only rarely.
void Channel::sendLine(MsgLevel level, const std::string& line) {
    if (outputTask && !directOutput()) {
        sendLine(level, new std::string(line));
    } else {
        print_msg(level, line.c_str());
    }
}

bool Channel::is_visible(const std::string& stem, std::string extension, bool isdir) {
    if (stem.length() && stem[0] == '.') {
        // Exclude hidden files and directories
        return false;
    }
    if (stem == "System Volume Information") {
        // Exclude a common SD card metadata subdirectory
        return false;
    }
    if (isdir) {
        return true;
    }

    // Convert extension to canonical lower case format
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return ::tolower(c); });

    // common gcode extensions
    std::string_view extensions(".g .gc .gco .gcode .nc .ngc .ncc .txt .cnc .tap");
    size_t           pos = 0;
    while (extensions.length()) {
        auto             next_pos       = extensions.find_first_of(' ', pos);
        std::string_view next_extension = extensions.substr(0, next_pos);
        if (extension == next_extension) {
            return true;
        }
        if (next_pos == extensions.npos) {
            break;
        }
        extensions.remove_prefix(next_pos + 1);
    }
    return false;
}

void Channel::writeUTF8(uint32_t code) {
    // One write: a status line written by another task between the bytes of
    // a codepoint (a pin command to an IO16) would break both
    auto v = _utf8.encode(code);
    write(v.data(), v.size());
}
