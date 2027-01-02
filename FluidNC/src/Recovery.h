// Recovery.h - job recovery owned by the controller.
//
// While a file job runs, the line being executed is recorded (on the local
// filesystem, so a power cut does not lose it). If the job ends any other way
// than reaching the end of the file - E-stop, alarm, reset, Stop, power loss -
// it is kept as "interrupted" and offered for recovery. The pendant and the
// WebUI only show it; the controller works out safe restart points and
// continues the job from a chosen line with the machine set up exactly as the
// file had it there (coordinate system, units, feed, spindle, coolant, tool
// position).
//
// Commands (any channel):
//   $Job/Recovery          report the state
//   $Job/Points            work out safe restart points (last retract, last tool change)
//   $Job/Resume=<line>     continue the interrupted job from <line>
//   $Job/Resume=<line>:dry go to that line's start position at safe height only
//   $Job/Discard           forget the interrupted job
//   $Job/Zeroed            no homing on this machine: X/Y/Z zero is set again at the same spot
//   $Job/RunFrom=<line>:<file>  start a file from a line: offered like an interrupted job
// Reports (all channels):
//   [MSG:Recovery:<state>:<stopLine>:<retractLine>:<toolLine>:<reason>:<file>]
//     state: none | interrupted | scanning | resuming
//     retractLine / toolLine: suggested restart lines, 0 = not worked out / none
//   [MSG:RecoveryErr:<text>]
//   [MSG:ToolWait:<n>:<line>:<spindle>:<description>]  a tool to be put in by hand
//     line > 0: the job stopped there, Z is up, the machine is Idle: put it in,
//     set Z0, $Job/Resume=<line> (that says it is in). line 0: in Hold (a job
//     sent line by line): put it in, cycle start.   [MSG:ToolWait:none]
#pragma once
#include <cstdint>
#include <string>

class Channel;

void recov_init();                                              // at boot
void recov_flush();  // polling task, every pass: writes the periodic record handed over during a job
uint32_t recov_jobs_done();  // any task: jobs of the SD card that ran to their end since boot (macro files not counted)
void recov_poll();                                              // protocol task, every pass
void recov_job_start(Channel* file, const std::string& path);   // just before Job::nest of an SD file job
// M6 in a job, on a spindle without a changer: the operator changes the tool.
// true: the job stops here like an interrupted one and is offered to go on with
// the next line. false: not a file job of the SD card, the caller holds instead.
bool recov_tool_wait(int tool);
void recov_tool_hold(int tool);  // tells the screens: in Hold for this tool; -1: over
int  recov_wait_tool();          // the tool an ended job waits for (put in by hand), -1: none
bool recov_tool_pending();       // the running job is ending for recov_tool_wait()
void recov_job_eof(Channel* ch);                                // a job source reached its end (before unnest)
bool recov_command(const char* line);                           // $Job/... (protocol task); false = not ours

// Position trust for a resume (stricter than FluidNC's own homed flags, which
// $X sets back): lost at power-up and when motion stops abruptly (a reset or
// E-stop while moving, a hard limit, a hard stop, a failed homing). Only a real
// homing of the axes that home brings it back - or, on a machine without
// homing, the operator's confirmation that X/Y/Z zero is set again at the same
// spot ($Job/Zeroed). Until then RecoveryReady is "unhomed" (or "rezero").
void recov_position_lost();                                     // any task (alarm handling)
void recov_axes_homed(uint32_t axes);                           // a homing cycle set these axes
// Clamp marking (ShopData.h) uses machine coordinates: it needs homing switches
// and a homing in this power-on session, lost again by anything that may have
// moved the machine without the controller knowing - a reset or E-stop while
// moving, a hard limit, any alarm, motors disabled. $Job/Zeroed does not count.
void        recov_clamp_lost();   // any task: an alarm, motors disabled
const char* recov_clamp_gate();   // "ok", "nohoming" (no homing switches), "unhomed"
// File protection (any task): the file of a kept or running job may not be
// deleted, moved or overwritten - the resume reads it again. path: on the SD
// card, with or without "/sd" ("/jobs/door.nc"); a folder that holds it counts.
bool recov_protects(const std::string& path);
std::string recov_protected_file();  // "/sd/..." or empty (for $Files/Protected)
bool recov_cutting();  // the job's own file is at work (or its last moves), not a macro or tool change in it
bool recov_pending();  // an interrupted job is kept (or a job runs): DPC-UP updates wait (DpcUp/DpcUpdate.cpp)

// Where the record is kept ($SST line [STEP:REC_STORE=...]).
struct RecStoreInfo {
    bool     partition    = false;  // the "recovery" partition; false: recovery.txt on the local file system
    uint32_t freeKb       = 0;      // erased room left
    uint32_t sizeKb       = 0;
    uint32_t erases       = 0;      // sector erases since boot
    uint32_t forcedErases = 0;      // ... a save had to wait for (no erased room)
    uint32_t stretch      = 1;      // save interval factor (room running low)
    uint32_t lastUs       = 0;      // the last save into the partition
    uint32_t maxUs        = 0;      // the longest since the stats reset
};
void recov_store_info(RecStoreInfo& info);
void recov_store_reset_stats();
