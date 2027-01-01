// FwUpdate.cpp - see FwUpdate.h
#include "TimeStamp.h"
#include "FwUpdate.h"

#include "Channel.h"
#include "Logging.h"
#include "Report.h"  // git_info
#include "DpcoreVersion.h"      // DPC_FW_VERSION
#include "DpcUp/DpcUpSender.h"  // parseVersion, compareVersions
#include "Settings.h"
#include "PendantLink.h"
#include "ExpanderMonitor.h"
#include "Driver/board_id.h"
#include "Job.h"
#include "Machine/MachineConfig.h"
#include "System.h"

#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <vector>

#ifdef ARDUINO_ARCH_ESP32
#    include "FwUpdateKey.h"
#    include <Arduino.h>  // millis
#    include <esp_ota_ops.h>
#    include <esp_flash_partitions.h>
#    include <esp_partition.h>
#    include <esp_rom_crc.h>
#    include <esp_image_format.h>
#    include <esp_system.h>
#    include <esp_timer.h>
#    include <nvs.h>
#    include <mbedtls/sha256.h>
#    include <mbedtls/pk.h>
#endif

#if defined(CONFIG_IDF_TARGET_ESP32S3)
#    define FW_PRODUCT "fluidnc-s3"
#    define FW_CHIP "esp32s3"
#elif defined(CONFIG_IDF_TARGET_ESP32)
#    define FW_PRODUCT "fluidnc-wroom32"
#    define FW_CHIP "esp32"
#else
#    define FW_PRODUCT "fluidnc-host"
#    define FW_CHIP "host"
#endif

// This image's hw (image class) and version in a form found in the file itself:
// tools/dpc_sign.py reads them from the file it signs, so a file can't be signed
// under another number than the one it reports.
extern "C" const char dpc_marker[] __attribute__((used)) = "DPC-HW=" DPC_R3_HW ";DPC-FW=" DPC_FW_VERSION ";";

namespace FwUpdate {
    // Keep only what can't break a [UPD:...] line or a log line.
    static std::string clean(const std::string& s, size_t max = 40) {
        std::string r;
        for (char c : s) {
            if (r.size() >= max) {
                break;
            }
            if (isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_' || c == '+' || c == ' ' || c == '(' || c == ')') {
                r += c;
            }
        }
        return r;
    }

    // ---- versions
    static std::atomic<bool> _downgrade { false };  // $DPC/Service/AllowDowngrade, until the next start

    bool version_ok(const std::string& version, const std::string& running, std::string& err) {
        uint32_t v[4], r[4];
        if (version.size() > 31 || !DpcUp::parseVersion(version.c_str(), v)) {
            return err = "version missing or not valid", false;
        }
        if (DpcUp::parseVersion(running.c_str(), r) && DpcUp::compareVersions(v, r) < 0 && !_downgrade) {
            return err = "older than the installed " + running + ": refused (DOWNGRADE_REFUSED)", false;
        }
        return true;
    }

    // Someone at the machine: the USB port. Not the network, and not a device
    // on a UART (pendant, IO16).
    static bool over_usb(Channel& out) {
        std::string n = out.name();
#if defined(CONFIG_IDF_TARGET_ESP32S3)
        return n == "usbcdc";
#elif defined(ARDUINO_ARCH_ESP32)
        return n == "usbcdc" || n == "uart_channel0";  // WROOM-32: USB is UART 0
#else
        return n == "PosixConsole";  // host build: its terminal
#endif
    }

    static Error cmd_allow_downgrade(const char* value, AuthenticationLevel, Channel& out) {
        if (value && *value) {
            return Error::InvalidStatement;
        }
        if (!over_usb(out)) {
            log_error_to(out, "Only over USB, at the machine");
            return Error::AuthenticationFailed;
        }
        _downgrade = true;
        log_warn("Updates to an older version are allowed until the next restart");
        return Error::Ok;
    }

