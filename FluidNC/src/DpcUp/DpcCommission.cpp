// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Commissioning helpers for the WebUI Setup Guide (handover 02 C):
//   $DPC/Config/Validate  [JSON:{"file":..,"board":..,"problems":[{"level":"error|warn","path":..,"msg":..,"fix":{"path":..,"value":..}}]}]
//                         the active config.yaml checked against the R3 pin map (R3 / R3.1)
//   $DPC/BootLog          the FluidNC messages of the last start (as $SS)
//   $DPC/Inputs           [JSON:{"limits":{"x":[m0,m1],..},"probe":..,"toolsetter":..,"control":"..","estop":..,"io16":[..]}]
//   $DPC/Config/Backup    the active config -> /sd/.dpc/config.backup.yaml (a header line with the time)
//   $DPC/Config/Restore   /sd/.dpc/config.backup.yaml -> the active config (takes effect at the next start)
#include "DpcUpdate.h"
#include "../PsramAlloc.h"
#include <strings.h>

#include "Channel.h"
#include "Config.h"
#include "ExpanderMonitor.h"
#include "FluidPath.h"
#include "Limit.h"
#include "Logging.h"
#include "Machine/MachineConfig.h"
#include "Module.h"
#include "SettingsDefinitions.h"
#include "Settings.h"
#include "StartupLog.h"

#include <Arduino.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <vector>

