// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// See Driver/ram_guard.h.

#include "Driver/ram_guard.h"
#include <cstring>
#include "CrashTrail.h"
#include "Logging.h"
#include "Report.h"            // state_name(): the low point's context
#include "Job.h"               // Job::active()
#include "FluidPath.h"         // sd_users()
#include "WebUI/WSChannel.h"   // WebUI clients connected

#include <Arduino.h>  // millis
#include <atomic>
#include <cstdint>  // UINT32_MAX
#include <cstdio>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace {
    // Internal DMA RAM kept back for the moment an SPI transfer cannot get any.
    constexpr size_t RESERVE_BYTES = 8 * 1024;
    // Take the reserve again once a block this big is free (the reserve plus
    // room to spare), so taking it back does not itself cause the next miss.
    constexpr size_t RETAKE_LARGEST = RESERVE_BYTES + 8 * 1024;
    // Previews wait while the reserve is out (an SPI transfer could not get
    // RAM) or while the largest internal DMA block is this small.  No fixed
    // "free" threshold: how much a healthy board has free is not known for
    // every config, and a guess too high would stop previews for good.
    constexpr size_t TIGHT_LARGEST = 2 * 1024;
    // While the machine moves there is no largest-block read (a heap walk),
    // so the reserve is retaken by trying the allocation itself once the
    // free counter shows this much: TLSF allocates in constant time, so the
    // attempt costs what any other malloc costs. Without this a reserve spent
    // during a job stayed out - and the preview paused - until the job ended,
    // however much RAM came back.
    // 16 KB: the reserve itself (8 KB) plus 8 KB left. The R3 runs at ~23 KB
    // free with the WebUI open (lowest ~15 KB over a night's soak), so the
    // first try at 32 KB (570d9395) never retook it during a job.
    constexpr size_t RETAKE_FREE_MOVING = 16 * 1024;

    std::atomic<void*>    s_reserve { nullptr };
    std::atomic<uint32_t> s_fails { 0 };
    std::atomic<uint32_t> s_rescued { 0 };
    std::atomic<uint32_t> s_reserve_spent { 0 };
    uint32_t              s_reported_fails = 0;
    uint32_t              s_last_poll_ms   = 0;
    bool                  s_tight          = false;

    // Kept across a crash restart (not across a power cut).
    struct RtcRam {
        uint32_t magic;
        uint32_t uptime_s;
        uint32_t int_free;
        uint32_t int_min_free;
        uint32_t dma_largest;
        uint32_t fails;
        uint32_t rescued;
        uint32_t reserve_spent;
    };
    constexpr uint32_t     RTC_MAGIC = 0x52414D31;  // "RAM1"
    RTC_NOINIT_ATTR RtcRam s_rtc;
    RtcRam                 s_prev;
    bool                   s_have_prev = false;

    constexpr uint32_t CAP_INT = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

    // The internal RAM low point with what was going on (R3, 16 Dec 2026:
    // lowest 7 KB during a night run, cause unknown - the IDF keeps only the
    // number). Sampled on every protocol-loop pass (one counter read); a new
    // low records the context. Dips shorter than a pass on another task can
    // be missed: the IDF's exact lowest is still reported next to it.
    struct LowSeen {
        uint32_t free  = UINT32_MAX;
        uint32_t up_ms = 0;
        char     ctx[120] {};
    } s_low;

    void low_sample() {
        uint32_t f = heap_caps_get_free_size(CAP_INT);
        if (f >= s_low.free) {
            return;
        }
        s_low.free  = f;
        s_low.up_ms = millis();
        snprintf(s_low.ctx, sizeof(s_low.ctx), "%s%s, %u WebUI client(s), SD %s, last command \"%s\"", state_name(),
                 Job::active() ? " (job)" : "", unsigned(WebUI::WSChannels::count()), sd_users() > 0 ? "in use" : "idle",
                 crash_trail_last());
    }
    constexpr uint32_t CAP_DMA = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;

    void take_reserve() {
        if (s_reserve.load()) {
            return;
        }
        void* r = heap_caps_malloc(RESERVE_BYTES, CAP_DMA);
        void* expected = nullptr;
        if (r && !s_reserve.compare_exchange_strong(expected, r)) {
            heap_caps_free(r);
        }
    }

    // dma_largest: the caller's reading (the largest-block read walks the heap)
    void rtc_update(uint32_t dma_largest) {
        s_rtc.magic         = RTC_MAGIC;
        s_rtc.uptime_s      = millis() / 1000;
        s_rtc.int_free      = heap_caps_get_free_size(CAP_INT);
        s_rtc.int_min_free  = heap_caps_get_minimum_free_size(CAP_INT);
        s_rtc.dma_largest   = dma_largest;
        s_rtc.fails         = s_fails.load();
        s_rtc.rescued       = s_rescued.load();
        s_rtc.reserve_spent = s_reserve_spent.load();
    }
}

