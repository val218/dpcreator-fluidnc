// dpCREATOR: controller health ($Health, Dec 2026).
//
// Did the controller itself step correctly? After a broken bit or a stopped
// job, green means the steps went out as planned and the cause is the motor,
// the driver, the mechanics or the settings. It reads only counters the
// customer build keeps anyway (no step-ISR code, nothing worked out while
// the machine moves; $Health itself reads NVS at most once per boot). It
// cannot see steps lost in the motor or driver: only what was sent.
//
//   $Health        [HEALTH:G,UNDERRUNS=0,HANGS=0,BADPULSE=0,CAPPED=0,CRASH24H=0,
//                   CRASHJOB=0,RAMLOW_KB=34,POSLOST=0,POSWHY=-,SINCE=boot]
//                  since boot, or since $Health/Clear (SINCE=clear)
//   $Health/Job    [HEALTH_JOB:G,STATE=ended,UNDERRUNS=0,HANGS=0,BADPULSE=0,
//                   CAPPED=0,FAULT_LINE=-1,END=done,END_LINE=1234]
//                  the last file job (STATE none / running / ended / crashed)
//   $Health/Clear  starts the "since" set again (the crash history is kept,
//                  crashes before the clear no longer count)
//   ?              |HC:G (Y, R) in the status reports for a second after the
//                  level changes, and in the first reports after boot. The
//                  level is worked out once a second on the polling core,
//                  never while the machine runs, jogs or homes.
//
// Levels: R (fault) underrun, motion-hang alarm, bad pulse end, a crash
// during a job, 2+ crash restarts in 24 h of running, position lost by an
// alarm (POSWHY=alarm). Y (note) the rate was capped since the last job
// start, internal RAM low point < 10 KB, 1 crash restart in 24 h, position
// lost since the power-on / restart (POSWHY=restart: every axis until homed
// or zeroed). G: none of these.
#pragma once

#include <cstdint>

namespace Health {
    void register_commands();
    void jobStart();                        // a file job starts (Stats.cpp)
    void jobEnd(const char* result, uint32_t line);
    void poll();                            // polling task: the level, once a second
    bool reportLevel(char& level);          // status report: true while |HC: should be sent
}