namespace DpcUpdate {
    namespace {
        std::string js(const std::string& s) {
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

        // ---------------------------------------------------------------- config.yaml, the simple way
        // Every "key: value" with its path ("axes/y/motor1/standard_stepper/step_pin").
        // The storage is in PSRAM: as std::map and std::set of std::string the 300
        // lines of a usual config.yaml took all of the ~35 KB of internal RAM that
        // are free with the WebUI open (bench 27 Dec 2026: lowest 0 KB, the SPI
        // reserve spent). Paths are compared without case, as the configuration
        // parser does ("X:" and "x:" are the same axis).
        class Table {
            struct Entry {
                PsramString path, value;
            };
            std::vector<Entry, PsramAlloc<Entry>> _e;

            const Entry* find(const std::string& path) const {
                for (auto it = _e.rbegin(); it != _e.rend(); ++it) {  // the last one wins
                    if (it->path.size() == path.size() && strcasecmp(it->path.c_str(), path.c_str()) == 0) {
                        return &*it;
                    }
                }
                return nullptr;
            }

        public:
            void        add(const std::string& path, const std::string& value) { _e.push_back({ PsramString(path.c_str()), PsramString(value.c_str()) }); }
            bool        count(const std::string& path) const { return find(path) != nullptr; }
            std::string operator[](const std::string& path) const {
                auto e = find(path);
                return e ? std::string(e->value.c_str()) : std::string();
            }
            size_t      size() const { return _e.size(); }
            // the path as the file spells it: a fix is written to that key
            std::string spelled(const std::string& path) const {
                auto e = find(path);
                return e ? std::string(e->path.c_str()) : path;
            }
            std::string path(size_t i) const { return _e[i].path.c_str(); }
        };
        struct Yaml {
            Table leaf;      // path -> value, in file order
            Table sections;  // paths of keys with children / no value
        };
        std::string trim(const std::string& s) {
            size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
            return a == std::string::npos ? "" : s.substr(a, b - a + 1);
        }
        bool parseYaml(const std::string& text, Yaml& y) {
            std::vector<std::pair<int, std::string>> stack;
            size_t                                   pos = 0;
            while (pos < text.size()) {
                size_t      e    = text.find('\n', pos);
                std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
                pos              = e == std::string::npos ? text.size() : e + 1;
                // comments: a # at the start or after a space (not inside a value like "gpio.4#")
                size_t h = line.find('#');
                while (h != std::string::npos && h > 0 && line[h - 1] != ' ' && line[h - 1] != '\t') {
                    h = line.find('#', h + 1);
                }
                if (h != std::string::npos) {
                    line.erase(h);
                }
                if (trim(line).empty()) {
                    continue;
                }
                int ind = 0;
                while (ind < (int)line.size() && line[ind] == ' ') {
                    ++ind;
                }
                size_t c = line.find(':');
                if (c == std::string::npos) {
                    continue;
                }
                std::string key = trim(line.substr(ind, c - ind)), val = trim(line.substr(c + 1));
                if (val.size() >= 2 && (val[0] == '"' || val[0] == '\'') && val.back() == val[0]) {
                    val = val.substr(1, val.size() - 2);
                }
                while (!stack.empty() && stack.back().first >= ind) {
                    stack.pop_back();
                }
                std::string path;
                for (auto& s : stack) {
                    path += s.second + "/";
                }
                path += key;
                if (val.empty()) {
                    y.sections.add(path, "");
                    stack.push_back({ ind, key });
                } else {
                    y.leaf.add(path, val);
                }
            }
            return true;
        }
        std::string lastKey(const std::string& p) { return p.substr(p.rfind('/') == std::string::npos ? 0 : p.rfind('/') + 1); }
        std::string parentOf(const std::string& p) { return p.rfind('/') == std::string::npos ? "" : p.substr(0, p.rfind('/')); }
        int         gpioOf(const std::string& v) {
            std::string s = v;
            for (auto& c : s) {
                c = (char)tolower((unsigned char)c);
            }
            if (s.compare(0, 5, "gpio.")) {
                return -1;
            }
            return atoi(s.c_str() + 5);
        }

        // ---------------------------------------------------------------- the R3 pin map
        enum Dir : uint8_t { In, Out, Bus };
        struct Pin {
            int         gpio;
            const char* name;
            Dir         dir;
            const char* keys;  // the config keys this line is for ("|step_pin|output_pin|"), "" = any of its direction
        };
        const Pin R3_PINS[] = {
            { 4, "X STEP", Out, "|step_pin|" },
            { 5, "X DIR", Out, "|direction_pin|" },
            { 6, "Y STEP", Out, "|step_pin|" },
            { 7, "Y DIR", Out, "|direction_pin|" },
            { 15, "Z STEP", Out, "|step_pin|" },
            { 16, "Z DIR", Out, "|direction_pin|" },
            { 17, "A STEP", Out, "|step_pin|output_pin|" },  // a laser / 0-10 V on A STEP when there is no A axis
            { 18, "A DIR", Out, "|direction_pin|" },
            { 8, "STEP_EN (step/dir enable)", Out, "|shared_stepper_disable_pin|disable_pin|" },
            { 47, "LIM_X input", In, "" },
            { 48, "LIM_Y input", In, "" },
            { 38, "LIM_A input", In, "" },
            { 3, "LIM_Z / PROBE input", In, "" },
            { 21, "PWM / 0-10 V output", Out, "|output_pin|" },
            { 39, "relay K1", Out, "|enable_pin|flood_pin|mist_pin|output_pin|direction_pin|" },
            { 1, "UART1 TX (pendant)", Bus, "|txd_pin|" },
            { 2, "UART1 RX (pendant)", Bus, "|rxd_pin|" },
            { 42, "RS485 TX", Bus, "|txd_pin|" },
            { 41, "RS485 RX", Bus, "|rxd_pin|" },
            { 40, "RS485 DE", Bus, "|rts_pin|" },
            { 43, "UART0 TX (J7)", Bus, "|txd_pin|" },
            { 44, "UART0 RX (J7)", Bus, "|rxd_pin|" },
            { 10, "SD card CS", Bus, "|cs_pin|" },
            { 11, "SPI MOSI", Bus, "|mosi_pin|" },
            { 12, "SPI SCK", Bus, "|sck_pin|" },
            { 13, "SPI MISO", Bus, "|miso_pin|" },
            { 14, "W5500 CS", Bus, "|cs_pin|" },
            { 9, "W5500 INT", Bus, "|int_pin|" },
        };
        const Pin R31_ESTOP = { 46, "E-stop sense (R3.1)", In, "|estop_pin|" };

        bool outputKey(const std::string& k) {
            static const char* const O[] = { "step_pin", "direction_pin", "disable_pin", "shared_stepper_disable_pin", "shared_stepper_reset_pin",
                                             "output_pin", "enable_pin", "flood_pin", "mist_pin", "txd_pin", "rts_pin", "mosi_pin", "sck_pin", "cs_pin",
                                             "rst_pin" };
            for (auto o : O) {
                if (k == o) {
                    return true;
                }
            }
            return false;
        }

        struct Problem {
            const char* level;
            std::string path, msg, fixPath, fixValue;
        };

        const char* const VFDS[] = { "Huanyang", "H100", "H2A", "YL620", "NowForever", "SiemensV20", "DeltaMS300", "FolinnBD600", "MollomG70", "ModbusVFD" };

        std::string boardName() { return config ? config->_board : ""; }
        bool        isR31() { return boardName().find("R3.1") != std::string::npos; }

        void validate(const std::string& text, std::vector<Problem>& out) {
            Yaml y;
            parseYaml(text, y);
            auto add = [&](const char* level, const std::string& path, const std::string& msg, const std::string& fp = "", const std::string& fv = "") {
                if (out.size() < 40) {  // more help nobody, and they cost internal RAM
                    out.push_back({ level, path, msg, fp, fv });
                }
            };
            bool r31 = isR31();

            // ---- pins: on this R3, used for what they are, once
            std::map<int, std::vector<std::string>> used;
            for (size_t i = 0; i < y.leaf.size(); i++) {
                std::string p = y.leaf.path(i);
                std::string k = lastKey(p);
                if (!(k == "pin" || (k.size() > 4 && k.compare(k.size() - 4, 4, "_pin") == 0))) {
                    continue;
                }
                int g = gpioOf(y.leaf[p]);
                if (g < 0) {
                    continue;  // NO_PIN, expander or I2S pins
                }
                used[g].push_back(p);
                const Pin* pin = nullptr;
                for (auto& q : R3_PINS) {
                    if (q.gpio == g) {
                        pin = &q;
                    }
                }
                if (!pin && g == 46 && r31) {
                    pin = &R31_ESTOP;
                }
                char b[160];
                if (!pin) {
                    const char* why = g == 46       ? "not connected on an R3 (the E-stop is read on GPIO46 only from R3.1)"
                                      : g == 0 || g == 45 ? "a strapping pin, not brought out on the R3"
                                      : g >= 26 && g <= 37 ? "used by the flash / PSRAM"
                                      : g == 19 || g == 20 ? "the USB port"
                                                           : "not wired on the R3";
                    snprintf(b, sizeof(b), "gpio.%d is %s", g, why);
                    add("error", p, b);
                    continue;
                }
                bool        outK = outputKey(k);
                std::string kk   = "|" + k + "|";
                bool        fits = pin->keys[0] ? strstr(pin->keys, kk.c_str()) != nullptr : (pin->dir == In ? !outK : outK);
                // a bus pin is right only in the section it belongs to
                if (fits && (g == 10 || g == 14)) {
                    fits = parentOf(p) == (g == 10 ? "sdcard" : "ethernet");
                }
                if (fits && g == 46) {
                    fits = parentOf(p) == "control";
                }
                if (!fits) {
                    snprintf(b, sizeof(b), "gpio.%d is the R3's %s (%s): it can't be %s", g, pin->name,
                             pin->dir == In ? "an input" : pin->dir == Out ? "an output" : "a bus line", k.c_str());
                    add("error", p, b);
                }
            }
            for (auto& u : used) {
                if (u.second.size() < 2) {
                    continue;
                }
                std::string list;
                for (auto& p : u.second) {
                    list += (list.empty() ? "" : ", ") + p;
                }
                // the special case: 0-10 V and a PWM / laser on the same output
                std::set<std::string> kinds;
                for (auto& p : u.second) {
                    std::string top = p.substr(0, p.find('/'));
                    if (top == "10V" || top == "PWM" || top == "Laser" || top == "BESC") {
                        kinds.insert(top);
                    }
                }
                char b[200];
                if (kinds.size() >= 2) {
                    snprintf(b, sizeof(b), "gpio.%d drives both the %s and the %s spindle: 0-10 V and PWM / laser can't share one output", u.first,
                             kinds.begin()->c_str(), std::next(kinds.begin())->c_str());
                    add("error", u.second[1], b);
                    continue;
                }
                bool probeZ = u.first == 3;
                for (auto& p : u.second) {
                    probeZ &= p == "probe/pin" || p.find("limit_") != std::string::npos;
                }
                if (probeZ && y.leaf.count("probe/pin")) {
                    add("error", "probe/pin", "the probe and the Z limit are one input (gpio.3): set probe use_z_limit_pin instead of the pin",
                        "probe/use_z_limit_pin", "true");
                    continue;
                }
                snprintf(b, sizeof(b), "gpio.%d is used more than once: %s", u.first, list.c_str());
                add("error", u.second[1], b);
            }

            // ---- axes
            static const char* const AX[] = { "x", "y", "z", "a", "b", "c" };
            for (auto ax : AX) {
                std::string a = std::string("axes/") + ax;
                if (!y.sections.count(a)) {
                    continue;
                }
                a             = y.sections.spelled(a);
                bool anyLimit = false;
                std::string lim[2];
                for (int m = 0; m < 2; m++) {
                    std::string mp = a + "/motor" + std::to_string(m);
                    if (!y.sections.count(mp)) {
                        continue;
                    }
                    for (size_t i = 0; i < y.leaf.size(); i++) {
                        std::string p = y.leaf.path(i);
                        if (strncasecmp(p.c_str(), (mp + "/").c_str(), mp.size() + 1) == 0 && lastKey(p).find("limit_") == 0 && gpioOf(y.leaf[p]) >= 0) {
                            anyLimit = true;
                            lim[m]   = y.leaf[p];
                        }
                    }
                    for (const char* drv : { "standard_stepper", "stepstick", "tmc_2208", "tmc_2209", "tmc_2130", "tmc_5160" }) {
                        std::string d = mp + "/" + drv;
                        if (!y.sections.count(d)) {
                            continue;
                        }
                        for (const char* need : { "step_pin", "direction_pin" }) {
                            if (gpioOf(y.leaf.count(d + "/" + need) ? y.leaf[d + "/" + need] : "") < 0) {
                                add("error", d + "/" + need, std::string("the ") + ax + " motor" + std::to_string(m) + " has no " + need);
                            }
                        }
                    }
                }
                // Y2: the second Y motor squares the gantry only with its own limit
                if (!strcmp(ax, "y") && y.sections.count(a + "/motor1")) {
                    if (lim[1].empty()) {
                        add("warn", a + "/motor1/limit_all_pin", "Y2 has no limit switch of its own: homing can't square the gantry", a + "/motor1/limit_all_pin",
                            "gpio.38:low");
                    }
                }
                int cycle = y.leaf.count(a + "/homing/cycle") ? atoi(y.leaf[a + "/homing/cycle"].c_str()) : (y.sections.count(a + "/homing") ? 1 : 0);
                if (cycle > 0 && !anyLimit) {
                    add("error", a + "/homing/cycle", std::string("homing on ") + ax + " without a limit pin", a + "/homing/cycle", "0");
                }
                std::string soft = y.leaf.count(a + "/soft_limits") ? y.leaf[a + "/soft_limits"] : "false";
                if (soft == "true" && cycle <= 0) {
                    add("warn", a + "/soft_limits", std::string("soft limits on ") + ax + " without homing: the limits are wherever the machine started",
                        a + "/soft_limits", "false");
                }
                if (y.leaf.count(a + "/max_travel_mm") && atof(y.leaf[a + "/max_travel_mm"].c_str()) <= 0) {
                    add("error", a + "/max_travel_mm", std::string("max_travel_mm of ") + ax + " is 0");
                }
            }

            // ---- RS485 VFD on the R3's RS485 port (UART pins 42 / 41 / 40)
            for (auto v : VFDS) {
                if (!y.sections.count(v)) {
                    continue;
                }
                std::string un = std::string(v) + "/uart_num";
                if (!y.leaf.count(un)) {
                    add("error", un, std::string(v) + " has no uart_num", un, "2");
                    continue;
                }
                std::string u = "uart" + y.leaf[un];
                if (!y.sections.count(u)) {
                    add("error", u, std::string(v) + " uses " + u + ", which is not configured");
                    continue;
                }
                const char* want[3][2] = { { "txd_pin", "gpio.42" }, { "rxd_pin", "gpio.41" }, { "rts_pin", "gpio.40" } };
                for (auto& w : want) {
                    std::string p = u + "/" + w[0];
                    if (!y.leaf.count(p) || gpioOf(y.leaf[p]) != atoi(w[1] + 5)) {
                        add("error", p, std::string("the R3's RS485 port is on ") + w[1] + " for " + w[0], p, w[1]);
                    }
                }
            }

            // ---- what FluidNC itself said when it read the config
            std::string boot = StartupLog::text();
            size_t      at   = 0;
            while (at < boot.size()) {
                size_t      e = boot.find('\n', at);
                std::string l = boot.substr(at, e == std::string::npos ? std::string::npos : e - at);
                at            = e == std::string::npos ? boot.size() : e + 1;
                bool err = l.find("[MSG:ERR") != std::string::npos, warn = l.find("[MSG:WARN") != std::string::npos;
                if (err || warn) {
                    size_t c = l.find(": ");
                    add(err ? "error" : "warn", "", trim(c == std::string::npos ? l : l.substr(c + 2)));
                }
            }
        }

        bool readFile(const FluidPath& p, std::string& text) {
            FILE* f = fopen(p.c_str(), "r");
            if (!f) {
                return false;
            }
            char   b[512];
            size_t n;
            while ((n = fread(b, 1, sizeof(b), f)) > 0) {
                text.append(b, n);
            }
            fclose(f);
            return true;
        }
        bool writeFile(const FluidPath& p, const std::string& text) {
            FILE* f = fopen(p.c_str(), "w");
            if (!f) {
                return false;
            }
            bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
            return fclose(f) == 0 && ok;
        }
        FluidPath activeConfig(std::error_code& ec) { return FluidPath { config_filename->get(), LocalFS, ec }; }

        Error cmdValidate(const char*, AuthenticationLevel, Channel& out) {
            std::error_code ec;
            std::string     text;
            FluidPath       p = activeConfig(ec);
            if (ec || !readFile(p, text)) {
                log_error_to(out, "Can't read " << config_filename->get());
                return Error::FsFailedOpenFile;
            }
            std::vector<Problem> pr;
            validate(text, pr);
            std::string j = "{\"file\":" + js(config_filename->get()) + ",\"board\":" + js(boardName()) + ",\"problems\":[";
            for (size_t i = 0; i < pr.size(); i++) {
                j += (i ? ",{" : "{") + std::string("\"level\":") + js(pr[i].level) + ",\"path\":" + js(pr[i].path) + ",\"msg\":" + js(pr[i].msg);
                if (!pr[i].fixPath.empty()) {
                    j += ",\"fix\":{\"path\":" + js(pr[i].fixPath) + ",\"value\":" + js(pr[i].fixValue) + "}";
                }
                j += "}";
            }
            log_stream(out, "[JSON:" << j << "]}");
            return Error::Ok;
        }

        Error cmdBootLog(const char*, AuthenticationLevel, Channel& out) {
            StartupLog::dump(out);
            return Error::Ok;
        }

        Error cmdInputs(const char*, AuthenticationLevel, Channel& out) {
            if (!config) {
                return Error::ConfigurationInvalid;
            }
            MotorMask   lim = limits_get_state();
            std::string j   = "{\"limits\":{";
            auto        n   = config->_axes->_numberAxis;
            for (axis_t a = X_AXIS; a < n; a++) {
                std::string an = Machine::Axes::axisName(a);
                for (auto& c : an) {
                    c = (char)tolower((unsigned char)c);
                }
                j += (a ? ",\"" : "\"") + an + "\":[" +
                     (bitnum_is_true(lim, Machine::Axes::motor_bit(a, 0)) ? "1" : "0") + "," +
                     (bitnum_is_true(lim, Machine::Axes::motor_bit(a, 1)) ? "1" : "0") + "]";
            }
            std::string ctl = config->_control->report_status();
            j += "},\"probe\":" + std::string(config->_probe->get_state() ? "true" : "false") +
                 ",\"toolsetter\":" + (config->_probe->toolsetterPin().get() ? "true" : "false") + ",\"control\":" + js(ctl) +
                 ",\"estop\":" + (ctl.find('E') != std::string::npos ? "true" : "false") + ",\"io16\":[";
            uint32_t now = millis();
            bool     first = true;
            for (auto* m : ExpanderMonitor::all()) {
                char b[24];
                snprintf(b, sizeof(b), "0x%04X", m->inputs());
                j += (first ? "{" : ",{") + std::string("\"channel\":") + std::to_string(m->channel()) + ",\"id\":" + js(m->id()) +
                     ",\"online\":" + (m->online(now) ? "true" : "false") + ",\"in\":\"" + b + "\"}";
                first = false;
            }
            log_stream(out, "[JSON:" << j << "]}");
            return Error::Ok;
        }

        Error cmdBackup(const char*, AuthenticationLevel, Channel& out) {
            std::error_code ec;
            std::string     text;
            FluidPath       src = activeConfig(ec);
            if (ec || !readFile(src, text)) {
                log_error_to(out, "Can't read " << config_filename->get());
                return Error::FsFailedOpenFile;
            }
            FluidPath dir { "/.dpc", SD, ec };
            if (ec) {
                log_error_to(out, "Backup: no SD card");
                return Error::FsFailedMount;
            }
            stdfs::create_directories(dir, ec);
            char      stamp[40];
            time_t    t = time(nullptr);
            struct tm tm;
            if (t > 1600000000 && gmtime_r(&t, &tm)) {
                strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S UTC", &tm);
            } else {
                snprintf(stamp, sizeof(stamp), "uptime %lu s (no clock)", (unsigned long)(millis() / 1000));
            }
            std::string head = std::string("# dpCREATOR config backup of ") + config_filename->get() + ", " + stamp + "\n";
            FluidPath   dst  = dir;
            dst /= "config.backup.yaml";
            if (!writeFile(dst, head + text)) {
                log_error_to(out, "Backup: can't write /sd/.dpc/config.backup.yaml");
                return Error::FsFailedCreateFile;
            }
            log_info_to(out, "Config saved to /sd/.dpc/config.backup.yaml (" << stamp << ")");
            return Error::Ok;
        }

        Error cmdRestore(const char*, AuthenticationLevel, Channel& out) {
            std::error_code ec;
            FluidPath       src { "/.dpc/config.backup.yaml", SD, ec };
            std::string     text;
            if (ec || !readFile(src, text)) {
                log_error_to(out, "Restore: no /sd/.dpc/config.backup.yaml");
                return Error::FsFailedOpenFile;
            }
            if (text.compare(0, 2, "# ") == 0 && text.find("dpCREATOR config backup") < text.find('\n')) {
                text.erase(0, text.find('\n') + 1);  // our header line
            }
            FluidPath dst = activeConfig(ec);
            if (ec || !writeFile(dst, text)) {
                log_error_to(out, "Restore: can't write " << config_filename->get());
                return Error::FsFailedCreateFile;
            }
            log_info_to(out, "Config restored from the backup: it takes effect at the next start ($Bye)");
            return Error::Ok;
        }

        class Module_ : public Module {
        public:
            Module_(const char* name) : Module(name) {}
            void init() override {
                new UserCommand("DCV", "DPC/Config/Validate", cmdValidate, anyState);
                new UserCommand("DBL", "DPC/BootLog", cmdBootLog, anyState);
                new UserCommand("DIN", "DPC/Inputs", cmdInputs, anyState);
                new UserCommand("DCB", "DPC/Config/Backup", cmdBackup, anyState);
                new UserCommand("DCR", "DPC/Config/Restore", cmdRestore, notIdleOrAlarm);
            }
        };
        ModuleFactory::InstanceBuilder<Module_> __attribute__((init_priority(110))) dpccommission_module("dpccommission", true);
    }  // namespace
}  // namespace DpcUpdate
