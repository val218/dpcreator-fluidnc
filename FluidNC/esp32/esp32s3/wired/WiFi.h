// Copyright (c) 2026 dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Stands in for the Arduino core's WiFi.h in builds without Wi-Fi (the include
// path from ld/esp32s3/no_wifi_lib.py, which also leaves the real library out).
//
// ESPAsyncWebServer includes WiFi.h for two filters nobody uses here
// (ON_STA_FILTER, ON_AP_FILTER). With the real one, that alone linked the
// whole Wi-Fi library and radio driver. Anything else that asks for Wi-Fi does
// not compile, which is the point.

#pragma once

#include <Network.h>
#include <NetworkClient.h>
#include <NetworkServer.h>

typedef NetworkClient WiFiClient;
typedef NetworkServer WiFiServer;

struct DpcNoWiFi {
    IPAddress localIP() const { return IPAddress(); }  // no Wi-Fi address: "not from Wi-Fi"
};
static constexpr DpcNoWiFi WiFi {};
