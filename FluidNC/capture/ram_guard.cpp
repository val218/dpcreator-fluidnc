// Host build: no internal/PSRAM split on a PC - the RAM guard never holds anything back.
#include "Driver/ram_guard.h"
void        ram_guard_init() {}
void        ram_guard_poll(bool) {}
bool        ram_tight() { return false; }
RamInfo     ram_info(bool) { return RamInfo { 64u << 20, 16u << 20, 64u << 20, 64u << 20, 16u << 20, 0, 0, 0, true }; }
uint32_t    psram_total_kb() { return 8192; }
const char* psram_problem() { return ""; }
std::string ram_report(bool) { return "host build"; }
std::string ram_stack_report() { return "host build"; }
std::string ram_crash_report() { return ""; }
void        web_task_to_psram_here() {}
void*       web_psram_task() { return nullptr; }
void        web_psram_count(bool, size_t) {}

// Driver/web_conn_limit.h (host build: no lwIP)
#include "Driver/web_conn_limit.h"
bool        web_conn_limit(uint16_t, uint8_t) { return false; }
void        web_conn_limit_off() {}
std::string web_conn_report() { return ""; }
