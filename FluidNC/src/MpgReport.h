// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
//
// The wireless pendant's report: text <-> values (MpgLink.h). No firmware
// headers, so it is tested on a PC (tests/test_unit/MpgReportTest.cpp).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>

namespace MpgReport {
    enum class LinkState : uint8_t { Lost, On, Sleep };
    enum class Battery : uint8_t { Unknown, Ok, Low, Empty };

    struct Report {
        char      id[13] = "";  // MAC, 12 upper-case hex digits, "" = no pendant
        LinkState link   = LinkState::Lost;
        Battery   batt   = Battery::Unknown;
        uint16_t  mv     = 0;  // both cells together, 0 = not measured

        // mv alone is no news: it changes all the time
        bool same(const Report& o) const { return strcmp(id, o.id) == 0 && link == o.link && batt == o.batt; }
    };

    inline const char* name(LinkState l) { return l == LinkState::On ? "on" : l == LinkState::Sleep ? "sleep" : "lost"; }
    inline const char* name(Battery b) {
        return b == Battery::Ok ? "ok" : b == Battery::Low ? "low" : b == Battery::Empty ? "empty" : "unknown";
    }

    inline void format(const Report& r, char* out, size_t size) {
        snprintf(out, size, "[MSG:MPG:id=%s:link=%s:batt=%s:mv=%u]", r.id, name(r.link), name(r.batt), unsigned(r.mv));
    }

    // "id=..:link=..:batt=..:mv=..", in any order; keys it does not know are
    // skipped (newer receivers). All four are needed, each valid.
    inline bool parse(const char* s, Report& r) {
        unsigned got = 0;
        while (*s) {
            const char* end = strchr(s, ':');
            size_t      len = end ? size_t(end - s) : strlen(s);
            const char* eq  = static_cast<const char*>(memchr(s, '=', len));
            if (!eq) {
                return false;
            }
            size_t klen = size_t(eq - s);
            char   v[16];
            size_t vlen = len - klen - 1;
            auto   key  = [&](const char* k) { return strlen(k) == klen && strncasecmp(s, k, klen) == 0; };
            bool   mine = key("id") || key("link") || key("batt") || key("mv");
            if (mine) {
                if (vlen == 0 || vlen >= sizeof(v)) {
                    return false;
                }
                memcpy(v, eq + 1, vlen);
                v[vlen] = 0;
            }
            if (key("id")) {
                if (vlen != 12) {
                    return false;
                }
                for (size_t i = 0; i < 12; i++) {
                    char c = v[i];
                    if (c >= 'a' && c <= 'f') {
                        c = char(c - 'a' + 'A');
                    }
                    if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) {
                        return false;
                    }
                    r.id[i] = c;
                }
                r.id[12] = 0;
                got |= 1;
            } else if (key("link")) {
                if (!strcasecmp(v, "on")) {
                    r.link = LinkState::On;
                } else if (!strcasecmp(v, "sleep")) {
                    r.link = LinkState::Sleep;
                } else if (!strcasecmp(v, "lost")) {
                    r.link = LinkState::Lost;
                } else {
                    return false;
                }
                got |= 2;
            } else if (key("batt")) {
                if (!strcasecmp(v, "ok")) {
                    r.batt = Battery::Ok;
                } else if (!strcasecmp(v, "low")) {
                    r.batt = Battery::Low;
                } else if (!strcasecmp(v, "empty")) {
                    r.batt = Battery::Empty;
                } else if (!strcasecmp(v, "unknown")) {
                    r.batt = Battery::Unknown;
                } else {
                    return false;
                }
                got |= 4;
            } else if (key("mv")) {
                unsigned mv = 0;
                if (vlen > 5) {
                    return false;
                }
                for (size_t i = 0; i < vlen; i++) {
                    if (v[i] < '0' || v[i] > '9') {
                        return false;
                    }
                    mv = mv * 10 + unsigned(v[i] - '0');
                }
                if (mv > 9999) {
                    return false;
                }
                r.mv = uint16_t(mv);
                got |= 8;
            }
            if (!end) {
                break;
            }
            s = end + 1;
        }
        return got == 15;
    }
}
