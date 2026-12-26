// ToolLib.h - the tool list on the SD card, shared by the WebUI and the pendant.
//
//   /sd/.dpc/tools.txt   one line per tool:  <number>|<spindle name>|<description>
//                        e.g.  3|Huanyang|6 mm 2-flute flat
//
// A tool in the list belongs to the spindle it names: M6 T<n> / M61 Q<n>
// select that spindle, whatever its tool_num. Without this, tool numbers
// choose the spindle by tool_num (T3 would go to the spindle with tool_num 1
// on the R3 example config). Tools not in the list behave as before.
//
// The WebUI edits the file and then sends $Tools/Reload. The list is read at
// boot (once the SD card is there) and on $Tools/List / $Tools/Reload.
//
// Commands:
//   $Tools/List     [MSG:ToolSpindle:<name>:<tool_num>:<changer>]  per spindle
//                   [MSG:Tool:<n>:<spindle>:<changer>:<description>] per tool
//                   [MSG:ToolCurrent:<n>]   [MSG:ToolEnd:<count>]
//                   changer: atc (the spindle has atc:), macro (m6_macro:), none
//                   [MSG:ToolIn:<spindle>:<n>] per spindle: the tool in it (api 17)
//                   [MSG:SpindleLabel:<spindle>:<text>] per spindle: what to show for it
//   $Tool/Measure   Idle: measure the tool that is in on the tool setter (atc_manual)
//                   and set its length; nothing is changed (api 17)
//   $Tool/Empty     Idle: no tool in the selected spindle ($Tool/Empty=<spindle>:
//                   in that one). ToolIn says -1, the next M6 asks (api 17)
//   $Tools/Reload   read the file again; every channel gets [MSG:Tools:changed]
#pragma once

#include <cstdint>
#include <string>

class Channel;

bool        toollib_command(const char* line, Channel& channel);  // false = not ours
void        toollib_poll();                                        // protocol loop: first read after boot
std::string toollib_name(uint32_t tool);                           // its description, empty = not listed
const char* toollib_spindle_for(uint32_t tool);                    // spindle name of a listed tool, nullptr = not listed
