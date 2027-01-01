// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "../TimeStamp.h"
#include "DpcUpdate.h"
#include "DpcUpSender.h"

#include "Config.h"
#include "Channel.h"
#include "FluidPath.h"
#include "DpcoreVersion.h"
#include "FwUpdate.h"
#include "FwUpdateKey.h"
#include "GCode.h"
#include "Job.h"
#include "Logging.h"
#include "NutsBolts.h"
#include "Machine/MachineConfig.h"
#include "Module.h"
#include "PendantLink.h"
#include "Recovery.h"
#include "Report.h"
#include "Serial.h"
#include "Settings.h"
#include "System.h"
#include "UartChannel.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#ifdef ARDUINO_ARCH_ESP32
#    include <mbedtls/pk.h>
#    include <esp_mac.h>
#endif

namespace DpcUpdate {
    using DpcUp::field;
    using DpcUp::hex;
    using DpcUp::Image;
    using DpcUp::Io;
    using DpcUp::Link;
    using DpcUp::parseVersion;
    using DpcUp::Progress;
    using DpcUp::Sha256;
    using DpcUp::stateName;
    using DpcUp::transfer;
    using DpcUp::unbase64;
    using DpcUp::unhex;
    using UState = DpcUp::State;  // FluidNC has its own State (Idle, Alarm...)

    namespace {
        // ---------------------------------------------------------------- ports
        // "uart1" = the UART of a uart_channel (pendant: uart_channel1 on UART1;
        // IO16: on UART0); "uart0.slave" = an IO16 slave behind its master.
        UartChannel* channelOf(const std::string& port) {
            if (!config || port.compare(0, 4, "uart")) {
                return nullptr;
            }
            int n = atoi(port.c_str() + 4);
            for (auto* ch : config->_uart_channels) {
                if (ch && ch->uart() && ch->uart()->configured() && (int)ch->uart_num() == n) {
                    return ch;
                }
            }
            return nullptr;
        }
        std::string portOf(UartChannel* ch) { return "uart" + std::to_string(ch->uart_num()); }
        UartChannel* asUart(Channel& c) {
            if (!config) {
                return nullptr;
            }
            for (auto* ch : config->_uart_channels) {
                if (ch && static_cast<Channel*>(ch) == &c) {
                    return ch;
                }
            }
            return nullptr;
        }

        // ---------------------------------------------------------------- inventory
        struct Dev {
            std::string port;    // uart1, uart0, uart0.slave
            std::string fields;  // the HELLO's key=value fields
            uint32_t    seenMs = 0;
        };
        std::mutex       _devMtx;
        std::vector<Dev> _devs;
        uint32_t         _helloAskedMs = 0;

        void storeHello(const std::string& port, const std::string& fields) {
            std::lock_guard<std::mutex> l(_devMtx);
            for (auto& d : _devs) {
                if (d.port == port) {
                    d.fields = fields, d.seenMs = stamp_ms(millis());
                    return;
                }
            }
            _devs.push_back({ port, fields, stamp_ms(millis()) });
        }
        bool devFields(const std::string& port, std::string& fields) {
            std::lock_guard<std::mutex> l(_devMtx);
            for (auto& d : _devs) {
                if (d.port == port) {
                    fields = d.fields;
                    return true;
                }
            }
            return false;
        }

        // Written by the polling task only (it also writes the status reports
        // to these channels): other tasks ask through these flags.
        std::atomic<uint32_t> _askMask { 0 };  // bit n: ask the channel on UART n
        void askHelloNow(UartChannel* ch) {
            if (ch && !ch->detached()) {
                const char* q = "[DPC:HELLO?]\n";
                ch->write((const uint8_t*)q, strlen(q));
            }
        }
        void askHello(UartChannel* ch) {
            if (ch) {
                _askMask |= 1u << (ch->uart_num() & 31);
            }
        }
        void askAll() {
            _helloAskedMs = stamp_ms(millis());
            _askMask      = 0xFFFFFFFFu;
        }
        void askPending() {  // polling task
            uint32_t m = _askMask.exchange(0);
            if (!m || !config) {
                return;
            }
            for (auto* ch : config->_uart_channels) {
                if (ch && ch->uart() && ch->uart()->configured() && (m & (1u << (ch->uart_num() & 31)))) {
                    askHelloNow(ch);
                }
            }
        }

