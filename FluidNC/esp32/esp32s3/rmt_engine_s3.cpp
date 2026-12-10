// Copyright (c) 2026 - dpCREATOR (val218), based on the ESP32 RMT engine by Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// RMT stepping engine for the ESP32-S3 (config: stepping/engine: RMT).
//
// Each STEP pin gets one RMT TX channel. The step ISR only kicks the channel;
// the RMT hardware then produces the pulse (HIGH time = pulse_us, 0.1 us
// resolution) by itself. Unlike the Timed engine there is no spin loop for
// the HIGH time, so the ISR is shorter and the pulse width does not depend on
// interrupt latency, Wi-Fi/Ethernet load or flash cache stalls.
//
// Why not the legacy driver (driver/rmt.h) like esp32/esp32/rmt_engine.cpp:
// on ESP-IDF 5.x the legacy RMT driver aborts at boot ("CONFLICT! driver_ng
// is not allowed to be used with the legacy driver") as soon as the new RMT
// driver is linked too - the same problem Platform.h describes for I2C. The
// new driver (rmt_tx.h) cannot be started from an ISR. So the channels are
// programmed directly through the HAL (hal/rmt_ll.h); no RMT driver is used.
// Nothing else in this firmware uses the RMT; if something ever installs the
// IDF RMT driver, it will take channels 0..3 and this engine stops working.
//
// The S3 has 4 TX channels (0..3): enough for the R3 (X, Y, Z, A/Y2). A 5th
// or later motor falls back to a plain GPIO pulse timed by a spin loop (the
// Timed method), so a config with more motors still steps all of them.
//
// Pulse timing rules (same as the Timed engine after the R3 Monitor findings,
// Dec 2026):
//   - HIGH time  = pulse_us (done by the RMT)
//   - LOW time  >= pulse_us between two pulses on the same output, even when
//                  the step ISR ran late (start_step() waits for it)
//   - DIR never changes while a STEP pulse is HIGH, and dir_delay_us is
//     waited once after a DIR change, before the next STEP edge
// so the maximum rate is 1 / (2 * pulse), like Timed.
//
// stepping/pulse_ns (RMT only) sets the pulse in ns, at the RMT's 0.1 us
// resolution, e.g. 2800 ns: 178 kHz max instead of 166 kHz at pulse_us: 3.
//
// Starting a pulse is two plain stores to the channel's CONF0 register
// (rewind the read pointer, then latch + start), precomputed per channel:
// no read-modify-write of the peripheral register in the step ISR.

#include "Driver/step_engine.h"
#include "Driver/fluidnc_gpio.h"
#include "Driver/delay_usecs.h"
#include "Driver/StepTimer.h"

#include <sdkconfig.h>
#include <esp_attr.h>  // IRAM_ATTR
#include <soc/soc_caps.h>
#include <soc/rmt_struct.h>
#include <soc/gpio_sig_map.h>
#include <soc/system_struct.h>
#include <hal/rmt_ll.h>
#include <hal/rmt_types.h>
#include <esp_private/periph_ctrl.h>
#include <esp_rom_gpio.h>
#include <driver/gpio.h>

#if !defined(CONFIG_IDF_TARGET_ESP32S3)
#    error "rmt_engine_s3.cpp is for the ESP32-S3 only"
#endif

// RMT channel memory (48 words per channel on the S3), from the chip's
// peripherals linker script (PROVIDE(RMTMEM = 0x60016800)).
extern "C" volatile uint32_t RMTMEM[];

// RMT tick: 80 MHz APB / 8 = 10 MHz = 0.1 us
static const uint32_t RMT_CLK_DIV       = 8;
static const uint32_t RMT_TICKS_PER_US  = 80 / RMT_CLK_DIV;
static const uint32_t RMT_N_TX_CHANNELS = SOC_RMT_TX_CANDIDATES_PER_GROUP;  // 4

