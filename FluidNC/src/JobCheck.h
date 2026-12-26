// JobCheck.h - dpCREATOR R3.1: the checks a job must pass before it can start.
//
// Prepare ($Job/Prepare=<file>, VizGenerator.cpp) reads the whole file once
// with scan_begin()/scan_step(): CRC-32, bytes, number of moves, and the
// toolpath's extents (tool centre), kept per work coordinate system so the
// travel check uses the offsets in force when it runs - the operator may set
// the zero after Prepare. Then machine_ok() checks the machine. Run checks
// machine_ok() again just before it starts the job. Nothing can be skipped:
// a failed check is fixed, then the file is prepared again.
//
// The checks (names as reported in [MSG:PrepareFail:<file>:<check>:<text>]):
//   moves     the file was read to the end and has at least one move
//   position  the position is trusted (DpcPosition.h)
//   alarm     no alarm (an E-stop or fault input raises one)
//   tool      a VFD the job uses answers ($VFD/State answering=1): the spindles
//             its M6 T.. select, and the active one if it starts a spindle
//             before any M6. PWM / relay spindles: always fine
//   travel    the whole toolpath stays inside the machine's travel (the
//             spoilboard) with the current work offsets, for each axis that is
//             homed or has soft limits on (otherwise its machine position
//             means nothing: travel_unchecked()); files that set their
//             own offsets (G10, G92, G43.1) or move from an unknown position
//             cannot be checked and fail here
//   sd        the SD card read the file without an error, size unchanged
//   memory    internal RAM is not short
//   preview   (VizGenerator.cpp) the pendant shows the preview, if connected
#pragma once

#include <cstdint>
#include <string>

namespace Spindles {
    class Spindle;
}

namespace JobCheck {
    // The spindle M6 T<tool> / M61 Q<tool> selects (read-only)
    Spindles::Spindle* spindle_for_tool(uint32_t tool);

    // Scan of the file (protocol task only).
    bool scan_begin(const std::string& path, std::string& why);  // false: cannot open (why)
    bool scan_step(int64_t budget_us);                          // true: finished (ok or not)
    void scan_cancel();
    bool scanning();

    struct Scan {
        bool        done    = false;
        bool        ok      = false;  // read to the end, has moves, travel checkable
        std::string check;            // failing check when !ok
        std::string text;
        uint32_t    crc   = 0;
        uint32_t    bytes = 0;
        uint32_t    moves = 0;
        uint32_t    lines = 0;  // lines read (for the job log's percent)
    };
    const Scan& scan();
    const std::string& scanned_path();

    // Machine-state checks plus the travel check against the scanned extents.
    // `for_run` adds the checks that only matter at the start: Idle, and the
    // file's size unchanged since the scan.
    bool machine_ok(std::string& check, std::string& text, bool for_run);

    // Axes the travel check leaves out now ("XYZ"): not homed, soft limits off
    std::string travel_unchecked();

    // Spindles the scanned job uses, for the log: "T1 T3", "active", "none".
    std::string tools_report();

    // CRC-32 (IEEE, as zlib / Python's zlib.crc32), for $Job/Prepare reports.
    uint32_t crc32_update(uint32_t crc, const void* data, size_t len);
}
