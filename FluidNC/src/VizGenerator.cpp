// VizGenerator.cpp — toolpath preview (.viz) builder for the TabUI pendant / WebUI
// ─────────────────────────────────────────────────────────────────────────────
// Scans a G-code file and writes "<file>.viz": header + x,y,z,type,line points.
// Builds are incremental: viz_poll() (protocol task main loop) advances the
// current build a few milliseconds at a time, so the controller keeps taking
// commands, and a build can run during a job (small, throttled slices) - which
// is how a job started from the WebUI gets its preview on the pendant.
// ─────────────────────────────────────────────────────────────────────────────

#include "LineKeep.h"
#include "TimeStamp.h"
#include "VizGenerator.h"
#include "Serial.h"     // allChannels
#include "System.h"
#include "Driver/watchdog.h"  // feed_watchdog
#include "State.h"            // state_is
#include "Job.h"              // Job::active
#include "PendantLink.h"      // pendant_channel
#include "UartChannel.h"
#include "Logging.h"          // message_queue, MsgLevelNone
#include "Error.h"
#include "Recovery.h"  // job recovery ($Job/Recovery, Resume...)
#include "FluidPath.h"        // keeps the SD card mounted while we use it
#include "Planner.h"          // plan_get_block_buffer_available
#include "Machine/MachineConfig.h"  // config->_planner_blocks
#include "Driver/ram_guard.h"  // ram_tight(): previews wait while internal RAM is short
#include "JobCheck.h"          // Prepare: the checks before a job may start

#include <Arduino.h>  // millis
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>  // xTaskGetCurrentTaskHandle
#include <atomic>
#include <mutex>
#include <vector>

#include <cstring>
#include <strings.h>
#include <cstdlib>
#include <cstdio>
#include <cmath>
#include <cctype>
#include <algorithm>
#include <string>
#include <cerrno>
#include <memory>
#include <esp_timer.h>  // esp_timer_get_time
#include <sys/stat.h>   // mkdir (pendant preview cache)

#define VIZ_MAX_POINTS    8000
#define VIZ_MAX_POINTS_LASER 16000  // a grey-scale raster changes power on nearly every move
#define VIZ_ARC_SEGMENTS  16


// Thinning, scaled per file so large files are covered end to end instead of
// stopping at VIZ_MAX_POINTS part-way through.
static int   _arc_segments = VIZ_ARC_SEGMENTS;
static float _modal_x = 0, _modal_y = 0, _modal_z = 0;
static bool  _modal_abs  = true;
static int   _modal_motion = -1;  // G0/G1/G2/G3 stays active on following lines
static bool  _modal_inch = false;

static float to_mm(float v) { return _modal_inch ? v * 25.4f : v; }

static bool parse_float(const char** p, float* out) {
    while (**p == ' ' || **p == '\t') (*p)++;
    if (**p == '\0') return false;
    char* end;
    *out = strtof(*p, &end);
    if (end == *p) return false;
    *p = end;
    return true;
}

static const char* skip_to_letter(const char* p) {
    while (*p && !isalpha(*p)) p++;
    return p;
}

// Builds from the upload queue report as VizAutoBusy/VizAutoReady/VizAutoErr
// and skip the pendant UART: the pendant loads whatever file a "VizReady:"
// names, which would hijack its preview. Builds the pendant asked for, or for
// the running job, report as plain Viz* to everyone.
static bool _auto_mode = false;

static void viz_say(const char* msg, bool auto_mode) {
    char buf[200];
    if (auto_mode && strncmp(msg, "Viz", 3) == 0) {
        snprintf(buf, sizeof(buf), "[MSG:VizAuto%s]\r\n", msg + 3);
        allChannels.print_except(buf, static_cast<Channel*>(pendant_channel()));
        return;
    }
    snprintf(buf, sizeof(buf), "[MSG:%s]\r\n", msg);
    allChannels.print(buf);
}
// Messages about the build in progress (labelled by who asked for it).
static void viz_msg(const char* msg) { viz_say(msg, _auto_mode); }
static void viz_progress_to_pendant(const char* msg);  // the pendant waits for this build
static void cache_drop(const std::string& vpath);      // pendant preview cache (push section)

std::string viz_path(const std::string& nc_path) { return nc_path + ".viz"; }

static bool on_sd(const std::string& p) { return p.compare(0, 4, "/sd/") == 0; }
static std::string sd_norm(const std::string& p) {
    if (on_sd(p)) return p;
    return "/sd" + std::string(!p.empty() && p[0] == '/' ? "" : "/") + p;
}

// ---------------------------------------------------------------------------
// One build in progress. Only touched on the protocol task (viz_poll).
// ---------------------------------------------------------------------------
enum class VizMode { Auto, Requested, Job };

static const int HEADER_W = 96;  // fixed-width header, rewritten in place at the end

struct VizBuild {
    bool                       active = false;
    bool                       push   = false;  // send it to the pendant when done
    VizMode                    mode   = VizMode::Auto;
    std::string                nc, out, tmp;
    std::unique_ptr<FluidPath> mount;  // SD is mounted on demand; hold it while we work
    FILE*                      in  = nullptr;
    FILE*                      vf  = nullptr;
    long                       file_size = 0;
    float                      xmin, xmax, ymin, ymax;
    int                        n_points, line_num, sample_ct;
    float                      last_px, last_py, last_pz;
    int                        last_t;
    float                      pend_x, pend_y, pend_z;
    int                        pend_line;
    bool                       pend_ok;
    uint32_t                   last_busy_ms;
    // Two passes: 1 measures the path (length, rapids, bounds), 2 writes it
    // with one detail size for the whole file, so the point budget covers
    // the file end to end (a large file used to stop part-way at 8000).
    int                        pass = 1;
    double                     plen = 0;    // path length (pass 1)
    int                        forced = 0;  // rapids / rapid<->cut switches (pass 1)
    float                      res = 0;     // detail size in mm (pass 2)
    int                        retries = 0; // pass 2 restarted with a coarser res
    // Laser power. Pass 1 finds the highest S while the spindle/laser is on,
    // whether M4 is used and how flat the cuts are; a laser job (M4, or flat
    // with several power levels) then gets a 6th field on every point in
    // pass 2: the power in % of that highest S (0 = off). Other jobs keep the
    // 5-field points.
    bool                       spin_on = false;
    float                      s_cur = 0, s_max = 0;
    bool                       used_m4 = false;
    float                      s_vals[3];
    int                        s_nvals = 0;
    float                      cut_zmin = 1e9f, cut_zmax = -1e9f;
    bool                       laser = false;
    int                        last_pw = -1, pend_pw = 0;
    // Laser: moves merged into one preview point get their length-weighted
    // average power, so the point count follows the path length like any job
    // (one pass, no re-reads) and a grey-scale picture shrinks like an image.
    double                     acc_l = 0, acc_p = 0;    // since the last written point
    double                     pend_l = 0, pend_p = 0;  // ... up to the pending point
    // Direction of the last cut move: a turn of more than 90 degrees keeps its
    // corner (raster line ends, pocket corners), counted in pass 1.
    float                      mdx = 0, mdy = 0;
};
static VizBuild         _b;
static std::atomic<bool> _cancel { false };
static std::string      _current;  // path being built (guarded by _q_mutex)

static int max_points() { return _b.laser ? VIZ_MAX_POINTS_LASER : VIZ_MAX_POINTS; }

static int cur_pw() {
    if (!_b.laser || !_b.spin_on || _b.s_max <= 0) return 0;
    int pw = (int)lroundf(_b.s_cur * 100.0f / _b.s_max);
    return pw < 0 ? 0 : pw > 100 ? 100 : pw;
}

static void emit(float x, float y, float z, int t, int line, int pw = -1) {
    if (_b.pass == 1) {  // measuring
        if (_b.last_px < 1e8f) {
            float dx = x - _b.last_px, dy = y - _b.last_py, dz = z - _b.last_pz;
            _b.plen += sqrtf(dx * dx + dy * dy + dz * dz);
        }
        if (x < _b.xmin) _b.xmin = x; if (x > _b.xmax) _b.xmax = x;
        if (y < _b.ymin) _b.ymin = y; if (y > _b.ymax) _b.ymax = y;
        if (t == 1) { _b.cut_zmin = std::min(_b.cut_zmin, z); _b.cut_zmax = std::max(_b.cut_zmax, z); }
        _b.last_px = x; _b.last_py = y; _b.last_pz = z; _b.last_t = t;
        _b.n_points++;
        return;
    }
    if (_b.n_points >= max_points()) return;
    if (_b.laser) {
        if (pw < 0) pw = cur_pw();
        fprintf(_b.vf, "%.3f,%.3f,%.3f,%d,%d,%d\n", x, y, z, t, line, t == 0 ? 0 : pw);
        _b.last_pw = t == 0 ? 0 : pw;
    } else {
        fprintf(_b.vf, "%.3f,%.3f,%.3f,%d,%d\n", x, y, z, t, line);
    }
    if (x < _b.xmin) _b.xmin = x; if (x > _b.xmax) _b.xmax = x;
    if (y < _b.ymin) _b.ymin = y; if (y > _b.ymax) _b.ymax = y;
    _b.last_px = x; _b.last_py = y; _b.last_pz = z; _b.last_t = t;
    _b.n_points++;
}
static int avg_power(double l, double p, int fallback) {
    if (l <= 1e-6) return fallback;
    int v = (int)lround(p / l);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}
static void flush_pending() {
    if (_b.pend_ok) {
        emit(_b.pend_x, _b.pend_y, _b.pend_z, 1, _b.pend_line, avg_power(_b.pend_l, _b.pend_p, _b.pend_pw));
        _b.acc_l -= _b.pend_l;
        _b.acc_p -= _b.pend_p;
        _b.pend_ok = false;
    }
}

