// ToolMemory.h - dpCREATOR: the R3 always remembers its tool.
//
// The tool in the spindle (M6, M61), the one picked for the next change (T),
// the tool length offset and the tool setter's reference are kept in internal
// flash (NVS), whatever happens: a power cut, a restart, a reset or E-stop.
// Every spindle has its own: T0 in the router, T1 the laser.
// Also the active work area (G54..G59.3) and a G92 offset. The work zeros
// themselves have always been saved (G10, Settings.cpp).
// FluidNC clears them at each of those (gc_init()): the machine came back on
// T0, with the first spindle and no tool length, while the tool was still in
// the spindle.
//
// Saved when they change, at the first moment nothing moves (a flash write
// must not disturb the steps). During a job the recovery record has them too
// (JobSetup.h), so a power cut before that moment loses nothing.
//
// Put back once the machine is Idle after a restart or a reset: M61 Q<n>
// selects the tool's spindle, its length is set, G54.. selects the work area.
// Nothing moves. If the tool was changed by hand while the power was off,
// tell the R3 (M61 Q<n>).
//
// The change position, tool setter position and safe Z of atc_manual are in
// config.yaml and the tool list is copied to internal flash by ToolLib.
#pragma once

namespace Spindles {
    class Spindle;
}

namespace ToolMemory {
    void init();  // at boot, before the first poll
    void poll();  // protocol task, every pass
    // A job was cut off: the tool its record had last (newer than ours)
    void from_job(int tool, const float* tlo);
    // The work area selected outside jobs: 0..8. A job may use others, but it
    // does not change which one the operator has.
    int  work_area();
    // The tool in each spindle, also in those not selected now. -1: never told;
    // EMPTY: the operator said that there is none.
    const int EMPTY = -2;
    int  tool_in(Spindles::Spindle* s);
    void put_in(Spindles::Spindle* s, int tool);  // protocol task: the operator put it in
    void take_out(Spindles::Spindle* s);  // any task: it is empty now (done by poll(), Idle)
    // A job goes on after a stop: the work area the operator had before it
    void set_work_area(int wcs);
    int  to_restore(Spindles::Spindle* s);  // the tool that will be in it once restored
    bool restored();  // the tool is back since the last restart / reset
}
