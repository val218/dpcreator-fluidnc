// PendantLink.h - is the TabUI pendant on uart_channel1 connected?
//
// The pendant (val218/FluidNc-SmartTabUI) sends XON + '?' whenever it has
// received nothing for 500 ms. FluidNC only auto-reports on change, so an idle
// machine with a pendant attached sees that ping twice a second. Silence from
// the pendant while we were quiet too therefore means it is gone. While we are
// streaming reports (a job running) the pendant need not talk, so the last
// verdict is kept until the link goes quiet again.
//
//   $Pendant/Status        -> [MSG:Pendant:connected|disconnected|none]
//   on change (all channels except the pendant itself) -> same message
//
//   $Pendant/Hello=<chip ID>:<version>   sent by the SmartTabUI pendant on connect
//                          -> [MSG:PendantInfo:<chip ID>:<version>] to the other channels,
//                             and after [MSG:Pendant:...] in $Pendant/Status
//                             (the WebUI shows it and counts pendants for updates)
//
// What is on that port ($Pendant/Type, API 16):
//   Auto (default)  the device says it: $Pendant/Hello = SmartTabUI,
//                   $MPG/Receiver = the wireless pendant's receiver (MpgLink.h);
//                   one that says neither is taken for a SmartTabUI
//   SmartTabUI      previews, and Prepare waits until the pendant shows the job
//   Wireless        the receiver: no screen, so no previews and no waiting
//   None            the port is neither read nor written
// Without a screen the state is "none" for everyone who asks here: there is no
// pendant to show a job, to update or to tell the network address.
#pragma once
#include "Channel.h"

class UartChannel;

UartChannel* pendant_channel();          // uart_channel1 if configured, else nullptr
void         pendant_poll();             // call often from the polling task
void         pendant_report(Channel& out);
void         pendant_debug(Channel& out);  // $Pendant/Debug: raw counters
void         pendant_trace(Channel& out, bool on);  // $Pendant/Trace=on|off
const char*  pendant_state_name();
enum class PendantKind : uint8_t { Unknown, SmartTabUI, Receiver };
void         pendant_is(PendantKind kind);   // what the device on the port said it is
bool         pendant_has_screen();           // it can show previews (not a receiver, not None)
void         pendant_make_settings();        // $Pendant/Type
void         pendant_hello(const char* info);   // $Pendant/Hello=<chip>:<version>
const char*  pendant_info();                    // "<chip>:<version>" while connected, else ""
