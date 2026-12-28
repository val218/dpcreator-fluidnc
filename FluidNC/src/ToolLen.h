// ToolLen.h - dpCREATOR (api 19): the length of a tool, kept with its number.
//
// For tools that stay in a holder (ISO30, BT30, ...) and are changed by hand,
// on a spindle without a changer (atc:, m6_macro:). A tool with a saved length
// needs no new Z0 at a tool change. A bit clamped in a collet has another
// length every time: for that one nothing is saved, and it works as before.
// Without any saved length nothing here changes anything.
//
// The lengths are differences: how much longer (+) a tool is than the first one
// that was saved. So they need no homing and no tool setter. They count only as
// long as the work Z0 was set with a tool whose length is known; that is
// remembered for each work area. Z0 set with another tool: the next tool with a
// saved length needs a new Z0 too, and Resume and Prepare say so.
//
// While a tool is in, its length is part of the spindle's offset
// (Spindle::offsetAxis), like the offset_mm of a laser: a G49 at the start of
// a job does not take it away, and a power cut or reset brings it back.
// While a job waits for a tool (TOOL CHANGE) the length is already that tool's:
// it is the one that is put in, jogged and zeroed.
//
//   $Tool/Touch          Idle, the tip of the tool stands on the surface where
//                        the work Z0 is: save its length. The first tool saved
//                        gets the length 0 and Z0 is set here.
//   $Tool/Touch=<mm>     the tip stands at this work Z (a touch plate)
//   $Tool/Forget=<n>     forget the length of T<n>; =all: of all tools
//   $Tools/List          also [MSG:ToolLen:<n>:<spindle>:<mm>:<ok|old>]
//                        old: its line in the tool list was changed since
//   [MSG:ToolWaitLen:<n>:<use|zero|none>:<touch>:<mm>]   behind ToolWait and when
//                        it changes. use: Resume takes the saved length; zero: it
//                        is saved, but Z0 has to be set; none: not saved, set Z0.
//                        touch 1: $Tool/Touch is possible now
#pragma once
#include <cstdint>

class Channel;
namespace Spindles {
    class Spindle;
}

namespace ToolLen {
    void init();  // at boot, with ToolMemory::init()
    void poll();  // protocol task, every pass
    // Protocol task, nothing moves: the length of the tool in each spindle.
    // before_restore: the tool memory is about to put the tool back
    void sync(bool before_restore = false);
    // G10 set the Z0 of a work area (0..8) to this machine Z
    void zero_set(int wcs, float z);
    enum class Use : uint8_t { None, Take, Zero };
    Use  use(int tool, int wcs);  // None: not saved. wcs: 0..8, -1: the active one
    void wait_report(bool only_new);  // [MSG:ToolWaitLen:...] while a job waits for a tool
    void list(Channel& channel);
    bool command(const char* line, Channel& channel);  // false = not ours
}
