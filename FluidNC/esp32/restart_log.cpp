// The persistent restart history (see Driver/restart_log.h).
#include "Driver/restart_log.h"
#include "Driver/restart.h"    // restart_reason(), restart_was_panic()
#include "Driver/backtrace.h"  // backtrace_get()
#include "esp_attr.h"
#include "esp_timer.h"
#include "nvs.h"
#include <cstring>

namespace {
    const char*    NS    = "rstlog";
    const char*    KEY   = "log";
    const int      N     = 8;
    const uint32_t MAGIC = 0x5E7A11E5;

    // Uptime of the running board, kept in RTC memory: it survives a crash or
    // a software restart (not a power off), so the next boot knows how long
    // this run lasted.
    RTC_NOINIT_ATTR uint32_t s_magic;
    RTC_NOINIT_ATTR uint32_t s_up_s;
    // A file job is running: JOB_MAGIC, else anything (RTC memory, so the
    // boot after a crash knows the crash came during a job)
    const uint32_t           JOB_MAGIC = 0x10B5A11E;
    RTC_NOINIT_ATTR uint32_t s_job;
    bool                     s_crashed_in_job = false;

    RestartRec s_log[N];
    int        s_n = 0;

    void save() {
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
            return;
        }
        nvs_set_blob(h, KEY, s_log, sizeof(RestartRec) * s_n);
        nvs_commit(h);
        nvs_close(h);
    }
}

void restart_log_boot() {
    nvs_handle_t h;
    s_n = 0;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_log);
        if (nvs_get_blob(h, KEY, s_log, &len) == ESP_OK && len % sizeof(RestartRec) == 0) {
            s_n = int(len / sizeof(RestartRec));
        }
        nvs_close(h);
    }
    RestartRec r;
    memset(&r, 0, sizeof(r));
    r.seq   = s_n ? s_log[0].seq + 1 : 1;
    r.ran_s = s_magic == MAGIC ? s_up_s : 0;
    strncpy(r.reason, restart_reason(), sizeof(r.reason) - 1);
    r.crash = restart_was_panic() ? 1 : 0;
    s_crashed_in_job = r.crash && s_magic == MAGIC && s_job == JOB_MAGIC;
    s_job            = 0;
    if (r.crash) {
        r.unread = 1;
        backtrace_t bt;
        if (backtrace_get(&bt)) {
            r.pc  = bt.pc;
            r.nbt = uint8_t(bt.num_addresses < 16 ? bt.num_addresses : 16);
            for (int i = 0; i < r.nbt; i++) {
                r.bt[i] = bt.addresses[i];
            }
        }
    }
    // newest first
    if (s_n == N) {
        s_n--;
    }
    memmove(&s_log[1], &s_log[0], sizeof(RestartRec) * s_n);
    s_log[0] = r;
    s_n++;
    save();
    s_magic = MAGIC;
    s_up_s  = 0;
}

void restart_log_tick() {
    s_magic = MAGIC;
    s_up_s  = uint32_t(esp_timer_get_time() / 1000000);
}

int restart_log_count() {
    return s_n;
}

const RestartRec* restart_log_get(int i) {
    return i >= 0 && i < s_n ? &s_log[i] : nullptr;
}

const RestartRec* restart_log_unread_crash() {
    for (int i = 0; i < s_n; i++) {
        if (s_log[i].crash && s_log[i].unread) {
            return &s_log[i];
        }
    }
    return nullptr;
}

void restart_log_mark_read() {
    bool any = false;
    for (int i = 0; i < s_n; i++) {
        any = any || s_log[i].unread;
        s_log[i].unread = 0;
    }
    if (any) {
        save();
    }
}

void restart_log_job(bool active) {
    s_job = active ? JOB_MAGIC : 0;
}

bool restart_log_crashed_in_job() {
    return s_crashed_in_job;
}

uint32_t restart_log_health_mark() {
    nvs_handle_t h;
    uint32_t     v = 0;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "hmark", &v);
        nvs_close(h);
    }
    return v;
}

void restart_log_set_health_mark(uint32_t seq) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u32(h, "hmark", seq);
    nvs_commit(h);
    nvs_close(h);
    s_crashed_in_job = false;
}

uint32_t restart_log_uptime_s() {
    return uint32_t(esp_timer_get_time() / 1000000);
}