static void write_arc(float x0, float y0, float x1, float y1, float i, float j, bool cw, float z0, float z1, int line) {
    float cx = x0 + i, cy = y0 + j;
    float r = sqrtf(i*i + j*j);
    if (r < 0.001f) return;
    float a0 = atan2f(y0 - cy, x0 - cx);
    float a1 = atan2f(y1 - cy, x1 - cx);
    if (cw) { if (a1 >= a0) a1 -= 2.0f * M_PI; }
    else    { if (a1 <= a0) a1 += 2.0f * M_PI; }
    // Segments: one per detail size along the arc (2..16); 16 while measuring.
    int segs = _arc_segments;
    if (_b.pass == 2 && _b.res > 0) {
        float len = r * fabsf(a1 - a0);
        segs = std::max(2, std::min(VIZ_ARC_SEGMENTS, (int)ceilf(len / _b.res)));
    }
    for (int s = 1; s <= segs && (_b.pass == 1 || _b.n_points < max_points()); s++) {
        float t = (float)s / segs;
        float ang = a0 + t * (a1 - a0);
        emit(cx + r * cosf(ang), cy + r * sinf(ang), z0 + t * (z1 - z0), 1, line);  // helical Z
    }
    _b.acc_l = _b.acc_p = 0;
    _b.mdx = _b.mdy = 0;
}

static void build_close(bool keep) {
    if (_b.in) { fclose(_b.in); _b.in = nullptr; }
    if (_b.vf) { fclose(_b.vf); _b.vf = nullptr; }
    if (!keep && !_b.tmp.empty()) remove(_b.tmp.c_str());
    _b.mount.reset();
    _b.active  = false;
    _auto_mode = false;
    _cancel    = false;
}

static void build_fail(const char* what, const std::string& path) {
    int  e = errno;
    char msg[200];
    snprintf(msg, sizeof(msg), "VizErr:%s:%s (%s)", what, path.c_str(), e ? strerror(e) : "unknown");
    viz_msg(msg);
    build_close(false);
}

// Open the input and output; false (and a VizErr) when that is not possible.
static bool build_begin(const std::string& nc, VizMode mode, bool push) {
    _b        = VizBuild();
    _b.nc     = nc;
    _b.out    = viz_path(nc);
    _b.tmp    = _b.out + ".tmp";
    _b.mode   = mode;
    _b.push   = push;
    _auto_mode = (mode == VizMode::Auto);
    _cancel    = false;

    std::error_code ec;
    _b.mount.reset(new FluidPath(nc, SD, ec));
    if (ec) {
        char msg[200];
        snprintf(msg, sizeof(msg), "VizErr:no SD card:%s (%s)", nc.c_str(), ec.message().c_str());
        viz_msg(msg);
        build_close(false);
        return false;
    }
    errno = 0;
    _b.in = fopen(nc.c_str(), "r");
    if (!_b.in) { build_fail("cannot open", nc); return false; }

    if (fseek(_b.in, 0, SEEK_END) == 0) _b.file_size = ftell(_b.in);
    fseek(_b.in, 0, SEEK_SET);
    _arc_segments = VIZ_ARC_SEGMENTS;

    remove(_b.tmp.c_str());
    errno = 0;
    _b.vf = fopen(_b.tmp.c_str(), "w");
    if (!_b.vf) { build_fail("cannot write", _b.tmp); return false; }
    fprintf(_b.vf, "%-*s\n", HEADER_W - 1, "VIZ 0");  // placeholder, same width as the real one

    _modal_x = 0; _modal_y = 0; _modal_z = 0;
    _modal_abs = true; _modal_inch = false;
    _modal_motion = -1;
    _b.xmin = 1e9f; _b.xmax = -1e9f; _b.ymin = 1e9f; _b.ymax = -1e9f;
    _b.n_points = 0; _b.line_num = 0; _b.sample_ct = 0;
    _b.last_px = 1e9f; _b.last_py = 1e9f; _b.last_pz = 0; _b.last_t = -1;
    _b.pend_ok = false; _b.pend_line = 0;
    _b.spin_on = false; _b.s_cur = 0; _b.last_pw = -1; _b.pend_pw = 0;
    _b.acc_l = _b.acc_p = _b.pend_l = _b.pend_p = 0; _b.mdx = _b.mdy = 0;
    _b.last_busy_ms = millis();
    _b.active = true;
    return true;
}

// Read one G-code line; long lines are cut, the rest of the line is skipped
// so line numbers stay right. false at end of file.
static bool read_line(char* buf, size_t len) {
    if (!fgets(buf, len, _b.in)) return false;
    size_t n = strlen(buf);
    if (n && buf[n - 1] != '\n' && !feof(_b.in)) {  // long: comments are cut, as in the job (LineKeep.h)
        LineKeep keep;
        bool     fits = true;
        for (size_t i = 0; i < n && fits; ++i) fits = keep.add(buf, len, buf[i]);  // never writes ahead of i
        int c;
        while ((c = fgetc(_b.in)) != EOF && c != '\n') {
            if (fits) fits = keep.add(buf, len, char(c));
        }
        buf[keep.len] = '\0';
    }
    return true;
}

static void process_line(char* linebuf) {
    int len = strlen(linebuf);
    while (len > 0 && (linebuf[len-1] == '\n' || linebuf[len-1] == '\r')) linebuf[--len] = '\0';
    for (int i = 0; i < len; i++) linebuf[i] = toupper(linebuf[i]);
    // Drop comments: "(...)" anywhere and ";" to end of line - their
    // letters (T1 D=6, X-axis notes...) must not be read as words.
    {
        int  w = 0;
        bool inParen = false;
        for (int r = 0; r < len; r++) {
            char c = linebuf[r];
            if (inParen) { if (c == ')') inParen = false; continue; }
            if (c == '(') { inParen = true; continue; }
            if (c == ';') break;
            linebuf[w++] = c;
        }
        linebuf[w] = '\0';
    }
    const int line_num = ++_b.line_num;

    char* p = linebuf;
    if (*p == 'N') { while (*p && !isspace(*p)) p++; }

    float new_x = _modal_x, new_y = _modal_y, new_z = _modal_z;
    float arc_i = 0, arc_j = 0;
    int motion = -1;
    bool has_x = false, has_y = false, has_z = false;
    int   spin   = -1;     // M3/M4 -> 1, M5 -> 0
    float s_word = -1;

    const char* scan = p;
    while (*scan) {
        scan = skip_to_letter(scan);
        if (!*scan) break;
        char letter = *scan++;
        float val;
        if (!parse_float(&scan, &val)) continue;
        switch (letter) {
            case 'G':
                // In tenths, so G91.1 / G90.1 (arc-centre mode, in every
                // Vectric/Mach .tap header) are not taken for G91 / G90 -
                // that made the rest of the file relative: a wild path.
                switch ((int)lroundf(val * 10)) {
                    case 0: motion=0; break; case 10: motion=1; break;
                    case 20: motion=2; break; case 30: motion=3; break;
                    case 200: _modal_inch=true;  break; case 210: _modal_inch=false; break;
                    case 900: _modal_abs=true;   break; case 910: _modal_abs=false;  break;
                } break;
            case 'X': new_x = _modal_abs ? to_mm(val) : _modal_x + to_mm(val); has_x=true; break;
            case 'Y': new_y = _modal_abs ? to_mm(val) : _modal_y + to_mm(val); has_y=true; break;
            case 'Z': new_z = _modal_abs ? to_mm(val) : _modal_z + to_mm(val); has_z=true; break;
            case 'M': {
                int m = (int)lroundf(val);
                if (m == 3 || m == 4) { spin = 1; if (m == 4) _b.used_m4 = true; }
                else if (m == 5 || m == 2 || m == 30) spin = 0;
                break;
            }
            case 'S': s_word = val; break;
            case 'I': arc_i = to_mm(val); break;
            case 'J': arc_j = to_mm(val); break;
        }
    }

    if (s_word >= 0 || spin >= 0) {
        if (s_word >= 0) _b.s_cur = s_word;
        if (spin >= 0) _b.spin_on = spin == 1;
        if (_b.pass == 1 && _b.spin_on && _b.s_cur > 0) {
            _b.s_max = std::max(_b.s_max, _b.s_cur);
            bool seen = false;
            for (int i = 0; i < _b.s_nvals; i++) seen |= fabsf(_b.s_vals[i] - _b.s_cur) < 1e-3f;
            if (!seen && _b.s_nvals < 3) _b.s_vals[_b.s_nvals++] = _b.s_cur;
        }
    }

    // Motion is modal: "X10 Y20" after a G1 is still a G1.
    if (motion >= 0) _modal_motion = motion;
    else motion = _modal_motion;

    if (motion < 0 || (!has_x && !has_y && !has_z)) {
        _modal_x = new_x; _modal_y = new_y; _modal_z = new_z;
        return;
    }

    if (motion == 2 || motion == 3) {
        flush_pending();  // the arc starts at the current position
        write_arc(_modal_x, _modal_y, new_x, new_y, arc_i, arc_j, motion == 2, _modal_z, new_z, line_num);
        _b.last_px = new_x; _b.last_py = new_y; _b.last_pz = new_z; _b.last_t = 1;
    } else {
        // Keep every rapid, every Z change and every switch between rapid
        // and cut (so plunges/retracts and the 3D shape survive); thin only
        // runs of cuts at one depth, and then keep the last skipped point
        // before the next kept one so corners stay put.
        // Pass 1 keeps everything (measuring); pass 2 keeps a cut point when it
        // is _b.res away from the last kept one (XY or depth).
        int   t      = (motion == 0) ? 0 : 1;
        float dx     = new_x - _b.last_px, dy = new_y - _b.last_py;
        bool  first  = _b.last_px > 1e8f;
        bool  tchg   = t != _b.last_t;
        // this move (from the previous input point) and a sharp turn from the last one
        float mx = new_x - _modal_x, my = new_y - _modal_y;
        float ml = sqrtf(mx * mx + my * my);
        bool  sharp = t == 1 && ml > 1e-4f && (_b.mdx * mx + _b.mdy * my) < 0;
        if (t == 1 && ml > 1e-4f) { _b.mdx = mx; _b.mdy = my; }
        if (t == 0) { _b.mdx = _b.mdy = 0; }
        if (_b.pass == 1 && (t == 0 || tchg || sharp)) ++_b.forced;
        float res    = _b.pass == 1 ? 0.0f : _b.res;
        bool  zchg   = fabsf(new_z - _b.last_pz) > std::max(res, 0.001f);
        bool  far    = (dx * dx + dy * dy) >= res * res;
        int   pw     = cur_pw();
        if (_b.laser && t == 1) { _b.acc_l += ml; _b.acc_p += (double)ml * pw; }
        if (sharp && _b.pass == 2) flush_pending();  // the corner: end of the previous move
        bool  keep   = first || zchg || tchg || t == 0 || far;
        if (keep) {
            if (zchg || tchg || t == 0) flush_pending();
            emit(new_x, new_y, new_z, t, line_num, t == 1 ? avg_power(_b.acc_l, _b.acc_p, pw) : 0);
            _b.acc_l = _b.acc_p = 0;
            _b.sample_ct = 0;
            _b.pend_ok   = false;
        } else {
            _b.pend_x = new_x; _b.pend_y = new_y; _b.pend_z = new_z; _b.pend_line = line_num; _b.pend_ok = true;
            _b.pend_pw = pw;
            _b.pend_l  = _b.acc_l; _b.pend_p = _b.acc_p;
        }
    }
    _modal_x = new_x; _modal_y = new_y; _modal_z = new_z;
}

