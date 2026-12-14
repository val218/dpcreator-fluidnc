// RP2040 / RP2350: no restart history.
#include "Driver/restart_log.h"

void restart_log_boot() {}
void restart_log_tick() {}
int  restart_log_count() {
    return 0;
}
const RestartRec* restart_log_get(int) {
    return nullptr;
}
const RestartRec* restart_log_unread_crash() {
    return nullptr;
}
void restart_log_mark_read() {}
void restart_log_job(bool) {}
bool restart_log_crashed_in_job() {
    return false;
}
uint32_t restart_log_health_mark() {
    return 0;
}
void     restart_log_set_health_mark(uint32_t) {}
uint32_t restart_log_uptime_s() {
    return 0;
}
