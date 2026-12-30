// Copyright (c) 2026 dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// The network classes the web code needs, with or without Wi-Fi.
//
// DPC_WIRED_ONLY (the R3 / R3.1 builds): the controller has no radio in use.
// Nothing of the Wi-Fi library, the Wi-Fi driver or the radio's calibration
// is in the firmware, so no setting, reset or fault can start it. The client
// and server classes are the same ones under their real names (Arduino core
// 3.x: WiFiClient is only another name for NetworkClient).
// tools/no_radio_check.py checks every built file for this.

#pragma once

#ifdef DPC_WIRED_ONLY
#    include <Network.h>
#    include <NetworkClient.h>
#    include <NetworkServer.h>
typedef NetworkClient WiFiClient;  // as in esp32/esp32s3/wired/WiFi.h
typedef NetworkServer WiFiServer;
static inline const char* net_hostname() { return Network.getHostname(); }
#else
#    include <WiFi.h>
#    define net_hostname() WiFi.getHostname()  // a macro: the PC build's WiFi class has no such function
#endif