        std::string jstr(const std::string& s) {
            std::string o = "\"";
            for (char c : s) {
                if (c == '"' || c == '\\') {
                    o += '\\';
                }
                if ((unsigned char)c >= 0x20) {
                    o += c;
                }
            }
            return o + "\"";
        }

        // ---------------------------------------------------------------- the update job
        struct UpdJob {
            std::string port, file;
            std::string meta_hw, meta_version, sig;
            int         devType = 0;
            uint32_t    size    = 0;
            uint8_t     sha[32];
        };
        std::atomic<bool> _busy { false };
        std::atomic<bool> _abort { false };
        std::mutex        _stMtx;
        std::string       _stPort, _stFile, _stDetail, _stVersion;
        UState            _stState   = UState::Done;
        uint32_t          _stDone    = 0, _stTotal = 0;
        bool              _stEver    = false;
        bool              _rebootReq = false;
        uint32_t          _lastShown = 0;
        UState            _lastShownState = UState::Done;
        int               _lastPct = -1;

        // [DPC:UPD port=.. state=.. pct=..] to every channel. Through the log
        // queue (LogStream): this runs on the update task, and the polling task
        // writes to the same channels.
        void announce(bool force = false) {
            std::string line;
            {
                std::lock_guard<std::mutex> l(_stMtx);
                int pct = _stTotal ? (int)((uint64_t)_stDone * 100 / _stTotal) : 0;
                uint32_t now = millis();
                if (!force && _stState == _lastShownState && (pct == _lastPct || now - _lastShown < 500)) {
                    return;
                }
                _lastShown = now, _lastShownState = _stState, _lastPct = pct;
                line = "port=" + _stPort + " state=" + stateName(_stState) + " pct=" + std::to_string(pct) + " file=" + (_stFile.empty() ? "-" : _stFile) +
                       " version=" + (_stVersion.empty() ? "-" : _stVersion);
                if (!_stDetail.empty()) {
                    std::string d = _stDetail;
                    for (char& c : d) {
                        if (c == ' ') {
                            c = '_';
                        }
                    }
                    line += " detail=" + d;
                }
                if (_rebootReq && _stState == UState::Done) {
                    line += " restart=1";
                }
            }
            LogStream ss(MsgLevelNone, "[DPC:UPD ");  // closed with "]"
            ss << line;
        }
        void setState(UState s, const std::string& detail = "") {
            {
                std::lock_guard<std::mutex> l(_stMtx);
                _stState = s, _stDetail = detail;
            }
            announce(true);
        }

        // Read text lines from the detached UART until `match` starts one, or timeout
        bool waitLine(Uart* u, const char* match, std::string& got, uint32_t ms) {
            std::string cur;
            uint32_t    start = millis();
            while (millis() - start < ms) {
                char   c;
                size_t n = u->timedReadBytes(&c, 1, pdMS_TO_TICKS(20));
                if (!n) {
                    continue;
                }
                if (c == '\n' || c == '\r') {
                    if (!cur.empty() && cur.compare(0, strlen(match), match) == 0) {
                        got = cur;
                        return true;
                    }
                    cur.clear();
                } else if (cur.size() < 200) {
                    cur += c;
                }
            }
            return false;
        }

        bool readMeta(const std::string& file, UpdJob& j, std::string& err);

