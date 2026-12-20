// ShopData.cpp - see ShopData.h
#include "ShopData.h"

#include "FileStream.h"
#include "FluidPath.h"
#include "FilesLock.h"
#include "Channel.h"
#include "Serial.h"
#include "State.h"
#include "System.h"    // get_mpos
#include "Stats.h"     // stats_iso_now
#include "Recovery.h"  // recov_clamp_gate, recov_clamp_lost

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <string>
#include <vector>
#include <strings.h>

namespace {
    const char* COUNTER = "/.dpc/offcut_counter";
    const char* OFFDIR  = "/offcuts";
    const char* INDEX   = "/offcuts/offcuts.json";
    const char* CLAMPS  = "/.dpc/clamps.json";

    // ---- files ---------------------------------------------------------------
    void make_dir(const char* d) {
        std::error_code ec;
        FluidPath       p { d, SD, ec };
        if (!ec) stdfs::create_directory(p, ec);
    }

    // A file left as name.tmp by a power cut after the old one was removed: use it.
    void heal(const char* path) {
        std::error_code ec;
        std::string     tmp = std::string(path) + ".tmp";
        FluidPath       f { path, SD, ec };
        if (ec) return;
        FluidPath t { tmp, SD, ec };
        if (ec) return;
        if (!stdfs::exists(f, ec) && stdfs::exists(t, ec)) stdfs::rename(t, f, ec);
    }

    bool read_all(const char* path, std::string& out) {
        out.clear();
        heal(path);
        try {
            FileStream f(path, "r", SD);
            char       buf[256];
            int        n;
            while ((n = f.read(buf, sizeof(buf))) > 0 && out.size() < 128 * 1024) out.append(buf, n);
            return true;
        } catch (...) {
            return false;
        }
    }

    // name.tmp, then remove the old and rename (FAT has no rename-over)
    bool write_atomic(const char* path, const std::string& text) {
        std::string tmp = std::string(path) + ".tmp";
        try {
            FileStream f(tmp.c_str(), "w", SD);
            if (f.write((const uint8_t*)text.data(), text.size()) != text.size()) return false;
        } catch (...) {
            return false;
        }
        std::error_code ec;
        FluidPath       t { tmp, SD, ec };
        if (ec) return false;
        FluidPath f { path, SD, ec };
        if (ec) return false;
        stdfs::remove(f, ec);
        ec.clear();
        stdfs::rename(t, f, ec);
        return !ec;
    }

    // text for a JSON string: no quotes, backslashes, control characters, '|', ':' or ']'
    // (they would break the [MSG:...] lines that carry the same text)
    std::string clean(const char* s, size_t max = 40) {
        std::string o;
        for (; *s && o.size() < max; ++s) {
            unsigned char c = (unsigned char)*s;
            if (c < 0x20 || c == '"' || c == '\\' || c == ']' || c == '|' || c == ':') continue;
            o += (char)c;
        }
        while (!o.empty() && o.back() == ' ') o.pop_back();
        size_t a = 0;
        while (a < o.size() && o[a] == ' ') ++a;
        return o.substr(a);
    }
    std::string jstr(const std::string& s) { return s.empty() ? "null" : "\"" + s + "\""; }

    // '|'-separated fields of a command value
    std::vector<std::string> fields(const char* v) {
        std::vector<std::string> f;
        std::string              cur;
        for (; *v; ++v) {
            if (*v == '|') { f.push_back(cur); cur.clear(); }
            else cur += *v;
        }
        f.push_back(cur);
        return f;
    }

    bool idle_ok(Channel& ch) {
        if (files_locked()) {
            ch.print("[MSG:ShopErr:machine must be Idle, no job]\n");
            return false;
        }
        if (sd_unavailable()) {
            ch.print("[MSG:ShopErr:no SD card]\n");
            return false;
        }
        return true;
    }

    // ---- offcuts --------------------------------------------------------------
    int read_counter() {
        std::string t;
        if (!read_all(COUNTER, t)) return 0;
        return atoi(t.c_str());
    }

    // OC numbers already in the index (never reuse one, even after a lost counter)
    int highest_in_index(const std::string& idx) {
        int    hi  = 0;
        size_t pos = 0;
        while ((pos = idx.find("\"id\":\"OC-", pos)) != std::string::npos) {
            pos += 9;
            hi = std::max(hi, atoi(idx.c_str() + pos));
        }
        return hi;
    }

