// JobCheck.cpp - see JobCheck.h.
#include "JobCheck.h"

#include "Channel.h"   // maxLine
#include "LineKeep.h"

#include "GCode.h"           // gc_state, CoordIndex
#include "ToolLib.h"         // toollib_spindle_for
#include "ToolLen.h"
#include "ToolMemory.h"      // tool_in
#include "Settings.h"        // coords[]: stored work offsets
#include "Limit.h"           // limitsMinPosition / limitsMaxPosition: the work area
#include "Machine/Axes.h"    // Axes::_numberAxis
#include "Machine/MachineConfig.h"  // config
#include "Machine/Axis.h"    // _softLimits
#include "UartChannel.h"  // openLoop()
#include "Automation.h"   // automation_has_mcode
#include "Probe.h"
#include "Machine/Homing.h"  // homed_since_boot()
#include "State.h"           // state_is
#include "DpcPosition.h"     // position trusted
#include "FluidPath.h"       // keeps the SD card mounted while we read
#include "Driver/ram_guard.h"
#include "Spindles/VFD/VFDProtocol.h"
#include "Spindles/Spindle.h"  // spindle, SpindleFactory: which spindle a tool selects

#include <Arduino.h>  // micros
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#ifdef ARDUINO_ARCH_ESP32
#    include <esp_heap_caps.h>
#endif