        // Machine state the update needs (DPC-UP/1 section 7)
        const char* refusal() {
            if (!(state_is(State::Idle) || state_is(State::Alarm) || state_is(State::Critical) || state_is(State::ConfigAlarm))) {
                return "the machine is not Idle";
            }
            if (Job::active()) {
                return "a job is loaded or running";
            }
            if (recov_pending()) {
                return "an interrupted job is kept: resume or discard it first";
            }
            if (gc_state.modal.spindle != SpindleState::Disable) {
                return "the spindle / laser is on";
            }
            if (config->_userOutputs && config->_userOutputs->keptOn() >= 0) {
                return "an output that holds the work (keep_on) is on and would go off: switch it off first";
            }
            return nullptr;
        }

        void runJob(UpdJob* j) {
            std::unique_ptr<UpdJob> own(j);
            std::string          base = j->port.substr(0, j->port.find('.'));
            bool                 slave = j->port.size() > base.size();
            UartChannel*         ch    = channelOf(base);
            std::string          err, fields, oldFw;
            devFields(j->port, fields);
            oldFw = field(fields, "fw");
            bool recoveryMode = field(fields, "mode") == "recovery";

            // the image again, as it is now on the card / flash
            setState(UState::Checking);
            {
                FILE* f = fopen(j->file.c_str(), "rb");
                if (!f) {
                    setState(UState::Failed, "can't open the staged file");
                    _busy = false;
                    return;
                }
                Sha256  h;
                uint8_t b[1024];
                size_t  n, total = 0;
                while ((n = fread(b, 1, sizeof(b), f)) > 0) {
                    h.update(b, n), total += n;
                }
                fclose(f);
                uint8_t sha[32];
                h.finish(sha);
                if (total != j->size || memcmp(sha, j->sha, 32) || !sigOk(j->devType, j->meta_hw, sha, j->meta_version, j->sig)) {
                    setState(UState::Failed, "the staged file is damaged or not signed");
                    _busy = false;
                    return;
                }
            }
            if (!ch) {
                setState(UState::Failed, "no such port");
                _busy = false;
                return;
            }
            Uart* u = ch->uart();
            ch->detach(true);  // from here the UART is this task's
            delay_ms(50);
            u->flushRx();
            Io io;
            io.write = [u](const uint8_t* b, size_t n) { u->write(b, n); };
            io.read  = [u](uint8_t* b, size_t n, uint32_t w) -> size_t { return u->timedReadBytes((char*)b, n, pdMS_TO_TICKS(w)); };
            Link link(io);
            bool ok = false;

            setState(UState::WaitingDevice);
            std::string line;
            if (!recoveryMode) {
                const char* q = slave ? "[DPC:UPDATE? target=slave]\n" : "[DPC:UPDATE?]\n";
                u->write((const uint8_t*)q, strlen(q));
                if (waitLine(u, "[DPC:UPDATE ", line, 3000)) {
                    if (line.find("[DPC:UPDATE OK") != 0) {
                        std::string why = field(line, "reason");
                        err             = "the device refused: " + (why.empty() ? line : why);
                    }
                } else {
                    recoveryMode = true;  // no text answer: perhaps in recovery mode, binary only
                }
            }
            if (err.empty() && recoveryMode) {
                std::string h;
                if (link.hello(h) && field(h, "mode") == "recovery") {
                    storeHello(j->port, h);
                } else {
                    err = "the device does not answer";
                }
            }
            if (err.empty()) {
                Image img;
                img.size    = j->size;
                img.devType = j->devType;
                img.hw      = j->meta_hw;
                img.version = j->meta_version;
                img.sigDer  = j->sig;
                memcpy(img.sha256, j->sha, 32);
                FILE* f    = fopen(j->file.c_str(), "rb");
                img.readAt = [f](uint32_t off, uint8_t* b, size_t n) -> size_t {
                    if (!f || fseek(f, off, SEEK_SET)) {
                        return 0;
                    }
                    return fread(b, 1, n, f);
                };
                uint16_t maxblk = (uint16_t)atoi(field(fields, "maxblk").c_str());
                ok              = transfer(
                    link, img, maxblk ? maxblk : 4096,
                    [](const Progress& p) {
                        {
                            std::lock_guard<std::mutex> l(_stMtx);
                            _stState = p.state, _stDone = p.done, _stTotal = p.total;
                        }
                        announce(p.state != UState::Sending);
                    },
                    [] { return _abort.load(); }, err);
                if (f) {
                    fclose(f);
                }
            }
            if (!ok) {
                if (err.empty()) {
                    err = "failed";
                }
                // a device left in update mode goes back to its old firmware after 30 s by itself
                ch->detach(false);
                setState(UState::Failed, err);
                _busy = false;
                return;
            }

            // REBOOT into the new firmware, then it must say its new version
            setState(UState::Rebooting);
            uint8_t zero = 0;
            link.send(DpcUp::REBOOT, &zero, 1);
            delay_ms(300);
            u->flushRx();
            ch->detach(false);
            {
                std::lock_guard<std::mutex> l(_devMtx);
                for (auto& d : _devs) {
                    if (d.port == j->port) {
                        d.seenMs = 0, d.fields.clear();  // what it said before the update no longer counts
                    }
                }
            }
            bool        estopBefore = state_is(State::Alarm) || state_is(State::Critical);
            std::string now;
            uint32_t    t0 = millis(), asked = 0;
            delay_ms(700);  // the device restarts (the pendant also says HELLO by itself when it connects)
            while (millis() - t0 < 30000 && !_abort) {
                if (!asked || millis() - asked >= 1000) {
                    asked = stamp_ms(millis());
                    askHello(ch);
                }
                if (devFields(j->port, now) && !now.empty()) {
                    break;
                }
                delay_ms(20);
            }
            if (base == "uart1" && !estopBefore && (state_is(State::Alarm) || state_is(State::Critical))) {
                // the pendant feeds the E-stop line: it may drop while the pendant restarts
                log_info("Pendant restarted after its update: the E-stop line dropped meanwhile - reset the alarm");
            }
            std::string newFw = field(now, "fw");
            if (now.empty()) {
                setState(UState::Failed, "no answer after the restart");
            } else if (field(now, "mode") == "recovery") {
                setState(UState::Failed, "the device is in recovery mode");
            } else if (newFw == j->meta_version) {
                if (base == "uart0") {
                    _rebootReq = true;  // the IO16 restarted (Expander Reset): FluidNC configures it at the next start
                }
                stageRemove(j->file);
                setState(UState::Done, newFw);
            } else if (!oldFw.empty() && newFw == oldFw) {
                setState(UState::RolledBack, newFw);
            } else {
                setState(UState::Failed, "runs " + newFw + " after the update");
            }
            _busy = false;
        }

