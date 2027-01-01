// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "ExpanderMonitor.h"

#include <cstdio>
#include <cstring>

bool ExpanderMonitor::feed(uint32_t cp, uint32_t now_ms) {
    if (!isFrame(cp)) {
        return false;
    }
    uint32_t index = (cp - FrameFirst) >> 8;
    uint8_t  b     = uint8_t(cp & 0xff);
    if (index != 4) {
        _buf[index] = b;
        _got |= uint16_t(1u << index);
        return false;
    }
    // index 4: flags, the end of a frame.  A frame with a lost byte is skipped;
    // the next one (at the latest the once-a-second one) is whole again.
    uint16_t got = _got;
    _got         = 0;
    if ((got & 0x0f) != 0x0f) {
        return false;
    }
    int slave = (b & 0x40) ? ((b & 0x80) ? 2 : 1) : 0;
    if (slave == 2 && (got & 0x0fc0) != 0x0fc0) {
        return false;  // the slave's six bytes must all be there
    }
    if (got & 0x7000) {  // fw 1.4: fingerprint and sticky flags, all three or none
        if ((got & 0x7000) != 0x7000) {
            return false;
        }
        _fp.store(int(_buf[12]) | int(_buf[13]) << 8);
        _sticky.store(_buf[14]);
    }
    uint32_t io      = uint32_t(_buf[0]) | uint32_t(_buf[1]) << 8 | uint32_t(_buf[2]) << 16 | uint32_t(_buf[3]) << 24;
    int      faults  = (got & 0x20) ? _buf[5] : -1;
    uint32_t sio     = slave == 2 ? (uint32_t(_buf[6]) | uint32_t(_buf[7]) << 8 | uint32_t(_buf[8]) << 16 | uint32_t(_buf[9]) << 24) : 0;
    uint8_t  sfaults = slave == 2 ? _buf[10] : 0;
    uint8_t  sflags  = slave == 2 ? _buf[11] : 0;
    bool     changed = !_valid.load() || io != _io.load() || b != _flags.load() || faults != _faults.load() ||
                   slave != _slave.load() || sio != _sio.load() || sflags != _sflags.load() || sfaults != _sfaults.load();
    _io.store(io);
    _flags.store(b);
    _faults.store(faults);
    _slave.store(slave);
    _sio.store(sio);
    _sflags.store(sflags);
    _sfaults.store(sfaults);
    _last_ms.store(now_ms);
    if (changed) {
        _seq.fetch_add(1);
    }
    _valid.store(true);
    _frames.fetch_add(1);
    return changed;
}

uint16_t ExpanderMonitor::crc16(uint16_t crc, const std::string& s) {
    for (char c : s) {
        crc ^= uint16_t(uint8_t(c)) << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 0x8000) ? uint16_t((crc << 1) ^ 0x1021) : uint16_t(crc << 1);
        }
    }
    return crc;
}

bool ExpanderMonitor::online(uint32_t now_ms) const {
    return _valid.load() && (now_ms - _last_ms.load()) < OfflineMs;
}

std::string ExpanderMonitor::field(uint32_t now_ms) const {
    char buf[64];
    if (!online(now_ms)) {
        snprintf(buf, sizeof(buf), "%d,-", _channel);
        return buf;
    }
    snprintf(buf, sizeof(buf), "%d,%04X,%04X,%02X", _channel, inputs(), outputs(), flags());
    std::string s = buf;
    if (faults() >= 0) {
        snprintf(buf, sizeof(buf), ",%02X", faults());
        s += buf;
    }
    if (slave() == 1) {
        s += "/-";
    } else if (slave() == 2) {
        snprintf(buf, sizeof(buf), "/%04X,%04X,%02X,%02X", slaveInputs(), slaveOutputs(), slaveFlags(), slaveFaults());
        s += buf;
    }
    return s;
}

std::string ExpanderMonitor::stateLine(uint32_t now_ms, const std::string& slaveId, const std::string& extra) const {
    std::string s = "[EXP:" + std::to_string(_channel) + ",ID=" + _id;
    if (online(now_ms)) {
        char buf[80];
        snprintf(buf, sizeof(buf), ",IN=%04X,OUT=%04X,FLAGS=%02X", inputs(), outputs(), flags());
        s += buf;
        if (faults() >= 0) {
            snprintf(buf, sizeof(buf), ",FAULT=%02X", faults());
            s += buf;
        }
        if (slave()) {
            s += ",SLAVE=" + (slaveId.empty() ? std::string("?") : slaveId);
            if (slave() == 2) {
                snprintf(buf, sizeof(buf), ",SIN=%04X,SOUT=%04X,SFLAGS=%02X,SFAULT=%02X", slaveInputs(), slaveOutputs(), slaveFlags(),
                         slaveFaults());
                s += buf;
            } else {
                s += ",SOFFLINE";
            }
        }
    } else {
        s += ",OFFLINE";
    }
    s += extra;
    s += "]";
    return s;
}

std::vector<ExpanderMonitor*>& ExpanderMonitor::all() {
    static std::vector<ExpanderMonitor*> list;
    return list;
}

std::string ExpanderMonitor::reportField(uint32_t now_ms) {
    std::string s;
    for (auto m : all()) {
        if (!s.empty()) {
            s += ';';
        }
        s += m->field(now_ms);
    }
    return s;
}

uint32_t ExpanderMonitor::reportVersion(uint32_t now_ms) {
    uint32_t v = 0;
    for (auto m : all()) {
        v = v * 31 + (m->seq() << 1) + (m->online(now_ms) ? 1 : 0);
    }
    return v;
}

bool expander_pin_id(const char* pin_name, std::string& id) {
    static const char prefix[] = "uart_channel";
    const size_t      plen     = sizeof(prefix) - 1;
    if (!pin_name || strncmp(pin_name, prefix, plen) != 0) {
        return false;
    }
    const char* p    = pin_name + plen;
    const char* end  = p;
    bool        dot  = false;
    bool        num1 = false, num2 = false;
    for (; *end && *end != ':'; ++end) {
        if (*end == '.') {
            if (dot || !num1) {
                return false;
            }
            dot = true;
        } else if (*end >= '0' && *end <= '9') {
            (dot ? num2 : num1) = true;
        } else {
            return false;
        }
    }
    if (!dot || !num2) {
        return false;
    }
    id.assign(p, end - p);
    return true;
}
