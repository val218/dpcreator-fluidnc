// Copyright (c) 2022 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "FluidPath.h"
#include "Driver/sdspi.h"
#include "Config.h"
#include "Error.h"
#include "Machine/MachineConfig.h"
#include "FluidError.hpp"
#include "HashFS.h"
#include "string_util.h"
#include "Logging.h"
#include "State.h"  // state_is(): no automatic card check while moving
#include "Driver/ram_guard.h"  // ram_info(), ram_tight(): a mount that failed for lack of RAM
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <atomic>
#include <mutex>
#include "Arduino.h"

Volume SD { "sd" };
Volume LocalFS { "localfs" };

namespace {
    SemaphoreHandle_t sd_lifecycle_lock = xSemaphoreCreateMutex();
    uint32_t          sd_mount_users    = 0;

    // Whether there is a card (dpCREATOR, R3 crash of 15 Dec 2026).
    //
    // Without a card every mount attempt runs sdmmc_card_init() into its
    // timeouts, twice: seconds of busy SPI polling on whichever task asked.
    // That was the async web server task (priority 10, core 0) for the WebUI's
    // file list, which starved the polling task (priority 1, same core): no
    // status reports on any port for 2-10 s, so the pendant and the R3 Monitor
    // dropped the link and reconnected. The old 3 s hold-off only spaced the
    // attempts out; the WebUI asked every few seconds and at every job end.
    //
    // Now one failed mount marks the card absent, and every SD access fails at
    // once, without touching the card or the lock. A task of its own, at the
    // lowest priority, looks again a few times (2, 5, 15 s later, not while
    // the machine moves) - a card that is there but failed once comes back by
    // itself - and then only on $SD/Mount: R3 boards have no card-detect pin,
    // so nothing else can tell that a card went in. A mount that failed while
    // internal RAM was short is not taken as a missing card (below).
    // The first access after boot (Unknown) still mounts inline: the
    // protocol task's first pass reads the hour counters before any motion.
    enum class SdState : uint8_t { Unknown, Present, Absent, Checking };
    std::atomic<SdState> sd_state { SdState::Unknown };

    enum : uint8_t { SD_ASK = 1, SD_REARM = 2, SD_RAMWAIT = 3 };
    bool sd_check_send(uint8_t req);  // the card checker (below)

    // A mount can also fail because internal RAM ran short (the card init
    // needs DMA buffers): after a restart, several WebUIs loading at once
    // took it to 6 KB (R3, 18 Dec 2026). That said nothing about the card,
    // but it was marked absent, the three automatic looks fell in the same
    // dip, and the card stayed "missing" until it was taken out and put back.
    // Now a failure while RAM is short is not a missing card: the checker
    // waits until RAM is back and looks again, for as long as it takes (each
    // wait is a counter read, no SPI traffic).
    constexpr uint32_t SD_MOUNT_RAM_MIN = 16 * 1024;  // internal RAM a mount can count on
    bool ram_short_for_mount(uint32_t free_before, const std::error_code& ec) {
        return free_before < SD_MOUNT_RAM_MIN || ram_tight() || ram_info(false).int_free < SD_MOUNT_RAM_MIN ||
               ec.value() == ESP_ERR_NO_MEM;
    }
    void log_mount_failure(const char* who, const std::error_code& ec, uint32_t free_before, bool ram_short) {
        log_info("SD card: mount failed (" << who << "): " << ec.message() << ", " << free_before / 1024 << " KB internal RAM free"
                                           << (ram_short ? " - RAM was short; looking again when it is back" : ""));
    }

    std::error_code sd_absent_error() {
        return std::make_error_code(std::errc::no_such_device);
    }
    // Waiting forever for this lock is not safe.  It is taken by whichever task
    // wants the card, and a slow or failing card holds it for as long as the
    // mount takes.  A web request blocked behind a mount running on the polling
    // task sat there past the task watchdog timeout and rebooted the board -
    // the watchdog then names async_tcp as the task that failed to check in,
    // while the task actually running is the one holding the lock.  Give up
    // instead, and report the card as unavailable.
    constexpr TickType_t sd_lock_timeout = pdMS_TO_TICKS(2000);

    class SDLock {
    public:
        explicit SDLock(SemaphoreHandle_t lock, TickType_t timeout = sd_lock_timeout) : _lock(lock) {
            _locked = _lock && xSemaphoreTake(_lock, timeout) == pdTRUE;
        }

        SDLock(const SDLock&)            = delete;
        SDLock& operator=(const SDLock&) = delete;
        SDLock(SDLock&&)                 = delete;
        SDLock& operator=(SDLock&&)      = delete;

        ~SDLock() {
            if (_locked) {
                xSemaphoreGive(_lock);
            }
        }

        bool locked() const { return _locked; }

    private:
        SemaphoreHandle_t _lock   = nullptr;
        bool              _locked = false;
    };