// IDs handed to Stepping (motor_pins_t::step_pin is a pinnum_t = int8_t):
//   0..48         fallback GPIO output (no RMT channel left), not inverted
//   50..98        the same, inverted STEP pin (pin + GPIO_INV)
//   100..103      RMT TX channel 0..3 (RMT_ID + channel)
static const int32_t GPIO_INV = 50;
static const int32_t RMT_ID   = 100;
static_assert(SOC_GPIO_PIN_COUNT <= GPIO_INV, "GPIO numbers must fit below GPIO_INV");

static uint32_t _pulse_delay_us;  // what init_engine() returns (pulse_us)
static uint32_t _pulse_ns;        // the pulse in effect
static uint32_t _dir_delay_us;

// Precomputed CONF0 values per channel (see set_step_pin())
static uint32_t _conf0_rewind[SOC_RMT_TX_CANDIDATES_PER_GROUP];
static uint32_t _conf0_start[SOC_RMT_TX_CANDIDATES_PER_GROUP];

// CONF0 write-trigger (WT) and self-clearing bits: never part of the base value
static const uint32_t CONF0_TX_START   = 1u << 0;
static const uint32_t CONF0_MEM_RD_RST = 1u << 1;
static const uint32_t CONF0_TRIGGERS   = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 7) | (1u << 23) | (1u << 24) | (1u << 25);
static const uint32_t CONF0_UPDATE     = 1u << 24;

static inline int32_t IRAM_ATTR nsToCpuTicks(uint32_t ns) {
    return int32_t((uint64_t(ticks_per_us) * ns + 999) / 1000);
}

static uint32_t _n_channels = 0;
static bool     _chan_inverted[RMT_N_TX_CHANNELS];

// Bookkeeping for the timing rules above (CPU ticks, written in the ISR and
// in the foreground reset path - hence volatile).
static volatile bool    _rmtPulseActive = false;  // an RMT pulse was started
static volatile int32_t _rmtPulseEnd;             // ... and ends at this CPU tick
static volatile bool    _gpioPulsePending = false;
static volatile int32_t _gpioPulseEnd;
static volatile bool    _lowPending = false;  // a pulse ended (or ends) ...
static volatile int32_t _lowEnd;              // ... and its LOW time ends here

// Wait until `end`, but never longer than `max_ticks`: a mark from a step
// long ago is in the past, or - after the 32-bit CPU tick counter wrapped
// (~18 s at 240 MHz) - looks far in the future.
static inline void IRAM_ATTR spin_bounded(int32_t end, int32_t max_ticks) {
    int32_t left = end - getCpuTicks();
    if (left > 0 && left <= max_ticks) {
        spinUntil(end);
    }
}

static void rmt_group_init() {
    static bool done = false;
    if (done) {
        return;
    }
    done = true;

    // Bus clock on, and reset the module - only if nobody has turned it on
    // yet, so that a later user of the RMT would not be reset under us
    // (and we are not reset if someone was first).
    if (!SYSTEM.perip_clk_en0.rmt_clk_en) {
        PERIPH_RCC_ATOMIC() {
            rmt_ll_enable_bus_clock(0, true);
            rmt_ll_reset_register(0);
        }
    }
    rmt_ll_enable_periph_clock(&RMT, true);
    rmt_ll_mem_force_power_on(&RMT);
    // Group clock: APB 80 MHz, no group division (the channel divider does it)
    rmt_ll_set_group_clock_src(&RMT, 0, RMT_CLK_SRC_APB, 1, 1, 0);
    rmt_ll_enable_group_clock(&RMT, true);
    // The CPU (not DMA) writes the channel memory
    rmt_ll_enable_mem_access_nonfifo(&RMT, true);
    // No interrupts: the channels run on their own
    rmt_ll_enable_interrupt(&RMT, 0xFFFFFFFF, false);
    rmt_ll_clear_interrupt_status(&RMT, 0xFFFFFFFF);
}

// One pulse: `level_active` for pulse_us, then the end marker (duration 0).
// The channel then idles at its fixed idle level.
static void rmt_load_pulse(uint32_t ch) {
    bool              inverted = _chan_inverted[ch];
    rmt_symbol_word_t sym;
    sym.val       = 0;
    sym.duration0 = (_pulse_ns * RMT_TICKS_PER_US + 999) / 1000;  // round up to 0.1 us
    sym.level0    = inverted ? 0 : 1;
    sym.duration1 = 0;  // end of transmission
    sym.level1    = inverted ? 1 : 0;

    volatile uint32_t* mem = &RMTMEM[ch * SOC_RMT_MEM_WORDS_PER_CHANNEL];
    mem[0]                 = sym.val;
    mem[1]                 = 0;  // second end marker, in case the first is skipped
}

