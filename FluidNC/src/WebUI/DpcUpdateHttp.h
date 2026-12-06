// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
#pragma once
class AsyncWebServer;
namespace WebUI {
    void dpc_update_routes(AsyncWebServer* s);
    void dpc_update_prefs_routes(AsyncWebServer* s);  // register before /dpc/update  // /dpc/inventory, /dpc/stage, /dpc/webui (DpcUpdateHttp.cpp)
}