    void list(Channel& out) {
        std::string ver = clean(git_info, 60);
        log_stream(out, "[UPD:host," FW_PRODUCT "," FW_CHIP "," << board_id() << "," << ver << "," << how());

        // SmartTabUI pendant: "<chip>:<version>" from its hello. It can't take
        // an update through the board yet ("no": the WebUI offers USB).
        std::string p = pendant_info();
        if (!p.empty()) {
            size_t c = p.find(':');
            std::string chip = c == std::string::npos ? p : p.substr(0, c);
            std::string pv   = c == std::string::npos ? "" : p.substr(c + 1);
            log_stream(out, "[UPD:pendant,smarttabui,esp32," << clean(chip, 12) << "," << clean(pv) << ",no");
        }

        // IO16 expanders: "dpCREATOR IO16 v1.1.0" -> 1.1.0. Through the board: next step.
        for (auto* m : ExpanderMonitor::all()) {
            const std::string& id  = m->id();
            size_t             v   = id.rfind(" v");
            std::string        ver = v == std::string::npos ? "" : id.substr(v + 2);
            bool               on  = m->online(millis());
            log_stream(out, "[UPD:io16:" << m->channel() << ",io16,stm32,," << clean(ver) << ",no" << (on ? "" : ",offline"));
        }
    }

    static Error cmd_list(const char* value, AuthenticationLevel, Channel& out) {
        if (value && *value) {
            return Error::InvalidStatement;
        }
        list(out);
        return Error::Ok;
    }

    static Error cmd_info(const char* value, AuthenticationLevel, Channel& out) {
        if (value && *value) {
            return Error::InvalidStatement;
        }
        info(out);
        return Error::Ok;
    }

#if defined(DPC_LINK_BUILD) && defined(ARDUINO_ARCH_ESP32)
    static esp_err_t boot_trusted(const esp_partition_t* p);
    static void      restart_cb(void*) { esp_restart(); }
    // $DPC/Link/USBMode: back to the Link app (USB-GRBL mode) at once
    static Error cmd_usb_mode(const char* value, AuthenticationLevel, Channel& out) {
        if (Job::active() || !(state_is(State::Idle) || state_is(State::Alarm))) {
            log_error_to(out, "USB mode: only when Idle (no job)");
            return Error::IdleError;
        }
        char         label[17] = "link_a";
        size_t       n         = sizeof(label);
        nvs_handle_t h;
        if (nvs_open("link_upd", NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_str(h, "cur_link", label, &n) != ESP_OK) {
                strcpy(label, "link_a");
            }
            nvs_close(h);
        }
        const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label);
        if (boot_trusted(p) != ESP_OK) {
            log_error_to(out, "USB mode: no Link app in " << label);
            return Error::InvalidStatement;
        }
        log_info_to(out, "Starting the Link app (" << label << ", USB mode)");
        static esp_timer_handle_t t = nullptr;
        if (!t) {
            esp_timer_create_args_t a = {};
            a.callback                = restart_cb;
            a.name                    = "usb_mode";
            esp_timer_create(&a, &t);
        }
        if (t) {
            esp_timer_start_once(t, 500 * 1000);  // the answer goes out first
        }
        return Error::Ok;
    }
#endif

    void make_commands() {
        __asm__ volatile("" : : "r"(dpc_marker));  // keeps it in the file (nothing else reads it here)
        new UserCommand("UPL", "Update/List", cmd_list, anyState);
        new UserCommand("DFI", "DPC/Firmware/Info", cmd_info, anyState);
        new UserCommand("DSD", "DPC/Service/AllowDowngrade", cmd_allow_downgrade, anyState);
#if defined(DPC_LINK_BUILD) && defined(ARDUINO_ARCH_ESP32)
        new UserCommand("DLU", "DPC/Link/USBMode", cmd_usb_mode, anyState);
#endif
    }