        void taskMain(void* arg) {
            runJob(static_cast<UpdJob*>(arg));
#ifdef ARDUINO_ARCH_ESP32
            vTaskDelete(nullptr);
#endif
        }

        Error cmdStart(const char* value, AuthenticationLevel, Channel& out) {
            std::string v = value ? value : "";
            size_t      c = v.find(',');
            if (c == std::string::npos) {
                log_error_to(out, "$DPC/Update/Start=<port>,<staged file>");
                return Error::InvalidValue;
            }
            if (_busy) {
                log_error_to(out, "An update runs already");
                return Error::AnotherInterfaceBusy;
            }
            if (const char* why = refusal()) {
                log_error_to(out, "Update: " << why);
                return Error::IdleError;
            }
            auto* j  = new UpdJob();
            j->port  = v.substr(0, c);
            j->file  = v.substr(c + 1);
            std::string err;
            if (!readMeta(j->file, *j, err)) {
                log_error_to(out, "Update: " << err);
                delete j;
                return Error::InvalidValue;
            }
            std::string fields;
            if (devFields(j->port, fields) && !fields.empty()) {
                if (atoi(field(fields, "type").c_str()) != j->devType || field(fields, "hw") != j->meta_hw) {
                    log_error_to(out, "Update: the file is for type " << j->devType << " " << j->meta_hw << ", " << j->port << " is type "
                                                                       << field(fields, "type") << " " << field(fields, "hw"));
                    delete j;
                    return Error::InvalidValue;
                }
            }
            if (!channelOf(j->port.substr(0, j->port.find('.')))) {
                log_error_to(out, "Update: no device port " << j->port);
                delete j;
                return Error::InvalidValue;
            }
            {
                std::lock_guard<std::mutex> l(_stMtx);
                _stPort = j->port, _stFile = j->file, _stVersion = j->meta_version, _stDone = 0, _stTotal = j->size, _stDetail.clear();
                _stState = UState::Checking, _stEver = true;
            }
            _abort = false;
            _busy  = true;
            if (xTaskCreatePinnedToCore(taskMain, "dpcup", 8192, j, 2, nullptr, 0) != pdPASS) {
                _busy = false;
                delete j;
                log_error_to(out, "Update: can't start the task");
                return Error::InvalidStatement;
            }
            return Error::Ok;
        }
        Error cmdStatus(const char*, AuthenticationLevel, Channel& out) {
            if (!_stEver) {
                log_stream(out, "[DPC:UPD state=none");
                return Error::Ok;
            }
            announce(true);
            return Error::Ok;
        }
        Error cmdAbort(const char*, AuthenticationLevel, Channel& out) {
            if (!_busy) {
                log_info_to(out, "No update runs");
                return Error::Ok;
            }
            _abort = true;
            return Error::Ok;
        }
        Error cmdInventory(const char* value, AuthenticationLevel, Channel& out) {
            if (value && !strcasecmp(value, "refresh")) {
                refreshInventory();
                return Error::Ok;
            }
            if (value && *value) {
                return Error::InvalidValue;
            }
            log_stream(out, "[JSON:" << inventoryJson());
            return Error::Ok;
        }
        Error cmdRollbackWebui(const char*, AuthenticationLevel, Channel& out) {
            std::string err;
            if (!webuiRollback(err)) {
                log_error_to(out, "WebUI rollback: " << err);
                return Error::InvalidStatement;
            }
            log_info_to(out, "WebUI files restored to the previous version");
            return Error::Ok;
        }

