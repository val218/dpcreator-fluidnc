// Stats.h - job history and machine hour counters, kept on the SD card.
//
//   /sd/.dpc/jobs.log    one line per file job, newest last:
//                        <unix time or 0>|<file>|<seconds>|<done|stopped|alarm N|...>|<last line>
//   /sd/.dpc/jobs_log.jsonl  the same runs for the Uploader / WebUI file managers, one JSON
//                        object per line, newest last (append only: a power cut loses at
//                        most the line being written, never the history):
//                        {"file":"jobs/door.nc","size":184233,"crc32":"9F2A11C4",
//                         "start":"2026-12-18T14:10:00+02:00","end":"...","seconds":2520,
//                         "result":"finished","line":18422,"lines":18422,"percent":100}
//                        size / crc32 / lines: the Prepare scan of that file (0 / "" when
//                        the job was not prepared); start / end: null until a page has set
//                        the time; result: finished | stopped | alarm <n> | <other reason>.
//                        Over 256 KB it is cut to its newest half (at a job end).
//   /sd/.dpc/stats.txt   run=<s> spindle=<s> service=<s> jobs=<n>
//                        run: time in Cycle; spindle: time with the spindle on;
//                        service: spindle time since the last service reset.
//
// The board has no clock: a page tells it the time ($Stats/Time=<unix seconds>,
// the WebUI does this on connect), so the log has dates once a page was open.
//
// Commands:
//   $Stats                 [MSG:Stats:run=<s>:spindle=<s>:service=<s>:jobs=<n>]
//   $Stats/Time=<unix>[,<minutes east of UTC>]   the time now, and the PC's time zone
//   $Files/Protected       [MSG:FileProtected:<path>:<why>] ... [MSG:FileProtectedEnd]
//                          files no tool may delete, move or overwrite now (why: recovery)
//   $Stats/ResetService    spindle service counter to 0 (bearings, brushes ...)
#pragma once
#include <cstdint>
#include <string>

class Channel;

void stats_init();                                                // at boot (loads the counters)
void stats_poll();                                                // polling task: count run / spindle time
void stats_save_if_due();                                         // protocol task: write the counters now and then
void stats_job_start(const std::string& path);                    // a file job started
void stats_job_end(const char* result, uint32_t line);            // it ended (done / stopped / alarm ...)
std::string stats_iso_now();  // "2026-12-18T14:10:00+02:00" with quotes, or null (no time set yet)
bool stats_command(const char* line, Channel& channel);           // $Stats..., $Files/Protected; false = not ours           // $Stats...; false = not ours
