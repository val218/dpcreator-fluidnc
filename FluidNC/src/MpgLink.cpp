// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
#include "MpgLink.h"
#include "MpgReport.h"
#include "PendantLink.h"
#include "UartChannel.h"
#include "Serial.h"
#include "Logging.h"

#include <Arduino.h>  // millis()
#include <cstring>
#include <mutex>
#include <string>

namespace {
    // The receiver repeats $MPG/Receiver every 10 s: three missed = gone.
    constexpr uint32_t SILENT_MS = 32000;
    // The receiver reports once a minute; passed on unless one just went out.
    constexpr uint32_t REPEAT_MS = 50000;

    std::mutex        _mx;  // $MPG/State may come from the web task
    MpgReport::Report _r;   // the pendant, _r.id empty = none known
    uint32_t          _heard  = 0;  // last line from the receiver
    uint32_t          _toldMs = 0;  // last [MSG:MPG:...] to everyone
    char              _info[48] = "";

    void broadcast(const MpgReport::Report& r) {
        char buf[96];
        MpgReport::format(r, buf, sizeof(buf));
        allChannels.print_except((std::string(buf) + "\r\n").c_str(), pendant_channel());
    }
}

bool mpg_command(const char* line, Channel& ch, Error& result) {
    if (strncasecmp(line, "$MPG/", 5) != 0) {
        return false;
    }
    result          = Error::Ok;
    const char* cmd = line + 5;

    if (strcasecmp(cmd, "State") == 0) {
        MpgReport::Report r;
        {
            std::lock_guard<std::mutex> lock(_mx);
            r = _r;
        }
        if (r.id[0]) {
            char buf[96];
            MpgReport::format(r, buf, sizeof(buf));
            ch.print((std::string(buf) + "\n").c_str());
        }
        return true;
    }

    const bool isReceiver = strncasecmp(cmd, "Receiver=", 9) == 0;
    const bool isReport   = strncasecmp(cmd, "Report=", 7) == 0;
    if (!isReceiver && !isReport) {
        result = Error::InvalidStatement;
        return true;
    }
    // Only the device on the PENDANT port may say this: from a browser it
    // would switch the SmartTabUI's previews off.
    if (&ch != static_cast<Channel*>(pendant_channel())) {
        result = Error::InvalidStatement;
        return true;
    }

    if (isReceiver) {
        pendant_is(PendantKind::Receiver);
        const char* info = cmd + 9;
        bool        news;
        {
            std::lock_guard<std::mutex> lock(_mx);
            _heard = millis();
            news   = strncmp(_info, info, sizeof(_info) - 1) != 0;
            snprintf(_info, sizeof(_info), "%s", info);
        }
        if (news) {
            log_info("Wireless pendant receiver " << info);
        }
        return true;
    }

    MpgReport::Report n;
    if (!MpgReport::parse(cmd + 7, n)) {
        result = Error::InvalidValue;
        return true;
    }
    uint32_t now = millis();
    bool     tell;
    {
        std::lock_guard<std::mutex> lock(_mx);
        tell   = !n.same(_r) || now - _toldMs >= REPEAT_MS;
        _r     = n;
        _heard = now;
        if (tell) {
            _toldMs = now;
        }
    }
    if (tell) {
        broadcast(n);
    }
    return true;
}

void mpg_poll() {
    static uint32_t last = 0;
    uint32_t        now  = millis();
    if (now - last < 1000) {
        return;
    }
    last = now;
    // A line of its own is still being worked on ($H from the pendant: minutes
    // on a big machine). What it sends meanwhile waits behind it, so the
    // missing $MPG/Receiver says nothing about the receiver.
    UartChannel* ch = pendant_channel();
    if (ch && ch->pending_ack()) {
        std::lock_guard<std::mutex> lock(_mx);
        _heard = now;
        return;
    }
    MpgReport::Report r;
    {
        std::lock_guard<std::mutex> lock(_mx);
        // _heard may be newer than now (set by a line handled meanwhile)
        if (!_r.id[0] || _r.link == MpgReport::LinkState::Lost || int32_t(now - _heard) < int32_t(SILENT_MS)) {
            return;
        }
        _r.link = MpgReport::LinkState::Lost;  // battery: the last known values stay
        _toldMs = now;
        r       = _r;
    }
    broadcast(r);
}