#ifdef ARDUINO_ARCH_ESP32
    // ---- NVS "dpc_upd": the trial after an update
    //   trial (u8)  crash starts of the new firmware so far (key there = on trial)
    //   prev  (str) label of the slot it came from
    //   ver   (str) the new version (as the WebUI named it)
    //   rolled(str) a version that failed and was left
    static const char* NS = "dpc_upd";

    static std::string nvs_str(nvs_handle_t h, const char* key) {
        char   buf[64] = "";
        size_t n       = sizeof(buf);
        if (nvs_get_str(h, key, buf, &n) != ESP_OK) {
            return "";
        }
        return buf;
    }

    // The slot a network update goes into. On a Link (16 MB: the Link app in
    // link_a / link_b, this firmware in fluidnc_a / fluidnc_b, one otadata)
    // the next OTA slot after fluidnc_b is link_a: a Link build stays in its
    // own pair. The Link app's bookkeeping (NVS "link_upd": cur_fluidnc, the
    // signed version per slot) is kept up to date, so its mode switch starts
    // the right slot.
    static const esp_partition_t* update_partition() {
#ifdef DPC_LINK_BUILD
        const esp_partition_t* run   = esp_ota_get_running_partition();
        const char*            other = run && !strcmp(run->label, "fluidnc_a") ? "fluidnc_b" : "fluidnc_a";
        const esp_partition_t* p     = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, other);
        return p == run ? nullptr : p;
#else
        return esp_ota_get_next_update_partition(NULL);
#endif
    }

#ifdef DPC_LINK_BUILD
    static void link_note(const char* key, const char* value) {
        nvs_handle_t h;
        if (nvs_open("link_upd", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, key, value);  // written only when it changes
            nvs_commit(h);
            nvs_close(h);
        }
    }

    // Back to the Link app (USB mode): its current slot, started as a trusted
    // app (state VALID, no trial) - the same otadata write as the Link's
    // fwu_boot_trusted().
    static esp_err_t boot_trusted(const esp_partition_t* p) {
        esp_app_desc_t d;
        if (!p || p->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN || p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX ||
            esp_ota_get_partition_description(p, &d) != ESP_OK) {
            return ESP_ERR_INVALID_ARG;
        }
        const esp_partition_t* od = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
        if (!od) {
            return ESP_ERR_NOT_FOUND;
        }
        esp_ota_select_entry_t e[2];
        if (esp_partition_read(od, 0, &e[0], sizeof(e[0])) != ESP_OK || esp_partition_read(od, od->erase_size, &e[1], sizeof(e[1])) != ESP_OK) {
            return ESP_FAIL;
        }
        auto ok = [](const esp_ota_select_entry_t& x) {
            return x.ota_seq != UINT32_MAX && x.crc == esp_rom_crc32_le(UINT32_MAX, (const uint8_t*)&x.ota_seq, sizeof(x.ota_seq));
        };
        int active = ok(e[0]) && ok(e[1]) ? (e[0].ota_seq >= e[1].ota_seq ? 0 : 1) : ok(e[0]) ? 0 : ok(e[1]) ? 1 : -1;
        uint32_t n = esp_ota_get_app_partition_count(), id = p->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
        uint32_t seq = id + 1;
        int      next = 0;
        if (active != -1) {
            uint32_t cur = e[active].ota_seq, i = 0;
            while (cur > (id + 1) % n + i * n) {
                i++;
            }
            seq  = (id + 1) % n + i * n;
            next = (~active) & 1;
        }
        esp_ota_select_entry_t w;
        memset(&w, 0xFF, sizeof(w));
        w.ota_seq   = seq;
        w.ota_state = ESP_OTA_IMG_VALID;
        w.crc       = esp_rom_crc32_le(UINT32_MAX, (const uint8_t*)&w.ota_seq, sizeof(w.ota_seq));
        esp_err_t err = esp_partition_erase_range(od, next * od->erase_size, od->erase_size);
        if (err == ESP_OK) {
            err = esp_partition_write(od, next * od->erase_size, &w, sizeof(w));
        }
        return err;
    }
