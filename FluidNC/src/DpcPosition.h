// dpCREATOR: "position not trusted" per axis (WebUI safety audit, Dec 2026).
//
// On an axis that does not home (or before it homes) the machine position
// counts from power-up, and the work zero is an offset from it. A restart, or
// an alarm that stops motion abruptly, loses that position and the zero with
// it. One flag per axis, the same for every client (WebUI, pendant, macros, a
// sender on USB):
//
//   set      at boot (every axis), and on every alarm where steps can be lost
//            (1, 3, 6-9, 12, 13, 18) - an E-stop / fault input at rest too:
//            it cuts the drives' power (R3.1) - not on a probe fail (4, 5)
//   cleared  per axis by its homing cycle, or by setting its work zero again
//            in the active WCS (G10 L2 / L20, G92); all by $DPC/Position/Trust
//            or the recovery's $Job/Zeroed (the operator says it is right)
//   reported [MSG:DPC:PosLost:XZ] on every change (empty = all fine);
//            $DPC/Position -> [JSON:{"lost":"XZ","since":"alarm 1"}]
//   used     a job ($SD/Run, $LocalFS/Run, $Job/RunFrom=, $Retrace/RunFrom=)
//            is refused while any axis is lost. Macros (/.dpc/...) and files
//            run from inside a job are not jobs and still run.
#pragma once

#include "Types.h"  // AxisMask

#include <string>

class Channel;

namespace DpcPosition {
    void        boot();                       // config loaded: every axis lost ("restart")
    void        lost(const char* since);      // every axis: steps may have been lost
    void        found(AxisMask axes);         // homed, or the zero set again
    void        trust();                      // the operator says the position is right
    AxisMask    lost_axes();
    bool        lost_by_alarm();  // lost, and not just since the restart ($Health: R, not Y)
    std::string lost_letters();
    // A job is about to start: false (and the reason on `out`) while lost.
    bool job_allowed(Channel& out);
    void register_commands();  // $DPC/Position, $DPC/Position/Trust
}