    std::string oc_id(int n) {
        char b[16];
        snprintf(b, sizeof(b), "OC-%03d", n);
        return b;
    }

    // the index as lines of entries (each "{...}" on its own line)
    std::vector<std::string> index_entries(const std::string& idx) {
        std::vector<std::string> v;
        size_t                   pos = 0;
        while (pos < idx.size()) {
            size_t eol = idx.find('\n', pos);
            if (eol == std::string::npos) eol = idx.size();
            std::string l = idx.substr(pos, eol - pos);
            pos           = eol + 1;
            while (!l.empty() && (l.back() == '\r' || l.back() == ',' || l.back() == ' ')) l.pop_back();
            if (l.compare(0, 7, "{\"id\":\"") == 0) v.push_back(l);
        }
        return v;
    }
    bool write_index(const std::vector<std::string>& v) {
        std::string t = "{\"version\":1,\"offcuts\":[\n";
        for (size_t i = 0; i < v.size(); i++) t += v[i] + (i + 1 < v.size() ? ",\n" : "\n");
        t += "]}\n";
        make_dir(OFFDIR);
        return write_atomic(INDEX, t);
    }
    // replace "key":<old> in an entry line (value up to the next , or })
    void set_field(std::string& l, const char* key, const std::string& val) {
        std::string k   = std::string("\"") + key + "\":";
        size_t      at  = l.find(k);
        if (at == std::string::npos) return;
        size_t      v0  = at + k.size();
        size_t      v1  = v0;
        if (l[v1] == '"') {
            v1 = l.find('"', v1 + 1);
            if (v1 == std::string::npos) return;
            ++v1;
        } else {
            while (v1 < l.size() && l[v1] != ',' && l[v1] != '}') ++v1;
        }
        l.replace(v0, v1 - v0, val);
    }

    bool offcut_command(const char* c, Channel& ch) {
        char m[200];
        if (strcasecmp(c, "New") == 0) {
            if (!idle_ok(ch)) return true;
            std::string idx;
            read_all(INDEX, idx);
            int n = std::max(read_counter(), highest_in_index(idx)) + 1;
            make_dir("/.dpc");
            if (!write_atomic(COUNTER, std::to_string(n) + "\n")) {
                ch.print("[MSG:ShopErr:could not save the offcut counter]\n");
                return true;
            }
            snprintf(m, sizeof(m), "[MSG:OffcutNew:%s]\n", oc_id(n).c_str());
            ch.print(m);
            return true;
        }
        if (strncasecmp(c, "Add=", 4) == 0) {
            if (!idle_ok(ch)) return true;
            auto f = fields(c + 4);
            if (f.size() < 9) {
                ch.print("[MSG:ShopErr:use $Offcut/Add=<id>|<file>|<material>|<thickness>|<area>|<bbox w>|<bbox h>|<location>|<parent>]\n");
                return true;
            }
            std::string id  = clean(f[0].c_str(), 12);
            int         num = strncasecmp(id.c_str(), "OC-", 3) == 0 ? atoi(id.c_str() + 3) : 0;
            if (num <= 0 || num > read_counter()) {
                ch.print("[MSG:ShopErr:that offcut number was not issued - $Offcut/New first]\n");
                return true;
            }
            std::string idx;
            read_all(INDEX, idx);
            auto v = index_entries(idx);
            for (auto& l : v) {
                if (l.find("\"id\":\"" + id + "\"") != std::string::npos) {
                    ch.print("[MSG:ShopErr:that offcut is already in the index]\n");
                    return true;
                }
            }
            std::string now = stats_iso_now();
            char        num_s[160];
            snprintf(num_s, sizeof(num_s), "\"thickness_mm\":%.2f,\"area_mm2\":%.0f,\"bbox_mm\":[%.1f,%.1f]", atof(f[3].c_str()),
                     atof(f[4].c_str()), atof(f[5].c_str()), atof(f[6].c_str()));
            std::string parent = clean(f[8].c_str(), 12);
            std::string e = "{\"id\":\"" + id + "\",\"file\":" + jstr(clean(f[1].c_str(), 60)) + ",\"created\":" + now +
                            ",\"material\":" + jstr(clean(f[2].c_str())) + "," + num_s + ",\"location\":" + jstr(clean(f[7].c_str())) +
                            ",\"status\":\"on_shelf\",\"parent\":" + jstr(parent) + ",\"used_by_job\":null,\"changed\":" + now + "}";
            v.push_back(e);
            if (!write_index(v)) {
                ch.print("[MSG:ShopErr:could not write offcuts.json]\n");
                return true;
            }
            snprintf(m, sizeof(m), "[MSG:OffcutSaved:%s:%s:%.1f]\n", id.c_str(), clean(f[2].c_str()).c_str(), atof(f[3].c_str()));
            allChannels.print(m);
            return true;
        }
        if (strncasecmp(c, "Status=", 7) == 0) {
            if (!idle_ok(ch)) return true;
            auto        f  = fields(c + 7);
            std::string id = clean(f[0].c_str(), 12);
            std::string st = f.size() > 1 ? clean(f[1].c_str(), 12) : "";
            if (st != "on_shelf" && st != "used" && st != "scrapped") {
                ch.print("[MSG:ShopErr:status must be on_shelf, used or scrapped]\n");
                return true;
            }
            std::string idx;
            read_all(INDEX, idx);
            auto v     = index_entries(idx);
            bool found = false;
            for (auto& l : v) {
                if (l.find("\"id\":\"" + id + "\"") == std::string::npos) continue;
                found = true;
                set_field(l, "status", "\"" + st + "\"");
                set_field(l, "used_by_job", st == "used" && f.size() > 2 ? jstr(clean(f[2].c_str(), 60)) : "null");
                set_field(l, "changed", stats_iso_now());
            }
            if (!found) {
                ch.print("[MSG:ShopErr:no such offcut]\n");
                return true;
            }
            if (!write_index(v)) {
                ch.print("[MSG:ShopErr:could not write offcuts.json]\n");
                return true;
            }
            snprintf(m, sizeof(m), "[MSG:OffcutStatus:%s:%s]\n", id.c_str(), st.c_str());
            allChannels.print(m);
            return true;
        }
        return false;
    }

