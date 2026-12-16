// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// An allocator that puts a container's storage in PSRAM where the board has
// it (the R3: 8 MB), and falls back to ordinary RAM otherwise (or on a PC).
// For buffers that can grow large but are not touched by interrupts or DMA:
// they must never compete with the ~130 KB of internal RAM the SPI bus, the
// network and the job need. (Same idea as RwAlloc in RewindPath.h.)
#pragma once

#include <cstddef>
#include <cstdlib>
#include <new>
#include <string>
#ifdef ESP32
#    include <esp_heap_caps.h>
#endif

template <class T>
struct PsramAlloc {
    using value_type = T;
    PsramAlloc() = default;
    template <class U>
    PsramAlloc(const PsramAlloc<U>&) {}
    T* allocate(std::size_t n) {
        void* p = nullptr;
#ifdef ESP32
        p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
        if (!p) {
            p = std::malloc(n * sizeof(T));
        }
        if (!p) {
            throw std::bad_alloc();
        }
        return static_cast<T*>(p);
    }
    void deallocate(T* p, std::size_t) { std::free(p); }  // free() releases heap_caps memory too
};
template <class T, class U>
bool operator==(const PsramAlloc<T>&, const PsramAlloc<U>&) {
    return true;
}
template <class T, class U>
bool operator!=(const PsramAlloc<T>&, const PsramAlloc<U>&) {
    return false;
}

using PsramString = std::basic_string<char, std::char_traits<char>, PsramAlloc<char>>;