// ---------------------------------------------------------------------------
// heap_caps_aligned_alloc() wrapper (-Wl,--wrap=heap_caps_aligned_alloc).
//
// ESP-IDF's SPI master driver gets a temporary DMA-capable copy of any buffer
// that is not (word-aligned internal RAM) with heap_caps_aligned_alloc().  If
// that fails it "cleans up" by copying from a NULL pointer and the board
// crashes.  So when a DMA allocation fails here: hand back the reserve, and,
// where the caller may wait, give the other tasks (network, output) a moment
// to free RAM, then try again.  Only the failure path does anything extra.
// ---------------------------------------------------------------------------
#ifdef FNC_DMA_ALLOC_GUARD
extern "C" void* __real_heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps);
extern "C" void  __real_free(void* p);

// Last resort when the heap has nothing: a few small static buffers (static
// internal RAM is DMA-capable).  The SPI driver's bounce buffers for SD
// commands and sectors are small; it releases them with free(), which is
// wrapped below to recognise these.  Without this, a receive buffer that
// could not be allocated crashed the board (the driver copies from NULL).
namespace {
    constexpr int    POOL_SLOTS = 6;
    constexpr size_t POOL_SLOT  = 1088;  // a 1 KB transfer, rounded up to 64-byte alignment
    alignas(64) DRAM_ATTR uint8_t s_pool[POOL_SLOTS][POOL_SLOT];
    std::atomic<bool>             s_pool_used[POOL_SLOTS];
    std::atomic<uint32_t>         s_pool_hits { 0 };

    void* pool_take(size_t alignment, size_t size) {
        if (size > POOL_SLOT || alignment > 64) {
            return nullptr;
        }
        for (int i = 0; i < POOL_SLOTS; ++i) {
            bool expected = false;
            if (s_pool_used[i].compare_exchange_strong(expected, true)) {
                s_pool_hits.fetch_add(1);
                return s_pool[i];
            }
        }
        return nullptr;
    }
}

extern "C" void IRAM_ATTR __wrap_free(void* p) {
    uint8_t* b = static_cast<uint8_t*>(p);
    if (b >= &s_pool[0][0] && b < &s_pool[0][0] + sizeof(s_pool)) {
        s_pool_used[(b - &s_pool[0][0]) / POOL_SLOT].store(false);
        return;
    }
    __real_free(p);
}

static void* __attribute__((noinline)) dma_alloc_retry(size_t alignment, size_t size, uint32_t caps) {
    // 1. The reserve: no waiting, so the transfer (and the job) goes on.
    void* r = s_reserve.exchange(nullptr);
    if (r) {
        heap_caps_free(r);
        s_reserve_spent.fetch_add(1);
        void* p = __real_heap_caps_aligned_alloc(alignment, size, caps);
        if (p) {
            s_rescued.fetch_add(1);
            return p;
        }
    }
    // 2. Wait for RAM, up to ~100 ms (the SPI transfer has not started yet).
    if (!xPortCanYield() || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return nullptr;
    }
    for (int i = 0; i < 10; ++i) {
        vTaskDelay(pdMS_TO_TICKS(2));
        void* p = __real_heap_caps_aligned_alloc(alignment, size, caps);
        if (p) {
            s_rescued.fetch_add(1);
            return p;
        }
    }
    return nullptr;
}

extern "C" void* IRAM_ATTR __wrap_heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps) {
    void* p = __real_heap_caps_aligned_alloc(alignment, size, caps);
    if (p || !(caps & MALLOC_CAP_DMA) || xPortInIsrContext()) {
        return p;
    }
    s_fails.fetch_add(1);
    p = dma_alloc_retry(alignment, size, caps);
    if (!p) {
        p = pool_take(alignment, size);
        if (p) {
            s_rescued.fetch_add(1);
        }
    }
    s_rtc.fails   = s_fails.load();
    s_rtc.rescued = s_rescued.load();
    return p;
}
#endif

uint32_t psram_total_kb() {
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024;
}

const char* psram_problem() {
#if CONFIG_IDF_TARGET_ESP32
    return "";  // the ESP32 (WROOM-32) build expects no PSRAM: features use their small fallbacks
#endif
    uint32_t kb = psram_total_kb();
    if (kb == 0) {
        return "No PSRAM found. This firmware needs an ESP32-S3 module with 8 MB octal PSRAM (WROOM-1 N8R8 / N16R8 / N32R8V). "
               "Without it the board runs out of RAM and restarts during jobs.";
    }
    if (kb < 4096) {
        return "Only 2 MB PSRAM found (quad PSRAM module, e.g. N8R2). This firmware is built for 8 MB octal PSRAM (N8R8 / N16R8); "
               "use a supported module.";
    }
    return "";
}