    // ---- clamps ---------------------------------------------------------------
    struct Clamp {
        std::string        name;
        std::vector<float> xy;  // x0,y0,x1,y1,...
        float              top = NAN;
        std::string        updated;  // ISO with quotes, or null
    };
    std::vector<Clamp> _clamps;
    std::string        _exported = "null", _exportedG54 = "null", _updated = "null";
    bool               _loaded   = false;
    bool               _marking  = false;
    Clamp              _cur;

    void load_clamps() {
        if (_loaded) return;
        std::string t;
        _clamps.clear();
        if (read_all(CLAMPS, t)) {
            auto grab = [&](const std::string& l, const char* key) -> std::string {
                std::string k  = std::string("\"") + key + "\":";
                size_t      at = l.find(k);
                if (at == std::string::npos) return "null";
                size_t v0 = at + k.size(), v1 = v0;
                if (l[v1] == '"') v1 = l.find('"', v1 + 1) + 1;
                else if (l[v1] == '[') v1 = l.find(']', v1) + 1;
                else while (v1 < l.size() && l[v1] != ',' && l[v1] != '}') ++v1;
                return l.substr(v0, v1 - v0);
            };
            size_t pos = 0;
            while (pos < t.size()) {
                size_t eol = t.find('\n', pos);
                if (eol == std::string::npos) eol = t.size();
                std::string l = t.substr(pos, eol - pos);
                pos           = eol + 1;
                if (l.compare(0, 9, "{\"version") == 0) {
                    _updated     = grab(l, "updated");
                    _exported    = grab(l, "exported");
                    _exportedG54 = grab(l, "exported_g54");
                    continue;
                }
                if (l.compare(0, 9, "{\"name\":\"") != 0) continue;
                Clamp       c;
                std::string nm = grab(l, "name");
                c.name         = nm.size() > 2 ? nm.substr(1, nm.size() - 2) : nm;
                c.updated      = grab(l, "updated");
                std::string tz = grab(l, "top_z");
                c.top          = tz == "null" ? NAN : (float)atof(tz.c_str());
                size_t p0      = l.find("\"points\":[");
                if (p0 != std::string::npos) {
                    const char* s = l.c_str() + p0 + 10;
                    while (*s == '[') {
                        float x = 0, y = 0;
                        if (sscanf(s, "[%f,%f]", &x, &y) != 2) break;
                        c.xy.push_back(x);
                        c.xy.push_back(y);
                        s = strchr(s, ']');
                        if (!s) break;
                        ++s;
                        if (*s == ',') ++s;
                    }
                }
                if (c.xy.size() >= 4) _clamps.push_back(c);
            }
        }
        _loaded = true;
    }

