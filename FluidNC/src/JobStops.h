// dpCREATOR R3.1 - Copyright (c) 2026 dpCREATOR (Val).
//
// How a job stops and waits (api 20, T-r3-044, T-r3-045):
//
// - M0 stops the spindle and the coolant; Start brings them back. $M0/Spindle=ON|OFF
// - M1 stops like M0 while the switch is on: $Job/M1=1|0 (RAM only, off at the
//   start: no flash write while a job runs)
// - The Z lift. At a Stop (0x8B, $Job/Stop, a rule's stop) and at a fault that
//   holds the job, Z goes straight up once the axes stand still, before the
//   spindle goes off, so the tool does not burn or jam in the cut.
//
//   Never at the E-stop, an alarm, a limit switch or Ctrl-X: those stop all
//   motion. Never for a laser or torch, in a macro or tool change, while
//   rewound, or without a Z axis.
//
//   After a Stop the job is over; its record holds the line, not the position,
//   so $Job/Resume is not touched. After a fault the job is still held: Start
//   lowers the tool again first, then cuts on.
#pragma once
#include <cstdint>

class Channel;

namespace JobStops {
    void make_settings();
    bool command(const char* line, Channel& out);  // $Job/M1

    bool m0_spindle();  // M0 stops spindle and coolant
    bool m1();          // M1 stops
}

namespace Lift {
    enum class Why : uint8_t { Stop, Fault, Drive };

    // Any task. The lift runs in the hold, once the axes stand still.
    void request(Why why);
    bool busy();        // asked for, or moving: whoever resets or raises an alarm waits
    bool up();          // lifted in a hold: Start must lower first
    void ask_down();    // Start. While it still goes up: down again after that
    bool moving();      // on its way up now
    void stay();        // Hold while it goes down: no start behind it
    void suspend_poll();  // protocol task, in the hold
    void forget();      // a reset, an alarm, or the job goes on
    bool now();         // protocol task, Idle, in a job line: lift before an alarm
}