        // ---------------------------------------------------------------- module
        class Module_ : public Module {
        public:
            Module_(const char* name) : Module(name) {}
            void init() override {
                new UserCommand("DINV", "DPC/Inventory", cmdInventory, anyState);
                new UserCommand("DUS", "DPC/Update/Start", cmdStart, anyState);
                new UserCommand("DUST", "DPC/Update/Status", cmdStatus, anyState);
                new UserCommand("DUA", "DPC/Update/Abort", cmdAbort, anyState);
                new UserCommand("DWR", "DPC/WebUI/Rollback", cmdRollbackWebui, anyState);
            }
            void poll() override {
                static uint32_t last = 0, bootAt = 0;
                static bool     pendantWas = false, asked = false;
                uint32_t        now = millis();
                if (now - last < 200) {
                    return;
                }
                last = now;
                if (!bootAt) {
                    bootAt = stamp_ms(now);
                }
                if (!asked && now - bootAt > 3000 && !_busy) {  // at start, once the devices are up
                    asked = true;
                    askAll();
                }
                bool p = !strcmp(pendant_state_name(), "connected");
                if (p && !pendantWas && !_busy) {
                    askHello(pendant_channel());  // the pendant (re)connected
                }
                pendantWas = p;
                askPending();
                if (_busy) {
                    announce();
                }
            }
        };
        ModuleFactory::InstanceBuilder<Module_> __attribute__((init_priority(109))) dpcupdate_module("dpcupdate", true);
    }  // namespace

    // ==================================================================== public
    bool busy() { return _busy; }

    std::string helloField(const std::string& port, const char* key) {
        std::string f;
        return devFields(port, f) ? field(f, key) : std::string();
    }