namespace JobCheck {
    // ---- CRC-32 (reflected 0xEDB88320), a 16-entry table in flash
    static const uint32_t crc_nib[16] = { 0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4,
                                          0x4DB26158, 0x5005713C, 0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
                                          0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C };
    uint32_t crc32_update(uint32_t crc, const void* data, size_t len) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        crc              = ~crc;
        while (len--) {
            crc ^= *p++;
            crc = (crc >> 4) ^ crc_nib[crc & 15];
            crc = (crc >> 4) ^ crc_nib[crc & 15];
        }
        return ~crc;
    }

    // ---- Extents. Slots 0..8: G54..G59.3; 9: the system active when the job
    // starts (until the file selects one); 10: machine coordinates (G53, G28/G30).
    // Work slots come twice: with the tool length offset in force, and after
    // the file cancelled it (G49, in most CAM headers): box[slot + N_SLOTS].
    static const int SLOT_ACTIVE = 9, SLOT_MACHINE = 10, N_SLOTS = 11, N_AX = 3;
    struct Box {
        bool  used[N_AX] = { false, false, false };
        float mn[N_AX], mx[N_AX];
        void  add(int a, float v) {
            if (!used[a]) {
                used[a] = true;
                mn[a] = mx[a] = v;
            } else {
                if (v < mn[a]) mn[a] = v;
                if (v > mx[a]) mx[a] = v;
            }
        }
    };

    struct ScanState {
        std::string                path;
        std::unique_ptr<FluidPath> mount;
        FILE*                      f       = nullptr;
        bool                       active  = false;
        Scan                       res;
        Box                        box[2 * N_SLOTS];
        // parser state
        float pos[N_AX]   = { 0, 0, 0 };
        bool  known[N_AX] = { false, false, false };  // unknown: where the machine is at the start
        bool  abs   = true;
        bool  inch  = false;
        int   motion = -1;
        int   plane  = 0;  // 0 G17 (XY), 1 G18 (ZX), 2 G19 (YZ)
        int   slot   = SLOT_ACTIVE;
        bool  g49    = false;
        // Tools: which spindles the job uses (the tool check asks only those).
        uint16_t tools[16];
        uint8_t  ntools          = 0;
        bool     tools_overflow  = false;
        int32_t  pend_t          = -1;     // last T word
        bool     m6_seen         = false;
        bool     m6_no_t         = false;  // M6 with no T before it: the tool selected now
        bool     spin_before_m6  = false;  // M3/M4 before any M6: the spindle active now
        std::string cant;  // why the travel cannot be checked (first reason)
        uint32_t    line = 0;
        uint32_t    bad_line = 0;   // the first line with a code that the parser refuses
        char        bad_code[16] = "";
        int32_t     last_t = -1;    // the tool after the last M6
        uint32_t    long_line = 0;  // the first line whose code does not fit (LineKeep.h)
    };
    // ~700 bytes: in PSRAM, made on the first Prepare (internal RAM stays free).
    static ScanState& scan_state() {
        static ScanState* st = nullptr;
        if (!st) {
            void* m = nullptr;
#ifdef ARDUINO_ARCH_ESP32
            m = heap_caps_malloc(sizeof(ScanState), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
            st = m ? new (m) ScanState() : new ScanState();
        }
        return *st;
    }
#define _s scan_state()

    const Scan&        scan() { return _s.res; }
    const std::string& scanned_path() { return _s.path; }
    bool               scanning() { return _s.active; }

    static void close_file() {
        if (_s.f) {
            fclose(_s.f);
            _s.f = nullptr;
        }
        _s.mount.reset();
        _s.active = false;
    }
    void scan_cancel() { close_file(); }

    static void cant(const char* why) {
        if (_s.cant.empty()) {
            char b[120];
            snprintf(b, sizeof(b), "%s (line %u)", why, (unsigned)_s.line);
            _s.cant = b;
        }
    }

    bool scan_begin(const std::string& path, std::string& why) {
        close_file();
        _s      = ScanState();
        _s.path = path;
        std::error_code ec;
        _s.mount.reset(new FluidPath(path, SD, ec));
        if (ec) {
            why = "no SD card (" + ec.message() + ")";
            _s.mount.reset();
            return false;
        }
        errno = 0;
        _s.f  = fopen(path.c_str(), "r");
        if (!_s.f) {
            why = std::string("cannot open the file (") + (errno ? strerror(errno) : "unknown") + ")";
            _s.mount.reset();
            return false;
        }
        _s.active = true;
        return true;
    }

    static float mm(float v) { return _s.inch ? v * 25.4f : v; }
    static Box&  work_box() { return _s.box[_s.slot + (_s.g49 ? N_SLOTS : 0)]; }

    // Arc extents in its plane: start, end and every quarter point it passes.
    static void arc_box(int a0x, int a1x, float sa, float sb, float ea, float eb, float ca, float cb, bool cw) {
        Box&  b = work_box();
        float r = hypotf(sa - ca, sb - cb);
        b.add(a0x, sa), b.add(a1x, sb), b.add(a0x, ea), b.add(a1x, eb);
        double t0 = atan2(sb - cb, sa - ca), t1 = atan2(eb - cb, ea - ca);
        const double eps = 1e-9;
        if (cw) {
            if (t1 >= t0 - eps) t1 -= 2 * M_PI;  // equal: full circle
        } else {
            if (t1 <= t0 + eps) t1 += 2 * M_PI;
        }
        double lo = std::min(t0, t1), hi = std::max(t0, t1);
        for (int k = (int)floor(lo / M_PI_2); k <= (int)ceil(hi / M_PI_2); ++k) {
            double th = k * M_PI_2;
            if (th < lo || th > hi) continue;
            b.add(a0x, (float)(ca + r * cos(th)));
            b.add(a1x, (float)(cb + r * sin(th)));
        }
    }

    // G-code number: [+-]digits[.digits]. Not strtof: with the spaces gone,
    // "G0X1200" would read as the hex number 0X1200 (and "1E3" as 1000).
    static bool parse_num(const char*& p, float& v) {
        const char* q   = p;
        bool        neg = false;
        if (*q == '+' || *q == '-') neg = *q++ == '-';
        double val = 0, scale = 1;
        bool   digits = false;
        while (isdigit((unsigned char)*q)) val = val * 10 + (*q++ - '0'), digits = true;
        if (*q == '.') {
            ++q;
            while (isdigit((unsigned char)*q)) scale /= 10, val += (*q++ - '0') * scale, digits = true;
        }
        if (!digits) return false;
        v = (float)(neg ? -val : val);
        p = q;
        return true;
    }

    // What gc_execute_line() takes; anything else ended the job in the cut with
    // ALARM:17 (T-r3-044 d). tools/tool_change_test.py compares the two lists
    // number by number. num: the number times 100
    static bool code_known(char letter, int num, bool m6_before) {
        const int n = num / 100, f = num % 100;
        if (letter == 'G') {
            switch (n) {
                case 28: case 30: case 92: return f == 0 || f == 10;
                case 38: return config->_probe->exists() && (f == 20 || f == 30 || f == 40 || f == 50 || f == 60 || f == 70 || f == 80 || f == 90);
                case 43: return f == 10;
                case 49: return true;
                case 59: return f == 0 || f == 10 || f == 20 || f == 30;
                case 91: return f == 0 || f == 10;
                case 0: case 1: case 2: case 3: case 4: case 10: case 17: case 18: case 19: case 20: case 21: case 40: case 53: case 54:
                case 55: case 56: case 57: case 58: case 61: case 80: case 90: case 93: case 94: return f == 0;
                default: return false;
            }
        }
        if (letter == 'M') {
            if (n == 7 || n == 8) return f == 0 || f == 10;
            if (f) return false;
            if (n == 4) {
                Spindles::Spindle* s = m6_before && _s.last_t >= 0 ? spindle_for_tool(uint32_t(_s.last_t)) : spindle;
                return !s || s->is_reversable || s->isRateAdjusted();
            }
            if (n == 56) return config->_enableParkingOverrideControl;
            if (n >= 100 && n <= 199) return automation_has_mcode(n);
            return n <= 3 || n == 5 || n == 6 || n == 9 || n == 30 || (n >= 61 && n <= 68);
        }
        if (letter == 'H') return false;
        static const char AXES[] = "ABCUVW";
        if (strchr(AXES, letter)) {
            static const int idx[] = { A_AXIS, B_AXIS, C_AXIS, U_AXIS, V_AXIS, W_AXIS };
            return int(Machine::Axes::_numberAxis) > idx[strchr(AXES, letter) - AXES];
        }
        return true;
    }

    static void process(char* ln) {
        ++_s.line;
        // Upper case, comments out.
        int  w = 0;
        bool paren = false;
        for (int r = 0; ln[r] && ln[r] != '\n' && ln[r] != '\r'; ++r) {
            char c = toupper((unsigned char)ln[r]);
            if (paren) {
                if (c == ')') paren = false;
                continue;
            }
            if (c == '(') {
                paren = true;
                continue;
            }
            if (c == ';') break;
            if (c == ' ' || c == '\t') continue;
            ln[w++] = c;
        }
        ln[w] = '\0';
        if (!*ln || *ln == '%' || *ln == '$' || *ln == '[') return;  // empty, tape marks, $ commands
        if (strchr(ln, '#') || strchr(ln, '[') || *ln == 'O') {
            cant("the file uses variables or flow control");
            return;
        }

        int   motion_now = -1;  // set on this line
        bool  g53 = false, home = false, frame = false;
        int   home_idx = 0;
        bool  has[N_AX] = { false, false, false };
        float val[N_AX] = { 0, 0, 0 };
        float ijk[3] = { 0, 0, 0 }, r = 0;
        bool  has_r = false;
        bool  m6 = false, spin = false;

        const char* p = ln;
        while (*p) {
            char L = *p++;
            if (!isalpha((unsigned char)L)) continue;
            float v;
            const char* word = p - 1;
            if (!parse_num(p, v)) continue;
            if (!_s.bad_line && !code_known(L, (int)lroundf(fabsf(v) * 100), _s.m6_seen)) {
                _s.bad_line = _s.line;
                snprintf(_s.bad_code, sizeof(_s.bad_code), "%.*s", (int)std::min<ptrdiff_t>(p - word, sizeof(_s.bad_code) - 1), word);
            }
            switch (L) {
                case 'G': {
                    int g = (int)lroundf(v * 10);
                    switch (g) {
                        case 0: motion_now = 0; break;
                        case 10: motion_now = 1; break;
                        case 20: motion_now = 2; break;
                        case 30: motion_now = 3; break;
                        case 382: case 383: case 384: case 385: motion_now = 1; break;  // probing: to its target
                        case 800: _s.motion = -1; break;
                        case 170: _s.plane = 0; break;
                        case 180: _s.plane = 1; break;
                        case 190: _s.plane = 2; break;
                        case 200: _s.inch = true; break;
                        case 210: _s.inch = false; break;
                        case 900: _s.abs = true; break;
                        case 910: _s.abs = false; break;
                        case 530: g53 = true; break;
                        case 280: home = true; home_idx = CoordIndex::G28; break;
                        case 300: home = true; home_idx = CoordIndex::G30; break;
                        case 490: _s.g49 = true; break;
                        case 100: case 281: case 301: case 431: case 920: case 921: case 922: case 923: frame = true; break;
                        default:
                            if (g >= 540 && g <= 590 && g % 10 == 0) _s.slot = (g - 540) / 10;
                            else if (g >= 591 && g <= 593) _s.slot = 6 + (g - 591);
                            break;
                    }
                    break;
                }
                case 'X': has[0] = true, val[0] = mm(v); break;
                case 'Y': has[1] = true, val[1] = mm(v); break;
                case 'Z': has[2] = true, val[2] = mm(v); break;
                case 'I': ijk[0] = mm(v); break;
                case 'J': ijk[1] = mm(v); break;
                case 'K': ijk[2] = mm(v); break;
                case 'R': r = mm(v), has_r = true; break;
                case 'T': _s.pend_t = (int32_t)lroundf(v); break;
                case 'M': {
                    int m = (int)lroundf(v);
                    if (m == 6) m6 = true;
                    if (m == 3 || m == 4) spin = true;
                    break;
                }
                default: break;
            }
        }
        // The tool change comes before the spindle start on the same line.
        if (m6) {
            _s.m6_seen = true;
            _s.last_t  = _s.pend_t;
            if (_s.pend_t < 0) {
                _s.m6_no_t = true;
            } else {
                bool have = false;
                for (int i = 0; i < _s.ntools; ++i) have |= _s.tools[i] == (uint16_t)_s.pend_t;
                if (!have) {
                    if (_s.ntools < 16) _s.tools[_s.ntools++] = (uint16_t)_s.pend_t;
                    else _s.tools_overflow = true;
                }
            }
        }
        if (spin && !_s.m6_seen) _s.spin_before_m6 = true;
        if (frame) {
            cant("the file sets its own work offset (G10, G92, G28.1, G30.1 or G43.1)");
            return;
        }
        if (motion_now >= 0) _s.motion = motion_now;
        bool any = has[0] || has[1] || has[2];

        if (home) {  // G28 / G30: through the point given (if any), then to the stored position
            for (int a = 0; a < N_AX; ++a) {
                if (!has[a]) continue;
                float t = _s.abs ? val[a] : (_s.known[a] ? _s.pos[a] + val[a] : NAN);
                if (!_s.abs && !_s.known[a] && val[a] != 0) cant("a move from an unknown position (G28/G30 in G91)");
                if (!std::isnan(t)) work_box().add(a, t);
            }
            float stored[MAX_N_AXIS];
            coords[home_idx]->get(stored);
            for (int a = 0; a < N_AX; ++a) {
                if (any && !has[a]) continue;  // only the axes named (all when none)
                _s.box[SLOT_MACHINE].add(a, stored[a]);
                _s.known[a] = false;
            }
            ++_s.res.moves;
            return;
        }
        if (!any || _s.motion < 0) return;

        if (g53) {  // machine coordinates, this line only
            for (int a = 0; a < N_AX; ++a) {
                if (!has[a]) continue;
                _s.box[SLOT_MACHINE].add(a, val[a]);
                _s.known[a] = false;  // where that is in work coordinates depends on the offsets
            }
            ++_s.res.moves;
            return;
        }

        float tgt[N_AX];
        bool  tk[N_AX];
        for (int a = 0; a < N_AX; ++a) {
            if (!has[a]) {
                tgt[a] = _s.pos[a], tk[a] = _s.known[a];
            } else if (_s.abs) {
                tgt[a] = val[a], tk[a] = true;
            } else if (_s.known[a]) {
                tgt[a] = _s.pos[a] + val[a], tk[a] = true;
            } else {
                if (val[a] != 0) cant("a relative move (G91) from an unknown position");
                tgt[a] = 0, tk[a] = false;
            }
        }

        if (_s.motion == 2 || _s.motion == 3) {
            // GRBL plane axes: G17 X,Y (I,J); G18 Z,X (K,I); G19 Y,Z (J,K)
            static const int ax0[3] = { 0, 2, 1 }, ax1[3] = { 1, 0, 2 };
            int a0 = ax0[_s.plane], a1 = ax1[_s.plane];
            if (!_s.known[a0] || !_s.known[a1] || !tk[a0] || !tk[a1]) {
                cant("an arc from an unknown position");
            } else {
                float sa = _s.pos[a0], sb = _s.pos[a1], ea = tgt[a0], eb = tgt[a1];
                float ca, cb;
                bool  cw = _s.motion == 2;
                if (has_r) {  // radius form, as GRBL computes it
                    float x = ea - sa, y = eb - sb;
                    float d2 = 4 * r * r - x * x - y * y;
                    float d  = hypotf(x, y);
                    if (d < 1e-6f || d2 < -1e-3f * (4 * r * r)) {
                        cant("an arc with an impossible radius");
                        goto done;
                    }
                    float h = -sqrtf(std::max(0.0f, d2)) / d;
                    if (!cw) h = -h;
                    if (r < 0) h = -h;
                    ca = sa + 0.5f * (x - y * h);
                    cb = sb + 0.5f * (y + x * h);
                } else {
                    ca = sa + ijk[a0], cb = sb + ijk[a1];
                }
                arc_box(a0, a1, sa, sb, ea, eb, ca, cb, cw);
            }
        }
        for (int a = 0; a < N_AX; ++a)
            if (tk[a]) work_box().add(a, tgt[a]);
    done:
        for (int a = 0; a < N_AX; ++a) _s.pos[a] = tgt[a], _s.known[a] = tk[a];
        ++_s.res.moves;
    }

    static void finish(bool read_error) {
        close_file();
        Scan& r = _s.res;
        r.done  = true;
        r.ok    = false;
        if (read_error) {
            r.check = "sd", r.text = "the SD card could not read the whole file";
        } else if (_s.long_line) {
            r.check = "line", r.text = "line " + std::to_string(_s.long_line) + " is too long";
        } else if (_s.bad_line) {
            r.check = "code", r.text = "line " + std::to_string(_s.bad_line) + " has " + _s.bad_code + ", which this controller does not know";
        } else if (!_s.cant.empty()) {
            r.check = "travel", r.text = "cannot be checked: " + _s.cant;
        } else if (r.moves == 0) {
            r.check = "moves", r.text = "the file has no moves";
        } else {
            r.ok = true;
            r.check.clear(), r.text.clear();
        }
    }

    bool scan_step(int64_t budget_us) {
        if (!_s.active) return true;
        const uint32_t t0 = micros();
        char          buf[256];
        int           n = 0;
        for (;;) {
            if (!fgets(buf, sizeof(buf), _s.f)) {
                finish(ferror(_s.f) != 0);
                return true;
            }
            size_t len = strlen(buf);
            ++_s.res.lines;
            _s.res.crc = crc32_update(_s.res.crc, buf, len);
            _s.res.bytes += len;
            // As the job reads it (InputFile): long comments are cut, code that
            // does not fit stops the job, so it must not pass here.
            LineKeep keep;
            bool     fits = true;
            char     line[Channel::maxLine];
            auto     add  = [&](char c) {
                if (c != '\r' && c != '\n' && fits) {
                    fits = keep.add(line, sizeof(line), c);
                }
            };
            for (size_t i = 0; i < len; ++i) add(buf[i]);
            if (len && buf[len - 1] != '\n' && !feof(_s.f)) {
                int c;
                while ((c = fgetc(_s.f)) != EOF) {
                    uint8_t b = (uint8_t)c;
                    _s.res.crc = crc32_update(_s.res.crc, &b, 1);
                    ++_s.res.bytes;
                    add(char(c));
                    if (c == '\n') break;
                }
            }
            line[keep.len] = '\0';
            if (!fits && !_s.long_line) {
                _s.long_line = _s.res.lines;
            }
            process(line);
            if ((++n & 31) == 0 && (int64_t)(uint32_t)(micros() - t0) >= budget_us) return false;
        }
    }

    // ---- Machine checks
    static const char AXL[] = "XYZ";

    // The work area is in machine coordinates. They mean something only once
    // the axis is homed: before that, machine 0 is wherever it stood at
    // power-up, and no work zero makes the job "fit" (Val's bench, 26 Dec
    // 2026: Z at machine +62.3, area -100..0, every Prepare failed whatever
    // Z0 was). With soft limits on, the motion check uses the same numbers and
    // would stop the job with an alarm, so then it is checked here in any case.
    static bool travel_known(int a) {
        return Machine::Axes::_axis[a]->_softLimits || bitnum_is_true(Machine::Homing::homed_since_boot(), a);
    }

    std::string travel_unchecked() {
        std::string r;
        for (int a = 0; a < N_AX && a < (int)Machine::Axes::_numberAxis; ++a) {
            if (!travel_known(a)) r += AXL[a];
        }
        return r;
    }

    static bool travel_ok(std::string& text) {
        size_t naxes = Machine::Axes::_numberAxis;
        for (int i = 0; i < 2 * N_SLOTS; ++i) {
            const Box& b    = _s.box[i];
            int        s    = i % N_SLOTS;
            bool       g49  = i >= N_SLOTS;
            float      off[N_AX] = { 0, 0, 0 };
            if (s != SLOT_MACHINE) {
                float wcs[MAX_N_AXIS];
                if (s == SLOT_ACTIVE) {
                    memcpy(wcs, gc_state.coord_system, sizeof(wcs));
                } else {
                    coords[CoordIndex::G54 + s]->get(wcs);
                }
                for (int a = 0; a < N_AX; ++a) off[a] = wcs[a] + gc_state.coord_offset[a];
                if (!g49) {
                    off[2] += gc_state.tool_length_offset[2];
                } else {  // what G49 leaves: the spindle's offset_mm and a saved tool length
                    float tlo[3], applied[3];
                    gc_get_tool_offset(tlo, applied);
                    off[2] += applied[2];
                }
            }
            for (int a = 0; a < N_AX && a < (int)naxes; ++a) {
                if (!b.used[a] || !travel_known(a)) continue;
                float lo = limitsMinPosition(axis_t(a)), hi = limitsMaxPosition(axis_t(a));
                float mn = b.mn[a] + off[a], mx = b.mx[a] + off[a];
                char  m[160];
                if (mn < lo) {
                    snprintf(m, sizeof(m), "%c would reach %.1f mm (machine), the work area starts at %.1f mm", AXL[a], mn, lo);
                    text = m;
                    return false;
                }
                if (mx > hi) {
                    snprintf(m, sizeof(m), "%c would reach %.1f mm (machine), the work area ends at %.1f mm", AXL[a], mx, hi);
                    text = m;
                    return false;
                }
            }
        }
        return true;
    }

    // The spindle M6 T<tool> selects: the same rule as Spindle::switchSpindle
    // (the SD tool list, then a tools: list, else the closest tool_num at or below), read-only.
    Spindles::Spindle* spindle_for_tool(uint32_t tool) {
        if (const char* listed = toollib_spindle_for(tool)) {  // the SD tool list names its spindle
            for (auto s : Spindles::SpindleFactory::objects()) {
                if (strcasecmp(s->name(), listed) == 0) return s;
            }
        }
        Spindles::Spindle* cand = nullptr;
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (s->ownsTool(tool)) return s;
        }
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (s->hasToolList()) continue;
            if (s->_tool <= (int32_t)tool && (!cand || cand->_tool < s->_tool)) cand = s;
        }
        return cand;
    }
    // Does the job run the spindle called `name`? Only the spindles it selects
    // (M6 T..), and the active one if it starts a spindle before any M6.
    static bool job_uses_spindle(const std::string& name) {
        auto is = [&](Spindles::Spindle* s) { return s && name == s->name(); };
        if (_s.tools_overflow) return true;  // more than 16 tools: ask every drive
        if (_s.spin_before_m6 && is(spindle)) return true;
        if (_s.m6_no_t && is(spindle_for_tool(gc_state.selected_tool))) return true;
        for (int i = 0; i < _s.ntools; ++i)
            if (is(spindle_for_tool(_s.tools[i]))) return true;
        return false;
    }

    std::string tools_report() {
        std::string r;
        if (_s.spin_before_m6) r += "active";
        if (_s.m6_no_t) r += std::string(r.empty() ? "" : " ") + "selected";
        for (int i = 0; i < _s.ntools; ++i) r += std::string(r.empty() ? "" : " ") + "T" + std::to_string(_s.tools[i]);
        if (_s.tools_overflow) r += " ...";
        return r.empty() ? "none" : r;
    }

    bool machine_ok(std::string& check, std::string& text, bool for_run) {
        if (state_is(State::Alarm) || state_is(State::ConfigAlarm) || state_is(State::Critical)) {
            check = "alarm", text = "an alarm is active - release the E-stop / clear the alarm";
            return false;
        }
        if (for_run && !state_is(State::Idle)) {
            check = "alarm", text = "the machine is not idle";
            return false;
        }
        if (for_run && !ToolMemory::restored()) {  // right behind a reset
            check = "tool", text = "the tool is being selected again - press Start once more";
            return false;
        }
        if (DpcPosition::lost_axes()) {
            check = "position", text = "position lost on " + DpcPosition::lost_letters() + " - home or set the zero";
            return false;
        }
        if (const std::string open = UartChannel::openLoop(); !open.empty()) {
            check = "io16", text = "the E-stop loop of the IO16 (" + open + ") is open: its outputs stay off - close it (E-STOP 24V IN)";
            return false;
        }
        Spindles::VFD::VFDProtocol::Health h;
        if (Spindles::VFD::VFDProtocol::health(h) && !h.answering && job_uses_spindle(h.name)) {
            check = "tool", text = "the spindle drive (" + h.name + ") does not answer";
            return false;
        }
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (s->_spinup_missing && job_uses_spindle(s->name())) {
                check = "tool", text = std::string("spinup_ms of ") + s->name() + " is missing in config.yaml - set the time the spindle needs (0 for a laser)";
                return false;
            }
        }
        // A spindle start before any M6: with the tool that is in - there is none
        if (_s.spin_before_m6 && ToolMemory::tool_in(spindle) == ToolMemory::EMPTY) {
            check = "tool", text = std::string("the spindle (") + spindle->label() + ") is empty - put a tool in and select it";
            return false;
        }
        // The tool in has a saved length, but the Z0 is another tool's
        if (spindle && ToolLen::use(ToolMemory::tool_in(spindle), -1) == ToolLen::Use::Zero) {
            check = "tool", text = "Z0 was set with a tool without a saved length - set Z0 again with T" +
                                   std::to_string(ToolMemory::tool_in(spindle));
            return false;
        }
        if (ram_tight()) {
            check = "memory", text = "internal RAM is short - wait a moment and Prepare again";
            return false;
        }
        if (for_run) {
            std::error_code ec;
            FluidPath       mount { _s.path, SD, ec };
            long            size = -1;
            if (!ec) {
                FILE* f = fopen(_s.path.c_str(), "r");
                if (f) {
                    if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
                    fclose(f);
                }
            }
            if (size < 0) {
                check = "sd", text = "the file cannot be read now";
                return false;
            }
            if ((uint32_t)size != _s.res.bytes) {
                check = "sd", text = "the file changed since Prepare";
                return false;
            }
        }
        if (!travel_ok(text)) {
            check = "travel";
            return false;
        }
        return true;
    }
}
