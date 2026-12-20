// ShopData.h - offcut numbers and index, clamp records: the R3's part of the
// dpCREATOR Shared Data Spec (jobs, offcuts, clamps, backup). Reference data
// only: nothing here moves the machine or changes or blocks a move.
//
// Files on the SD card (each replaced as name.tmp, then renamed over the old):
//   /sd/.dpc/offcut_counter   the last OC number issued ("42")
//   /sd/offcuts/offcuts.json  {"version":1,"offcuts":[ one entry per line ]}
//       {"id":"OC-042","file":"OC-042_2026-12-18.dxf","created":"...","material":"Birch ply",
//        "thickness_mm":18.0,"area_mm2":412500,"bbox_mm":[820,610],"location":"Rack B",
//        "status":"on_shelf","parent":null,"used_by_job":null,"changed":"..."}
//       Entries are never deleted, only their status changes. The DXF itself
//       (offcuts/OC-042_2026-12-18.dxf) is written by the WebUI over WebDAV.
//   /sd/.dpc/clamps.json      {"version":1,"updated":"...","exported":"...","exported_g54":[x,y,z],
//                              "clamps":[ one clamp per line ]}
//       {"name":"C1","shape":"rect","points":[[x,y],[x,y]],"top_z":-42.000,"updated":"..."}
//       Machine coordinates (mm). rect: two opposite corners; poly: 3..8 points.
//
// Commands (Idle, no job; offcut: any channel, clamps: any channel):
//   $Offcut/New                 next number, saved before anything else:
//                               [MSG:OffcutNew:OC-043]
//   $Offcut/Add=<id>|<file>|<material>|<thickness mm>|<area mm2>|<bbox w>|<bbox h>|<location>|<parent id>
//                               index entry (status on_shelf); every channel gets
//                               [MSG:OffcutSaved:<id>:<material>:<thickness>] - "write this number on the material"
//   $Offcut/Status=<id>|<on_shelf|used|scrapped>|<job file>
//                               [MSG:OffcutStatus:<id>:<status>]
//   $Clamps/Gate                [MSG:ClampGate:ok|nohoming|unhomed]
//   $Clamps/Begin[=<name>]      start one clamp (a new C<n>, or update that one); needs gate ok
//   $Clamps/Point               add the machine X Y here (up to 8)
//   $Clamps/Top                 top_z = the machine Z here (touch or jog to the clamp top)
//   $Clamps/End                 save it (2 points = rectangle, 3..8 = polygon, top set)
//   $Clamps/Cancel              drop the one being marked
//   $Clamps/Delete=<name>       $Clamps/Clear      remove one / all
//   $Clamps/List                [MSG:Clamp:<name>:<rect|poly>:<x,y;x,y;...>:<top_z>] ... [MSG:ClampsEnd:<n>:<gate>]
//   $Clamps/Exported=<x>,<y>,<z>  the G54 offset the WebUI used for the DXF it wrote (zero-change warning)
// Every change to the clamps sends [MSG:Clamps:changed] to every channel.
#pragma once

class Channel;

bool shopdata_command(const char* line, Channel& channel);  // false = not ours
void shopdata_poll();                                        // protocol loop: alarm -> clamp marks need homing