    bool save_clamps() {
        _updated      = stats_iso_now();
        std::string t = "{\"version\":1,\"updated\":" + _updated + ",\"exported\":" + _exported + ",\"exported_g54\":" + _exportedG54 +
                        ",\n\"clamps\":[\n";
        for (size_t i = 0; i < _clamps.size(); i++) {
            const Clamp& c = _clamps[i];
            std::string  pts;
            char         b[48];
            for (size_t k = 0; k + 1 < c.xy.size(); k += 2) {
                snprintf(b, sizeof(b), "%s[%.3f,%.3f]", k ? "," : "", c.xy[k], c.xy[k + 1]);
                pts += b;
            }
            if (std::isnan(c.top)) snprintf(b, sizeof(b), "null");
            else snprintf(b, sizeof(b), "%.3f", c.top);
            t += "{\"name\":\"" + c.name + "\",\"shape\":\"" + (c.xy.size() == 4 ? "rect" : "poly") + "\",\"points\":[" + pts +
                 "],\"top_z\":" + b + ",\"updated\":" + c.updated + "}" + (i + 1 < _clamps.size() ? ",\n" : "\n");
        }
        t += "]}\n";
        make_dir("/.dpc");
        bool ok = write_atomic(CLAMPS, t);
        if (ok) allChannels.print("[MSG:Clamps:changed]\n");
        return ok;
    }

    std::string next_name() {
        for (int n = 1; n < 100; n++) {
            std::string nm = "C" + std::to_string(n);
            bool        used = false;
            for (auto& c : _clamps) used |= strcasecmp(c.name.c_str(), nm.c_str()) == 0;
            if (!used) return nm;
        }
        return "C99";
    }

