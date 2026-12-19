// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
//
// Stop a job without losing the position. A reset (Ctrl-X) while the machine
// moves stops the steps at once: steps may be lost, so FluidNC raises ALARM 3
// and the machine needs Home (or a new zero) before the next job. Stopping a
// job is not an emergency: the operator's Stop slows down to a halt along the
// path (a feed hold), and only then resets - no alarm, the position is kept,
// and the job can be resumed from the recovery screen.
//
// Asked by:  the realtime byte 0x8B (pendant, WebUI) - read like Ctrl-X,
//            also while a line waits for its answer; or "$Job/Stop".
// Moving (Cycle):  feed hold -> wait for Hold:0 -> reset.  20 s at most, then
//                  a plain reset.
// Hold:0 already:  reset at once.   Jog: jog cancel.   Idle / Alarm / other:
//                  a plain reset (nothing moves, so no alarm either).
// The E-stop and Ctrl-X are unchanged: they stop at once.
#pragma once

void soft_stop_request(const char* who);
void soft_stop_poll();     // polling task, every pass
bool soft_stop_pending();  // slowing down for a stop
