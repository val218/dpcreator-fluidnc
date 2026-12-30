// DpcoreVersion.h - the dpCORE release name the operator sees (boot log,
// $Build/Info's boot line). The protocol version lines stay FluidNC's.
#pragma once
#ifndef DPCORE_VERSION
#    define DPCORE_VERSION "R3.1-rc1"
#endif

// The version updates are compared by (DPC-UP/1 section 9): <FluidNC>-dpc.<n>,
// n only goes up. It is signed with the file (tools/dpc_sign.py reads it from the file),
// reported as "fw" (inventory, $DPC/Firmware/Info, discovery), and an older one
// is refused by /dpc/update. Raise n for every release, in the first commit
// after the last one: a test build must not carry the number of a release.
#ifndef DPC_FW_VERSION
#    define DPC_FW_VERSION "4.1.1-dpc.1"
#endif
