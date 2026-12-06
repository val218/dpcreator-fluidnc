// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// HTTP side of the DPC-UP/1 update engine (DpcUp/DpcUpdate.h). Behind the
// dpCREATOR login like every other route.
//   GET  /dpc/inventory[?refresh=1]
//   POST /dpc/stage   multipart: file + sha256, sig (hex or base64), dev_type, hw, version
//                     -> {"ok":true,"file":"<path for $DPC/Update/Start>"} or 400 {"error":..}
//   GET  /dpc/update/prefs   the customer's update choices (DpcPrefs.cpp), "{}" when none
//   POST /dpc/update/prefs   a JSON object as the request body -> {"ok":true} or 400
//   POST /dpc/webui   multipart: file (.tar) + sha256, sig, version, hw (webui-full / webui-lite, optional) -> {"ok":true} or 400
// The fields may also come as query parameters.
#include "DpcUpdateHttp.h"
#include "../DpcUp/DpcUpdate.h"
#include "../Logging.h"

#include <ESPAsyncWebServer.h>

namespace WebUI {
    namespace {
        DpcUpdate::Stage*        _stage = nullptr;
        DpcUpdate::WebuiInstall* _webui = nullptr;
        std::string              _err;
        uint32_t                 _gen = 0;

        std::string param(AsyncWebServerRequest* r, const char* name) {
            if (r->hasParam(name, true)) {
                return r->getParam(name, true)->value().c_str();
            }
            if (r->hasParam(name)) {
                return r->getParam(name)->value().c_str();
            }
            return "";
        }
        std::string js(const std::string& s) {
            std::string o = "\"";
            for (char c : s) {
                if (c == '"' || c == '\\') {
                    o += '\\';
                }
                if ((unsigned char)c >= 0x20) {
                    o += c;
                }
            }
            return o + "\"";
        }
        void fail(AsyncWebServerRequest* r, const std::string& e) { r->send(400, "application/json", ("{\"error\":" + js(e) + "}").c_str()); }

        void inventory(AsyncWebServerRequest* r) {
            if (param(r, "refresh") == "1") {
                DpcUpdate::refreshInventory();
            }
            r->send(200, "application/json", DpcUpdate::inventoryJson().c_str());
        }

        // ---- /dpc/stage
        void stageUpload(AsyncWebServerRequest* r, String filename, size_t index, uint8_t* data, size_t len, bool final) {
            if (!index) {
                if (_stage) {
                    DpcUpdate::stageAbort(_stage);  // an earlier upload that never finished
                }
                _err.clear();
                _stage               = DpcUpdate::stageBegin(filename.c_str(), r->contentLength(), _err);
                const uint32_t thisG = ++_gen;
                r->onDisconnect([thisG]() {
                    if (_stage && _gen == thisG) {
                        DpcUpdate::stageAbort(_stage);
                        _stage = nullptr;
                    }
                });
            }
            if (!_stage) {
                return;  // refused: the rest is dropped
            }
            if (len && !DpcUpdate::stageWrite(_stage, data, len, _err)) {
                DpcUpdate::stageAbort(_stage);
                _stage = nullptr;
            }
        }
        void stageDone(AsyncWebServerRequest* r) {
            if (!_stage) {
                return fail(r, _err.empty() ? "no file in the request" : _err);
            }
            DpcUpdate::Stage* s = _stage;
            _stage              = nullptr;
            std::string path, err;
            if (!DpcUpdate::stageEnd(s, param(r, "sha256"), param(r, "sig"), atoi(param(r, "dev_type").c_str()), param(r, "hw"), param(r, "version"),
                                     path, err)) {
                log_warn("Staging refused: " << err);
                return fail(r, err);
            }
            r->send(200, "application/json", ("{\"ok\":true,\"file\":" + js(path) + "}").c_str());
        }

        // ---- /dpc/webui
        void webuiUpload(AsyncWebServerRequest* r, String filename, size_t index, uint8_t* data, size_t len, bool final) {
            if (!index) {
                if (_webui) {
                    DpcUpdate::webuiAbort(_webui);
                }
                _err.clear();
                _webui               = DpcUpdate::webuiBegin(_err);
                const uint32_t thisG = ++_gen;
                r->onDisconnect([thisG]() {
                    if (_webui && _gen == thisG) {
                        DpcUpdate::webuiAbort(_webui);
                        _webui = nullptr;
                    }
                });
            }
            if (!_webui) {
                return;
            }
            if (len && !DpcUpdate::webuiWrite(_webui, data, len, _err)) {
                DpcUpdate::webuiAbort(_webui);
                _webui = nullptr;
            }
        }
        void webuiDone(AsyncWebServerRequest* r) {
            if (!_webui) {
                return fail(r, _err.empty() ? "no file in the request" : _err);
            }
            DpcUpdate::WebuiInstall* w = _webui;
            _webui                     = nullptr;
            std::string err;
            if (!DpcUpdate::webuiEnd(w, param(r, "sha256"), param(r, "sig"), param(r, "version"), param(r, "hw"), err)) {
                log_warn("WebUI files refused: " << err);
                return fail(r, err);
            }
            r->send(200, "application/json", ("{\"ok\":true,\"version\":" + js(param(r, "version")) + "}").c_str());
        }
    }  // namespace

    namespace {
        std::string _prefsBody;
        void        prefsGet(AsyncWebServerRequest* r) { r->send(200, "application/json", DpcUpdate::prefsGet().c_str()); }
        void        prefsBody(AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!index) {
                _prefsBody.clear();
            }
            if (_prefsBody.size() + len <= 4096 + 1) {
                _prefsBody.append((const char*)data, len);
            }
        }
        void prefsPost(AsyncWebServerRequest* r) {
            std::string body = _prefsBody;
            _prefsBody.clear();
            if (body.empty() && r->hasParam("prefs", true)) {  // also as a form field
                body = r->getParam("prefs", true)->value().c_str();
            }
            std::string err;
            if (!DpcUpdate::prefsSet(body, err)) {
                return fail(r, err);
            }
            r->send(200, "application/json", "{\"ok\":true}");
        }
    }

    // Before /dpc/update: that route also takes /dpc/update/... paths
    void dpc_update_prefs_routes(AsyncWebServer* s) {
        s->on("/dpc/update/prefs", HTTP_GET, prefsGet);
        s->on("/dpc/update/prefs", HTTP_POST, prefsPost, nullptr, prefsBody);
    }

    void dpc_update_routes(AsyncWebServer* s) {
        s->on("/dpc/inventory", HTTP_GET, inventory);
        s->on("/dpc/stage", HTTP_POST, stageDone, stageUpload);
        s->on("/dpc/webui", HTTP_POST, webuiDone, webuiUpload);
    }
}
