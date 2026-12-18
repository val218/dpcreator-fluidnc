// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Internal RAM tracer - diagnostic builds only (DPC_RAM_TRACE, r3-16m-diag).
//
// After a restart, three WebUIs loading at once took internal RAM from ~32 KB
// to 6 KB within seconds (R3, 18 Dec 2026), with no WebSocket client yet. To
// limit that properly we need to know who holds the RAM at that moment.
//
// Every allocation that lands in internal RAM is recorded (address, size, the
// task, the caller's address) in a table in PSRAM; a free removes it. When
// internal RAM reaches a new low while the machine is idle, ram_guard calls
// ram_trace_snapshot(): it sums what is held by task and by caller. $Heap/Trace
// prints that snapshot and one taken now. Caller addresses are decoded with
// the build's ELF (xtensa-esp32s3-elf-addr2line -e firmware.elf <pc>).
//
// The allocation functions are wrapped at link time (-Wl,--wrap=...): calls
// from every library linked in (lwIP, the Ethernet driver, AsyncTCP, ...) go
// through here. free() is already wrapped by ram_guard (DMA pool), which calls
// ram_trace_free(). Costs a table lookup per allocation: never in customer
// builds.
#ifdef DPC_RAM_TRACE

#    include "Driver/ram_trace.h"

#    include <esp_attr.h>
#    include <esp_heap_caps.h>
#    include <esp_memory_utils.h>
#    include <freertos/FreeRTOS.h>
#    include <freertos/task.h>
#    include <esp_private/cache_utils.h>  // spi_flash_cache_enabled()
#    include "Channel.h"
#    include "Logging.h"
#    include <cstdio>
#    include <cstring>

extern "C" void* __real_malloc(size_t);
extern "C" void* __real_calloc(size_t, size_t);
extern "C" void* __real_realloc(void*, size_t);
extern "C" void* __real_heap_caps_malloc(size_t, uint32_t);
extern "C" void* __real_heap_caps_calloc(size_t, size_t, uint32_t);
extern "C" void* __real_heap_caps_realloc(void*, size_t, uint32_t);
extern "C" void  __real_heap_caps_free(void*);

namespace {
    struct Entry {
        void*    p;     // nullptr: empty slot
        uint32_t size;
        void*    task;  // TaskHandle_t
        uint32_t pc;    // the caller of malloc & co.
    };
    constexpr uint32_t SLOTS = 4096;  // power of two; 64 KB of PSRAM
    Entry*             s_tab = nullptr;
    uint32_t           s_live = 0, s_dropped = 0;
    portMUX_TYPE       s_mux = portMUX_INITIALIZER_UNLOCKED;
    bool               s_ready = false;

    inline uint32_t slot_of(void* p) { return (uint32_t(uintptr_t(p)) >> 3) * 2654435761u & (SLOTS - 1); }

    // Called with cache possibly disabled (flash write): then PSRAM is not
    // reachable either, so nothing is recorded. Tracking resumes afterwards.
    inline bool usable() { return s_ready && spi_flash_cache_enabled(); }

    void IRAM_ATTR add(void* p, size_t size, uint32_t pc) {
        if (!p || !usable() || !esp_ptr_internal(p)) {
            return;
        }
        void* task = xTaskGetCurrentTaskHandle();
        portENTER_CRITICAL_SAFE(&s_mux);
        uint32_t i = slot_of(p);
        for (uint32_t n = 0; n < SLOTS; ++n, i = (i + 1) & (SLOTS - 1)) {
            if (s_tab[i].p == nullptr || s_tab[i].p == p) {
                if (s_tab[i].p == nullptr) {
                    ++s_live;
                }
                s_tab[i] = { p, uint32_t(size), task, pc };
                portEXIT_CRITICAL_SAFE(&s_mux);
                return;
            }
        }
        ++s_dropped;
        portEXIT_CRITICAL_SAFE(&s_mux);
    }

