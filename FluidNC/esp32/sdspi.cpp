// Copyright (c) 2022 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include <esp_log.h>
#undef CONFIG_LOG_MAXIMUM_LEVEL
#define CONFIG_LOG_MAXIMUM_LEVEL CORE_DEBUG_LEVEL

#include <vfs_api.h>
#include <esp_vfs_fat.h>
#include <diskio_impl.h>
#include <diskio_sdmmc.h>
#include <ff.h>
#include <soc/sdmmc_struct.h>
#include <sdmmc_cmd.h>
#include <driver/sdspi_host.h>
#include <driver/spi_master.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_error.hpp>

#include "Driver/sdspi.h"
#include <atomic>
#include "Driver/watchdog.h"  // feed_watchdog()
#include "Config.h"

#include <algorithm>  // std::min

#define CHECK_EXECUTE_RESULT(err, str)                                                                                                     \
    do {                                                                                                                                   \
        if ((err) != ESP_OK) {                                                                                                             \
            log_error(str << " code " << to_hex(err));                                                                                     \
            goto cleanup;                                                                                                                  \
        }                                                                                                                                  \
    } while (0)

static esp_err_t mount_to_vfs_fat(uint32_t max_files, sdmmc_card_t* card, uint8_t pdrv, const char* base_path) {
    FATFS*    fs = NULL;
    esp_err_t err;
    ff_diskio_register_sdmmc(pdrv, card);

    //    ESP_LOGD(TAG, "using pdrv=%i", pdrv);
    // Drive names are "0:", "1:", etc.
    const char drv[3] = { (char)('0' + pdrv), ':', 0 };

    FRESULT res;

    // connect FATFS to VFS
    err = esp_vfs_fat_register(base_path, drv, max_files, &fs);
    if (err == ESP_ERR_INVALID_STATE) {
        // it's okay, already registered with VFS
    } else if (err != ESP_OK) {
        //        ESP_LOGD(TAG, "esp_vfs_fat_register failed 0x(%x)", err);
        goto fail;
    }

    // Try to mount partition
    res = f_mount(fs, drv, 1);
    if (res != FR_OK) {
        err = ESP_FAIL;
        //        ESP_LOGW(TAG, "failed to mount card (%d)", res);
        goto fail;
    }
    return ESP_OK;

fail:
    if (fs) {
        f_mount(NULL, drv, 0);
    }
    esp_vfs_fat_unregister_path(base_path);
    ff_diskio_unregister(pdrv);
    return err;
}

// NOTE: SDSPI_HOST_DEFAULT is incomplete and will give a warning
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
sdmmc_host_t  host_config = SDSPI_HOST_DEFAULT();
#pragma GCC diagnostic pop

sdmmc_card_t* card        = NULL;
const char*   base_path   = "/sd";

// The SPI bus and the card's chip select, kept for sd_probe_card().
static spi_host_device_t _spi_host = SPI2_HOST;
static gpio_num_t        _cs       = GPIO_NUM_NC;

// ---------------------------------------------------------------------------
// Probe the card before the IDF driver may start on it.
//
// sdmmc_card_init() spends seconds on a card that does not start: it retries
// ACMD41 for about 3 s, and the mount tried it twice - on whichever task
// asked (the protocol task at the first SD use after boot, the web server for
// a file list). A card hung by a power dip (bench, 20 Dec 2026: the R3 kept
// powered over USB with the 24 V off - CMD0 answered, ACMD41 never ready, OCR
// power-up bit 0) froze the R3 that way: "Stall: protocol task at
// 'stats_save_if_due (SD)'", and every pendant command waited behind it.
//
// sd_probe_card() does the start of the identification by hand at 400 kHz,
// on its own device on the shared bus, taking the bus only for each command
// (the W5500 keeps running between them):
//   - CMD0 for up to ~0.5 s (10 tries, 50 ms apart); after the first miss,
//     free a card left mid-transfer (wait out a busy write, Stop Tran token,
//     CMD12). Still no answer: no card - in half a second instead of two
//     driver timeouts.
//   - CMD8, then ACMD41 for up to 3 s, as patient as upstream's driver. The
//     first version gave it 1 s (the SD specification's figure) and called
//     slower but healthy cards hung at power-up; every retry started them
//     from CMD0 again with 1 s, so they could stay "No SD card" for good
//     (bench 21 Dec 2026: "ACMD41 0x1 after 1 s"). Not ready after 3 s: the
//     card is hung, and only switching its power off frees it - said once in
//     the log, and the mount fails instead of trying again for seconds.
//   - Ready: the driver identifies it as usual (it starts again with CMD0).
// ---------------------------------------------------------------------------
namespace {
struct RawSpi {
    spi_device_handle_t dev  = nullptr;
    uint8_t*            tx   = nullptr;
    uint8_t*            rx   = nullptr;
    bool                held = false;
    static constexpr int N   = 64;

