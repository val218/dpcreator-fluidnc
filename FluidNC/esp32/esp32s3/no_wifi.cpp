// Copyright (c) 2026 dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Builds without Wi-Fi (DPC_WIRED_ONLY): the start code of the Arduino core and
// of the IDF calls into two radio libraries on every board, used or not. The
// functions they need are here instead, so that the linker never opens those
// libraries (see also wired/WiFi.h):
//
// 1. initArduino() gives back the memory of the Bluetooth controller, and that
//    call links the Bluetooth driver. The part worth keeping is the RAM that
//    the chip's ROM sets aside for Bluetooth: it goes to the heap, as the
//    driver's own release function does (esp_bt_controller_rom_mem_release in
//    IDF 5.5, components/bt/controller/esp32c3/bt.c).
// 2. The IDF prepares the software that shares the radio between Wi-Fi and
//    Bluetooth (init_coexist in esp_system). Nothing to share here.
//
// Any other use of Wi-Fi or Bluetooth would link the driver again:
// tools/no_radio_check.py finds that in the built file and fails the build.

#ifdef DPC_WIRED_ONLY

#    include <Arduino.h>
#    include <esp32-hal-bt.h>
#    include <esp_heap_caps_init.h>
#    include <esp32s3/rom/rom_layout.h>

static void give_to_heap(void* start, void* end) {
    if (start && end > start) {
        heap_caps_add_region(intptr_t(start), intptr_t(end));  // too small a piece: refused, nothing lost
    }
}

// data and bss, as one piece when they follow each other
static void give_to_heap(void* data_start, void* data_end, void* bss_start, void* bss_end) {
    if (data_end == bss_start) {
        give_to_heap(data_start, bss_end);
    } else {
        give_to_heap(bss_start, bss_end);
        give_to_heap(data_start, data_end);
    }
}

extern "C" {
bool _btInUse_default(void) { return false; }
bool btInUse(void) __attribute__((alias("_btInUse_default")));
bool btClassicInUse(void) { return false; }
bool bleInUse(void) { return false; }

// Called once per mode by initArduino(); the S3 has only BLE.
bool btMemRelease(bt_mode mode) {
    static bool done = false;
    if (mode == BT_MODE_BLE && !done) {
        done          = true;
        const auto* l = ets_rom_layout_p;
        give_to_heap(l->data_start_btdm, l->data_end_btdm, l->bss_start_btdm, l->bss_end_btdm);
        give_to_heap(l->data_start_interface_btdm, l->data_end_interface_btdm, l->bss_start_interface_btdm, l->bss_end_interface_btdm);
    }
    return true;
}
}

// init_coexist (esp_system/startup_funcs.c)
extern "C" {
uint32_t  g_coex_adapter_funcs[1];
esp_err_t esp_coex_adapter_register(void*) { return ESP_OK; }
esp_err_t coex_pre_init(void) { return ESP_OK; }
}

#endif
