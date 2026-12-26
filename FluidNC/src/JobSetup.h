// JobSetup.h - dpCREATOR: what was set up before a job's first line, and which
// tool is in the spindle, kept with the job recovery record (Recovery.cpp).
//
// A job file does not say everything it needs: the operator may have picked
// the tool (T1 on a PWM spindle), G55 or the spindle before Start. A restart
// and a reset clear all of that (gc_init()), tool length included. Bench,
// 26 Dec 2026: a laser job on T1 came back after a power cut on T0 with the
// output off, to the end.
//
// Pure code (no FluidNC dependencies) so it can be tested on a PC.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

struct JobSetup {
    // Before the first line (modal state when the job was started)
    bool  valid    = false;
    int   tool     = 0;      // the tool in use
    int   wcs      = 0;      // 0..8: G54..G59, G59.1..G59.3
    bool  inch     = false;  // G20
    bool  relative = false;  // G91
    int   plane    = 17;
    float feed     = 0;  // in the units above
    float speed    = 0;
    int   spindle  = 5;  // 3, 4 or 5
    bool  mist     = false;
    bool  flood    = false;
    // While it runs: the tool in the spindle and its offsets (mm, X Y Z)
    int   now_tool = 0;
    float tlo[3]   = { 0, 0, 0 };

    bool same_now(int tool_, const float* t) const {
        return now_tool == tool_ && tlo[0] == t[0] && tlo[1] == t[1] && tlo[2] == t[2];
    }

    // "setup=1,0,0,17,300,1000,3|1,0,0,-2.5": one line of the record
    int format(char* b, size_t cap) const {
        if (!valid) return snprintf(b, cap, "%s", "");
        int flags = (inch ? 1 : 0) | (relative ? 2 : 0) | (mist ? 4 : 0) | (flood ? 8 : 0);
        return snprintf(b, cap, "setup=%d,%d,%d,%d,%.6g,%.6g,%d|%d,%.4f,%.4f,%.4f\n", tool, wcs, flags, plane, feed, speed, spindle, now_tool,
                        tlo[0], tlo[1], tlo[2]);
    }

    // Finds its line in the tail of a record. false: none (a record of an
    // older firmware) or damaged - then nothing is known, not half of it.
    bool parse(const char* tail) {
        *this         = JobSetup();
        const char* s = tail ? strstr(tail, "setup=") : nullptr;
        if (!s) return false;
        JobSetup j;
        int      flags = 0;
        if (sscanf(s, "setup=%d,%d,%d,%d,%f,%f,%d|%d,%f,%f,%f", &j.tool, &j.wcs, &flags, &j.plane, &j.feed, &j.speed, &j.spindle, &j.now_tool,
                   &j.tlo[0], &j.tlo[1], &j.tlo[2]) != 11) {
            return false;
        }
        if (j.tool < 0 || j.now_tool < 0 || j.wcs < 0 || j.wcs > 8 || j.plane < 17 || j.plane > 19 || j.spindle < 3 || j.spindle > 5) return false;
        j.inch     = flags & 1;
        j.relative = flags & 2;
        j.mist     = flags & 4;
        j.flood    = flags & 8;
        j.valid    = true;
        *this      = j;
        return true;
    }

    static const char* wcs_name(int i) {
        static const char* const n[] = { "G54", "G55", "G56", "G57", "G58", "G59", "G59.1", "G59.2", "G59.3" };
        return n[i < 0 || i > 8 ? 0 : i];
    }
    static int wcs_index(const char* name) {
        for (int i = 0; i < 9; ++i) {
            if (!strcmp(name, wcs_name(i))) return i;
        }
        return 0;
    }
};