#endif

    static bool     _pending  = false;  // this start is on trial (bootloader)
    static bool     _setupOk  = false;  // setup() ran to the end
    static bool     _testDone = false;
    static bool     _passed   = false;
    static uint32_t _setupAt  = 0;

    static void confirm_cb(void*) {
        if (_pending && !_passed) {
            return;  // the self-test has not passed (yet): it decides
        }
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
            return;
        }
        std::string ver = nvs_str(h, "ver");
        nvs_erase_key(h, "trial");
        nvs_erase_key(h, "prev");
        nvs_erase_key(h, "rolled");
        nvs_commit(h);
        nvs_close(h);
        if (!ver.empty()) {
            log_info("Firmware updated to " << ver);
        }
    }

    // ---- self-test (02-r3-firmware A1): the bootloader's own rollback.
    // A new image starts "pending verify". Arduino would mark it valid at once
    // (initArduino); verifyRollbackLater() says we do it ourselves, the moment
    // the self-test passes: setup done, W5500 up (when configured), web server
    // listening - normally right at the end of setup(), at most 15 s later.
    // Only a reset before that (a crash or hang at start) goes back through
    // the bootloader. Crashes later in the first minute: the NVS counter.
    // WebUIServer.cpp; absent in builds without the WebUI (nothing to check)
    bool dpc_webui_started() __attribute__((weak));

    static uint32_t _failAt   = 0;

    void boot() {
        const esp_partition_t* run = esp_ota_get_running_partition();
        esp_ota_img_states_t   st;
        _pending = run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
#ifdef DPC_LINK_BUILD
        if (run && !strncmp(run->label, "fluidnc_", 8)) {
            link_note("cur_fluidnc", run->label);  // the slot that runs (also after a rollback)
        }
#endif

        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
            return;
        }
        uint8_t trial = 0;
        if (nvs_get_u8(h, "trial", &trial) != ESP_OK) {
            nvs_close(h);
            return;  // not just updated
        }
        if (run && nvs_str(h, "prev") == run->label) {
            // Running the slot the update came from: the bootloader went back
            // (the new firmware was reset before its self-test passed).
            nvs_set_str(h, "rolled", nvs_str(h, "ver").c_str());
            nvs_erase_key(h, "trial");
            nvs_erase_key(h, "prev");
            nvs_commit(h);
            nvs_close(h);
            return;
        }
        // Only crashes count (a panic, a watchdog, a brown-out), not power-off or $Bye.
        esp_reset_reason_t why   = esp_reset_reason();
        bool               crash = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT ||
                     why == ESP_RST_BROWNOUT;
        if (crash) {
            trial++;
        }
        if (trial >= 2) {
            // Back to where it came from. Before anything else runs (config, network).
            const esp_partition_t* prev = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, nvs_str(h, "prev").c_str());
            nvs_set_str(h, "rolled", nvs_str(h, "ver").c_str());
            nvs_erase_key(h, "trial");
            nvs_commit(h);
            nvs_close(h);
            if (prev && esp_ota_set_boot_partition(prev) == ESP_OK) {
                esp_restart();
            }
            return;  // the old slot can't be used: stay (and keep crashing to the default config)
        }
        nvs_set_u8(h, "trial", trial);
        nvs_commit(h);
        nvs_close(h);
        // Ran a minute without two crashes: the update record is done (with
        // the bootloader trial: once the self-test passed as well).
        static esp_timer_handle_t t;
        esp_timer_create_args_t   a = {};
        a.callback                  = confirm_cb;
        a.name                      = "fw_confirm";
        if (esp_timer_create(&a, &t) == ESP_OK) {
            esp_timer_start_once(t, 60ULL * 1000 * 1000);
        }
    }

    std::string rolled() {
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
            return "";
        }
        std::string r = nvs_str(h, "rolled");
        nvs_close(h);
        return r;
    }

    void setup_done() {
        _setupOk = true;
        _setupAt = stamp_ms(millis());
    }

    // Polling task, on a start on trial: the self-test, as soon as setup is
    // done. Passed: this firmware is kept at once. Not passed 15 s after setup
    // (45 s after the start if setup never ends): back to the previous one
    // (when no job runs).
    void selftest_poll() {
        if (!_pending || _testDone) {
            return;
        }
        std::string why;
        if (!_setupOk) {
            why = "the start did not finish";
        }
#if MAX_N_ETH
        else if (config && config->_ethernet && !config->_ethernet->config_ok) {
            why = "the Ethernet chip (W5500) did not start";
        }
#endif
        else if (dpc_webui_started && !dpc_webui_started()) {
            why = "the web server is not running";
        }
        if (why.empty()) {
            _testDone = true;
            _passed   = true;
            esp_ota_mark_app_valid_cancel_rollback();
            log_info("Firmware self-test passed: " << clean(git_info, 60) << " kept");
            if (millis() >= 60000) {
                confirm_cb(nullptr);  // the minute's timer already ran
            }
            return;
        }
        uint32_t now = millis();
        if (_setupOk ? now - _setupAt < 15000 : now < 45000) {
            return;  // still coming up
        }
        if (Job::active() || !(state_is(State::Idle) || state_is(State::Alarm) || state_is(State::Critical) || state_is(State::ConfigAlarm))) {
            return;  // not in the middle of something
        }
        if (!_failAt) {
            _failAt = millis();
            log_error("Firmware self-test failed (" << why << "): going back to the previous firmware");
            return;  // the message goes out first
        }
        if (millis() - _failAt > 2000) {
            _testDone = true;
            nvs_handle_t h;
            if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_str(h, "rolled", nvs_str(h, "ver").c_str());
                nvs_erase_key(h, "trial");
                nvs_commit(h);
                nvs_close(h);
            }
            esp_ota_mark_app_invalid_rollback_and_reboot();  // returns only if there is nothing to go back to
            if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
                nvs_erase_key(h, "rolled");  // it stays on this one after all
                nvs_commit(h);
                nvs_close(h);
            }
            log_error("Firmware self-test failed, and there is no previous firmware to go back to");
        }
    }

    static std::string slot_version(const esp_partition_t* p) {
        esp_app_desc_t d;
        if (!p || esp_ota_get_partition_description(p, &d) != ESP_OK) {
            return "-";
        }
        std::string v = clean(d.version, 40);
        return v.empty() ? "-" : v;
    }

    void info(Channel& out) {
        const esp_partition_t* run   = esp_ota_get_running_partition();
        const esp_partition_t* other = update_partition();
        const esp_partition_t* bad   = esp_ota_get_last_invalid_partition();
        esp_ota_img_states_t   st    = ESP_OTA_IMG_UNDEFINED;
        if (run) {
            esp_ota_get_state_partition(run, &st);
        }
        std::string r    = rolled();
        const char* last = !r.empty() || bad ? "rolled_back" : st == ESP_OTA_IMG_VALID ? "ok" : st == ESP_OTA_IMG_PENDING_VERIFY ? "pending" : "none";
        std::string ver  = clean(git_info, 60);
        for (char& c : ver) {
            if (c == ' ') {
                c = '_';
            }
        }
        log_stream(out,
                   "[DPC:FW proto=1 type=" << DPC_DEV_TYPE << " hw=" DPC_R3_HW " fw=" DPC_FW_VERSION " build=" << ver << " slot=" << (run ? run->label : "-") << " state="
                                 << (st == ESP_OTA_IMG_PENDING_VERIFY ? "on_trial" : "valid") << " other_slot=" << (other ? other->label : "-")
                                 << " other_fw=" << slot_version(other) << " last_update=" << last << " rolled=" << (r.empty() ? "-" : r)
                                 << " failed_fw=" << (bad ? slot_version(bad) : "-"));
    }

    void summary(std::string& other, std::string& last) {
        const esp_partition_t* run = esp_ota_get_running_partition();
        const esp_partition_t* bad = esp_ota_get_last_invalid_partition();
        esp_ota_img_states_t   st  = ESP_OTA_IMG_UNDEFINED;
        if (run) {
            esp_ota_get_state_partition(run, &st);
        }
        other = slot_version(update_partition());
        last  = !rolled().empty() || bad ? "rolled_back" : st == ESP_OTA_IMG_VALID ? "ok" : st == ESP_OTA_IMG_PENDING_VERIFY ? "pending" : "none";
    }

    size_t slot_size() {
        const esp_partition_t* p = update_partition();
        return p ? p->size : 0;
    }
    bool        have_key() { return DPC_FW_PUBKEY[0] != 0; }
    const char* how() { return slot_size() && have_key() ? "slot" : "usb"; }
    const char* running() {
        const esp_partition_t* p = esp_ota_get_running_partition();
        return p ? p->label : "";
    }

    // ---- one update
    static std::recursive_mutex     mtx;
    static bool                     active = false;
    static esp_ota_handle_t         ota    = 0;
    static const esp_partition_t*   part   = nullptr;
    static mbedtls_sha256_context   sha;
    static size_t                   want = 0, got = 0;
    static std::vector<uint8_t>     sig;
    static std::string              newver;

    bool busy() { return active; }

    static bool unhex(const std::string& s, std::vector<uint8_t>& out) {
        out.clear();
        if (s.size() % 2 || s.size() > 2 * 80) {
            return false;
        }
        for (size_t i = 0; i < s.size(); i += 2) {
            auto d = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
            int  a = d(s[i]), b = d(s[i + 1]);
            if (a < 0 || b < 0) {
                return false;
            }
            out.push_back(uint8_t(a * 16 + b));
        }
        return !out.empty();
    }

    void abort() {
        std::lock_guard<std::recursive_mutex> l(mtx);
        if (!active) {
            return;
        }
        esp_ota_abort(ota);
        mbedtls_sha256_free(&sha);
        active = false;
        log_info("Firmware update stopped");
    }

    bool begin(size_t size, const std::string& sig_hex, const std::string& version, std::string& err) {
        std::lock_guard<std::recursive_mutex> l(mtx);
        if (active) {
            return err = "already updating", false;
        }
        part = update_partition();
        if (!part) {
            return err = "USB only on this board", false;
        }
        if (!have_key()) {
            return err = "no update key in this build", false;
        }
        if (!version_ok(version, DPC_FW_VERSION, err)) {
            return false;  // the signature covers the version (finish())
        }
        if (!unhex(sig_hex, sig)) {
            return err = "not signed by dpCREATOR", false;
        }
        if (!size || size > part->size) {
            return err = "too big for the program slot", false;
        }
        if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
            return err = "can't open the program slot", false;
        }
        mbedtls_sha256_init(&sha);
        mbedtls_sha256_starts(&sha, 0);
        want = size, got = 0, newver = version, active = true;
        log_info("Firmware update " << newver << " (" << size << " bytes) into " << part->label);
        return true;
    }

    bool write(const uint8_t* data, size_t len, std::string& err) {
        std::lock_guard<std::recursive_mutex> l(mtx);
        if (!active) {
            return err = "no update started", false;
        }
        if (got == 0 && len >= sizeof(esp_image_header_t)) {
            auto* hd = reinterpret_cast<const esp_image_header_t*>(data);
            if (hd->magic != ESP_IMAGE_HEADER_MAGIC) {
                abort();
                return err = "not a firmware file", false;
            }
            if (hd->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
                abort();
                return err = "this file is for another chip", false;
            }
        }
        if (got + len > want) {
            abort();
            return err = "the file is bigger than it said", false;
        }
        if (esp_ota_write(ota, data, len) != ESP_OK) {
            abort();
            return err = "writing the program slot failed", false;
        }
        mbedtls_sha256_update(&sha, data, len);
        uint32_t before = (100 * got) / want;
        got += len;
        uint32_t now = (100 * got) / want;
        if (now / 10 != before / 10) {
            log_info("Firmware update " << now << "%");
        }
        return true;
    }

    static bool verify_with(const char* pem, const uint8_t digest[32]) {
        if (!pem[0]) {
            return false;  // empty key slot
        }
        mbedtls_pk_context pk;
        mbedtls_pk_init(&pk);
        bool ok = mbedtls_pk_parse_public_key(&pk, (const unsigned char*)pem, strlen(pem) + 1) == 0 &&
                  mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, sig.data(), sig.size()) == 0;
        mbedtls_pk_free(&pk);
        return ok;
    }

    // DPC-UP/1 (section 5): the signature covers
    //   "DPC1" || dev_type (1 = R3) || hw "\0" || sha256(file) || version "\0"
    // so a file can't be put on another product or layout, or under another
    // version. The form before DPC-UP (over sha256(file) alone) said neither, so
    // an older release could be put back: refused. Key slot 0 or 1.
    static bool signed_ok(const uint8_t hash[32]) {
        std::string msg("DPC1");
        msg += char(DPC_DEV_TYPE);
        msg += DPC_R3_HW;
        msg += '\0';
        msg.append((const char*)hash, 32);
        msg += newver;
        msg += '\0';
        uint8_t mdig[32];
        mbedtls_sha256((const unsigned char*)msg.data(), msg.size(), mdig, 0);
        for (const char* pem : { DPC_FW_PUBKEY, DPC_FW_PUBKEY_NEXT }) {
            if (verify_with(pem, mdig)) {
                return true;
            }
        }
        return false;
    }

    bool finish(std::string& err) {
        std::lock_guard<std::recursive_mutex> l(mtx);
        if (!active) {
            return err = "no update started", false;
        }
        if (got != want) {
            abort();
            return err = "the file arrived incomplete", false;
        }
        uint8_t hash[32];
        mbedtls_sha256_finish(&sha, hash);
        if (!signed_ok(hash)) {
            abort();
            return err = "not signed by dpCREATOR", false;
        }
        active = false;
        mbedtls_sha256_free(&sha);
        if (esp_ota_end(ota) != ESP_OK) {  // checks the image
            return err = "not a valid firmware image", false;
        }
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u8(h, "trial", 0);
            nvs_set_str(h, "prev", running());
            nvs_set_str(h, "ver", newver.c_str());
            nvs_erase_key(h, "rolled");
            nvs_commit(h);
            nvs_close(h);
        }
        if (esp_ota_set_boot_partition(part) != ESP_OK) {
            return err = "can't switch to the new firmware", false;
        }
