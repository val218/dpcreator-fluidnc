// Copyright (c) 2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "Types.h"  // AxisMask
// Axes with soft limits that are neither homed nor set or trusted: only slow
// jogs, probing, and moves up to BLIND_MOVE_MM
AxisMask        jog_blind_axes();
constexpr float BLIND_MOVE_MM   = 10.0f;
constexpr float BLIND_JOG_SPEED = 1000.0f;  // mm/min

#include "Error.h"
#include "Planner.h"
#include "GCode.h"

// System motion line numbers must be zero.
const int JOG_LINE_NUMBER = 0;

// Sets up valid jog motion received from g-code parser, checks for soft-limits, and executes the jog.
// cancelledInflight will be set to true if was not added to parser due to a cancelJog.
Error jog_execute(plan_line_data_t* pl_data, parser_block_t* gc_block, bool* cancelledInflight);

// dpCREATOR: after a jog cancel (0x85), the $J= lines received before it
// but not planned yet are dropped (answered "ok", as FluidNC answers a jog
// cancelled in flight): a sender that queued several jogs (back and forth)
// otherwise ran the rest after Stop - into the end of the axis (WebUI safety
// audit, R3). Exact, no time window: the lines the cancelling channel had
// received when the 0x85 came (Channel::lines_received()), and a line already
// handed to the protocol task before it (its cancel number).
class Channel;
void     jog_cancel_received(Channel& channel);              // the realtime 0x85, any state
bool     jog_drop_received(Channel& channel, const char* line);  // polling task, each line: true = drop
uint32_t jog_cancel_number();                                // stamped on a line handed to the protocol task
bool     jog_drop_queued(uint32_t number, const char* line); // protocol task: true = drop

// dpCREATOR: jog keep-alive (dead-man), $Jog/KeepAlive=<ms> (default 500,
// 0 = off). A continuous jog is a long move the client cancels on release; if
// the network stalls, the cancel comes late. The client sends "?" every
// ~150 ms while a jog button is held. When nothing, not one byte, comes from
// it for <ms>, the jog stops (as a jog cancel).
// It arms itself: only after two "?" from the sender during this jog, at most
// 250 ms apart. A step jog (a tap in the WebUI, a $J line typed in a
// terminal, a program that polls slowly or never) sends no such signal and
// runs to its end as always. Not covered: a stall in the first ~300 ms.
void jog_make_settings();
void jog_started(Channel& channel);  // a $J= line was planned
void jog_status_request(Channel& channel);  // a "?" came in
void jog_keepalive_poll();           // polling task, every pass
