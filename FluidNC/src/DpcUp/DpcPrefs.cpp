// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// The customer's update choices, kept on the board so every browser and the
// station see the same ones (WebUI Update Center):
//   /sd/.dpc/update-prefs.json, or /dpc/update-prefs.json on the local flash
//   without an SD card, e.g.
//   {"snooze_until":"2026-12-13T10:00:00Z","skipped":["4.1.1-dpc.15"],"seen":"4.1.1-dpc.15","email_hint_shown":true}
// The WebUI owns the content (times come from the browser: the board may
// have no clock); the board only checks it is one JSON object and stores it.
#include "DpcUpdate.h"

#include "FluidPath.h"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace DpcUpdate {
    namespace {
        constexpr size_t MAX_PREFS = 4096;

        // JSON, strictly enough to keep a broken file off the card
        struct J {
            const char* p;
            const char* e;
            int         depth = 0;
            void        ws() {
                while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
                    ++p;
                }
            }
            bool lit(const char* s) {
                for (; *s; ++s, ++p) {
                    if (p >= e || *p != *s) {
                        return false;
                    }
                }
                return true;
            }
            bool str() {
                if (p >= e || *p != '"') {
                    return false;
                }
                for (++p; p < e; ++p) {
                    if (*p == '"') {
                        ++p;
                        return true;
                    }
                    if ((unsigned char)*p < 0x20) {
                        return false;
                    }
                    if (*p == '\\') {
                        if (++p >= e) {
                            return false;
                        }
                        if (*p == 'u') {
                            for (int i = 0; i < 4; i++) {
                                if (++p >= e || !isxdigit((unsigned char)*p)) {
                                    return false;
                                }
                            }
                        } else if (!strchr("\"\\/bfnrt", *p)) {
                            return false;
                        }
                    }
                }
                return false;
            }
            bool num() {
                const char* s = p;
                if (p < e && *p == '-') {
                    ++p;
                }
                while (p < e && (isdigit((unsigned char)*p) || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-')) {
                    ++p;
                }
                return p > s && isdigit((unsigned char)p[-1]);
            }
            bool value() {
                ws();
                if (p >= e || ++depth > 16) {
                    return false;
                }
                bool ok;
                if (*p == '{') {
                    ++p, ws();
                    ok = true;
                    if (p < e && *p == '}') {
                        ++p;
                    } else {
                        while (true) {
                            ws();
                            if (!str()) {
                                ok = false;
                                break;
                            }
                            ws();
                            if (p >= e || *p++ != ':' || !value()) {
                                ok = false;
                                break;
                            }
                            ws();
                            if (p < e && *p == ',') {
                                ++p;
                                continue;
                            }
                            ok = p < e && *p++ == '}';
                            break;
                        }
                    }
                } else if (*p == '[') {
                    ++p, ws();
                    ok = true;
                    if (p < e && *p == ']') {
                        ++p;
                    } else {
                        while (true) {
                            if (!value()) {
                                ok = false;
                                break;
                            }
                            ws();
                            if (p < e && *p == ',') {
                                ++p;
                                continue;
                            }
                            ok = p < e && *p++ == ']';
                            break;
                        }
                    }
                } else if (*p == '"') {
                    ok = str();
                } else if (*p == 't') {
                    ok = lit("true");
                } else if (*p == 'f') {
                    ok = lit("false");
                } else if (*p == 'n') {
                    ok = lit("null");
                } else {
                    ok = num();
                }
                --depth;
                return ok;
            }
        };

        bool jsonObject(const std::string& s) {
            J j { s.data(), s.data() + s.size() };
            j.ws();
            if (j.p >= j.e || *j.p != '{' || !j.value()) {
                return false;
            }
            j.ws();
            return j.p == j.e;
        }

        bool sdPath(FluidPath& p) {
            std::error_code ec;
            FluidPath       d { "/.dpc", SD, ec };
            if (ec) {
                return false;
            }
            stdfs::create_directories(d, ec);
            p = d;
            p /= "update-prefs.json";
            return true;
        }
        bool localPath(FluidPath& p) {
            std::error_code ec;
            FluidPath       d { "/dpc", LocalFS, ec };
            if (ec) {
                return false;
            }
            stdfs::create_directories(d, ec);
            p = d;
            p /= "update-prefs.json";
            return true;
        }
        bool readAll(const FluidPath& p, std::string& out) {
            FILE* f = fopen(p.c_str(), "r");
            if (!f) {
                return false;
            }
            char   b[512];
            size_t n;
            out.clear();
            while ((n = fread(b, 1, sizeof(b), f)) > 0 && out.size() <= MAX_PREFS) {
                out.append(b, n);
            }
            fclose(f);
            return true;
        }
        // written next to it, then renamed: a power cut leaves the old file or the new one
        bool writeAll(const FluidPath& p, const std::string& s) {
            std::string tmp = std::string(p.c_str()) + ".new";
            FILE*       f   = fopen(tmp.c_str(), "w");
            if (!f) {
                return false;
            }
            bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
            ok      = (fclose(f) == 0) && ok;
            if (ok) {
                std::remove(p.c_str());
                ok = std::rename(tmp.c_str(), p.c_str()) == 0;
            }
            if (!ok) {
                std::remove(tmp.c_str());
            }
            return ok;
        }
    }  // namespace

    std::string prefsGet() {
        FluidPath   p;
        std::string s;
        // the card first (where they are written when there is one), then the flash
        if ((sdPath(p) && readAll(p, s) && jsonObject(s)) || (localPath(p) && readAll(p, s) && jsonObject(s))) {
            return s;
        }
        return "{}";
    }

    bool prefsSet(const std::string& json, std::string& err) {
        if (json.size() > MAX_PREFS) {
            err = "too long (4 KB at most)";
            return false;
        }
        if (!jsonObject(json)) {
            err = "not a JSON object";
            return false;
        }
        FluidPath p;
        if (sdPath(p) && writeAll(p, json)) {
            return true;
        }
        if (localPath(p) && writeAll(p, json)) {
            return true;
        }
        err = "can't write the file";
        return false;
    }
}  // namespace DpcUpdate