static void push_begin(const std::string& vpath);

static void build_finish() {
    flush_pending();
    fclose(_b.in); _b.in = nullptr;
    // " v6": generator version (v3 points, whole-file coverage, G90.1/G91.1 fix, v6 laser power); older files are rebuilt.
    // A laser job adds " pw" (its points carry the 6th field).
    char head[HEADER_W + 1];
    int  n = snprintf(head, sizeof(head), "VIZ %d %.3f %.3f %.3f %.3f v6%s", _b.n_points, _b.xmin, _b.xmax, _b.ymin, _b.ymax, _b.laser ? " pw" : "");
    if (n >= HEADER_W) n = HEADER_W - 1;
    errno = 0;
    bool ok = fseek(_b.vf, 0, SEEK_SET) == 0 && fprintf(_b.vf, "%-*.*s\n", HEADER_W - 1, n, head) == HEADER_W;
    ok      = (fclose(_b.vf) == 0) && ok;
    _b.vf   = nullptr;
    if (!ok) { build_fail("cannot write", _b.tmp); return; }
    remove(_b.out.c_str());
    errno = 0;
    if (rename(_b.tmp.c_str(), _b.out.c_str()) != 0) { build_fail("cannot rename", _b.out); return; }
    cache_drop(_b.out);  // the pendant's copy is for the old preview

    char done_msg[200];
    snprintf(done_msg, sizeof(done_msg), "VizReady:%s:%d:%.3f:%.3f:%.3f:%.3f",
             _b.out.c_str(), _b.n_points, _b.xmin, _b.xmax, _b.ymin, _b.ymax);
    viz_msg(done_msg);
    bool        push = _b.push;
    std::string out  = _b.out;
    build_close(true);
    if (push) push_begin(out);
}

// (Re)start the writing pass with detail size res.
static bool pass2_start(float res) {
    _b.pass = 2;
    _b.res  = res;
    fseek(_b.in, 0, SEEK_SET);
    if (_b.vf) { fclose(_b.vf); _b.vf = nullptr; }
    errno = 0;
    _b.vf = fopen(_b.tmp.c_str(), "w");
    if (!_b.vf) { build_fail("cannot write", _b.tmp); return false; }
    fprintf(_b.vf, "%-*s\n", HEADER_W - 1, "VIZ 0");
    _modal_x = 0; _modal_y = 0; _modal_z = 0;
    _modal_abs = true; _modal_inch = false;
    _modal_motion = -1;
    _b.xmin = 1e9f; _b.xmax = -1e9f; _b.ymin = 1e9f; _b.ymax = -1e9f;
    _b.n_points = 0; _b.line_num = 0; _b.sample_ct = 0;
    _b.last_px = 1e9f; _b.last_py = 1e9f; _b.last_pz = 0; _b.last_t = -1;
    _b.pend_ok = false; _b.pend_line = 0;
    _b.spin_on = false; _b.s_cur = 0; _b.last_pw = -1; _b.pend_pw = 0;
    _b.acc_l = _b.acc_p = _b.pend_l = _b.pend_p = 0; _b.mdx = _b.mdy = 0;
    return true;
}

// Pass 1 done: one detail size that spreads the point budget over the whole
// path (rapids and rapid/cut switches are always kept), never finer than
// 1/4000 of the part.
static bool pass1_done() {
    _b.laser     = _b.s_max > 0 && (_b.used_m4 || (_b.cut_zmax - _b.cut_zmin < 0.05f && _b.s_nvals > 2));
    // Points written = forced ones (rapids, rapid/cut switches, sharp turns)
    // + one per res of path: res from the budget that is left.
    const double budget = max_points() * 0.9;
    double avail = std::max(budget - _b.forced, budget / 4);
    float  span  = std::max(_b.xmax - _b.xmin, _b.ymax - _b.ymin);
    float  res   = (float)(_b.plen / avail);
    res          = std::max(res, span > 0 ? span / 4000.0f : 0.0f);
    res          = std::max(res, 0.005f);
    return pass2_start(res);
}

// Advance the current build until `budget_us` is used up.
static void build_step(int64_t budget_us) {
    if (_cancel) { build_close(false); return; }
    const int64_t t0 = esp_timer_get_time();
    char linebuf[256];
    int  n = 0;
    for (;;) {
        if (_b.pass == 2 && _b.n_points >= max_points()) {
            // More points than measured: coarser detail, write again.
            if (_b.retries < 3 && !feof(_b.in)) {
                ++_b.retries;
                if (!pass2_start(_b.res * 1.6f)) return;
                continue;
            }
            break;
        }
        if (!read_line(linebuf, sizeof(linebuf))) {
            if (ferror(_b.in)) { errno = EIO; build_fail("read error", _b.nc); return; }
            if (_b.pass == 1) {
                if (!pass1_done()) return;
                continue;
            }
            break;  // end of file
        }
        process_line(linebuf);
        if ((++n & 31) == 0) {
            if (esp_timer_get_time() - t0 >= budget_us) {
                uint32_t now = millis();
                if (now - _b.last_busy_ms >= 2000) {  // progress through the file
                    _b.last_busy_ms = now;
                    char msg[200];
                    long pos = ftell(_b.in);
                    int  pct = _b.file_size > 0 ? (int)(pos * 50 / _b.file_size) : 0;  // two passes
                    snprintf(msg, sizeof(msg), "VizBusy:%s:%d", _b.nc.c_str(), _b.pass == 1 ? pct : 50 + pct);
                    viz_msg(msg);
                    if (_auto_mode) viz_progress_to_pendant(msg);  // auto builds are not sent to it otherwise
                }
                return;
            }
        }
    }
    build_finish();
}

// A usable .viz exists: present and written by this generator version
// (files from the old generator missed modal moves - treat them as missing).
bool viz_exists(const std::string& nc_path) {
    FILE* f = fopen(viz_path(nc_path).c_str(), "r");
    if (!f) return false;
    char head[HEADER_W + 8] = {};
    bool ok = fgets(head, sizeof(head), f) && strstr(head, " v6");
    fclose(f);
    return ok;
}


// ---------------------------------------------------------------------------
// Push a .viz to the pendant ($Viz/Push=). FluidNC sends the points, the
// pendant only listens - no file reads from the pendant, no request/reply
// matching. Messages go to the pendant UART only:
//   [MSG:VZB:<n>:<xmin>:<xmax>:<ymin>:<ymax>:<zmin>:<zmax>:<viz path>]   begin
//   [MSG:VZ:<seq>:<sum>:<x,y,z,t,ln>;<x,y,z,t,ln>;...]     up to 4 points;
//        laser jobs add a 6th field: <x,y,z,t,ln,pw>, power in % of the
//        file's highest S (older pendants skip it);
//   [MSG:VZ2:<seq>:<sum>:<base64>]                         up to 10 points, compact
//        (when the pendant asks with "$Viz/Push=<px>:<max>:c:<file>", API 3):
//        per point x,y,z as 16-bit steps of (max-min)/65000 in the VZB bounds,
//        LE; a flag byte (bit 7 rapid, bits 0-6 power %, 127 = none); the line
//        as an unsigned varint delta from the previous point
//   [MSG:VizBusy:<file>:<pct>]                             still being built
//        (also for automatic builds the pendant is waiting for)
//        <sum> = 4 hex digits, byte sum of the points text (line noise check)
//   [MSG:VZE:<count>:<viz path>]                           end
//   [MSG:VZX:<viz path>:<reason>]                          cannot send it
//
// Sized for the pendant's screen: "$Viz/Push=<px>:<max>:<file>" says the
// screen is <px> pixels across and it has room for <max> points. Detail
// smaller than one pixel of the whole part is dropped (a point is kept when
// it is a pixel away from the last one, changes depth by a pixel, or
// switches between rapid and cut). If that is still more than <max>, the
// pixel is enlarged until it fits. A first pass counts, the second sends.
// Paced from viz_poll() so the UART and the output queue are never flooded.
// ---------------------------------------------------------------------------
static int _push_px  = 0;     // pendant screen size in pixels (0 = send every point)
static int _push_max = 8000;  // points the pendant can hold

struct ThinState {
    bool        have = false;
    float       lx = 0, ly = 0, lz = 0;
    int         lt = -1;
    bool        pend = false;
    std::string pline;
    // Laser jobs: merged moves get the length-weighted average power, so a
    // grey-scale raster shrinks like a picture being scaled down.
    float       px = 0, py = 0;            // previous input point
    double      acc_l = 0, acc_p = 0;      // since the last kept point
    double      pend_l = 0, pend_p = 0;    // ... up to the pending point
};

static std::string with_pw(const std::string& l, int pw) {
    size_t c = 0;
    for (int k = 0; k < 5; k++) {
        c = l.find(',', c);
        if (c == std::string::npos) return l;
        c++;
    }
    return l.substr(0, c) + std::to_string(pw);
}
static int avg_pw(double len, double sum, int fallback) {
    return len > 1e-6 ? (int)lround(sum / len) : fallback;
}

