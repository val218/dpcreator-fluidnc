// dpCREATOR: controller health (see Health.h).
#include "Health.h"

#include "DpcPosition.h"          // lost_axes()
#include "MotionStats.h"          // underrunsTotal(), rateCappedTotal(), firstUnderrunLine()
#include "Driver/isr_trace.h"     // isr_trace.bad_end, motion_hang_count()
#include "Driver/restart_log.h"   // crash history, the job flag, the clear mark
#include "Settings.h"             // UserCommand
#include "Channel.h"
#include "System.h"           // sys.state(): nothing is worked out while moving
#include "Machine/MachineConfig.h"  // Axes: OVERCAP axis names

#include <cstdio>
#include <cstring>
#ifdef ESP32
#    include "esp_heap_caps.h"
#endif

namespace Health {
    namespace {
        // The "since" set: counter values at boot or at $Health/Clear
        uint32_t b_under = 0, b_hang = 0, b_bad = 0, b_capped = 0;
        bool     cleared = false;
        // The rate cap counts since the last job start (or the clear)
        uint32_t c_capped = 0;

        // The last file job: values at its start, frozen at its end
        enum class Job : uint8_t { None, Running, Ended };
        Job      job      = Job::None;
        uint32_t j_under = 0, j_hang = 0, j_bad = 0, j_capped = 0, j_start_ms = 0;
        uint32_t e_under = 0, e_hang = 0, e_bad = 0, e_capped = 0;
        int32_t  j_fault_line = -1;
        char     j_result[16] = "";
        uint32_t j_end_line   = 0;

        char     level_now  = 0;
        volatile uint8_t report_left = 10;  // the first reports after boot carry |HC:
        uint32_t last_poll_ms = 0;

        uint32_t hangs() { return motion_hang_count(); }
        // Bad pulses: a pulse-end spin skipped, or the step pulse check found
        // a step lost or added at a STEP pin (each one also stopped the machine)
        uint32_t bad() { return isr_trace.bad_end + pulse_mismatch_count(); }

        int ram_low_kb() {
#ifdef ESP32
            return int(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024);
#else
            return -1;  // not known
#endif
        }

        // The boot number of the last $Health/Clear: read from NVS once, then
        // kept here (no flash read on every $Health)
        bool     mark_read = false;
        uint32_t mark_seq  = 0;
        uint32_t clear_mark() {
            if (!mark_read) {
                mark_seq  = restart_log_health_mark();
                mark_read = true;
            }
            return mark_seq;
        }

        // Crash restarts in the last 24 h of running, after the last clear
        int crashes_24h() {
            uint32_t mark = clear_mark();
            uint32_t age  = restart_log_uptime_s();  // how long ago the newest boot was
            int      n    = 0;
            for (int i = 0; i < restart_log_count(); i++) {
                const RestartRec* r = restart_log_get(i);
                if (!r || age > 86400 || r->seq <= mark) {
                    break;
                }
                if (r->crash) {
                    n++;
                }
                if (!r->ran_s) {
                    break;  // power off before it: how long ago is not known
                }
                age += r->ran_s;
            }
            return n;
        }

        struct Now {
            uint32_t under, hang, bad, capped;
            int      crash24, ram;
            bool     crashjob, poslost, posalarm;
            AxisMask overcap;
            char     level;
        };

        Now now() {
            Now n;
            n.under    = MotionStats::underrunsTotal() - b_under;
            n.hang     = hangs() - b_hang;
            n.bad      = bad() - b_bad;
            n.capped   = MotionStats::rateCappedTotal() - c_capped;
            n.crash24  = crashes_24h();
            n.ram      = ram_low_kb();
            n.crashjob = restart_log_crashed_in_job();
            n.overcap  = MotionStats::overCapAxes();  // a max rate the engine cannot step: its moves run capped
            n.poslost  = DpcPosition::lost_axes() != 0;
            n.posalarm = DpcPosition::lost_by_alarm();
            // Position lost since the power-on / restart is expected (every
            // axis until homed or zeroed): Y. Lost by an alarm: R.
            if (n.under || n.hang || n.bad || n.crashjob || n.crash24 >= 2 || n.posalarm) {
                n.level = 'R';
            } else if (n.capped || n.overcap || (n.ram >= 0 && n.ram < 10) || n.crash24 == 1 || n.poslost) {
                n.level = 'Y';
            } else {
                n.level = 'G';
            }
            return n;
        }

        char job_level(uint32_t u, uint32_t h, uint32_t b, uint32_t c) { return (u || h || b) ? 'R' : c ? 'Y' : 'G'; }

