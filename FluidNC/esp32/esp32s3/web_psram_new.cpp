// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// C++ allocations made on the web task go to PSRAM.
//
// Measured on the R3 (24 h soak, 405e6733): internal RAM fell to 1 KB while
// the WebUI loaded during a job, and after 24 h the largest internal block was
// 7 KB. Everything under 4 KB goes to internal RAM by default
// (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096), and every web request makes
// several such allocations on the async_tcp task: the connection
// (AsyncClient), the request and response objects, a 2,872-byte send buffer
// per response, and for /command a WebClient channel with a 2 KB output ring.
// A page load opens several connections at once, so they piled up in
// internal RAM, and their short, varied lifetimes cut it into small pieces.
//
// Here the ordinary C++ operator new is replaced. On the web task only
// (ram_guard: web_task_to_psram()) it asks PSRAM first; everywhere else it
// is exactly malloc(), as before. So:
//   - the step interrupt, motion, SPI/DMA and every other task are unchanged
//     (the global malloc threshold is NOT changed);
//   - nothing the web task allocates with new is used by an interrupt or by
//     DMA: lwIP copies what it sends (ASYNC_WRITE_FLAG_COPY), and the SPI/SD
//     drivers allocate their own DMA buffers (copying from PSRAM if needed);
//   - when PSRAM has no room, it falls back to internal RAM as before.
// delete is not replaced: the default one calls free(), which releases
// memory from either heap.
#include "Driver/ram_guard.h"

#include <cstdlib>
#include <new>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#if CONFIG_SPIRAM
namespace {
    inline void* web_alloc(std::size_t n) {
        void* t = web_psram_task();
        if (!t || xPortInIsrContext() || xTaskGetCurrentTaskHandle() != t) {
            return nullptr;
        }
        void* p = heap_caps_malloc(n ? n : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        web_psram_count(p != nullptr, n);
        return p;
    }

    inline void* any_alloc(std::size_t n) {
        void* p = web_alloc(n);
        return p ? p : std::malloc(n ? n : 1);
    }

    [[noreturn]] void out_of_memory() {
#    if __cpp_exceptions
        throw std::bad_alloc();
#    else
        abort();
#    endif
    }
}

void* operator new(std::size_t n) {
    void* p = any_alloc(n);
    if (!p) {
        out_of_memory();
    }
    return p;
}

void* operator new[](std::size_t n) {
    void* p = any_alloc(n);
    if (!p) {
        out_of_memory();
    }
    return p;
}

void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    return any_alloc(n);
}

void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    return any_alloc(n);
}
#endif
