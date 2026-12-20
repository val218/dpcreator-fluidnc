#pragma once
// A persistent history of the last restarts (NVS, survives power off and
// later restarts): why the board restarted, how long it had run, and for a
// crash its PC and backtrace. A crash stays "unread" until $Crash/Clear, so
// a planned restart afterwards ($Bye, a config change) no longer hides it:
// the R3 Monitor's overnight on 1ac07409 saw two restarts and $Crash said
// "none" because the planned restart at the end had replaced the reason.
#include <cstddef>
#include <cstdint>

struct RestartRec {
    uint32_t seq;      // boot number (counts up, survives power off)
    uint32_t ran_s;    // how long the previous run lasted (0: unknown, e.g. after power off)
    uint32_t pc;       // crash: where
    uint32_t bt[16];   // crash: backtrace (nbt entries; 8 hid the caller of the 20 Dec boot panics)
    uint8_t  nbt;
    uint8_t  crash;    // 1: panic / watchdog
    uint8_t  unread;   // 1: a crash not yet acknowledged with $Crash/Clear
    char     reason[17];
};

void restart_log_boot();                  // once at boot, after NVS is up
void restart_log_tick();                  // ~1 Hz: the uptime that the next boot records
int  restart_log_count();                 // newest first
const RestartRec* restart_log_get(int i);
const RestartRec* restart_log_unread_crash();  // the newest unread crash, nullptr if none
void restart_log_mark_read();                  // $Crash/Clear

// $Health (Health.h)
void     restart_log_job(bool active);           // a file job runs (RTC memory: the next boot sees it after a crash)
bool     restart_log_crashed_in_job();           // this boot followed a crash during a job
uint32_t restart_log_health_mark();              // boot number of the last $Health/Clear (NVS), 0 = none
void     restart_log_set_health_mark(uint32_t seq);
uint32_t restart_log_uptime_s();                 // this run, seconds