    bool deviceLine(const char* line, Channel& from) {
        UartChannel* ch = asUart(from);
        if (!ch) {
            return false;  // typed by a person: not a device answer
        }
        if (!strncmp(line, "[DPC:HELLO ", 11)) {
            std::string f(line + 11);
            if (!f.empty() && f.back() == ']') {
                f.pop_back();
            }
            std::string port = portOf(ch);
            if (field(f, "role") == "slave") {
                port += ".slave";
            }
            storeHello(port, f);
        }
        return true;  // other [DPC: lines from a device: ignored
    }

    bool motionLocked(const char* l) {
        if (!_busy) {
            return false;
        }
        while (*l == ' ') {
            ++l;
        }
        if (!*l) {
            return false;
        }
        if (*l != '$' && *l != '[') {
            return true;  // G-code
        }
        static const char* const P[] = { "$J=", "$H", "$SD/Run", "$LocalFS/Run", "$Job/Resume", "$Rewind", "$MacroLib/Run", "$Automation/Run", "$Macros/Run" };
        for (const char* p : P) {
            if (!strncasecmp(l, p, strlen(p))) {
                return true;
            }
        }
        return false;
    }

    void refreshInventory() {
        if (_busy) {
            return;
        }
        {
            std::lock_guard<std::mutex> l(_devMtx);
            uint32_t                    now = millis();
            // forget what has not been heard for a while; fresh answers come back within ~1 s
            std::vector<Dev> keep;
            for (auto& d : _devs) {
                if (now - d.seenMs < 2000) {
                    keep.push_back(d);
                }
            }
            _devs.swap(keep);
        }
        askAll();
    }

    std::string inventoryJson() {
        std::string j = "{\"r3\":{\"id\":";
        {
            char    id[13] = "";
#ifdef ARDUINO_ARCH_ESP32
            uint8_t m[6] = {};
            esp_efuse_mac_get_default(m);
            snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
#else
            snprintf(id, sizeof(id), "000000000000");
#endif
            j += jstr(id);
        }
        j += ",\"type\":1,\"hw\":" + jstr(DPC_R3_HW) + ",\"fw\":" + jstr(DPC_FW_VERSION) + ",\"build\":" + jstr(git_info) + ",\"proto\":1";
        std::string other, last;
        FwUpdate::summary(other, last);
        j += ",\"other_slot\":" + jstr(other) + ",\"last_update\":" + jstr(last) + "},\"devices\":[";
        {
            std::lock_guard<std::mutex> l(_devMtx);
            bool                        first = true;
            for (auto& d : _devs) {
                if (d.fields.empty()) {
                    continue;
                }
                j += first ? "{" : ",{";
                first = false;
                j += "\"port\":" + jstr(d.port);
                static const char* const K[] = { "type", "hw", "board", "fw", "proto", "mode", "id", "rec", "maxblk", "role" };
                for (const char* k : K) {
                    std::string v = field(d.fields, k);
                    if (v.empty()) {
                        continue;
                    }
                    bool num = !strcmp(k, "type") || !strcmp(k, "proto") || !strcmp(k, "maxblk");
                    j += std::string(",\"") + k + "\":" + (num ? std::to_string(atoi(v.c_str())) : jstr(v));
                }
                j += ",\"age_ms\":" + std::to_string(millis() - d.seenMs) + "}";
            }
        }
        std::error_code ec;
        FluidPath       c { "/.dpc/commissioned.json", SD, ec };
        bool            commissioned = !ec && stdfs::exists(c, ec);
        j += "],\"webui\":" + jstr(webuiVersion()) + ",\"webui_hw\":" + jstr(DPC_WEBUI_HW) + ",\"commissioned\":" + (commissioned ? "true" : "false") + ",\"updating\":" +
             (_busy ? "true" : "false") + "}";
        return j;
    }

    // ---------------------------------------------------------------- signatures
    bool decodeSig(const std::string& text, std::string& sig) {
        std::string t;
        for (char c : text) {
            if (!isspace((unsigned char)c)) {
                t += c;
            }
        }
        if (unhex(t, sig) && sig.size() >= 8 && sig.size() <= 72) {
            return true;
        }
        return unbase64(t, sig) && sig.size() >= 8 && sig.size() <= 72;
    }