static uint32_t init_engine(uint32_t dir_delay_us, uint32_t pulse_delay_us, uint32_t& frequency, bool (*callback)(void)) {
    frequency = stepTimerInit(callback);

    // 0 us would be no pulse at all; the RMT symbol holds up to 3276 us.
    if (pulse_delay_us < 1) {
        pulse_delay_us = 1;
    }
    _dir_delay_us   = dir_delay_us;
    _pulse_delay_us = pulse_delay_us;
    _pulse_ns       = pulse_delay_us * 1000;
    if (step_pulse_ns) {
        // stepping/pulse_ns: 0.5 .. 30 us
        _pulse_ns = step_pulse_ns < 500 ? 500 : step_pulse_ns;
    }

    rmt_group_init();
    // Channels set up before (none today: Stepping::init() runs first) get
    // the pulse length now.
    for (uint32_t ch = 0; ch < _n_channels; ch++) {
        rmt_load_pulse(ch);
    }
    return _pulse_delay_us;
}

static uint32_t init_step_pin(pinnum_t step_pin, bool step_inverted) {
    if (_n_channels >= RMT_N_TX_CHANNELS) {
        // No RMT channel left: plain GPIO, pulse timed by a spin loop.
        // The pin is already an output (StandardStepper::init()); just make
        // sure it starts at its idle level.
        gpio_write(step_pin, step_inverted);
        return step_pin + (step_inverted ? GPIO_INV : 0);
    }

    rmt_group_init();

    uint32_t ch         = _n_channels++;
    _chan_inverted[ch]  = step_inverted;
    uint32_t idle_level = step_inverted ? 1 : 0;

    rmt_ll_tx_stop(&RMT, ch);
    rmt_ll_tx_set_channel_clock_div(&RMT, ch, RMT_CLK_DIV);
    rmt_ll_tx_set_mem_blocks(&RMT, ch, 1);  // 1 block: the 4 channels do not overlap
    rmt_ll_tx_enable_loop(&RMT, ch, false);
    rmt_ll_tx_enable_wrap(&RMT, ch, false);
    rmt_ll_tx_enable_carrier_modulation(&RMT, ch, false);
    rmt_ll_tx_fix_idle_level(&RMT, ch, idle_level, true);
    rmt_ll_tx_reset_pointer(&RMT, ch);
    RMT.chnconf0[ch].conf_update_chn = 1;  // apply the settings above

    // The settings as a base value; the trigger bits read back as 0, but
    // mask them anyway so a stale tx_stop or reset never gets written again.
    uint32_t base     = RMT.chnconf0[ch].val & ~CONF0_TRIGGERS;
    _conf0_rewind[ch] = base | CONF0_MEM_RD_RST;
    _conf0_start[ch]  = base | CONF0_UPDATE | CONF0_TX_START;

    // The pulse length is not known yet if init_engine() has not run; it
    // reloads the pulse then.
    if (_pulse_ns) {
        rmt_load_pulse(ch);
    }

    // Hand the pin from the GPIO output to the RMT channel. The channel
    // already outputs its idle level, so there is no glitch.
    gpio_write(step_pin, step_inverted);
    esp_rom_gpio_connect_out_signal(step_pin, RMT_SIG_OUT0_IDX + ch, false, false);

    return RMT_ID + ch;
}

// The pulse that was started last must be LOW (finished) before a DIR pin
// changes. Normally it ended long ago; this only waits after a late ISR.
static void IRAM_ATTR set_dir_pin(pinnum_t pin, bool level) {
    if (_rmtPulseActive) {
        _rmtPulseActive = false;
        spin_bounded(_rmtPulseEnd, nsToCpuTicks(_pulse_ns + 1000));
    }
    gpio_write(pin, level);
}