void ram_guard_init() {
    s_have_prev = s_rtc.magic == RTC_MAGIC;
    if (s_have_prev) {
        s_prev = s_rtc;
    }
    take_reserve();
    rtc_update(heap_caps_get_largest_free_block(CAP_DMA));
    log_info("RAM: " << ram_report());
    if (*psram_problem()) {
        log_error(psram_problem());
    }
}

void ram_guard_poll(bool walk) {
    low_sample();
    uint32_t now = millis();
    if (now - s_last_poll_ms < 1000) {
        return;
    }
    s_last_poll_ms = now;

    // heap_caps_get_free_size() reads counters; the largest-block read walks
    // every block of the internal heap with its spinlock held (interrupts
    // masked on this core). While the machine moves: no walk - the reserve is
    // retaken and the preview gate (s_tight) updated once it stands still
    // (previews only build then anyway).
    static size_t dma_largest = 0;
    size_t        dma_free    = heap_caps_get_free_size(CAP_DMA);
    if (walk) {
        dma_largest = heap_caps_get_largest_free_block(CAP_DMA);
    }
    if (walk && !s_reserve.load() && dma_largest >= RETAKE_LARGEST) {
        take_reserve();
        if (s_reserve.load()) {
            log_info("Internal RAM recovered (" << dma_free / 1024 << " KB free)");
        }
    }
    if (walk) {
        s_tight = !s_reserve.load() || dma_largest < TIGHT_LARGEST;
    } else {
        if (!s_reserve.load() && dma_free >= RETAKE_FREE_MOVING) {
            take_reserve();
            if (s_reserve.load()) {
                log_info("Internal RAM recovered (" << dma_free / 1024 << " KB free)");
            }
        }
        s_tight = !s_reserve.load();  // the reserve is out: tight until it is back
    }

    uint32_t fails = s_fails.load();
    if (fails != s_reported_fails) {
        uint32_t n       = fails - s_reported_fails;
        s_reported_fails = fails;
        // ram_report(walk): no heap walk while the machine moves. This warning
        // used to walk twice (internal and DMA largest block) on the motion
        // core in the middle of a job: two step-ISR hold-offs of ~250 us
        // (R3 Monitor, ec42a6c3: LATE US=245/247, PROTO=viz_poll).
        log_warn("Internal RAM ran out: " << n << " SPI transfer(s) had to wait (" << ram_report(walk) << ")");
        char note[40];
        snprintf(note, sizeof(note), "!RAM low: dma %u free", (unsigned)dma_free);
        crash_trail_note(note);
    }
    rtc_update(dma_largest);
}

bool ram_tight() {
    return s_tight;
}

// Web task allocations in PSRAM (web_psram_new.cpp). The counters show it
// working: allocations moved, and any that found PSRAM full (they then went
// to internal RAM as before).
namespace {
    std::atomic<void*>    s_web_task { nullptr };
    std::atomic<uint32_t> s_web_moved { 0 };
    std::atomic<uint32_t> s_web_moved_kb { 0 };
    std::atomic<uint32_t> s_web_moved_bytes { 0 };  // below 1 KB, carried into s_web_moved_kb
    std::atomic<uint32_t> s_web_missed { 0 };
}

void web_task_to_psram_here() {
    if (s_web_task.load(std::memory_order_relaxed)) {
        return;
    }
    void* expected = nullptr;
    s_web_task.compare_exchange_strong(expected, static_cast<void*>(xTaskGetCurrentTaskHandle()));
}

void* web_psram_task() {
    return s_web_task.load(std::memory_order_relaxed);
}