    bool open() {
        spi_device_interface_config_t c = {};
        c.clock_speed_hz                = 400 * 1000;
        c.mode                          = 0;
        c.spics_io_num                  = -1;  // the chip select is driven here
        c.queue_size                    = 1;
        if (spi_bus_add_device(_spi_host, &c, &dev) != ESP_OK) {
            dev = nullptr;
            return false;
        }
        tx = static_cast<uint8_t*>(heap_caps_malloc(N, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        rx = static_cast<uint8_t*>(heap_caps_malloc(N, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (!tx || !rx) {
            close();
            return false;
        }
        return true;
    }
    void close() {
        end();
        if (dev) spi_bus_remove_device(dev);
        heap_caps_free(tx);
        heap_caps_free(rx);
        dev = nullptr, tx = rx = nullptr;
    }
    // Take the bus and select the card / deselect it and give the bus back.
    bool begin() {
        if (!held) {
            if (spi_device_acquire_bus(dev, portMAX_DELAY) != ESP_OK) return false;
            held = true;
        }
        gpio_set_level(_cs, 0);
        xfer(nullptr, 1);
        return true;
    }
    void end() {
        if (!held) return;
        gpio_set_level(_cs, 1);
        xfer(nullptr, 2);  // the card lets go of MISO only on a clock after CS goes high
        spi_device_release_bus(dev);
        held = false;
    }
    // Send n bytes (n <= N) from out, or 0xFF when out is null; read into rx.
    bool xfer(const uint8_t* out, int n) {
        for (int i = 0; i < n; i++) tx[i] = out ? out[i] : 0xFF;
        spi_transaction_t t = {};
        t.length            = 8 * n;
        t.tx_buffer         = tx;
        t.rx_buffer         = rx;
        return spi_device_polling_transmit(dev, &t) == ESP_OK;
    }
    // Clock 0xFF until the card stops holding MISO low (busy), or the time is up.
    bool wait_not_busy(int64_t us) {
        int64_t end_us = esp_timer_get_time() + us;
        while (esp_timer_get_time() < end_us) {
            if (!xfer(nullptr, 8)) return false;
            if (rx[7] == 0xFF) return true;
        }
        return false;
    }
    // A command and its first answer byte (R1: bit 7 clear), 0xFF if none;
    // `more` bytes after R1 (R3 / R7) go to extra.
    uint8_t cmd(uint8_t index, uint8_t crc, uint32_t arg = 0, int more = 0, uint8_t* extra = nullptr) {
        uint8_t c[6] = { uint8_t(0x40 | index), uint8_t(arg >> 24), uint8_t(arg >> 16), uint8_t(arg >> 8), uint8_t(arg), crc };
        if (!xfer(c, 6)) return 0xFF;
        for (int i = 0; i < 9; i++) {  // a stuff byte after CMD12, then up to 8 bytes
            if (!xfer(nullptr, 1)) return 0xFF;
            if (!(rx[0] & 0x80)) {
                uint8_t r1 = rx[0];
                if (more > 0 && extra && xfer(nullptr, more)) {
                    for (int k = 0; k < more; k++) extra[k] = rx[k];
                }
                return r1;
            }
        }
        return 0xFF;
    }
    uint8_t go_idle() {  // CMD0 up to 3 times
        uint8_t r = 0xFF;
        for (int i = 0; i < 3 && r != 0x01; i++) {
            if (!begin()) return 0xFF;
            r = cmd(0, 0x95);
            end();
        }
        return r;
    }
};
}  // namespace

enum class SdProbe { Ready, NoCard, Hung, NoBus };

static std::atomic<bool> _cardHung { false };
bool                     sd_card_hung() { return _cardHung.load(); }

static SdProbe sd_probe_card() {
    if (_cs == GPIO_NUM_NC) return SdProbe::NoBus;
    RawSpi s;
    if (!s.open()) return SdProbe::NoBus;
    // CMD0 for up to ~0.5 s: a card just powered up can take a moment before it
    // answers (upstream's driver is patient there too). Between the first and
    // the second try: free a card left mid-transfer by a restart (it stayed
    // powered) - wait out a busy write, Stop Tran token, CMD12.
    uint8_t r0 = 0xFF;
    for (int attempt = 0; attempt < 10 && r0 != 0x01; attempt++) {
        if (attempt == 1 && s.begin()) {
            s.wait_not_busy(250 * 1000);  // a write finishing
            uint8_t stop = 0xFD;          // end a multi-block write
            s.xfer(&stop, 1);
            s.xfer(nullptr, 1);
            s.wait_not_busy(250 * 1000);
            s.cmd(12, 0x61);              // end a multi-block read
            s.wait_not_busy(250 * 1000);
            s.end();
        }
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        for (int i = 0; i < 2; i++) s.xfer(nullptr, 10);  // 160 clocks, CS high: into SPI mode
        r0 = s.go_idle();
    }
    if (r0 != 0x01) {
        s.close();
        return SdProbe::NoCard;
    }
    uint8_t r7[4] = { 0 };
    uint8_t r8    = 0xFF;
    if (s.begin()) {
        r8 = s.cmd(8, 0x87, 0x1AA, 4, r7);
        s.end();
    }
    // SD v2 (CMD8 accepted): ask for high capacity; v1 cards: plain ACMD41.
    uint32_t arg   = (r8 & 0x04) ? 0 : 0x40000000;
    uint8_t  crc41 = arg ? 0x77 : 0xE5;
    int64_t  t0    = esp_timer_get_time();
    uint8_t  r41   = 0xFF;
    while (esp_timer_get_time() - t0 < 3000 * 1000) {  // as upstream's driver: ~3 s
        if (!s.begin()) break;
        s.cmd(55, 0x65);
        r41 = s.cmd(41, crc41, arg);
        s.end();
        if (r41 == 0x00) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s.close();
    if (r41 == 0x00) return SdProbe::Ready;
    // MMC / very old cards refuse ACMD41 (illegal command): leave them to the driver.
    if (r41 != 0xFF && (r41 & 0x04)) return SdProbe::Ready;
    static bool said = false;
    if (!said) {
        said = true;
        log_warn("SD card: it answers but does not start (CMD8 " << to_hex(r8) << ", ACMD41 " << to_hex(r41)
                                                                   << " after 3 s) - only switching its power off frees it");
    }
    return SdProbe::Hung;
}

static void call_host_deinit(const sdmmc_host_t* host_config) {
    if (host_config->flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
        host_config->deinit_p(host_config->slot);
    } else {
        host_config->deinit();
    }
}

// cppcheck-suppress unusedFunction
bool sd_init_slot(uint32_t freq_hz, pinnum_t cs_pin, pinnum_t cd_pin, pinnum_t wp_pin) {
    esp_err_t err;

    esp_log_level_set("sdmmc_sd", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_common", ESP_LOG_NONE);

    // Note: esp_vfs_fat_sdmmc/sdspi_mount is all-in-one convenience functions.
    // Please check its source code and implement error recovery when developing
    // production applications.

    bool host_inited = false;

    sdspi_device_config_t slot_config;

    host_config.flags &= ~SDMMC_HOST_FLAG_DDR;
    host_config.max_freq_khz = freq_hz / 1000;

    err = host_config.init();
    CHECK_EXECUTE_RESULT(err, "host init failed");
    host_inited = true;

    // Attach a set of GPIOs to the SPI SD card slot
    slot_config         = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.host_id = static_cast<spi_host_device_t>(host_config.slot);
    slot_config.gpio_cs = gpio_num_t(cs_pin);
    _spi_host           = slot_config.host_id;  // for sd_probe_card()
    _cs                 = gpio_num_t(cs_pin);
    slot_config.gpio_cd = gpio_num_t(cd_pin);
    slot_config.gpio_wp = gpio_num_t(wp_pin);

    err = sdspi_host_init_device(&slot_config, &(host_config.slot));
    CHECK_EXECUTE_RESULT(err, "slot init failed");

    SDMMC.clock.phase_dout = 1;
    SDMMC.clock.phase_din  = 6;

    return true;

cleanup:
    if (host_inited) {
        call_host_deinit(&host_config);
    }
    return false;
}

// adapted from vfs_fat_sdmmc.c:esp_vfs_fat_sdmmc_mount()
// cppcheck-suppress unusedFunction
std::error_code sd_mount(uint32_t max_files) {
    log_verbose("Mount_sd");
    esp_err_t err;

    // Identify the card at the 400 kHz the SD specification allows during
    // initialisation, or at the configured maximum when that is lower;
    // sdmmc_card_init() raises the clock to max_freq_khz by itself once the
    // card is identified.  Identifying at the full configured speed works with
    // a card fresh from power-on, but it is outside the specification, and
    // some cards that stay powered across a controller restart would not
    // finish identification that way until they were power-cycled.
    const int probe_khz = std::min(SDMMC_FREQ_PROBING, host_config.max_freq_khz);
    if ((err = host_config.set_card_clk(host_config.slot, probe_khz)) != ESP_OK) {
        log_debug("spi_set_card_clk failed");
        return esp_error::make_error_code(err);
    }

    // mount_prepare_mem() ... minus the strdup of base_path
    // Search for a free drive slot
    BYTE pdrv = FF_DRV_NOT_USED;
    if ((err = ff_diskio_get_drive(&pdrv)) != ESP_OK) {
        log_debug("ff_diskio_get_drive failed");
        return esp_error::make_error_code(err);
    }
    if (pdrv == FF_DRV_NOT_USED) {
        log_debug("the maximum count of volumes is already mounted");
        return esp_error::make_error_code(ESP_FAIL);
    }
    // pdrv is now the index of the unused drive slot

    // not using ff_memalloc here, as allocation in internal RAM is preferred
    card = static_cast<sdmmc_card_t*>(malloc(sizeof(sdmmc_card_t)));
    if (card == NULL) {
        log_debug("could not allocate new sdmmc_card_t");
        return esp_error::make_error_code(ESP_ERR_NO_MEM);
    }
    // /mount_prepare_mem()

    // probe and initialize card.
    //
    // sdmmc_card_init() sleeps inside SPI transactions waiting for a card that
    // may never answer properly, and a card that fails does so slowly - each
    // command has to time out.  There is no way to feed the watchdog from
    // inside it.  Mounting runs on whichever task wanted the card, including
    // the watchdog-watched network task, so an unreadable card rebooted the
    // board rather than reporting itself unusable.  Step out of the watchdog
    // for the duration and step back in afterwards.
    suspend_watchdog_for_task();
    SdProbe probe = sd_probe_card();
    _cardHung     = probe == SdProbe::Hung;
    switch (probe) {
        case SdProbe::NoCard:
            err = ESP_ERR_NOT_FOUND;  // no answer at all: no card (in ms, not two driver timeouts)
            break;
        case SdProbe::Hung:
            err = ESP_ERR_TIMEOUT;  // answers but never starts: the driver would only time out again
            break;
        default:  // Ready (or the probe could not run): the driver identifies it
            err = sdmmc_card_init(&host_config, card);
            if (err != ESP_OK) {
                // Some cards fail the first time after they are inserted, but then
                // succeed, so retry once, at the identification clock again
                // (sdmmc_card_init() does not reset it).
                if ((err = host_config.set_card_clk(host_config.slot, probe_khz)) == ESP_OK) {
                    err = sdmmc_card_init(&host_config, card);
                } else {
                    log_debug("spi_set_card_clk failed before retry");
                }
            }
            break;
    }
    resume_watchdog_for_task();
    CHECK_EXECUTE_RESULT(err, "sdmmc_card_init failed");

    err = mount_to_vfs_fat(max_files, card, pdrv, base_path);
    CHECK_EXECUTE_RESULT(err, "mount_to_vfs failed");

    return {};
cleanup:
    free(card);
    card = NULL;
    return esp_error::make_error_code(err);
}

// cppcheck-suppress unusedFunction
void sd_unmount() {
    BYTE pdrv = ff_diskio_get_pdrv_card(card);
    if (pdrv == 0xff) {
        return;
    }

    // unmount
    const char drv[3] = { (char)('0' + pdrv), ':', 0 };
    f_mount(NULL, drv, 0);

    esp_vfs_fat_unregister_path(base_path);

    // release SD driver
    ff_diskio_unregister(pdrv);

    free(card);
    card = NULL;
}

// cppcheck-suppress unusedFunction
void sd_deinit_slot() {
    sdspi_host_remove_device(host_config.slot);
    call_host_deinit(&host_config);

    //deinitialize the bus after all devices are removed
    //    spi_bus_free(HSPI_HOST);
}