// Feed one .viz point line; calls out() for each point to keep.
template <class F>
static void thin_point(ThinState& s, const char* line, float res, F&& out) {
    float    x, y, z;
    int      t;
    unsigned ln;
    int      pw = -1;  // laser jobs: power % of the move ending here
    if (sscanf(line, "%f,%f,%f,%d,%u,%d", &x, &y, &z, &t, &ln, &pw) < 4) return;
    const bool laser = pw >= 0;
    if (laser && s.have && t == 1) {
        double d = hypot(x - s.px, y - s.py);
        s.acc_l += d;
        s.acc_p += d * pw;
    }
    s.px = x; s.py = y;
    bool keep = true;
    if (s.have && res > 0) {
        float dx = x - s.lx, dy = y - s.ly;
        bool  tchg = t != s.lt;
        bool  zchg = fabsf(z - s.lz) >= res;
        keep       = tchg || zchg || (dx * dx + dy * dy >= res * res);
        if (keep && (tchg || zchg) && s.pend) {  // exact corner before a plunge / rapid
            if (laser) {
                out(with_pw(s.pline, avg_pw(s.pend_l, s.pend_p, 0)).c_str());
                s.acc_l -= s.pend_l; s.acc_p -= s.pend_p;
            } else {
                out(s.pline.c_str());
            }
        }
    }
    if (keep) {
        if (laser && t == 1) out(with_pw(line, avg_pw(s.acc_l, s.acc_p, pw)).c_str());
        else out(line);
        s.have = true; s.lx = x; s.ly = y; s.lz = z; s.lt = t;
        s.pend  = false;
        s.acc_l = s.acc_p = 0;
    } else {
        s.pend   = true;
        s.pline  = line;
        while (!s.pline.empty() && (s.pline.back() == '\n' || s.pline.back() == '\r')) s.pline.pop_back();
        s.pend_l = s.acc_l; s.pend_p = s.acc_p;
    }
}
template <class F>
static void thin_end(ThinState& s, F&& out) {
    if (s.pend) {  // the last point
        if (s.pline.find(',') != std::string::npos && s.pend_l > 0) out(with_pw(s.pline, avg_pw(s.pend_l, s.pend_p, 0)).c_str());
        else out(s.pline.c_str());
    }
    s.pend = false;
}

struct VizPush {
    bool                       active = false;
    bool                       sending = false;  // false: counting pass
    std::string                path;             // .viz
    std::unique_ptr<FluidPath> mount;
    FILE*                      f     = nullptr;
    long                       data_pos = 0;     // first point line
    float                      b[4] = {};
    int                        n_file = 0;       // points in the file
    float                      res = 0;          // thinning "pixel" in mm
    int                        iter = 0;
    int                        count = 0;        // counting pass result
    float                      zmin = 0, zmax = 0;
    int                        stride = 1;
    int                        idx = 0;          // kept points seen while sending
    int                        seq = 0;
    int                        sent = 0;
    ThinState                  thin;
    // Laser jobs (" pw" in the header) that still do not fit drop whole
    // rapid-to-rapid runs (raster lines) instead of every n-th point, which
    // would mix up the power of neighbouring moves. The last runs (usually
    // the cut-out) are always kept.
    bool                       laser = false;
    std::vector<uint16_t>      gsz;              // points per run (counting pass)
    int                        gstride = 1;
    int                        gidx = -1;
    std::vector<std::string>   outq;
    uint32_t                   last_ms = 0;
    int32_t                    credit  = 0;      // bytes it may send now (see push_step)
    // The pendant-sized preview is kept in /sd/.dpc/pv/<hash>.vzp: the next
    // push of the same file (another Prepare, a restart) streams it straight
    // away, without the counting passes.
    bool                       cached = false;   // sending from the cache file
    FILE*                      cf = nullptr;     // cache being written while sending
    std::string                ctmp;
    long                       vsize = 0;        // .viz size: the cache key, with px and max
    int                        n_send = 0;
    // compact points (VZ2): 16-bit coordinates in the VZB bounds
    float                      qx = 1, qy = 1, qz = 1, ox = 0, oy = 0, oz = 0;
    unsigned                   prev_line = 0;
};
static VizPush _p;
static int         _push_fmt = 1;  // 1: text points (VZ), 2: compact (VZ2, the pendant asked with "c:")
static std::string _pend_want;     // .nc the pendant is waiting for while its preview is built

static std::string cache_path(const std::string& vpath) {
    uint32_t h = 2166136261u;  // FNV-1a of the .viz path
    for (unsigned char c : vpath) {
        h ^= c;
        h *= 16777619u;
    }
    char b[48];
    snprintf(b, sizeof(b), "/sd/.dpc/pv/%08x.vzp", (unsigned)h);
    return b;
}
static void cache_drop(const std::string& vpath) {
    remove(cache_path(vpath).c_str());
}

static void to_pendant(const std::string& line) {
    UartChannel* ch = pendant_channel();
    if (ch && pendant_has_screen()) {
        ch->sendLine(MsgLevelNone, line);
    }
}

static void push_end() {
    if (_p.f) { fclose(_p.f); _p.f = nullptr; }
    if (_p.cf) {  // stopped part-way: the cache would be incomplete
        fclose(_p.cf);
        _p.cf = nullptr;
        remove(_p.ctmp.c_str());
    }
    _p.mount.reset();
    _p.active = false;
    _p.cached = false;
    _p.outq.clear();
}

static void viz_progress_to_pendant(const char* msg) {
    if (!_pend_want.empty() && _pend_want == _b.nc) to_pendant(std::string("[MSG:") + msg + "]");
}