    bool clamp_command(const char* c, Channel& ch) {
        char m[220];
        const char* gate = recov_clamp_gate();
        if (strcasecmp(c, "Gate") == 0) {
            snprintf(m, sizeof(m), "[MSG:ClampGate:%s]\n", gate);
            ch.print(m);
            return true;
        }
        if (strcasecmp(c, "List") == 0) {
            if (sd_unavailable()) {
                ch.print("[MSG:ShopErr:no SD card]\n");
                return true;
            }
            load_clamps();
            for (auto& cl : _clamps) {
                std::string pts;
                char        b[40];
                for (size_t k = 0; k + 1 < cl.xy.size(); k += 2) {
                    snprintf(b, sizeof(b), "%s%.3f,%.3f", k ? ";" : "", cl.xy[k], cl.xy[k + 1]);
                    pts += b;
                }
                if (std::isnan(cl.top)) snprintf(b, sizeof(b), "none");
                else snprintf(b, sizeof(b), "%.3f", cl.top);
                std::string l = "[MSG:Clamp:" + cl.name + ":" + (cl.xy.size() == 4 ? "rect" : "poly") + ":" + pts + ":" + b + "]\n";
                ch.print(l.c_str());
            }
            if (_marking) {
                snprintf(m, sizeof(m), "[MSG:ClampMarking:%s:%u:%s]\n", _cur.name.c_str(), (unsigned)(_cur.xy.size() / 2),
                         std::isnan(_cur.top) ? "none" : "set");
                ch.print(m);
            }
            snprintf(m, sizeof(m), "[MSG:ClampsEnd:%u:%s]\n", (unsigned)_clamps.size(), gate);
            ch.print(m);
            return true;
        }
        // every other command changes the record: Idle, a card, and (marking) the homing gate
        if (!idle_ok(ch)) return true;
        load_clamps();
        auto need_gate = [&]() {
            if (strcmp(gate, "ok") == 0) return true;
            ch.print(strcmp(gate, "nohoming") == 0 ? "[MSG:ShopErr:Clamp marking needs homing switches]\n"
                                                    : "[MSG:ShopErr:Home the machine first - clamp marks use machine coordinates]\n");
            return false;
        };
        if (strncasecmp(c, "Begin", 5) == 0) {
            if (!need_gate()) return true;
            _cur      = Clamp();
            _cur.name = (c[5] == '=' && c[6]) ? clean(c + 6, 8) : next_name();
            _marking  = true;
            snprintf(m, sizeof(m), "[MSG:ClampMarking:%s:0:none]\n", _cur.name.c_str());
            ch.print(m);
            return true;
        }
        if (strcasecmp(c, "Point") == 0 || strcasecmp(c, "Top") == 0) {
            if (!_marking) {
                ch.print("[MSG:ShopErr:$Clamps/Begin first]\n");
                return true;
            }
            if (!need_gate()) return true;
            float* mp = get_mpos();
            if (strcasecmp(c, "Top") == 0) {
                _cur.top = mp[2];
            } else {
                if (_cur.xy.size() >= 16) {
                    ch.print("[MSG:ShopErr:8 points at most]\n");
                    return true;
                }
                _cur.xy.push_back(mp[0]);
                _cur.xy.push_back(mp[1]);
            }
            snprintf(m, sizeof(m), "[MSG:ClampMarking:%s:%u:%s]\n", _cur.name.c_str(), (unsigned)(_cur.xy.size() / 2),
                     std::isnan(_cur.top) ? "none" : "set");
            ch.print(m);
            return true;
        }
        if (strcasecmp(c, "Cancel") == 0) {
            _marking = false;
            ch.print("[MSG:ClampMarking:none:0:none]\n");
            return true;
        }
        if (strcasecmp(c, "End") == 0) {
            if (!_marking) {
                ch.print("[MSG:ShopErr:$Clamps/Begin first]\n");
                return true;
            }
            size_t n = _cur.xy.size() / 2;
            if (n < 2 || n > 8) {
                ch.print("[MSG:ShopErr:2 corners (rectangle) or 3 to 8 points (polygon)]\n");
                return true;
            }
            if (std::isnan(_cur.top)) {
                ch.print("[MSG:ShopErr:set the clamp top first ($Clamps/Top)]\n");
                return true;
            }
            if (n == 2 && (fabsf(_cur.xy[0] - _cur.xy[2]) < 0.5f || fabsf(_cur.xy[1] - _cur.xy[3]) < 0.5f)) {
                ch.print("[MSG:ShopErr:the two corners must be opposite corners]\n");
                return true;
            }
            _cur.updated = stats_iso_now();
            bool replaced = false;
            for (auto& cl : _clamps) {
                if (strcasecmp(cl.name.c_str(), _cur.name.c_str()) == 0) {
                    cl       = _cur;
                    replaced = true;
                }
            }
            if (!replaced) {
                if (_clamps.size() >= 32) {
                    ch.print("[MSG:ShopErr:32 clamps at most]\n");
                    return true;
                }
                _clamps.push_back(_cur);
            }
            _marking = false;
            if (!save_clamps()) ch.print("[MSG:ShopErr:could not write clamps.json]\n");
            return true;
        }
        if (strncasecmp(c, "Delete=", 7) == 0) {
            size_t before = _clamps.size();
            for (size_t i = 0; i < _clamps.size(); i++) {
                if (strcasecmp(_clamps[i].name.c_str(), c + 7) == 0) {
                    _clamps.erase(_clamps.begin() + i);
                    break;
                }
            }
            if (_clamps.size() == before) {
                ch.print("[MSG:ShopErr:no such clamp]\n");
                return true;
            }
            if (!save_clamps()) ch.print("[MSG:ShopErr:could not write clamps.json]\n");
            return true;
        }
        if (strcasecmp(c, "Clear") == 0) {
            _clamps.clear();
            _marking = false;
            if (!save_clamps()) ch.print("[MSG:ShopErr:could not write clamps.json]\n");
            return true;
        }
        if (strncasecmp(c, "Exported=", 9) == 0) {
            float x = 0, y = 0, z = 0;
            if (sscanf(c + 9, "%f,%f,%f", &x, &y, &z) != 3) {
                ch.print("[MSG:ShopErr:use $Clamps/Exported=<x>,<y>,<z>]\n");
                return true;
            }
            char b[64];
            snprintf(b, sizeof(b), "[%.3f,%.3f,%.3f]", x, y, z);
            _exportedG54 = b;
            _exported    = stats_iso_now();
            if (!save_clamps()) ch.print("[MSG:ShopErr:could not write clamps.json]\n");
            return true;
        }
        return false;
    }
}

bool shopdata_command(const char* line, Channel& channel) {
    if (strncasecmp(line, "$Offcut/", 8) == 0) return offcut_command(line + 8, channel);
    if (strncasecmp(line, "$Clamps/", 8) == 0) return clamp_command(line + 8, channel);
    return false;
}

void shopdata_poll() {
    // any alarm (entered): clamp marks need a new homing (Recovery.h)
    static bool wasAlarm = false;
    bool        alarm    = state_is(State::Alarm) || state_is(State::Critical);
    if (alarm && !wasAlarm) {
        recov_clamp_lost();
        if (_marking) _marking = false;
    }
    wasAlarm = alarm;
}
