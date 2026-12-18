// PathRetrace.cpp — FluidNC 4.0.3 path retrace + safe-jog + run-from-line
// ─────────────────────────────────────────────────────────────────────────────
#include "PathRetrace.h"

#include "Planner.h"
#include "Protocol.h"
#include "System.h"
#include "MotionControl.h"
#include "Stepper.h"
#include "Report.h"
#include "GCode.h"
#include "Machine/MachineConfig.h"
#include "Machine/Homing.h"  // lift_mpos_z()
#include "DpcPosition.h"     // RunFrom refused while lost
#include "Serial.h"            // allChannels
#include "RealtimeCmd.h"       // Cmd::JogCancel
#include "Settings.h"          // execute_line
#include "SpindleDatatypes.h"  // SpindleState
#include "Channel.h"
#include "Driver/watchdog.h"  // feed_watchdog

#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <cmath>
#include <cctype>
#include <algorithm>
#include <string>

// The old path retrace (a 512-block ring of planner targets, 12 KB of
// internal RAM) was replaced by $Rewind (Rewind.h): nothing filled the ring
// any more, so it is gone (R3.1, 18 Dec 2026). What remains: $Retrace/RunFrom
// and the "replaced" answer to the old commands.

// ── Serial output (FluidNC 4.0.3) ───────────────────────────────────────────
static void rt_send(const char* msg) {
    allChannels.print(msg);
}

static void rt_msg(const char* text) {
    char buf[128];
    snprintf(buf, sizeof(buf), "[MSG:PathRetrace:%s]\r\n", text);
    rt_send(buf);
}

// ── G-code execution (FluidNC 4.0.3) ────────────────────────────────────────
static void rt_gcode(const char* gcode) {
    // FluidNC 4.1.x: gc_execute_line() takes the reply channel
    Error err = gc_execute_line(gcode, allChannels);
    (void)err;
}

static void rt_dollar(const char* cmd) {
    // Execute a $ command via the settings handler
    // Use Uart0 channel as the response destination
    // FluidNC 4.1.x: retrace commands are dispatched on the protocol task
    // (see execute_line() in ProcessSettings.cpp), so run the $ command here.
    execute_line(cmd, allChannels, AuthenticationLevel::LEVEL_GUEST, true);
}

struct ModalState {
    bool   abs_mode   = true;
    bool   inch_mode  = false;
    int    wcs        = 0;
    float  feed       = 0;
    float  spindle    = 0;
    uint8_t spindle_dir = 0;
    bool   flood      = false;
    bool   mist       = false;
    int    tool       = 0;
};

static void scan_modal(const char* line, ModalState& m) {
    const char* p = line;
    while (*p) {
        while (*p && !isalpha(*p)) p++;
        if (!*p) break;
        char letter = toupper(*p++);
        char* end;
        float val = strtof(p, &end);
        if (end == p) { p++; continue; }
        p = end;
        switch (letter) {
            case 'G':
                switch ((int)val) {
                    case 90: m.abs_mode=true;  break; case 91: m.abs_mode=false; break;
                    case 20: m.inch_mode=true;  break; case 21: m.inch_mode=false; break;
                    case 54: m.wcs=0; break; case 55: m.wcs=1; break;
                    case 56: m.wcs=2; break; case 57: m.wcs=3; break;
                    case 58: m.wcs=4; break; case 59: m.wcs=5; break;
                } break;
            case 'M':
                switch ((int)val) {
                    case 3: m.spindle_dir=1; break; case 4: m.spindle_dir=2; break;
                    case 5: m.spindle_dir=0; m.spindle=0; break;
                    case 7: m.mist=true;  break; case 8: m.flood=true; break;
                    case 9: m.flood=false; m.mist=false; break;
                } break;
            case 'F': m.feed = val; break;
            case 'S': m.spindle = val; break;
            case 'T': m.tool = (int)val; break;
        }
    }
}