    // raw r||s (64 bytes, the IO16's form) -> DER
    static std::string rawToDer(const std::string& raw) {
        auto intDer = [](const uint8_t* p) {
            int i = 0;
            while (i < 31 && p[i] == 0) {
                ++i;
            }
            std::string v((const char*)p + i, 32 - i);
            if ((uint8_t)v[0] & 0x80) {
                v.insert(v.begin(), '\0');
            }
            return std::string("\x02", 1) + (char)v.size() + v;
        };
        std::string body = intDer((const uint8_t*)raw.data()) + intDer((const uint8_t*)raw.data() + 32);
        return std::string("\x30", 1) + (char)body.size() + body;
    }

    bool sigOk(uint8_t devType, const std::string& hw, const uint8_t sha[32], const std::string& version, const std::string& sigIn) {
        std::string sig = sigIn.size() == 64 && (uint8_t)sigIn[0] != 0x30 ? rawToDer(sigIn) : sigIn;
        std::string msg = "DPC1";
        msg += (char)devType;
        msg += hw;
        msg += '\0';
        msg.append((const char*)sha, 32);
        msg += version;
        msg += '\0';
        uint8_t digest[32];
        Sha256  h;
        h.update((const uint8_t*)msg.data(), msg.size());
        h.finish(digest);
#ifdef ARDUINO_ARCH_ESP32
        for (const char* pem : { DPC_FW_PUBKEY, DPC_FW_PUBKEY_NEXT }) {
            if (!pem[0]) {
                continue;
            }
            mbedtls_pk_context pk;
            mbedtls_pk_init(&pk);
            bool ok = mbedtls_pk_parse_public_key(&pk, (const unsigned char*)pem, strlen(pem) + 1) == 0 &&
                      mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, (const unsigned char*)sig.data(), sig.size()) == 0;
            mbedtls_pk_free(&pk);
            if (ok) {
                return true;
            }
        }
        return false;
#else
        // Host build (simulator): no mbedTLS. Only the test signature "host-test" passes.
        return sigIn == "host-test";  // sent as hex 686f73742d74657374
#endif
    }

    // ---------------------------------------------------------------- staging
    struct Stage {
        FluidPath path;
        FILE*     f = nullptr;
        Sha256    h;
        size_t    size = 0, got = 0;
    };

    static bool roomFor(const FluidPath& dir, size_t bytes) {
        std::error_code ec;
        auto            sp = stdfs::space(dir, ec);
        return !ec && sp.available > bytes + 64 * 1024;  // LittleFS full = a panic: keep a reserve
    }

    static std::string cleanName(const std::string& n) {
        std::string s = n.substr(n.find_last_of("/\\") == std::string::npos ? 0 : n.find_last_of("/\\") + 1);
        std::string o;
        for (char c : s) {
            o += isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_' ? c : '_';
        }
        return o.empty() || o[0] == '.' ? "image.bin" : o;
    }

    Stage* stageBegin(const std::string& name, size_t size, std::string& err) {
        if (_busy) {
            err = "an update runs";
            return nullptr;
        }
        std::string     n = cleanName(name);
        std::error_code ec;
        // the local flash when it has room, else the SD card
        FluidPath dir { "/dpc/stage", LocalFS, ec };
        if (ec || !(stdfs::create_directories(dir, ec), true) || (size && !roomFor(dir, size))) {
            ec.clear();
            dir = FluidPath { "/.dpc/stage", SD, ec };
            if (ec) {
                err = "no room on the local flash and no SD card";
                return nullptr;
            }
            stdfs::create_directories(dir, ec);
            if (size && !roomFor(dir, size)) {
                err = "not enough room on the SD card";
                return nullptr;
            }
        }
        auto* s = new Stage();
        s->path = dir;
        s->path /= n;
        s->size = 0;  // `size` is a hint (the whole request): room check only
        s->f    = fopen(s->path.c_str(), "wb");
        if (!s->f) {
            err = "can't create " + std::string(s->path.c_str());
            delete s;
            return nullptr;
        }
        return s;
    }

    bool stageWrite(Stage* s, const uint8_t* p, size_t n, std::string& err) {
        if (!s || !s->f) {
            err = "not started";
            return false;
        }
        if (s->size && s->got + n > s->size) {
            err = "bigger than it said";
            return false;
        }
        if (fwrite(p, 1, n, s->f) != n) {
            err = "write failed (full?)";
            return false;
        }
        s->h.update(p, n);
        s->got += n;
        return true;
    }

    void stageAbort(Stage* s) {
        if (!s) {
            return;
        }
        if (s->f) {
            fclose(s->f);
        }
        std::error_code ec;
        stdfs::remove(s->path, ec);
        delete s;
    }

    bool stageEnd(Stage* s, const std::string& sha256hex, const std::string& sigText, int devType, const std::string& hw,
                  const std::string& version, std::string& path, std::string& err) {
        if (!s) {
            err = "not started";
            return false;
        }
        fclose(s->f);
        s->f = nullptr;
        uint8_t sha[32];
        s->h.finish(sha);
        std::string want, sig;
        uint32_t    v[4];
        if (s->size && s->got != s->size) {
            err = "the file arrived incomplete";
        } else if (!unhex(sha256hex, want) || want.size() != 32 || memcmp(want.data(), sha, 32)) {
            err = "sha256 does not match the file";
        } else if (devType <= 0 || devType > 255 || hw.empty() || hw.size() > 31 || version.size() > 31 || !parseVersion(version.c_str(), v)) {
            err = "dev_type, hw or version missing or not valid";
        } else if (!decodeSig(sigText, sig) || !sigOk((uint8_t)devType, hw, sha, version, sig)) {
            err = "not signed by dpCREATOR";
        }
        if (!err.empty()) {
            stageAbort(s);
            return false;
        }
        // the facts next to it: <file>.dpc = dev_type hw version sha256 sig(hex)
        std::string meta = std::to_string(devType) + " " + hw + " " + version + " " + hex(sha, 32) + " " + hex((const uint8_t*)sig.data(), sig.size()) + "\n";
        std::string mp   = std::string(s->path.c_str()) + ".dpc";
        FILE*       m    = fopen(mp.c_str(), "w");
        if (!m || fwrite(meta.data(), 1, meta.size(), m) != meta.size()) {
            if (m) {
                fclose(m);
            }
            err = "can't write the file's record";
            stageAbort(s);
            return false;
        }
        fclose(m);
        path = s->path.c_str();
        delete s;
        log_info("Staged " << path << " (type " << devType << " " << hw << " " << version << ")");
        return true;
    }

    namespace {
        bool readMeta(const std::string& file, UpdJob& j, std::string& err) {
            FILE* m = fopen((file + ".dpc").c_str(), "r");
            if (!m) {
                err = "not a staged file (POST /dpc/stage first): " + file;
                return false;
            }
            char hw[40], ver[40], sh[80], sg[160];
            int  t = 0;
            int  n = fscanf(m, "%d %39s %39s %79s %159s", &t, hw, ver, sh, sg);
            fclose(m);
            std::string sha, sig;
            if (n != 5 || !unhex(sh, sha) || sha.size() != 32 || !unhex(sg, sig)) {
                err = "the staged file's record is damaged";
                return false;
            }
            FILE* f = fopen(file.c_str(), "rb");
            if (!f) {
                err = "can't open " + file;
                return false;
            }
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fclose(f);
            j.devType = t, j.meta_hw = hw, j.meta_version = ver, j.sig = sig, j.size = (uint32_t)size;
            memcpy(j.sha, sha.data(), 32);
            return true;
        }
    }  // namespace

    void stageRemove(const std::string& file) {
        std::remove(file.c_str());
        std::remove((file + ".dpc").c_str());
    }
}  // namespace DpcUpdate
