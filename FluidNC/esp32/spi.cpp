// Copyright (c) 2022 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Driver/spi.h"
#include "Driver/fluidnc_gpio.h"

#include "driver/spi_common.h"
#include "driver/spi_master.h"
#include "Config.h"

#include <sdkconfig.h>
#include <esp_idf_version.h>
#include <soc/soc_caps.h>  // SOC_CPU_CORES_NUM
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#ifdef CONFIG_IDF_TARGET_ESP32S3
#    define HSPI_HOST SPI2_HOST
#endif

// Start the bus with its interrupt on core 0, from a task on core 0.
// Called from setup() on core 1 with isr_cpu_id = core 0, spi_bus_initialize()
// had the interrupt allocated through the IPC task on core 0 (esp_ipc_call),
// whose stack is ~1 KB: the 20 Dec soak showed ipc0 with 72 bytes left, and
// two boot-time panics that night decoded to an interrupt entry inside a heap
// call. The UARTs are started the same way (fnc_uart.cpp, init_uart_on_core).
namespace {
struct SpiStart {
    spi_bus_config_t  cfg;
    bool              dma;
    bool              ok;
    SemaphoreHandle_t done;
};
void spi_start_task(void* arg) {
    auto* a = static_cast<SpiStart*>(arg);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 2, 0)
    // Already on core 0: "this core". A named core makes the IDF SPI driver
    // allocate the interrupt through esp_ipc_call_blocking() - inside the 1 KB
    // IPC task even when it is this same core. Decoded crash on 1ff9175
    // (boot #119): esp_intr_alloc -> heap_caps_malloc -> an interrupt entry,
    // with ipc0 at 72 bytes of stack left. AUTO allocates it here (4 KB stack),
    // on this core: the interrupt still runs on core 0.
    a->cfg.isr_cpu_id = ESP_INTR_CPU_AFFINITY_AUTO;
#endif
    a->ok = !spi_bus_initialize(HSPI_HOST, &a->cfg, a->dma ? SPI_DMA_CH_AUTO : SPI_DMA_DISABLED);
    if (a->ok) {
        // The IDF allocates the bus interrupt when the first device is added
        // (spi_master_init_driver), on the core of the task that adds it. A
        // placeholder device added here, on core 0, sets it up now, in this
        // task; the SD card and the W5500, added later from core 1, use it as
        // it is. The placeholder stays (one of the bus's 6 device slots, no
        // chip select, never used): removing the last device could free the
        // driver and its interrupt again.
        static spi_device_handle_t keep = nullptr;
        spi_device_interface_config_t d = {};
        d.clock_speed_hz                = 1000 * 1000;
        d.spics_io_num                  = -1;
        d.queue_size                    = 1;
        spi_bus_add_device(HSPI_HOST, &d, &keep);
    }
    xSemaphoreGive(a->done);
    vTaskDelete(NULL);
}
bool spi_bus_start(const spi_bus_config_t& cfg, bool dma) {
#if SOC_CPU_CORES_NUM > 1
    if (xPortGetCoreID() != 0) {
        SpiStart a { cfg, dma, false, xSemaphoreCreateBinary() };
        if (a.done && xTaskCreatePinnedToCore(spi_start_task, "spi_init", 4096, &a, 5, NULL, 0) == pdPASS) {
            xSemaphoreTake(a.done, portMAX_DELAY);
            vSemaphoreDelete(a.done);
            return a.ok;
        }
        if (a.done) vSemaphoreDelete(a.done);
    }
#endif
    return !spi_bus_initialize(HSPI_HOST, &cfg, dma ? SPI_DMA_CH_AUTO : SPI_DMA_DISABLED);
}
}  // namespace

// cppcheck-suppress unusedFunction
bool spi_init_bus(pinnum_t sck_pin, pinnum_t miso_pin, pinnum_t mosi_pin, bool dma, int8_t sck_drive_strength, int8_t mosi_drive_strength) {
    // Start the SPI bus with the pins defined here.  Once it has been started,
    // those pins "stick" and subsequent attempts to restart it with defaults
    // for the miso, mosi, and sck pins are ignored
    /*
    {
        gpio_config_t gp_cfg = { 0 };
        gp_cfg.mode          = GPIO_MODE_INPUT;
        gp_cfg.pull_up_en    = GPIO_PULLUP_ENABLE;
        gp_cfg.pin_bit_mask  = 1UL << miso_pin;
        gpio_config(&gp_cfg);
    }
    {
        gpio_config_t gp_cfg = { 0 };
        gp_cfg.mode          = GPIO_MODE_OUTPUT;
        gp_cfg.pull_up_en    = GPIO_PULLUP_ENABLE;
        gp_cfg.pin_bit_mask  = (1UL << mosi_pin) | (1UL << sck_pin);
        gpio_config(&gp_cfg);
    }*/

    // gpio_set_pull_mode(gpio_num_t(mosi_pin), GPIO_PULLUP_ONLY);
    // gpio_set_pull_mode(gpio_num_t(miso_pin), GPIO_PULLUP_ONLY);
    // gpio_set_pull_mode(gpio_num_t(sck_pin), GPIO_PULLUP_ONLY);

    spi_bus_config_t bus_cfg = {};
    bus_cfg.mosi_io_num      = mosi_pin;
    bus_cfg.miso_io_num      = miso_pin;
    bus_cfg.sclk_io_num      = sck_pin;
    bus_cfg.quadwp_io_num    = -1;
    bus_cfg.quadhd_io_num    = -1;
    bus_cfg.max_transfer_sz  = 4000;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 2, 0) && SOC_CPU_CORES_NUM > 1
    // dpCREATOR: the bus interrupt on the support core (0), not on the core
    // that happens to add the first device. That is the SD card, from setup()
    // on core 1 - the core of the step timer interrupt, which runs at a higher
    // level up to ~170000 times a second. Every interrupt-driven transfer (SD
    // card data and busy waits; the W5500 shares the bus lock) then waited for
    // it, and at 100-166 kHz the card init timed out (0x107), Ethernet
    // stuttered and the status output, which writes to the WebUI, stalled for
    // every port (R3 Monitor rate sweep, 15 Dec 2026; clean at 50 kHz). The
    // UARTs other than UART0 were moved to core 0 for the same reason.
    bus_cfg.isr_cpu_id = ESP_INTR_CPU_AFFINITY_0;
#endif

    // Depends on the chip variant
    bool ok = spi_bus_start(bus_cfg, dma);
    if (ok) {
        if (sck_drive_strength != -1) {
            gpio_drive_strength(sck_pin, sck_drive_strength);
        }
        if (mosi_drive_strength != -1) {
            gpio_drive_strength(mosi_pin, mosi_drive_strength);
        }
    }
    return ok;
}

// cppcheck-suppress unusedFunction
void spi_deinit_bus() {
    esp_err_t err = spi_bus_free(HSPI_HOST);
    log_debug("deinit spi " << int(err));
}