static void retrace_run_from_line(int target_line, const char* filepath) {
    if (target_line < 1) { rt_msg("RunFrom:invalid line"); return; }
    if (DpcPosition::lost_axes()) {  // dpCREATOR: as $SD/Run (DpcPosition.h)
        std::string m = "RunFrom:position lost on " + DpcPosition::lost_letters() + " - home or set the zero again, or $DPC/Position/Trust";
        rt_msg(m.c_str());
        return;
    }

    // Use FluidNC's file system - try localfs path
    FILE* f = fopen(filepath, "r");
    if (!f) {
        // Try with /sd prefix
        std::string sdpath = std::string("/sd") + filepath;
        f = fopen(sdpath.c_str(), "r");
    }
    if (!f) { rt_msg("RunFrom:file not found"); return; }

    ModalState modal;
    char linebuf[256];
    int line_num = 0;

    while (fgets(linebuf, sizeof(linebuf), f) && line_num < target_line - 1) {
        line_num++;
        if (linebuf[0] == '(' || linebuf[0] == ';' || linebuf[0] == '%' || linebuf[0] == '\n')
            continue;
        scan_modal(linebuf, modal);
        if (line_num % 100 == 0) {
            feed_watchdog();  // 4.1.x: protocol/poller tasks are TWDT-monitored
        }
        if (line_num % 500 == 0) {
            char msg[48];
            snprintf(msg, sizeof(msg), "RunFrom:scanning %d/%d", line_num, target_line);
            rt_msg(msg);
        }
    }
    fclose(f);

    // Apply modal state
    rt_gcode(modal.inch_mode ? "G20" : "G21");
    rt_gcode(modal.abs_mode  ? "G90" : "G91");
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "G%d", 54 + modal.wcs); rt_gcode(cmd);
    if (modal.feed > 0) { snprintf(cmd, sizeof(cmd), "F%.0f", modal.feed); rt_gcode(cmd); }
    if (modal.flood) rt_gcode("M8");
    if (modal.mist)  rt_gcode("M7");
    if (modal.spindle > 0 && modal.spindle_dir > 0) {
        snprintf(cmd, sizeof(cmd), "%s S%.0f",
                 modal.spindle_dir == 2 ? "M4" : "M3", modal.spindle);
        rt_gcode(cmd);
        rt_gcode("G4 P2");
    }

    // Start file (FluidNC runs it via $Localfs/Run)
    snprintf(cmd, sizeof(cmd), "$Localfs/Run=%s", filepath);
    rt_dollar(cmd);

    char msg[64];
    snprintf(msg, sizeof(msg), "RunFrom:started line %d", target_line);
    rt_msg(msg);
}

// ══════════════════════════════════════════════════════════════════════════════
// COMMAND DISPATCH
// ══════════════════════════════════════════════════════════════════════════════

bool retrace_handle_command(const char* line) {
    if (strncmp(line, "$Retrace/", 9) != 0) return false;
    const char* cmd = line + 9;

    // The old retrace jogged to recorded planner targets: refused in Hold, in
    // the wrong coordinates, and it resumed the held job from the wrong place.
    // Replaced by $Rewind/... (Rewind.h); these do nothing now.
    if (strcmp(cmd, "Start") == 0 || strcmp(cmd, "Rev") == 0 || strcmp(cmd, "Fwd") == 0 || strcmp(cmd, "Resume") == 0 ||
        strcmp(cmd, "Cancel") == 0 || strcmp(cmd, "SafeZ") == 0 || strcmp(cmd, "Return") == 0 || strncmp(cmd, "ZOffset=", 8) == 0 ||
        strncmp(cmd, "ZSet=", 5) == 0) {
        rt_msg("Replaced:use $Rewind - update the pendant firmware");
        return true;
    }
    if (strncmp(cmd, "RunFrom=", 8) == 0) {
        const char* args = cmd + 8;
        int line_num = atoi(args);
        const char* comma = strchr(args, ',');
        if (comma && line_num > 0) {
            retrace_run_from_line(line_num, comma + 1);
        } else {
            rt_msg("RunFrom:usage $Retrace/RunFrom=LINE,/path/file.nc");
        }
        return true;
    }
    if (strcmp(cmd, "Status") == 0) {
        rt_msg("Replaced:use $Rewind - update the pendant firmware");
        return true;
    }
    return false;
}

// ══════════════════════════════════════════════════════════════════════════════
// INIT
// ══════════════════════════════════════════════════════════════════════════════

void retrace_init() {}
