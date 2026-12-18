// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Internal RAM tracer, diagnostic builds only (DPC_RAM_TRACE): who holds
// internal RAM at its lowest point. See esp32/ram_trace.cpp.
#pragma once

#ifdef DPC_RAM_TRACE
#    include <cstddef>
#    include <cstdint>
class Channel;
void ram_trace_init();            // at startup, from ram_guard_init()
void ram_trace_free(void* p);     // from ram_guard's free() wrapper
void ram_trace_add(void* p, size_t size, uint32_t pc);  // from ram_guard's aligned-alloc wrapper
void ram_trace_snapshot();        // a new internal RAM low while idle
void ram_trace_report(Channel& out);  // $Heap/Trace
#endif