#ifdef DPC_LINK_BUILD
        link_note((std::string("v_") + part->label).substr(0, 15).c_str(), newver.c_str());  // the Link's record of each slot
#endif
        log_info("Firmware update checked and written: restarting into " << newver);
        return true;
    }
#else
    // Host build: no program slots.
    void        boot() {}
    void        setup_done() {}
    void        summary(std::string& other, std::string& last) { other = "-", last = "none"; }
    void        selftest_poll() {}
    void        info(Channel& out) { log_stream(out, "[DPC:FW proto=1 type=" << DPC_DEV_TYPE << " hw=" DPC_R3_HW " fw=" DPC_FW_VERSION " build=host slot=- state=valid other_slot=- other_fw=- last_update=none rolled=- failed_fw=-"); }
    std::string rolled() { return ""; }
    size_t      slot_size() { return 0; }
    bool        have_key() { return false; }
    const char* how() { return "usb"; }
    const char* running() { return ""; }
    bool        busy() { return false; }
    void        abort() {}
    bool        begin(size_t, const std::string&, const std::string& version, std::string& err) {
        return version_ok(version, DPC_FW_VERSION, err) && (err = "USB only on this board", false);
    }
    bool        write(const uint8_t*, size_t, std::string& err) { return err = "no update started", false; }
    bool        finish(std::string& err) { return err = "no update started", false; }
#endif
}

#ifdef ARDUINO_ARCH_ESP32
// Arduino-ESP32 (initArduino): a new image "pending verify" is ours to mark
// valid, after FwUpdate's self-test (selftest_poll).
extern "C" bool verifyRollbackLater() {
    return true;
}
#endif
