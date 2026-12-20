// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
//
// The pendant link's black box: the last 64 lines the pendant sent and the R3
// answered, with the time, kept in PSRAM (no internal RAM). Status reports
// (<Idle|...>) and status polls are left out - they would push everything else
// out in seconds. Realtime commands (reset, hold, stop...) and noise bursts
// the line guard dropped are in it. "$Pendant/Log" prints it, oldest first:
//   [MSG:PLOG:<ms> IN  $Job/Discard]
//   [MSG:PLOG:<ms> OUT ok]
// Costs a short copy per line; nothing while the link is quiet.
#pragma once
#include <cstddef>

class Channel;

void linklog_add(const char* dir, const char* data, size_t n);
void linklog_dump(Channel& out);