// Some drivers need time between a DIR change and the next STEP edge
// (DM856: 5 us). Done once, only when a DIR pin changed.
static void IRAM_ATTR finish_dir() {
    if (_dir_delay_us) {
        delay_us(_dir_delay_us);
    }
}

// Minimum LOW time: if the previous pulse ended less than pulse_us ago (the
// ISR ran late and this one is on time), wait for the rest of the LOW time,
// otherwise the driver would see two pulses merged into one.
static void IRAM_ATTR start_step() {
    if (_lowPending) {
        _lowPending = false;
        spin_bounded(_lowEnd, nsToCpuTicks(2 * _pulse_ns + 1000));
    }
}

static volatile bool _stepped_rmt  = false;  // an RMT pulse was started in this pass
static volatile bool _stepped_gpio = false;  // a GPIO fallback pin went active in this pass

static void IRAM_ATTR set_step_pin(pinnum_t id, bool level) {
    if (id < 0) {
        return;
    }
    if (id < RMT_ID) {
        bool     inverted = id >= GPIO_INV;
        pinnum_t pin      = inverted ? id - GPIO_INV : id;
        gpio_write(pin, level);
        if (level != inverted) {
            _stepped_gpio = true;
        }
        return;
    }
    uint32_t ch = id - RMT_ID;
    if (ch >= RMT_N_TX_CHANNELS) {
        return;
    }
    // Stepping::unstep() calls this with the idle level for every motor;
    // the RMT ends its pulse by itself, so only the active level starts one.
    if (level == _chan_inverted[ch]) {
        return;
    }
    // Rewind the channel's read pointer, then latch and start it: two plain
    // stores (the WT bits self-clear), no read-modify-write.
    RMT.chnconf0[ch].val = _conf0_rewind[ch];
    RMT.chnconf0[ch].val = _conf0_start[ch];
    _stepped_rmt         = true;
}

static void IRAM_ATTR finish_step() {
    int32_t end = getCpuTicks() + nsToCpuTicks(_pulse_ns);
    if (_stepped_rmt) {
        _stepped_rmt    = false;
        _rmtPulseEnd    = end;
        _rmtPulseActive = true;
        _lowEnd         = end + nsToCpuTicks(_pulse_ns);
        _lowPending     = true;
    }
    if (_stepped_gpio) {
        // A GPIO fallback motor (5th or later) stepped: start_unstep()
        // spins out its HIGH time, then Stepping::unstep() writes idle levels.
        _stepped_gpio     = false;
        _gpioPulseEnd     = end;
        _gpioPulsePending = true;
    }
}

// RMT outputs end their pulses by themselves. Only a GPIO fallback pulse
// needs the spin and the deassertion pass in Stepping::unstep().
static bool IRAM_ATTR start_unstep() {
    if (!_gpioPulsePending) {
        return true;  // nothing to deassert
    }
    _gpioPulsePending = false;
    spin_bounded(_gpioPulseEnd, nsToCpuTicks(_pulse_ns + 1000));
    return false;
}

// GPIO fallback pins went to their idle level just now: their LOW time
// starts here.
static void IRAM_ATTR finish_unstep() {
    _lowEnd     = getCpuTicks() + nsToCpuTicks(_pulse_ns);
    _lowPending = true;
}

static uint32_t max_pulses_per_sec() {
    return 1000000000u / (2 * _pulse_ns);
}

static void IRAM_ATTR set_timer_ticks(uint32_t ticks) {
    stepTimerSetTicks(ticks);
}

static void IRAM_ATTR start_timer() {
    stepTimerStart();
}

static void IRAM_ATTR stop_timer() {
    stepTimerStop();
}

// clang-format off
static step_engine_t engine = {
    "RMT",
    init_engine,
    init_step_pin,
    set_dir_pin,
    finish_dir,
    start_step,
    set_step_pin,
    finish_step,
    start_unstep,
    finish_unstep,
    max_pulses_per_sec,
    set_timer_ticks,
    start_timer,
    stop_timer,
    NULL
};

REGISTER_STEP_ENGINE(RMT, &engine);
