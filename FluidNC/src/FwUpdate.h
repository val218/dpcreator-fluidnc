// FwUpdate.h - firmware updates from the dpCREATOR WebUI (System update).
//
// The WebUI downloads a build from dpcreator.eu and posts it to the board
// (POST /dpc/update, WebUIServer.cpp). The board:
//   - takes it only when Idle, logged in, and signed with the dpCREATOR key
//     (ECDSA P-256, DPC-UP/1 section 5: device type, hw, file hash and version
//     are signed together; public keys in FwUpdateKey.h);
//   - refuses a version older than the one running (DpcoreVersion.h), unless
//     $DPC/Service/AllowDowngrade was sent over USB since the start;
//   - writes it into the spare program slot (boards with two: the R3 /
//     ESP32-S3 8 MB+; the WROOM-32 build has one slot: USB only);
//   - switches only after the signature and the image check, restarts;
//   - goes back to the previous slot when the new firmware crashes twice
//     before it has run for a minute.
//
//   $Update/List ($UPL)  what can be updated here, for the WebUI:
//     [UPD:host,<product>,<chip>,<id>,<version>,<slot|usb>]
//     [UPD:pendant,smarttabui,esp32,<chip id>,<version>,no]
//     [UPD:io16:<ch>,io16,stm32,,<version>,no[,offline]]
//
// Protocol for all devices: dpcreator-webui docs/UPDATES.md.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

class Channel;

// DPC-UP/1: this product (dev_type 1 = R3) and its hw (image class, signed
// into every image; the manifest item's "hw"). The 16 MB
// layout takes only 16 MB images (platformio.ini wifi_s3_16m).
#define DPC_DEV_TYPE 1
#ifndef DPC_R3_HW
#    define DPC_R3_HW "R3-S3-8M"
#endif
// The WebUI package this board takes (DPC-UP/1 dev_type 0): the full WebUI on
// the ESP32-S3 (R3, Link), the lite one on the original ESP32 (WROOM-32).
// Each build takes only its own: the hw is in the signed message.
#ifdef ARDUINO_ARCH_ESP32
#    include <sdkconfig.h>  // CONFIG_IDF_TARGET_*
#endif
#ifndef DPC_WEBUI_HW
#    if defined(CONFIG_IDF_TARGET_ESP32)
#        define DPC_WEBUI_HW "webui-lite"
#    else
#        define DPC_WEBUI_HW "webui-full"
#    endif
#endif

namespace FwUpdate {
    void boot();  // first thing in setup(): count a trial start, go back after two crashes
    void setup_done();     // end of setup()
    void selftest_poll();  // polling task: 60 s after a new firmware's first start, keep it or go back
    void summary(std::string& other, std::string& last);  // other slot's version; last update ok|pending|rolled_back|none
    void info(Channel& out);  // $DPC/Firmware/Info:
    //   [DPC:FW proto=1 type=1 hw=R3-S3-8M|R3-S3-16M fw=<version> slot=app0 state=valid|on_trial other_slot=app1 other_fw=<version>
    //           last_update=ok|pending|rolled_back|none rolled=<version>|- failed_fw=<version>|-]
    void list(Channel& out);

    // The spare program slot: its size, 0 = none (USB updates only).
    size_t      slot_size();
    bool        have_key();
    const char* how();      // "slot" or "usb"
    const char* running();  // label of the running slot ("app0")
    std::string rolled();   // the version that failed to start and was left, "" if none

    // DPC-UP/1 section 5: false (reason in err) when `version` is not a version, or
    // older than `running` and no downgrade was allowed over USB. A `running`
    // that is no version ("-": nothing installed) is older than anything.
    bool version_ok(const std::string& version, const std::string& running, std::string& err);

    // One update at a time. Each returns false with the reason in words.
    bool begin(size_t size, const std::string& sig_hex, const std::string& version, std::string& err);
    bool write(const uint8_t* data, size_t len, std::string& err);
    bool finish(std::string& err);  // checks size, signature, image; switches slot
    void abort();
    bool busy();

    void make_commands();
}
