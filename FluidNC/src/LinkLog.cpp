// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
#include "LinkLog.h"
#include "Channel.h"
#include <Arduino.h>  // millis()
#include "PsramAlloc.h"
#include <mutex>
#include <vector>
#include <cstdio>
#include <cstring>
#ifdef ARDUINO_ARCH_ESP32
#    include <esp_heap_caps.h>
#endif

namespace {
struct Entry {
    uint32_t ms;
    char     dir[4];
    char     text[88];
};
constexpr int N = 64;
Entry*        ring  = nullptr;  // PSRAM, on first use
int           head  = 0;        // next slot
int           count = 0;
bool          tried = false;
std::mutex    mx;

bool ready() {
    if (ring || tried) return ring != nullptr;
    tried = true;
#ifdef ARDUINO_ARCH_ESP32
    ring = static_cast<Entry*>(heap_caps_malloc(sizeof(Entry) * N, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
#else
    ring = new Entry[N];
#endif
    return ring != nullptr;
}
}  // namespace

void linklog_add(const char* dir, const char* data, size_t n) {
    std::lock_guard<std::mutex> lk(mx);
    if (!ready()) return;
    Entry& e = ring[head];
    e.ms     = millis();
    snprintf(e.dir, sizeof(e.dir), "%s", dir);
    size_t k = 0;
    for (size_t i = 0; i < n && k < sizeof(e.text) - 1; i++) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (c == '\r' || c == '\n') continue;
        e.text[k++] = (c >= 0x20 && c < 0x7f) ? char(c) : '.';
    }
    e.text[k] = 0;
    head      = (head + 1) % N;
    if (count < N) ++count;
}

void linklog_dump(Channel& out) {
    // Copied out first: printing to the channel must not hold the lock (that
    // channel may be the pendant's, whose write adds to this log).
    // In PSRAM, and only while it prints: it was 6 KB of internal RAM for good.
    std::vector<Entry, PsramAlloc<Entry>> copy(N);
    int                                   n, first;
    {
        std::lock_guard<std::mutex> lk(mx);
        if (!ring) {
            out.print("[MSG:PLOG:empty]\n");
            return;
        }
        n     = count;
        first = (head - count + N) % N;
        for (int i = 0; i < n; i++) copy[i] = ring[(first + i) % N];
    }
    char b[128];
    for (int i = 0; i < n; i++) {
        snprintf(b, sizeof(b), "[MSG:PLOG:%u %-3s %s]\n", unsigned(copy[i].ms), copy[i].dir, copy[i].text);
        out.print(b);
    }
    snprintf(b, sizeof(b), "[MSG:PLOG:end, %d lines, now %u]\n", n, unsigned(millis()));
    out.print(b);
}