        Error cmdHealth(const char* value, AuthenticationLevel auth_level, Channel& out) {
            Now  n = now();
            char b[260];
            // OVERCAP (added at the end, so readers of the older line still parse
            // it): the axes whose max_rate_mm_per_min is above what the step
            // engine runs (boot warning "Stepping: X max_rate_mm_per_min ..."), "-" none
            char over[MAX_N_AXIS + 2] = "-";
            if (n.overcap) {
                int k = 0;
                for (axis_t a = X_AXIS; a < Machine::Axes::_numberAxis && k < MAX_N_AXIS; ++a) {
                    if (bitnum_is_true(n.overcap, a)) {
                        over[k++] = Machine::Axes::axisName(a)[0];
                    }
                }
                over[k] = 0;
            }
            snprintf(b, sizeof(b),
                     "[HEALTH:%c,UNDERRUNS=%u,HANGS=%u,BADPULSE=%u,CAPPED=%u,CRASH24H=%d,CRASHJOB=%d,RAMLOW_KB=%d,POSLOST=%d,POSWHY=%s,SINCE=%s,"
                     "OVERCAP=%s,UPTIME_S=%u]\n",
                     n.level, unsigned(n.under), unsigned(n.hang), unsigned(n.bad), unsigned(n.capped), n.crash24, int(n.crashjob), n.ram,
                     int(n.poslost), !n.poslost ? "-" : n.posalarm ? "alarm" : "restart", cleared ? "clear" : "boot", over,
                     unsigned(restart_log_uptime_s()));
            out.print(b);
            return Error::Ok;
        }

        Error cmdJob(const char* value, AuthenticationLevel auth_level, Channel& out) {
            char b[220];
            if (job == Job::None && restart_log_crashed_in_job()) {
                snprintf(b, sizeof(b), "[HEALTH_JOB:R,STATE=crashed]\n");  // the job before this boot
            } else if (job == Job::None) {
                snprintf(b, sizeof(b), "[HEALTH_JOB:G,STATE=none]\n");
            } else {
                uint32_t u, h, bb, c;
                if (job == Job::Running) {
                    u  = MotionStats::underrunsTotal() - j_under;
                    h  = hangs() - j_hang;
                    bb = bad() - j_bad;
                    c  = MotionStats::rateCappedTotal() - j_capped;
                } else {
                    u = e_under, h = e_hang, bb = e_bad, c = e_capped;
                }
                int32_t fl = j_fault_line;
                if (job == Job::Running && u && fl < 0) {
                    fl = MotionStats::firstUnderrunLine(j_start_ms);
                }
                snprintf(b, sizeof(b), "[HEALTH_JOB:%c,STATE=%s,UNDERRUNS=%u,HANGS=%u,BADPULSE=%u,CAPPED=%u,FAULT_LINE=%d,END=%s,END_LINE=%u]\n",
                         job_level(u, h, bb, c), job == Job::Running ? "running" : "ended", unsigned(u), unsigned(h), unsigned(bb),
                         unsigned(c), int(fl), job == Job::Running ? "-" : j_result, unsigned(job == Job::Running ? 0 : j_end_line));
            }
            out.print(b);
            return Error::Ok;
        }

        Error cmdClear(const char* value, AuthenticationLevel auth_level, Channel& out) {
            b_under  = MotionStats::underrunsTotal();
            b_hang   = hangs();
            b_bad    = bad();
            c_capped = MotionStats::rateCappedTotal();
            cleared  = true;
            const RestartRec* r = restart_log_get(0);
            mark_seq            = r ? r->seq : 0;
            mark_read           = true;
            restart_log_set_health_mark(mark_seq);  // one NVS write; also forgets the crash during a job
            return cmdHealth(value, auth_level, out);
        }
    }

    void register_commands() {
        // ReportCommand: run on the polling task, never on the motion task and
        // never waiting for the planner buffer to empty - a $Health from a
        // sender between G-code lines must not stop the machine, and it is
        // answered during a job (another channel's interloper) too
        new ReportCommand("HL", "Health", cmdHealth, anyState);
        new ReportCommand("HLJ", "Health/Job", cmdJob, anyState);
        new ReportCommand("HLC", "Health/Clear", cmdClear, anyState);
    }

    void jobStart() {
        job        = Job::Running;
        j_under    = MotionStats::underrunsTotal();
        j_hang     = hangs();
        j_bad      = bad();
        j_capped   = MotionStats::rateCappedTotal();
        c_capped   = j_capped;  // "capped since the last job start"
        j_start_ms = MotionStats::nowMs();
        j_fault_line = -1;
        restart_log_job(true);
    }

    void jobEnd(const char* result, uint32_t line) {
        if (job != Job::Running) {
            return;
        }
        restart_log_job(false);
        e_under  = MotionStats::underrunsTotal() - j_under;
        e_hang   = hangs() - j_hang;
        e_bad    = bad() - j_bad;
        e_capped = MotionStats::rateCappedTotal() - j_capped;
        j_fault_line = e_under ? MotionStats::firstUnderrunLine(j_start_ms) : -1;
        strncpy(j_result, result ? result : "?", sizeof(j_result) - 1);
        j_result[sizeof(j_result) - 1] = '\0';
        j_end_line = line;
        job        = Job::Ended;
    }

    void poll() {
        // Nothing while the machine moves (no heap walk, no restart-log
        // scan): the level is worked out again once it stops
        switch (sys.state()) {
            case State::Cycle:
            case State::Jog:
            case State::Homing:
                return;
            default:
                break;
        }
        uint32_t ms = MotionStats::nowMs();
        if (level_now && ms - last_poll_ms < 1000) {
            return;
        }
        last_poll_ms = ms;
        char l       = now().level;
        if (l != level_now) {
            level_now   = l;
            report_left = 10;  // about a second of status reports
        }
    }

    bool reportLevel(char& level) {
        if (!report_left || !level_now) {
            return false;
        }
        report_left = report_left - 1;
        level       = level_now;
        return true;
    }
}