void web_psram_count(bool in_psram, size_t n) {
    if (!in_psram) {
        s_web_missed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    s_web_moved.fetch_add(1, std::memory_order_relaxed);
    uint32_t b = s_web_moved_bytes.fetch_add(uint32_t(n), std::memory_order_relaxed) + uint32_t(n);
    if (b >= 1024) {
        uint32_t kb = b / 1024;
        s_web_moved_bytes.fetch_sub(kb * 1024, std::memory_order_relaxed);
        s_web_moved_kb.fetch_add(kb, std::memory_order_relaxed);
    }
}

// walk = false: no largest-block reads (they walk the heap with its spinlock
// held; see ram_guard_poll()); the largest blocks then read 0.
RamInfo ram_info(bool walk) {
    RamInfo i;
    i.int_free     = heap_caps_get_free_size(CAP_INT);
    i.int_largest  = walk ? heap_caps_get_largest_free_block(CAP_INT) : 0;
    i.int_min_free = heap_caps_get_minimum_free_size(CAP_INT);
    i.dma_free     = heap_caps_get_free_size(CAP_DMA);
    i.dma_largest  = walk ? heap_caps_get_largest_free_block(CAP_DMA) : 0;
    i.psram_free   = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    i.alloc_fails  = s_fails.load();
    i.rescued      = s_rescued.load();
    i.reserve_held = s_reserve.load() != nullptr;
    return i;
}

static uint32_t pool_hits() {
#ifdef FNC_DMA_ALLOC_GUARD
    return s_pool_hits.load();
#else
    return 0;
#endif
}

std::string ram_report(bool walk) {
    RamInfo i = ram_info(walk);
    char    largest[48];
    if (walk) {
        // Free pieces: how cut up the internal RAM is (fragmentation). The
        // count comes from the same kind of heap walk as the largest block.
        multi_heap_info_t h;
        heap_caps_get_info(&h, CAP_INT);
        snprintf(largest, sizeof(largest), "%u KB (%u free pieces)", (unsigned)(i.int_largest / 1024), (unsigned)h.free_blocks);
    } else {
        snprintf(largest, sizeof(largest), "not read (moving)");
    }
    char b[520];
    int  n = snprintf(b,
             sizeof(b),
             "internal %u KB free (lowest %u KB), largest block %s, DMA %u KB, PSRAM %u KB, DMA alloc fails %u (saved %u, static %u), "
             "reserve %s (used %u times)",
             (unsigned)(i.int_free / 1024),
             (unsigned)(i.int_min_free / 1024),
             largest,
             (unsigned)(i.dma_free / 1024),
             (unsigned)(i.psram_free / 1024),
             (unsigned)i.alloc_fails,
             (unsigned)i.rescued,
             (unsigned)pool_hits(),
             i.reserve_held ? "held" : "in use",
             (unsigned)s_reserve_spent.load());
    if (web_psram_task() && n > 0 && n < int(sizeof(b))) {
        n += snprintf(b + n, sizeof(b) - n, ", web in PSRAM %u allocations / %u KB (%u missed)", (unsigned)s_web_moved.load(),
                      (unsigned)s_web_moved_kb.load(), (unsigned)s_web_missed.load());
    }
    if (s_low.up_ms && n > 0 && n < int(sizeof(b))) {
        snprintf(b + n, sizeof(b) - n, "; lowest seen %u KB at up %us: %s", unsigned(s_low.free / 1024), unsigned(s_low.up_ms / 1000),
                 s_low.ctx);
    }
    return b;
}

std::string ram_crash_report() {
    if (!s_have_prev) {
        return "";
    }
    char b[200];
    snprintf(b,
             sizeof(b),
             "up %us, internal %u KB free (lowest %u KB), DMA largest %u KB, DMA alloc fails %u (saved %u), reserve used %u",
             (unsigned)s_prev.uptime_s,
             (unsigned)(s_prev.int_free / 1024),
             (unsigned)(s_prev.int_min_free / 1024),
             (unsigned)(s_prev.dma_largest / 1024),
             (unsigned)s_prev.fails,
             (unsigned)s_prev.rescued,
             (unsigned)s_prev.reserve_spent);
    return b;
}

// Unused stack per task, in bytes (the least that was ever free). The tasks
// whose stacks are internal RAM and sized by this firmware or its libraries;
// a name that does not exist (feature not configured) is skipped.
std::string ram_stack_report() {
    static const char* const names[] = { "loopTask", "poller",   "async_tcp",  "vfd_cmdTaskHandle", "sd_check", "limitCheckTask",
                                         "modbus_bus", "dpcup",   "tiT",        "w5500_tsk",         "mdns",     "esp_timer",
                                         "sys_evt",  "ipc0",     "ipc1",       "uart_init", "uart_rpt" };
    std::string out = "stack unused (bytes):";
    for (const char* n : names) {
        // FreeRTOS keeps names to configMAX_TASK_NAME_LEN - 1 characters and
        // ASSERTS (stops the controller) on a longer query: "vfd_cmdTaskHandle"
        // (17) crashed $Heap/Show in rc1 afe1b34. Ask for the stored, cut name.
        char q[configMAX_TASK_NAME_LEN];
        strncpy(q, n, sizeof(q) - 1);
        q[sizeof(q) - 1] = 0;
        TaskHandle_t h = xTaskGetHandle(q);
        if (!h) {
            continue;
        }
        out += " ";
        out += q;
        out += "=";
        out += std::to_string(uxTaskGetStackHighWaterMark(h));
    }
    return out;
}
