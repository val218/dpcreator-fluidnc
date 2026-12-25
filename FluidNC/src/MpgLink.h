// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
//
// Wireless pendant DPC-MPG1 through its receiver on uart_channel1 (API 16;
// contracts repo: contracts/mpg-link.md, contracts/mpg-battery.md). The radio
// is in the receiver: the R3 sees a wired device that sends jogs, jog cancel,
// the soft stop and $Pendant/Point like the SmartTabUI, but has no screen.
//
//   $MPG/Receiver=<chip ID>:<version>   from the receiver only: "I am a
//        receiver, not a SmartTabUI" - no previews, Prepare does not wait for
//        it (PendantLink.h). Repeated every 10 s.
//   $MPG/Report=id=<12 hex>:link=<on|sleep|lost>:batt=<ok|low|empty|unknown>:mv=<mV>
//        from the receiver only: its pendant, on a change and once a minute
//   $MPG/State -> one [MSG:MPG:...] line if a pendant is known, then ok
//
// To every other channel, on a change of id, link or batt and about once a minute:
//   [MSG:MPG:id=A1B2C3D4E5F6:link=on:batt=low:mv=2180]
// Information only: nothing starts, stops or waits because of it.
#pragma once
#include "Channel.h"
#include "Error.h"

bool mpg_command(const char* line, Channel& ch, Error& result);  // true: it was an $MPG/ command
void mpg_poll();                                                 // polling task: a receiver gone silent = link lost