    void IRAM_ATTR remove(void* p) {
        if (!p || !usable() || !esp_ptr_internal(p)) {
            return;
        }
        portENTER_CRITICAL_SAFE(&s_mux);
        uint32_t i = slot_of(p);
        for (uint32_t n = 0; n < SLOTS && s_tab[i].p; ++n, i = (i + 1) & (SLOTS - 1)) {
            if (s_tab[i].p == p) {
                // Backward-shift deletion keeps the probe chains intact.
                uint32_t j = i;
                while (true) {
                    j = (j + 1) & (SLOTS - 1);
                    if (s_tab[j].p == nullptr) {
                        break;
                    }
                    uint32_t home = slot_of(s_tab[j].p);
                    bool     move = (i <= j) ? (home <= i || home > j) : (home <= i && home > j);
                    if (move) {
                        s_tab[i] = s_tab[j];
                        i        = j;
                    }
                }
                s_tab[i].p = nullptr;
                --s_live;
                break;
            }
        }
        portEXIT_CRITICAL_SAFE(&s_mux);
    }

    // One snapshot: totals by task and the biggest holders by (task, caller).
    struct Sum {
        void*    task;
        uint32_t pc;
        uint32_t bytes, count;
    };
    constexpr int MAX_SUMS = 48;
    struct Snap {
        uint32_t up_s = 0, int_free = 0, live = 0, held = 0;
        int      n    = 0;
        Sum      s[MAX_SUMS];
        char     names[MAX_SUMS][configMAX_TASK_NAME_LEN];
    };
    Snap* s_low  = nullptr;  // at the lowest internal RAM seen (idle)
    Snap* s_now  = nullptr;  // for $Heap/Trace

    void take(Snap& out) {
        out   = Snap();
        out.up_s     = xTaskGetTickCount() / configTICK_RATE_HZ;
        out.int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        // Copy the table out in short critical sections (64 slots each), so
        // interrupts are never held off for long.
        for (uint32_t base = 0; base < SLOTS; base += 64) {
            Entry chunk[64];
            portENTER_CRITICAL_SAFE(&s_mux);
            memcpy(chunk, &s_tab[base], sizeof(chunk));
            portEXIT_CRITICAL_SAFE(&s_mux);
            for (auto& e : chunk) {
                if (!e.p) {
                    continue;
                }
                ++out.live;
                out.held += e.size;
                int k = 0;
                while (k < out.n && !(out.s[k].task == e.task && out.s[k].pc == e.pc)) {
                    ++k;
                }
                if (k == out.n) {
                    if (out.n == MAX_SUMS) {
                        continue;  // rare: counted in held, not listed
                    }
                    out.s[out.n++] = { e.task, e.pc, 0, 0 };
                }
                out.s[k].bytes += e.size;
                out.s[k].count += 1;
            }
        }
        // Biggest first
        for (int a = 1; a < out.n; ++a) {
            for (int b = a; b > 0 && out.s[b].bytes > out.s[b - 1].bytes; --b) {
                Sum t        = out.s[b];
                out.s[b]     = out.s[b - 1];
                out.s[b - 1] = t;
            }
        }
        // Task names now, while the tasks exist (a closed connection's task may not later)
        for (int k = 0; k < out.n; ++k) {
            const char* nm = out.s[k].task ? pcTaskGetName(TaskHandle_t(out.s[k].task)) : "?";
            snprintf(out.names[k], sizeof(out.names[k]), "%s", nm ? nm : "?");
        }
    }