// VZB: point count, bounds; also sets up the compact coordinate scale (the
// pendant computes the same from the printed bounds).
static void send_vzb(int n) {
    char buf[256];
    if (_p.zmin > _p.zmax) { _p.zmin = _p.zmax = 0; }
    snprintf(buf, sizeof(buf), "[MSG:VZB:%d:%.3f:%.3f:%.3f:%.3f:%.3f:%.3f:%s]", n, _p.b[0], _p.b[1], _p.b[2], _p.b[3], _p.zmin, _p.zmax,
             _p.path.c_str());
    to_pendant(buf);
    float v[6];
    sscanf(buf + 9, "%*d:%f:%f:%f:%f:%f:%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    auto q = [](float a, float b) { return b - a > 0 ? (b - a) / 65000.0f : 0.001f; };
    _p.qx = q(v[0], v[1]); _p.qy = q(v[2], v[3]); _p.qz = q(v[4], v[5]);
    _p.ox = v[0]; _p.oy = v[2]; _p.oz = v[4];
    _p.prev_line = 0;
    _p.n_send    = n;
}

static void push_rewind() {
    fseek(_p.f, _p.data_pos, SEEK_SET);
    _p.thin  = ThinState();
    _p.count = 0;
    _p.zmin  = 1e9f;
    _p.zmax  = -1e9f;
    _p.idx   = 0;
    _p.gidx  = -1;
    if (!_p.sending) _p.gsz.clear();  // run sizes are counted, then used while sending
}

static bool push_keep_group(int g) {
    int n = (int)_p.gsz.size();
    return _p.gstride <= 1 || g % _p.gstride == 0 || g >= n - 4;
}

static void push_begin(const std::string& vpath) {
    push_end();
    if (!pendant_channel() || !pendant_has_screen()) return;
    std::error_code ec;
    _p.mount.reset(new FluidPath(vpath, SD, ec));
    if (!ec) _p.f = fopen(vpath.c_str(), "r");
    char head[HEADER_W + 8] = {};
    int  n = 0;
    if (!_p.f || !fgets(head, sizeof(head), _p.f) || !strstr(head, " v6") ||
        sscanf(head, "VIZ %d %f %f %f %f", &n, &_p.b[0], &_p.b[1], &_p.b[2], &_p.b[3]) != 5) {
        to_pendant("[MSG:VZX:" + vpath + ":" + (_p.f ? "old format" : "missing") + "]");
        push_end();
        return;
    }
    _p.path     = vpath;
    _p.laser    = strstr(head, " pw") != nullptr;
    _p.gstride  = 1;
    _p.data_pos = ftell(_p.f);
    fseek(_p.f, 0, SEEK_END);
    _p.vsize = ftell(_p.f);
    fseek(_p.f, _p.data_pos, SEEK_SET);
    _pend_want.clear();
    // Sent before with the same screen and memory: stream the cached copy.
    {
        FILE* c = fopen(cache_path(vpath).c_str(), "r");
        char  ch[200];
        int   px = -1, mx = -1, cn = 0;
        long  vs = -1;
        float cb[4], cz0, cz1, cres;
        if (c && fgets(ch, sizeof(ch), c) &&
            sscanf(ch, "VZP1 %d %d %ld %d %f %f %f %f %f %f %f", &px, &mx, &vs, &cn, &cb[0], &cb[1], &cb[2], &cb[3], &cz0, &cz1, &cres) == 11 &&
            px == _push_px && mx == _push_max && vs == _p.vsize) {
            fclose(_p.f);
            _p.f        = c;
            _p.data_pos = ftell(c);
            for (int i = 0; i < 4; ++i) _p.b[i] = cb[i];
            _p.zmin = cz0; _p.zmax = cz1; _p.res = cres;
            _p.n_file = n;
            _p.cached = true; _p.sending = true; _p.active = true;
            _p.seq = 0; _p.sent = 0; _p.last_ms = 0; _p.credit = 0; _p.idx = 0; _p.stride = 1;
            _p.outq.clear();
            send_vzb(cn);
            char buf[200];
            snprintf(buf, sizeof(buf), "[MSG:VizPush:%s:%d of %d points (cached)]\r\n", _p.path.c_str(), cn, n);
            allChannels.print_except(buf, static_cast<Channel*>(pendant_channel()));
            return;
        }
        if (c) fclose(c);
    }
    _p.n_file   = n;
    float span  = std::max(_p.b[1] - _p.b[0], _p.b[3] - _p.b[2]);
    _p.res      = (_push_px > 0 && span > 0) ? span / _push_px : 0;
    _p.iter     = 0;
    _p.stride   = 1;
    _p.seq      = 0;
    _p.sent     = 0;
    _p.sending  = false;
    _p.last_ms  = 0;
    _p.credit   = 0;
    _p.active   = true;
    push_rewind();
}

// Counting pass finished: fits? Otherwise coarser pixel and count again.
// Laser rasters: keep every k-th line at full detail (the smallest k that fits)
// instead of making every line coarse.
static bool push_try_rows() {
    if (!_p.laser || _p.gsz.size() <= 16) return false;
    for (_p.gstride = 2; _p.gstride <= 64 && _p.gstride < (int)_p.gsz.size(); ++_p.gstride) {
        int k = 0;
        for (int g = 0; g < (int)_p.gsz.size(); ++g)
            if (push_keep_group(g)) k += _p.gsz[g];
        if (k <= _push_max) {
            _p.n_send = k;
            return true;
        }
    }
    _p.gstride = 1;
    return false;
}

static void push_cache_open(int n) {
    mkdir("/sd/.dpc", 0777);
    mkdir("/sd/.dpc/pv", 0777);
    _p.ctmp = cache_path(_p.path) + ".tmp";
    _p.cf   = fopen(_p.ctmp.c_str(), "w");
    if (_p.cf)
        fprintf(_p.cf, "VZP1 %d %d %ld %d %.3f %.3f %.3f %.3f %.3f %.3f %.3f\n", _push_px, _push_max, _p.vsize, n, _p.b[0], _p.b[1], _p.b[2],
                _p.b[3], _p.zmin, _p.zmax, _p.res);
}

// Counting pass finished: fits? Otherwise coarser pixel and count again.
static void push_counted() {
    int n = _p.count;
    _p.stride = 1;
    if (_p.count > _push_max && _push_max > 0) {
        if (_p.iter == 0 && push_try_rows()) {
            n = _p.n_send;
        } else if (_p.iter < 10) {
            // Coarser until it fits. Every-n-th thinning (below) is only a last
            // resort: it would drop corners.
            float f = std::max(1.3f, sqrtf((float)_p.count / _push_max) * 1.15f);
            float span = std::max(_p.b[1] - _p.b[0], _p.b[3] - _p.b[2]);
            _p.res = _p.res > 0 ? _p.res * f : std::max(span / 2000.0f, 0.01f);
            ++_p.iter;
            push_rewind();
            return;
        } else {
            _p.stride = (_p.count + _push_max - 1) / _push_max;
            n         = (_p.count + _p.stride - 1) / _p.stride;
        }
    }
    send_vzb(n);
    char buf[256];
    snprintf(buf, sizeof(buf), "[MSG:VizPush:%s:%d of %d points, %.2f mm detail]\r\n", _p.path.c_str(), n, _p.n_file, _p.res);
    allChannels.print_except(buf, static_cast<Channel*>(pendant_channel()));
    push_cache_open(n);
    _p.sending = true;
    push_rewind();
}

// VZ2: per point x, y, z as 16-bit steps in the VZB bounds (little endian),
// a flag byte (bit 7 rapid, bits 0-6 laser power %, 127 = none) and the
// line as an unsigned varint delta from the previous point; base64.
static std::string pack_points(size_t take) {
    static const char* B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t buf[16 * 12];
    size_t  n = 0;
    auto    q16 = [](float v, float o, float q) {
        float u = (v - o) / q + 0.5f;
        return (uint16_t)(u < 0 ? 0 : u > 65535 ? 65535 : u);
    };
    for (size_t i = 0; i < take && n + 12 <= sizeof(buf); ++i) {
        float    x = 0, y = 0, z = 0;
        int      t = 1, pw = -1;
        unsigned ln = 0;
        sscanf(_p.outq[i].c_str(), "%f,%f,%f,%d,%u,%d", &x, &y, &z, &t, &ln, &pw);
        uint16_t c[3] = { q16(x, _p.ox, _p.qx), q16(y, _p.oy, _p.qy), q16(z, _p.oz, _p.qz) };
        for (int k = 0; k < 3; ++k) {
            buf[n++] = c[k] & 0xFF;
            buf[n++] = c[k] >> 8;
        }
        buf[n++]   = (t == 0 ? 0x80 : 0) | (pw < 0 ? 127 : (pw > 100 ? 100 : pw));
        unsigned d = ln >= _p.prev_line ? ln - _p.prev_line : 0;
        _p.prev_line = ln;
        do {
            uint8_t b = d & 0x7F;
            d >>= 7;
            buf[n++] = b | (d ? 0x80 : 0);
        } while (d);
    }
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = buf[i] << 16 | (i + 1 < n ? buf[i + 1] << 8 : 0) | (i + 2 < n ? buf[i + 2] : 0);
        out += B64[(v >> 18) & 63];
        out += B64[(v >> 12) & 63];
        out += i + 1 < n ? B64[(v >> 6) & 63] : '=';
        out += i + 2 < n ? B64[v & 63] : '=';
    }
    return out;
}