    std::error_code sd_lock_error() {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

// SDMountState manages the SD card mount/unmount lifecycle. FluidPath copies
// share a state, while independently created paths may have separate states.
// The protected user count keeps the card mounted until the last state exits.
SDMountState::SDMountState() {
    // Before the lock: $SD/Mount holds it for as long as the card takes to fail
    {
        auto st = sd_state.load();
        if (st == SdState::Absent || st == SdState::Checking) {
            throw stdfs::filesystem_error { "No SD card ($SD/Mount after inserting one)", sd_absent_error() };
        }
    }
    SDLock lock(sd_lifecycle_lock);
    if (!lock.locked()) {
        throw stdfs::filesystem_error { "Failed to lock SD card mount state", sd_lock_error() };
    }

    if (sd_mount_users == 0) {
        auto st = sd_state.load();
        if (st == SdState::Absent || st == SdState::Checking) {
            throw stdfs::filesystem_error { "No SD card ($SD/Mount after inserting one)", sd_absent_error() };
        }
        // Up to 5 open files: a running job, the WebUI / WebDAV / pendant
        // reading or uploading, and a .viz build (input + output).  With the
        // old limit of 2, a pendant preview read during a job left no handle
        // for the .viz builder ("VizErr:cannot open").  A FIL is < 256 bytes
        // here (FF_FS_TINY), so this costs well under 1 KB.
        uint32_t free_before = ram_info(false).int_free;
        auto     ec          = sd_mount(5);
        if (ec) {
            bool ram_short = ram_short_for_mount(free_before, ec);
            sd_state       = SdState::Absent;
            log_mount_failure("first use", ec, free_before, ram_short);
            sd_check_send(ram_short ? SD_RAMWAIT : SD_REARM);
            throw stdfs::filesystem_error { "Failed to mount SD card", ec };
        }
        sd_state = SdState::Present;
    }
    ++sd_mount_users;
}

SDMountState::~SDMountState() {
    SDLock lock(sd_lifecycle_lock);
    if (lock.locked() && sd_mount_users && --sd_mount_users == 0) {
        sd_unmount();
    }
}

int sd_users() {
    return sd_mount_users;
}

bool sd_unavailable() {
    auto st = sd_state.load();
    return st == SdState::Absent || st == SdState::Checking;
}

// The card checker: one task, created when first needed. It looks for the
// card when asked ($SD/Mount) and, after a failed mount, by itself a few
// times (a card that is there but failed once comes back without anyone
// asking); then it stops until asked, as each look at a missing card keeps
// the SPI bus - shared with the W5500 - busy for seconds.
namespace {
    QueueHandle_t                sd_check_q   = nullptr;
    std::mutex                   sd_check_mx;  // creates the queue and the task once
    const uint32_t               sd_retry_ms[] = { 2000, 5000, 15000 };
    constexpr int                SD_RETRIES   = sizeof(sd_retry_ms) / sizeof(sd_retry_ms[0]);

    // One look. Returns true if the card answered; ram_short: it did not,
    // and internal RAM was short at the time (no verdict on the card).
    bool sd_look(bool& ram_short) {
        ram_short = false;
        SDLock lock(sd_lifecycle_lock, portMAX_DELAY);
        if (sd_mount_users) {
            return true;  // mounted and in use
        }
        uint32_t free_before = ram_info(false).int_free;
        auto     ec          = sd_mount(5);
        if (!ec) {
            sd_unmount();  // mounted again by the next user, as always
            return true;
        }
        ram_short = ram_short_for_mount(free_before, ec);
        log_mount_failure("look", ec, free_before, ram_short);
        return false;
    }
    bool ram_back() { return !ram_tight() && ram_info(false).int_free >= SD_MOUNT_RAM_MIN; }

    bool moving() { return state_is(State::Cycle) || state_is(State::Jog) || state_is(State::Homing); }

    void sd_check_task(void*) {
        int  retry   = SD_RETRIES;  // automatic looks left; SD_RETRIES = none pending
        bool ramwait = false;       // a look failed for lack of RAM: look again when it is back
        while (true) {
            TickType_t wait = ramwait ? pdMS_TO_TICKS(1000) : retry < SD_RETRIES ? pdMS_TO_TICKS(sd_retry_ms[retry]) : portMAX_DELAY;
            uint8_t    req  = 0;
            bool       got  = xQueueReceive(sd_check_q, &req, wait) == pdTRUE;
            if (got && req == SD_REARM) {
                retry = 0;
                continue;
            }
            if (got && req == SD_RAMWAIT) {
                ramwait = true;
                continue;
            }
            bool asked = got && req == SD_ASK;
            if (!asked && !ramwait && retry >= SD_RETRIES) {
                continue;
            }
            if (!asked && (moving() || (ramwait && !ram_back()))) {
                continue;  // not while the machine moves, nor before RAM is back: next wait
            }
            sd_state       = SdState::Checking;
            bool ram_short = false;
            bool found     = sd_look(ram_short);
            sd_state       = found ? SdState::Present : SdState::Absent;
            if (found) {
                retry   = SD_RETRIES;
                ramwait = false;
                log_info("SD card: found");
            } else if (ram_short) {
                ramwait = true;  // no verdict: the card was not the problem
            } else if (asked) {
                retry   = SD_RETRIES;
                ramwait = false;
                log_info("SD card: none (or unreadable)");
            } else if (ramwait) {
                ramwait = false;  // RAM was fine and it still failed: the usual looks
                retry   = 0;
            } else if (++retry >= SD_RETRIES) {
                log_info("SD card: none (or unreadable); $SD/Mount to look again");
            }
        }
    }

    bool sd_check_send(uint8_t req) {
        std::lock_guard<std::mutex> lk(sd_check_mx);
        if (!sd_check_q) {
            sd_check_q = xQueueCreate(4, sizeof(uint8_t));
            // Lowest priority, core 0: the card init busy-polls the SPI bus
            // while it times out, and only idle time may go to that
            if (!sd_check_q || xTaskCreatePinnedToCore(sd_check_task, "sd_check", 4096, nullptr, 0, nullptr, 0) != pdPASS) {
                return false;
            }
        }
        return xQueueSend(sd_check_q, &req, 0) == pdTRUE;
    }
}

bool sd_check_async() {
    if (!config->_sdCard || !config->_sdCard->config_ok) {
        return false;
    }
    if (sd_state.load() != SdState::Checking) {
        sd_check_send(SD_ASK);
    }
    return true;
}

const std::string FluidPath::canonPath(std::string_view filename, const Volume& defaultFs) {
    std::string ret;
    //    log_debug("fn " << filename << " fs " << defaultFs.name);
    if (filename.empty()) {
        ret = defaultFs.prefix;
        return ret;
    }

    // A std::filesystem::path with a trailing slash (except for just "/")
    // is considered to be a path with an empty final component, not a
    // final directory component.  That causes problems when trying to
    // determine the file type, so we remove trailing slases.
    while (filename.length() > 1 && filename[filename.length() - 1] == '/') {
        filename.remove_suffix(1);
    }

    // A path that already begins with a volume's prefix has been resolved
    // before; return it unchanged, so that resolving is idempotent.  On ESP32
    // the prefixes ("/littlefs", "/sd") are absolute and the volume-name
    // check below already maps them to themselves, but on native ports they
    // are relative ("native_localfs", "native_sd"), and re-resolving one
    // used to prepend the default volume's prefix a second time.
    for (const Volume* v : { &LocalFS, &SD }) {
        const std::string& prefix = v->prefix;
        if (!prefix.empty() && filename.substr(0, prefix.length()) == prefix &&
            (filename.length() == prefix.length() || filename[prefix.length()] == '/')) {
            ret = filename;
            return ret;
        }
    }

    if (filename[0] == '/') {
        auto        pos = filename.find('/', 1);
        std::string fsname;
        std::string tail;
        if (pos != std::string::npos) {
            fsname = filename.substr(1, pos - 1);
            tail   = filename.substr(pos);
        } else {
            fsname = filename.substr(1);
            tail   = "";
        }
        //            log_debug("FS " << fsname << " tail " << tail << " fn " << filename);
        if (string_util::equal_ignore_case(fsname, LocalFS.name) || string_util::equal_ignore_case(fsname, "spiffs") ||
            string_util::equal_ignore_case(fsname, "littlefs")) {
            ret = LocalFS.prefix;
            ret += tail;
            return ret;
        }
        if (string_util::equal_ignore_case(fsname, SD.name)) {
            ret = SD.prefix;
            ret += tail;
            return ret;
        }
        ret = defaultFs.prefix;
        ret += filename;
        return ret;
    }

    // The pathname did not begin with /
    ret = defaultFs.prefix;
    ret += "/";
    ret += filename;
    return ret;
}

FluidPath::FluidPath(const std::string_view name, const Volume& fs, std::error_code* ecptr) : stdfs::path(canonPath(name, fs)) {
    auto mount = *(++begin());  // Use the path iterator to get the first component
    _isSD = mount == "sd";

    if (_isSD) {
        if (!config->_sdCard->config_ok) {
            std::error_code ec = FluidError::SDNotConfigured;
            if (ecptr) {
                *ecptr = ec;
                return;
            }
            throw stdfs::filesystem_error { "SD card is inaccessible", name, ec };
        }
        try {
            _sd_mount_state = std::make_shared<SDMountState>();
        } catch (const stdfs::filesystem_error& ex) {
            if (ecptr) {
                *ecptr = ex.code();
                return;
            }
            throw stdfs::filesystem_error { "SD card is inaccessible", name, ex.code() };
        }
    }
}