    void print(const Snap& sn, const char* what, Channel& out, int top) {
        char line[160];
        snprintf(line, sizeof(line), "RamTrace %s: up %us, internal free %u KB, traced %u blocks / %u KB held", what,
                 unsigned(sn.up_s), unsigned(sn.int_free / 1024), unsigned(sn.live), unsigned(sn.held / 1024));
        log_info_to(out, line);
        // By task
        struct T {
            const char* name;
            uint32_t    bytes, count;
        } t[MAX_SUMS];
        int nt = 0;
        for (int k = 0; k < sn.n; ++k) {
            int j = 0;
            while (j < nt && strcmp(t[j].name, sn.names[k])) {
                ++j;
            }
            if (j == nt) {
                t[nt++] = { sn.names[k], 0, 0 };
            }
            t[j].bytes += sn.s[k].bytes;
            t[j].count += sn.s[k].count;
        }
        for (int j = 0; j < nt; ++j) {
            snprintf(line, sizeof(line), "RamTrace %s task %s: %u B in %u blocks", what, t[j].name, unsigned(t[j].bytes),
                     unsigned(t[j].count));
            log_info_to(out, line);
        }
        for (int k = 0; k < sn.n && k < top; ++k) {
            snprintf(line, sizeof(line), "RamTrace %s pc 0x%08x (%s): %u B in %u blocks", what, unsigned(sn.s[k].pc),
                     sn.names[k], unsigned(sn.s[k].bytes), unsigned(sn.s[k].count));
            log_info_to(out, line);
        }
    }
}

void ram_trace_init() {
    if (s_ready) {
        return;
    }
    s_tab = static_cast<Entry*>(__real_heap_caps_calloc(SLOTS, sizeof(Entry), MALLOC_CAP_SPIRAM));
    s_low = static_cast<Snap*>(__real_heap_caps_calloc(1, sizeof(Snap), MALLOC_CAP_SPIRAM));
    s_now = static_cast<Snap*>(__real_heap_caps_calloc(1, sizeof(Snap), MALLOC_CAP_SPIRAM));
    s_ready = s_tab && s_low && s_now;
}

void IRAM_ATTR ram_trace_free(void* p) {
    remove(p);
}

void IRAM_ATTR ram_trace_add(void* p, size_t size, uint32_t pc) {
    add(p, size, pc);
}

void ram_trace_snapshot() {
    if (s_ready) {
        take(*s_low);
    }
}

void ram_trace_report(Channel& out) {
    if (!s_ready) {
        log_info_to(out, "RamTrace: not running (no PSRAM for the table)");
        return;
    }
    char line[120];
    snprintf(line, sizeof(line), "RamTrace: %u live internal blocks traced, %u not traced (table full)", unsigned(s_live),
             unsigned(s_dropped));
    log_info_to(out, line);
    if (s_low->up_s || s_low->live) {
        print(*s_low, "at low", out, 20);
    }
    take(*s_now);
    print(*s_now, "now", out, 12);
}

// ---------------------------------------------------------------------------
// The wrappers. __builtin_return_address(0): the code that asked.
extern "C" void* IRAM_ATTR __wrap_malloc(size_t size) {
    void* p = __real_malloc(size);
    add(p, size, uint32_t(__builtin_return_address(0)));
    return p;
}
extern "C" void* IRAM_ATTR __wrap_calloc(size_t n, size_t size) {
    void* p = __real_calloc(n, size);
    add(p, n * size, uint32_t(__builtin_return_address(0)));
    return p;
}
extern "C" void* IRAM_ATTR __wrap_realloc(void* old, size_t size) {
    void* p = __real_realloc(old, size);
    if (p || size == 0) {
        remove(old);
    }
    add(p, size, uint32_t(__builtin_return_address(0)));
    return p;
}
extern "C" void* IRAM_ATTR __wrap_heap_caps_malloc(size_t size, uint32_t caps) {
    void* p = __real_heap_caps_malloc(size, caps);
    add(p, size, uint32_t(__builtin_return_address(0)));
    return p;
}
extern "C" void* IRAM_ATTR __wrap_heap_caps_calloc(size_t n, size_t size, uint32_t caps) {
    void* p = __real_heap_caps_calloc(n, size, caps);
    add(p, n * size, uint32_t(__builtin_return_address(0)));
    return p;
}
extern "C" void* IRAM_ATTR __wrap_heap_caps_realloc(void* old, size_t size, uint32_t caps) {
    void* p = __real_heap_caps_realloc(old, size, caps);
    if (p || size == 0) {
        remove(old);
    }
    add(p, size, uint32_t(__builtin_return_address(0)));
    return p;
}
extern "C" void IRAM_ATTR __wrap_heap_caps_free(void* p) {
    remove(p);
    __real_heap_caps_free(p);
}

#endif  // DPC_RAM_TRACE