static void push_step() {
    if (!_p.active) return;
    // Every SD read needs a little internal DMA RAM; while it is short the
    // running job and the network get it, and the preview waits.
    if (ram_tight()) {
        _p.last_ms = 0;  // no credit piles up while waiting
        return;
    }
    uint32_t   now = millis();
    const bool job = Job::active();
    char       line[64];
    if (!_p.sending) {
        // Counting: a few hundred lines per call (a 8000-point .viz is ~200 KB).
        int  lines = job ? 150 : 600;
        auto cnt   = [&](const char* l) {
            ++_p.count;
                    float z;
            int   t = 1;
            if (sscanf(l, "%*f,%*f,%f,%d", &z, &t) >= 1) {
                _p.zmin = std::min(_p.zmin, z);
                _p.zmax = std::max(_p.zmax, z);
            }
            if (_p.laser) {
                if (t == 0 || _p.gsz.empty()) _p.gsz.push_back(0);
                if (_p.gsz.back() < 0xFFFF) ++_p.gsz.back();
            }
        };
        while (lines-- > 0) {
            if (!fgets(line, sizeof(line), _p.f)) {
                thin_end(_p.thin, cnt);
                push_counted();
                return;
            }
            thin_point(_p.thin, line, _p.res, cnt);
        }
        return;
    }
    // Paced by bytes: about 25 KB/s idle (an 8000-point preview in ~8 s),
    // 8 KB/s during a job. Faster overran the pendant's receive buffer while
    // it redrew the screen (lost data, "asking again", partial previews) and
    // kept the polling task busy with the UART instead of the WebUI.
    const int32_t rate = job ? 8 : 25;  // bytes per ms
    if (_p.last_ms == 0) _p.last_ms = now;
    _p.credit  = std::min<int32_t>(_p.credit + (int32_t)(now - _p.last_ms) * rate, 1200);
    _p.last_ms = now;
    if (_p.credit < 140) return;
    if (uxQueueMessagesWaiting(message_queue) > 8) return;  // let the output drain first
    auto keep = [&](const char* l) {
        if (_p.gstride > 1) {
            int t = 1;
            sscanf(l, "%*f,%*f,%*f,%d", &t);
            if (t == 0 || _p.gidx < 0) ++_p.gidx;
            if (!push_keep_group(_p.gidx)) return;
        }
        if ((_p.idx++ % _p.stride) != 0) return;
        std::string s(l);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        if (_p.cf) fprintf(_p.cf, "%s\n", s.c_str());
        _p.outq.push_back(s);
    };
    const size_t per_msg = _push_fmt == 2 ? 10 : 4;
    for (int m = 0; m < 12 && _p.credit >= 140; ++m) {
        bool eof = false;
        while (_p.outq.size() < per_msg) {
            if (!fgets(line, sizeof(line), _p.f)) {
                if (!_p.cached) thin_end(_p.thin, keep);
                eof = true;
                break;
            }
            if (_p.cached) {  // already thinned
                std::string l(line);
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                if (!l.empty()) _p.outq.push_back(l);
            } else {
                thin_point(_p.thin, line, _p.res, keep);
            }
        }
        size_t take = std::min<size_t>(per_msg, _p.outq.size());
        if (take) {
            std::string pts = _push_fmt == 2 ? pack_points(take) : std::string();
            if (_push_fmt != 2) {
                for (size_t i = 0; i < take; ++i) {
                    if (i) pts += ';';
                    pts += _p.outq[i];
                }
            }
            unsigned sum = 0;
            for (unsigned char c : pts) sum += c;
            char head[32];
            snprintf(head, sizeof(head), _push_fmt == 2 ? "[MSG:VZ2:%d:%04X:" : "[MSG:VZ:%d:%04X:", _p.seq, sum & 0xFFFF);
            std::string out = head + pts + "]";
            _p.outq.erase(_p.outq.begin(), _p.outq.begin() + take);
            to_pendant(out);
            _p.credit -= (int32_t)out.size() + 2;
            ++_p.seq;
            _p.sent += take;
        }
        if (eof && _p.outq.empty()) {
            to_pendant("[MSG:VZE:" + std::to_string(_p.sent) + ":" + _p.path + "]");
            if (_p.cf) {  // complete: keep it for the next push of this file
                bool ok = fclose(_p.cf) == 0;
                _p.cf   = nullptr;
                std::string cp = cache_path(_p.path);
                remove(cp.c_str());
                if (!ok || _p.sent != _p.n_send || rename(_p.ctmp.c_str(), cp.c_str()) != 0) remove(_p.ctmp.c_str());
            }
            push_end();
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Request queue. Filled from any task (WebDAV/uploads on the web server task,
// $Viz commands on the polling task); drained by viz_poll() on the protocol
// task. Uploads wait a short settle delay to coalesce the empty-file PUT +
// data PUT that Windows/macOS do, and bursts of copied files.
// ---------------------------------------------------------------------------
struct VizRequest {
    std::string path;
    uint32_t    due;
    VizMode     mode;
    bool        push;  // the pendant wants the points sent to it
};
static std::mutex              _q_mutex;
static std::vector<VizRequest> _queue;
static std::atomic<int>        _q_len { 0 };
static const uint32_t          settle_ms = 1500;
// Previews built ahead for new files (Auto) wait here for Idle. A card
// filled through WebDAV or a folder copy brings hundreds of files at once,
// and each waiting entry holds its path in internal RAM: past this many the
// rest are not built ahead. Nothing is lost - the pendant's request or the
// job start builds a missing preview on demand (those go to the front and
// are never capped).
static const size_t            AUTO_MAX  = 32;

static bool is_gcode(const std::string& p) {
    static const char* const exts[] = { ".nc", ".gcode", ".gc", ".ngc", ".tap", ".cnc", ".g" };
    auto dot = p.find_last_of('.');
    if (dot == std::string::npos || p.find('/', dot) != std::string::npos) return false;
    std::string ext = p.substr(dot);
    for (auto& c : ext) c = tolower(c);
    for (auto e : exts) if (ext == e) return true;
    return false;
}

static void enqueue(const std::string& path, uint32_t delay, VizMode mode, bool push = false) {
    {
        std::lock_guard<std::mutex> lock(_q_mutex);
        uint32_t due = millis() + delay;
        bool     found = false;
        for (auto& r : _queue) {
            if (r.path == path) {
                r.due = due;
                if (mode == VizMode::Auto) r.mode = VizMode::Auto;  // file changed: rebuild
                else if (r.mode == VizMode::Job) r.mode = mode;
                r.push = r.push || push;
                found = true;
                break;
            }
        }
        if (!found && mode == VizMode::Auto) {
            size_t autos = 0;
            for (auto& r : _queue) autos += r.mode == VizMode::Auto;
            if (autos >= AUTO_MAX) {
                _q_len = _queue.size();
                return;  // built on demand instead (see AUTO_MAX); no "queued" notice
            }
        }
        if (!found) {
            VizRequest r { path, due, mode, push };
            if (mode == VizMode::Auto) _queue.push_back(r);
            else _queue.insert(_queue.begin(), r);  // the pendant / the job is waiting for it
        }
        _q_len = _queue.size();
        // The file was rewritten while its preview was being built: start over.
        if (mode == VizMode::Auto && path == _current) _cancel = true;
    }
    if (mode == VizMode::Auto) {
        // Tell the web UI it is waiting.
        char buf[200];
        snprintf(buf, sizeof(buf), "[MSG:VizAutoQueued:%s]\r\n", path.c_str());
        allChannels.print_except(buf, static_cast<Channel*>(pendant_channel()));
    }
}

static void queue_internal(const std::string& line);  // below, with the command queue

void viz_file_written(const std::string& path) {
    // A preview built on the PC (Uploader), uploaded as <job>.vizpc after the job:
    // checked and put in place on the protocol task, after the job's own Changed.
    // Also a <job>.viz uploaded as it is (the Uploader does this): the job's own
    // Changed was queued when the job finished uploading, so it runs first.
    auto ends = [&](const char* sfx) {
        size_t n = strlen(sfx);
        return path.size() > n && strcasecmp(path.c_str() + path.size() - n, sfx) == 0;
    };
    if (on_sd(path) && (ends(".vizpc") || (ends(".viz") && is_gcode(path.substr(0, path.size() - 4))))) {
        queue_internal("$Viz/PcPreview=" + path);
        return;
    }
    if (!on_sd(path) || !is_gcode(path)) return;
    enqueue(path, settle_ms, VizMode::Auto);
    // A file the pendant may be showing was rewritten under the same name
    // (Studio's Send always writes studio-job.nc): its preview is old. The
    // pendant asks again; that request joins the rebuild queued above.
    to_pendant("[MSG:VizStale:" + path + "]");
    // Its preview file, a push of it and a prepared state belong to the
    // protocol task: handled there (file_changed).
    queue_internal("$Viz/Changed=" + path);
}

void viz_job_started(const std::string& path) {
    if (on_sd(path) && is_gcode(path)) enqueue(path, 0, VizMode::Job);
}

void viz_file_removed(const std::string& path) {
    if (!on_sd(path) || !is_gcode(path)) return;
    {
        std::lock_guard<std::mutex> lock(_q_mutex);
        for (auto it = _queue.begin(); it != _queue.end(); ++it) {
            if (it->path == path) { _queue.erase(it); break; }
        }
        _q_len = _queue.size();
        if (path == _current) _cancel = true;
    }
    // This may run on the web server task while the protocol task sends that
    // very preview to the pendant: the push is stopped and the files removed
    // there (file_gone), never under an open read.
    queue_internal("$Viz/Gone=" + path);
}

// Protocol task: a G-code file was rewritten (changed) or deleted (gone).
static void drop_preview_files(const std::string& nc) {
    std::string vp = viz_path(nc);
    if (_p.active && _p.path == vp) push_end();
    std::error_code ec;
    FluidPath       mount { nc, SD, ec };
    if (!ec) {
        remove(vp.c_str());
        cache_drop(vp);
    }
}
static void prep_clear(bool tell_pendant);
static void prep_set(const std::string& state, const std::string& nc);
static void prep_start(const std::string& p, bool from_pendant);
static std::string _prep_nc;
static std::string _prep_state = "none";
static void file_changed(const std::string& nc) {
    // The old preview must never be served for the new file (Run right after
    // $Teach/Save showed the previous route); the rebuild is queued already.
    drop_preview_files(nc);
    // Prepared (or failed), then rewritten (Studio's Send to the same name, a
    // corrected re-upload): the checks were for the old file. Prepare again.
    if (nc == _prep_nc && (_prep_state == "ready" || _prep_state == "nopendant" || _prep_state == "loading" || _prep_state == "failed")) {
        prep_start(nc, false);
    }
}
// Protocol task: a PC-built preview arrived, as <job>.viz or <job>.vizpc.
// Taken when it is a v6 preview of the job as it is now on the card
// (src=<job bytes> in the header): it is (or becomes) <job>.viz and the R3's
// own build for that job is dropped. Anything else is removed, and the R3
// builds the preview itself as before.
static void pc_preview(const std::string& up) {
    bool        direct = up.size() > 4 && strcasecmp(up.c_str() + up.size() - 4, ".viz") == 0;
    std::string nc     = up.substr(0, up.size() - (direct ? 4 : 6));
    std::string vp     = viz_path(nc);
    std::error_code ec;
    FluidPath       mount { nc, SD, ec };
    if (ec) return;
    auto refuse = [&](const char* why) {
        remove(up.c_str());
        char m[220];
        snprintf(m, sizeof(m), "VizErr:PC preview not used (%s):%s", why, nc.c_str());
        viz_say(m, true);
    };
    long ncBytes = -1;
    if (FILE* f = fopen(nc.c_str(), "r")) {
        fseek(f, 0, SEEK_END);
        ncBytes = ftell(f);
        fclose(f);
    }
    if (ncBytes < 0) { refuse("its job file is not on the card"); return; }
    char head[HEADER_W + 8] = {};
    long upBytes = -1;
    if (FILE* f = fopen(up.c_str(), "r")) {
        if (!fgets(head, sizeof(head), f)) head[0] = 0;
        fseek(f, 0, SEEK_END);
        upBytes = ftell(f);
        fclose(f);
    }
    int   n = 0;
    float b[4];
    const char* src = strstr(head, " src=");
    if (sscanf(head, "VIZ %d %f %f %f %f", &n, &b[0], &b[1], &b[2], &b[3]) != 5 || !strstr(head, " v6")) { refuse("not a v6 preview"); return; }
    if (n <= 0 || n > (strstr(head, " pw") ? VIZ_MAX_POINTS_LASER : VIZ_MAX_POINTS) || upBytes < (long)HEADER_W + (long)n * 10) { refuse("point count"); return; }
    if (!src || strtol(src + 5, nullptr, 10) != ncBytes) { refuse("made for another version of the job"); return; }
    {   // the R3's own build for this job is not needed now
        std::lock_guard<std::mutex> lock(_q_mutex);
        for (auto it = _queue.begin(); it != _queue.end();) {
            if (it->path == nc && it->mode == VizMode::Auto) it = _queue.erase(it);
            else ++it;
        }
        _q_len = _queue.size();
        if (_current == nc) _cancel = true;
    }
    if (_p.active && _p.path == vp) push_end();
    if (!direct) {
        remove(vp.c_str());
        if (rename(up.c_str(), vp.c_str()) != 0) { refuse("cannot rename"); return; }
    }
    // The pendant copy (/.dpc/pv/<hash>.vzp) is not dropped here: the Uploader
    // may send its own right after, and a copy made for another .viz is never
    // used (it carries the .viz size it was made from).
    char m[220];
    snprintf(m, sizeof(m), "VizReady:%s:%d:%.3f:%.3f:%.3f:%.3f", vp.c_str(), n, b[0], b[1], b[2], b[3]);
    viz_say(m, true);
}

static void file_gone(const std::string& nc) {
    drop_preview_files(nc);
    if (nc == _prep_nc) prep_clear(true);
}

static bool idle_no_job() {
    return !Job::active() && (state_is(State::Idle) || state_is(State::Alarm) || state_is(State::Critical) || state_is(State::Sleep));
}

// Start the next request that is due and allowed now. Uploads (Auto) wait
// for Idle with no job; the pendant's requests and the running job's preview
// go any time.
static void start_next() {
    VizRequest req;
    bool       got = false;
    bool       idle = idle_no_job();
    {
        std::lock_guard<std::mutex> lock(_q_mutex);
        uint32_t now = millis();
        for (auto it = _queue.begin(); it != _queue.end(); ++it) {
            if ((int32_t)(now - it->due) < 0) continue;
            if (it->mode == VizMode::Auto && !idle) continue;
            req = *it;
            _queue.erase(it);
            got = true;
            break;
        }
        _q_len = _queue.size();
        if (got) _current = req.path;
    }
    if (!got) return;

    bool started = false;
    {
        std::error_code ec;
        FluidPath       mount { req.path, SD, ec };  // hold the card for the checks below
        if (!ec) {
            if (req.mode != VizMode::Auto && viz_exists(req.path)) {
                if (req.push) {
                    push_begin(viz_path(req.path));
                } else if (req.mode == VizMode::Requested) {
                    char msg[200];
                    snprintf(msg, sizeof(msg), "VizReady:%s", viz_path(req.path).c_str());
                    viz_say(msg, false);
                }
            } else {
                if (req.mode == VizMode::Auto) {
                    FILE* f = fopen(req.path.c_str(), "r");  // deleted or renamed meanwhile?
                    if (f) {
                        fclose(f);
                        // Being sent to the pendant right now: stop, and send the
                        // new one when it is built (the pendant starts over on VZB).
                        bool resend = _p.active && _p.path == viz_path(req.path);
                        if (resend) push_end();
                        remove(viz_path(req.path).c_str());  // never serve a stale preview for a rewritten file
                        started = build_begin(req.path, req.mode, req.push || resend);
                    }
                } else {
                    started = build_begin(req.path, req.mode, req.push);
                }
            }
        } else if (req.push) {
            to_pendant("[MSG:VZX:" + viz_path(req.path) + ":no SD card]");
        } else if (req.mode != VizMode::Auto) {
            char msg[200];
            snprintf(msg, sizeof(msg), "VizErr:no SD card:%s (%s)", req.path.c_str(), ec.message().c_str());
            viz_say(msg, false);
        }
    }
    if (!started) {
        std::lock_guard<std::mutex> lock(_q_mutex);
        _current.clear();
    }
}

// ---------------------------------------------------------------------------
// Prepare (R3.1): a job starts only after it is prepared and every check has
// passed (JobCheck.h), and only when the operator then presses Run. Nothing
// starts by itself and nothing can be skipped: a failed check is fixed, then
// the file is prepared again.
//
//   $Job/Prepare=<file>   read the whole file (CRC-32, moves, travel), show it
//                         on the pendant if one is connected, check the machine
//   $SD/Run=<file>        prepared and ready: the checks run again, then it starts
//                         preparing: refused ("wait for ready")
//                         not prepared / failed: it is prepared now, not started
//   $Job/Unprepare        cancels, from either side; $Job/Prepared reports
//
// Broadcast to every channel but the pendant:
//   [MSG:Prepared:<state>:<file>]   loading | ready | nopendant | failed |
//                                   running | none
//   [MSG:PrepareCRC:<file>:<crc32 hex>:<bytes>]   right before ready/nopendant
//   [MSG:PrepareFail:<file>:<check>:<text>]       right before failed (to the
//                                                 pendant too)
// The pendant gets [MSG:VZP:<file>] (show it, Run grey), answers
// $Viz/Shown=<file> when it is on screen, then [MSG:VZR:<file>] when every
// check passed (Run green), [MSG:VZF:<file>:<check>:<text>] when one failed
// (Run red: Prepare again), [MSG:VZC] on cancel.
// Macros and files run from inside a job are not jobs: they run at once.
// ---------------------------------------------------------------------------
static bool pendant_connected() { return strcmp(pendant_state_name(), "connected") == 0; }

static bool     _prep_pendant = false;  // a pendant was connected: it must show the preview
static bool     _prep_shown   = false;  // ... and it did ($Viz/Shown)
static uint32_t _prep_since   = 0;      // Prepare started (stamp_ms)
static uint32_t _prep_quiet   = 0;      // waiting for $Viz/Shown with no preview built or pushed since (stamp_ms)
static bool     _prep_reasked = false;  // VZJ sent once: the pendant shows it again or says Shown again
static uint32_t _prep_wait    = 0;      // when the scan finished (memory may need a moment)
static std::string _prep_check, _prep_text;  // why it failed

static void prep_broadcast() {
    const JobCheck::Scan& sc = JobCheck::scan();
    Channel* pend = static_cast<Channel*>(pendant_channel());
    if ((_prep_state == "ready" || _prep_state == "nopendant") && sc.done) {
        char b[200];
        snprintf(b, sizeof(b), "[MSG:PrepareCRC:%s:%08x:%u]\r\n", _prep_nc.c_str(), (unsigned)sc.crc, (unsigned)sc.bytes);
        allChannels.print_except(b, pend);
    }
    if (_prep_state == "failed") {
        std::string f = "[MSG:PrepareFail:" + _prep_nc + ":" + _prep_check + ":" + _prep_text + "]\r\n";
        allChannels.print_except(f.c_str(), pend);
    }
    std::string m = "[MSG:Prepared:" + _prep_state + ":" + _prep_nc + "]\r\n";
    allChannels.print_except(m.c_str(), pend);
}
static void prep_set(const std::string& state, const std::string& nc) {
    _prep_state = state;
    _prep_nc    = nc;
    prep_broadcast();
}
static void prep_clear(bool tell_pendant) {
    JobCheck::scan_cancel();
    if (_prep_state == "none") return;
    if (tell_pendant) to_pendant("[MSG:VZC]");
    prep_set("none", "");
}
static void prep_fail(const std::string& check, const std::string& text) {
    JobCheck::scan_cancel();
    _prep_check = check;
    _prep_text  = text;
    // The pendant keeps the job on screen with the reason (Run -> Prepare again).
    if (_prep_pendant) to_pendant("[MSG:VZF:" + _prep_nc + ":" + check + ":" + text + "]");
    log_info("Prepare " << _prep_nc << ": " << check << " check failed - " << text);
    prep_set("failed", _prep_nc);
}

static void prep_start(const std::string& p, bool from_pendant) {
    if (Job::active()) {
        allChannels.print("[MSG:ERR: Prepare: a job is running]\r\n");
        return;
    }
    if (_p.active && !_prep_nc.empty() && _prep_nc != p && _p.path == viz_path(_prep_nc)) push_end();
    _prep_nc      = p;
    _prep_check.clear();
    _prep_text.clear();
    _prep_shown   = false;
    _prep_wait    = 0;
    _prep_since   = stamp_ms(millis());
    _prep_quiet   = 0;
    _prep_reasked = false;
    // From the pendant itself it is connected, whatever the link monitor says.
    _prep_pendant = pendant_connected() || from_pendant;
    std::string why;
    if (!JobCheck::scan_begin(p, why)) {
        prep_fail("sd", why);
        return;
    }
    if (_prep_pendant) to_pendant("[MSG:VZP:" + p + "]");
    prep_set("loading", p);
}

// Protocol task, every viz_poll(): advance the scan, then decide.
static void prep_poll() {
    if (_prep_state != "loading") return;
    if (JobCheck::scanning()) {
        if (!JobCheck::scan_step(idle_no_job() ? 20000 : 2000)) return;
    }
    const JobCheck::Scan& sc = JobCheck::scan();
    if (!sc.done) return;
    if (!sc.ok) {
        prep_fail(sc.check, sc.text);
        return;
    }
    // A pendant unplugged meanwhile: carry on without it.
    if (_prep_pendant && !_prep_shown && pendant_connected()) {
        // Not for ever (soak 22 Dec 2026, run 85: the preview went out, no
        // $Viz/Shown came back, Prepare stayed "loading"). The pendant gives
        // up a broken stream after 3 tries without telling us, and its Shown
        // can be lost on the link. The wait counts only while no preview is
        // built or pushed; after 20 s VZJ asks it once to show the file (it
        // answers Shown, or loads it again); after 45 s, or 5 min in all,
        // Prepare fails with the reason - the operator prepares again.
        uint32_t now = millis();
        if (_b.active || _p.active || _q_len > 0) {
            _prep_quiet = 0;
        } else if (!_prep_quiet) {
            _prep_quiet = stamp_ms(now);
        }
        if (_prep_quiet && !_prep_reasked && now - _prep_quiet >= 20000) {
            _prep_reasked = true;
            to_pendant("[MSG:VZJ:" + _prep_nc + "]");
        }
        if ((_prep_quiet && now - _prep_quiet >= 45000) || now - _prep_since >= 300000) {
            prep_fail("pendant", "the pendant did not show the preview - check it, then Prepare again");
        }
        return;
    }
    std::string check, text;
    if (!JobCheck::machine_ok(check, text, false)) {
        if (check == "memory") {  // a short dip (a page loading): wait up to 15 s
            if (!_prep_wait) _prep_wait = stamp_ms(millis());
            if (millis() - _prep_wait < 15000) return;
        }
        prep_fail(check, text);
        return;
    }
    log_info("Prepare " << _prep_nc << ": all checks passed (" << sc.moves << " moves, " << sc.bytes << " bytes, tools "
                        << JobCheck::tools_report() << ")");
    std::string open = JobCheck::travel_unchecked();
    if (!open.empty()) log_info("Prepare: " << open << " not homed, so the travel is not checked there");
    if (_prep_pendant && _prep_shown) to_pendant("[MSG:VZR:" + _prep_nc + "]");  // its Run turns green
    prep_set(_prep_pendant && _prep_shown ? "ready" : "nopendant", _prep_nc);
}

Error viz_run_gate(const std::string& path, Channel& out) {
    // Jobs are SD files; $LocalFS/Run (the WebUI's flash macros) runs as before.
    if (!on_sd(path)) return Error::Ok;
    if (_prep_nc == path && _prep_state == "loading") {
        log_error_to(out, "Not started: " << path << " is still being prepared - Run when it is ready");
        return Error::JobNotReady;
    }
    bool ready = _prep_nc == path && (_prep_state == "ready" || _prep_state == "nopendant") && JobCheck::scanned_path() == path;
    // Prepared without a pendant, and one is connected now: it must show the preview first.
    if (ready && _prep_state == "nopendant" && pendant_connected()) ready = false;
    if (!ready) {
        prep_start(path, false);
        log_error_to(out, "Not started: " << path << " is being prepared first - Run again when it is ready");
        return Error::JobNotReady;
    }
    std::string check, text;
    if (!JobCheck::machine_ok(check, text, true)) {
        prep_fail(check, text);
        log_error_to(out, "Not started: " << check << " check - " << text << ". Fix it, then Prepare again");
        return Error::JobNotReady;
    }
    prep_set("running", path);  // "running": the bar goes, the preview stays
    _prep_state = "none";
    _prep_nc.clear();
    return Error::Ok;
}

static void viz_job_shown(const std::string& arg) {
    std::string p = sd_norm(arg);
    if (p.size() > 4 && p.compare(p.size() - 4, 4, ".viz") == 0) p.resize(p.size() - 4);
    if (p == _prep_nc && _prep_state == "loading") _prep_shown = true;
}

static bool job_command(const char* line, bool from_pendant) {
    if (strncasecmp(line, "$Job/", 5) != 0) return false;
    const char* cmd = line + 5;
    if (strncasecmp(cmd, "Prepare=", 8) == 0) {
        std::string p = sd_norm(cmd + 8);
        if (!is_gcode(p)) { allChannels.print("[MSG:ERR: Prepare: not a G-code file on the SD card]\r\n"); return true; }
        prep_start(p, from_pendant);
        return true;
    }
    if (strcasecmp(cmd, "Unprepare") == 0) {
        // Stop sending its path: the pendant clears its preview on VZC.
        if (_p.active && !_prep_nc.empty() && _p.path == viz_path(_prep_nc)) push_end();
        prep_clear(true);
        return true;
    }
    if (strcasecmp(cmd, "Prepared") == 0) {
        prep_broadcast();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// $Viz/ and $Job/ commands run on the protocol task only. Arriving on the
// polling task (always while a job runs) they are queued here and run from
// viz_poll(): the build / push / prepare state belongs to this task alone -
// touching the open .viz from the polling task while viz_poll() read it
// crashed the board.
// ---------------------------------------------------------------------------
struct VizCmd {
    std::string line;
    bool        from_pendant;
};
static std::mutex          _cmd_mutex;
static std::vector<VizCmd> _cmds;
static std::atomic<int>    _cmd_len { 0 };

static void run_command(const std::string& line, bool from_pendant) {
    if (strncasecmp(line.c_str(), "$Job/", 5) == 0) {
        if (!job_command(line.c_str(), from_pendant)) recov_command(line.c_str());
    } else {
        viz_handle_command(line.c_str());
    }
}

bool viz_command(const char* line, Channel& out, bool on_protocol_task) {
    if (strncmp(line, "$Viz/", 5) != 0 && strncasecmp(line, "$Job/", 5) != 0) return false;
    bool from_pendant = &out == static_cast<Channel*>(pendant_channel());
    // Only a SmartTabUI asks for previews and prepares jobs: one that does not
    // say hello (old firmware), plugged in where a receiver was.
    if (from_pendant) pendant_is(PendantKind::SmartTabUI);
    from_pendant = from_pendant && pendant_has_screen();
    if (on_protocol_task) {
        run_command(line, from_pendant);
        return true;
    }
    // Never dropped: past 16 waiting, a pendant request ($Viz/Push, $Job/...)
    // used to vanish and the pendant waited for an answer that never came.
    // A repeat of a waiting request is skipped; the queue empties on every
    // protocol loop, so it holds no more than the requests since.
    std::lock_guard<std::mutex> lock(_cmd_mutex);
    for (auto& c : _cmds) {
        if (c.from_pendant == from_pendant && c.line == line) return true;
    }
    _cmds.push_back({ line, from_pendant });
    _cmd_len = _cmds.size();
    return true;
}

// Work for the protocol task from any task (file hooks).
static TaskHandle_t _viz_task = nullptr;  // the task that runs viz_poll() (protocol)

// $Viz/Changed and $Viz/Gone must never be lost: a dropped Changed left the
// old preview in place for a rewritten file. On the protocol task itself
// (a file copied by a $ command) it runs at once; from other tasks a repeat
// of a waiting line is skipped and the rest always queue. The queue empties
// on every protocol loop, so it holds no more than the files written since.
static void queue_internal(const std::string& line) {
    if (_viz_task && xTaskGetCurrentTaskHandle() == _viz_task) {
        run_command(line, false);
        return;
    }
    std::lock_guard<std::mutex> lock(_cmd_mutex);
    for (auto& c : _cmds) {
        if (!c.from_pendant && c.line == line) return;
    }
    _cmds.push_back({ line, false });
    _cmd_len = _cmds.size();
}

static void drain_commands() {
    if (_cmd_len == 0) return;
    std::vector<VizCmd> cmds;
    {
        std::lock_guard<std::mutex> lock(_cmd_mutex);
        cmds.swap(_cmds);
        _cmd_len = 0;
    }
    for (auto& c : cmds) run_command(c.line, c.from_pendant);
}

// One notice per low-RAM episode, so it is clear why a preview stopped.
static void ram_wait_notice() {
    static bool waiting = false;
    bool        busy    = _b.active || _p.active || _q_len > 0;
    if (ram_tight() && busy && !waiting) {
        waiting = true;
        allChannels.print_except("[MSG:VizWait:internal RAM is low - the preview continues when it frees up]\r\n",
                                 static_cast<Channel*>(pendant_channel()));
    } else if (!ram_tight() && waiting) {
        waiting = false;
    }
}

void viz_poll() {
    if (!_viz_task) _viz_task = xTaskGetCurrentTaskHandle();
    static uint32_t last_slice_ms = 0;
    // No heap walks while the machine moves (this runs on the step interrupt's core)
    ram_guard_poll((state_is(State::Idle) || state_is(State::Alarm) || state_is(State::Critical)) && !Job::active());
    drain_commands();
    prep_poll();
    ram_wait_notice();
    push_step();
    if (ram_tight()) return;  // no new build / build slice until RAM frees up
    if (!_b.active) {
        if (_q_len == 0) return;
        start_next();
        if (!_b.active) return;
    }
    // Slice size by what the machine is doing. Idle: big slices (commands
    // still get through between them). Job running: a short slice now and
    // then, and only while the planner has moves queued, so the job is never
    // starved. Jogging / homing / MDI motion: wait.
    int64_t  budget;
    uint32_t now = millis();
    if (idle_no_job()) {
        budget = 30000;
    } else if (Job::active()) {
        if (now - last_slice_ms < 25) return;
        int queued = (config->_planner_blocks - 1) - plan_get_block_buffer_available();
        if (state_is(State::Cycle) && queued < 4) return;
        budget = 2000;
    } else {
        return;
    }
    feed_watchdog();
    build_step(budget);
    last_slice_ms = millis();
    if (!_b.active) {
        std::lock_guard<std::mutex> lock(_q_mutex);
        _current.clear();
    }
}

// Pendant: send me this file's preview (build it first if needed).
// "$Viz/Push=<px>:<max>:<file>" or "$Viz/Push=<file>"
static void viz_push_request(const char* arg) {
    if (isdigit((unsigned char)*arg)) {
        char* e;
        long  px = strtol(arg, &e, 10);
        if (*e == ':') {
            long mx = strtol(e + 1, &e, 10);
            if (*e == ':') {
                _push_px  = (int)std::max(0L, std::min(px, 4000L));
                _push_max = (int)std::max(100L, std::min(mx, 20000L));
                arg       = e + 1;
            }
        }
    } else {
        _push_px  = 0;
        _push_max = 8000;
    }
    // "c:" before the file: the pendant reads compact points (VZ2, API level 3)
    _push_fmt = 1;
    if (arg[0] == 'c' && arg[1] == ':') {
        _push_fmt = 2;
        arg += 2;
    }
    std::string p = sd_norm(arg);
    // Asked again while it is being sent: the pendant started over (it cleared
    // what it had), so start over too instead of finishing a half it dropped.
    if (_p.active && _p.path == viz_path(p)) {
        std::string vp = _p.path;  // push_begin resets _p
        push_begin(vp);
        return;
    }
    enqueue(p, 0, VizMode::Requested, true);
    // Built first (or waiting for another build): tell the pendant it is
    // coming, and pass it the build progress, so it does not give up.
    _pend_want = p;
    to_pendant("[MSG:VizBusy:" + p + ":0]");
}

bool viz_generate(const std::string& nc_path) {
    enqueue(sd_norm(nc_path), 0, VizMode::Requested);
    return true;
}

bool viz_handle_command(const char* line) {
    if (strncmp(line, "$Viz/", 5) != 0) return false;
    const char* cmd = line + 5;
    // Rebuild in the background (Idle only, pendant not disturbed).
    if (strncmp(cmd, "Refresh=", 8) == 0) {
        std::string p = sd_norm(cmd + 8);
        if (!is_gcode(p)) { viz_say("VizErr:not a G-code file", true); return true; }
        enqueue(p, 0, VizMode::Auto);
        return true;
    }
    // Pendant: answer VizReady when the .viz exists, otherwise build it.
    if (strncmp(cmd, "Generate=", 9) == 0) { viz_generate(cmd + 9); return true; }
    if (strncmp(cmd, "Push=", 5) == 0) { viz_push_request(cmd + 5); return true; }
    if (strncmp(cmd, "Shown=", 6) == 0) { viz_job_shown(cmd + 6); return true; }
    if (strncmp(cmd, "Changed=", 8) == 0) { file_changed(sd_norm(cmd + 8)); return true; }
    if (strncmp(cmd, "Gone=", 5) == 0) { file_gone(sd_norm(cmd + 5)); return true; }
    if (strncmp(cmd, "PcPreview=", 10) == 0) { pc_preview(sd_norm(cmd + 10)); return true; }
    if (strncmp(cmd, "Delete=", 7) == 0) {
        std::string     p = sd_norm(cmd + 7);
        std::error_code ec;
        FluidPath       mount { p, SD, ec };
        if (!ec) remove(viz_path(p).c_str());
        viz_say("VizDeleted", false); return true;
    }
    if (strncmp(cmd, "Status=", 7) == 0) {
        std::string     p = sd_norm(cmd + 7);
        std::error_code ec;
        FluidPath       mount { p, SD, ec };
        bool exists = !ec && viz_exists(p);
        char msg[200]; snprintf(msg, sizeof(msg), "VizStatus:%s:%s", cmd + 7, exists ? "ready" : "missing");
        viz_say(msg, false); return true;
    }
    return false;
}

void viz_init() {}
