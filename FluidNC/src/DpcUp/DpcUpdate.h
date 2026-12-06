// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// DPC-UP/1 update engine on the R3 (handover 02 B1, B3, B4, B5; docs DPC-UP.md):
//
//  Inventory   [DPC:HELLO?] on the UART channels (pendant, IO16) at start, when
//              the pendant connects and on request; the answers are kept per
//              port. A silent device (recovery mode) is asked in binary.
//                $DPC/Inventory            the JSON below
//                $DPC/Inventory=refresh    ask again (answers come within ~1 s)
//              {"r3":{...},"devices":[{"port":"uart1","type":2,"hw":"TC1-A",...}],
//               "webui":"2.3.0","webui_hw":"webui-full","commissioned":false}
//  Staging     POST /dpc/stage (WebUI/DpcUpdateHttp.cpp): an image with its
//              sha256, sig, dev_type, hw and version is checked (sha256 and
//              signature) before it is kept in /dpc/stage/ (or the SD card).
//  Transfer    $DPC/Update/Start=<port>,<staged file>   port: uart1, uart0,
//              uart0.slave (an IO16 slave, through its master)
//              $DPC/Update/Status, $DPC/Update/Abort
//              Progress to all channels: [DPC:UPD port=uart1 state=sending pct=45 ...]
//              states: checking waiting_device erasing sending verifying
//              rebooting done failed rolled_back
//              Motion is locked from start to end (G-code, jogging, homing,
//              runs are refused).
//  WebUI files POST /dpc/webui: a signed .tar (dev_type 0, hw "webui-full" on
//              R3 / ESP32-S3 builds, "webui-lite" on WROOM-32 builds) is
//              unpacked to /webui.new/, checked, then swapped in; the files it
//              replaces go to /webui.old/ ($DPC/WebUI/Rollback puts them back).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

class Channel;

namespace DpcUpdate {
    // execute_line(): a [DPC:...] line from a UART device; true = handled
    bool deviceLine(const char* line, Channel& from);
    // execute_line(): refused while an update runs (motion lock); true = refuse
    bool motionLocked(const char* line);
    bool busy();  // an update runs

    std::string inventoryJson();
    void        refreshInventory();

    // ---- signatures (DPC-UP/1 section 5), DER or raw r||s, key slot 0 or 1
    bool sigOk(uint8_t devType, const std::string& hw, const uint8_t sha[32], const std::string& version, const std::string& sig);
    bool decodeSig(const std::string& text, std::string& sig);  // hex or base64

    // ---- staging (POST /dpc/stage)
    struct Stage;
    Stage*      stageBegin(const std::string& name, size_t sizeHint, std::string& err);  // nullptr: refused (hint: for the room check)
    bool        stageWrite(Stage* s, const uint8_t* p, size_t n, std::string& err);
    // the fields, then the checks; true: kept, `path` = the staged file
    bool        stageEnd(Stage* s, const std::string& sha256hex, const std::string& sig, int devType, const std::string& hw,
                         const std::string& version, std::string& path, std::string& err);
    void        stageAbort(Stage* s);
    void        stageRemove(const std::string& file);  // after a successful update

    // ---- WebUI files (POST /dpc/webui)
    struct WebuiInstall;
    WebuiInstall* webuiBegin(std::string& err);
    bool          webuiWrite(WebuiInstall* w, const uint8_t* p, size_t n, std::string& err);
    // hw: the package's hw as the request names it ("" = not named); the signature is checked for this build's own
    bool          webuiEnd(WebuiInstall* w, const std::string& sha256hex, const std::string& sig, const std::string& version, const std::string& hw,
                           std::string& err);
    void          webuiAbort(WebuiInstall* w);
    std::string   webuiVersion();

    // ---- update choices (DpcPrefs.cpp): GET / POST /dpc/update/prefs
    std::string prefsGet();                                      // the stored JSON object, "{}" when none
    bool        prefsSet(const std::string& json, std::string& err);  // one JSON object, <= 4 KB  // "-" when not installed this way
    bool          webuiRollback(std::string& err);  // the files in /webui.old/ back in place
}
