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
