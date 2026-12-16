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
//                  the step ISR ran late
//   - DIR never changes while a STEP pulse is HIGH, and dir_delay_us passes
//     after a DIR change before the next STEP edge
// so the maximum rate is 1 / (2 * pulse), like Timed.
//
// The LOW time after a late ISR and the DIR setup time are not spun out in
// the ISR: each channel's program is {idle for a lead time, active for the
// pulse}, and the lead (normally 0.1 us) is set to what is still missing, so
// the RMT starts the pulse that much later by itself. The step ISR stays
// short on reversals (the 5 us DIR setup used to be a spin: R3 Monitor, RMT
// ISR_MAX 10-11 us). The only spins left: a DIR change or a new pulse while
// the previous pulse is still going (after a late ISR, at most one pulse +
// lead), and the GPIO fallback motors (5th or later), which use the Timed
// method throughout.
//
// stepping/pulse_ns (RMT only) sets the pulse in ns, at the RMT's 0.1 us
// resolution, e.g. 2800 ns: 178 kHz max instead of 166 kHz at pulse_us: 3.
//
// Starting a pulse is two plain stores to the channel's CONF0 register
// (rewind the read pointer, then latch + start), precomputed per channel:
// no read-modify-write of the peripheral register in the step ISR.
//
// Step pulse check (production safety, Dec 2026): each RMT channel's STEP pin
// is also an input to one of the S3's 4 pulse counters (PCNT, unit = channel),
// counting the active edges that actually left the pin. Every PV_EVERY passes
// the step ISR compares them with the pulses it started on that channel; a
// difference means a step was lost or added at the pin (a stuck or missed
// channel start, an RMT fault, an output glitch). It is never silent: it
// counts in isr_trace.pv_mismatch, and the other core raises an alarm (the
// machine stops, position lost) - see Stepper.cpp. The comparison is made at
// the start of a pass, after start_step()'s wait for the previous pulse, so
// every pulse started before it has had its edge counted (the PCNT filter
// takes it after half the pulse width). Cost: 4 register reads and clears
// every PV_EVERY passes (~0.1 % of the step core at 100 kHz).

#include "Driver/step_engine.h"
#include "Driver/fluidnc_gpio.h"
#include "Driver/delay_usecs.h"
#include "Driver/StepTimer.h"

#include <sdkconfig.h>
#include <esp_attr.h>  // IRAM_ATTR
#include <freertos/FreeRTOS.h>  // xPortInIsrContext
#include <soc/soc_caps.h>
#include <soc/rmt_struct.h>
#include <soc/gpio_sig_map.h>
#include <soc/system_struct.h>
#include <hal/rmt_ll.h>
#include <hal/rmt_types.h>
#include <esp_private/periph_ctrl.h>
#include <esp_rom_gpio.h>
#include <driver/gpio.h>
#include <hal/pcnt_ll.h>
#include <soc/pcnt_struct.h>
#include <soc/pcnt_periph.h>
#include <soc/gpio_pins.h>  // GPIO_MATRIX_CONST_ZERO_INPUT
#include "Driver/isr_trace.h"  // isr_trace.pv_*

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
static uint32_t _n_gpio     = 0;  // GPIO fallback STEP pins (no RMT channel left)
static bool     _chan_inverted[RMT_N_TX_CHANNELS];

// Each channel's program: mem[0] = {idle level for the lead, active level for
// the pulse}, mem[1] = end marker. _sym_pulse[] holds mem[0] without the lead;
// _chan_lead[] the lead (RMT ticks) programmed now, rewritten only when the
// lead changes.
static uint32_t _sym_pulse[RMT_N_TX_CHANNELS];
static uint32_t _chan_lead[RMT_N_TX_CHANNELS];
static uint32_t _pulse_rmt    = 0;  // pulse in RMT ticks (0.1 us)
static int32_t  _rmt_tick_cpu = 24;  // CPU ticks per RMT tick (240 MHz / 10 MHz)
static uint32_t _lead_rmt     = 1;   // lead for the pulses of this pass, RMT ticks (>= 1)

// Bookkeeping for the timing rules above (CPU ticks, written in the ISR and
// in the foreground reset path - hence volatile).
static volatile bool    _rmtPulseActive = false;  // an RMT pulse was started
static volatile int32_t _rmtPulseEnd;             // ... and ends at this CPU tick
static volatile bool    _gpioPulsePending = false;
static volatile int32_t _gpioPulseEnd;
static volatile bool    _lowPending = false;  // a pulse ended (or ends) ...
static volatile int32_t _lowEnd;              // ... and its LOW time ends here
static volatile bool    _dirPending = false;  // a DIR pin changed ...
static volatile int32_t _dirReady;            // ... and STEP may rise from here on

// Step pulse check (see the top)
static const uint32_t PV_EVERY = 64;
static pinnum_t       _pv_pin[RMT_N_TX_CHANNELS];     // the STEP pin of each counted channel
static int16_t        _pv_expect[RMT_N_TX_CHANNELS];  // pulses started since the last comparison: +1 with the DIR pin HIGH, -1 LOW
static pinnum_t       _pv_dir[RMT_N_TX_CHANNELS];     // the channel's motor's DIR pin, INVALID_PINNUM if none
static bool           _pv_dirlvl[RMT_N_TX_CHANNELS];  // the level last written to it
static uint32_t       _pv_pass = 0;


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

// One pulse: the idle level for the lead (1 tick = 0.1 us normally), then the
// active level for pulse_us, then the end marker (duration 0). The channel
// then idles at its fixed idle level.
static void rmt_load_pulse(uint32_t ch) {
    bool              inverted = _chan_inverted[ch];
    rmt_symbol_word_t sym;
    sym.val       = 0;
    sym.duration0 = 0;                 // the lead, OR-ed in by set_step_pin()
    sym.level0    = inverted ? 1 : 0;  // idle
    sym.duration1 = _pulse_rmt;
    sym.level1    = inverted ? 0 : 1;  // active
    _sym_pulse[ch] = sym.val;
    _chan_lead[ch] = 1;

    volatile uint32_t* mem = &RMTMEM[ch * SOC_RMT_MEM_WORDS_PER_CHANNEL];
    mem[0]                 = _sym_pulse[ch] | 1;
    mem[1]                 = 0;  // end of transmission
    mem[2]                 = 0;  // second end marker, in case the first is skipped
}

static void pcnt_group_init() {
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    // As for the RMT: only if nobody turned the counters on before us
    if (!SYSTEM.perip_clk_en0.pcnt_clk_en) {
        PERIPH_RCC_ATOMIC() {
            pcnt_ll_enable_bus_clock(0, true);
            pcnt_ll_reset_register(0);
        }
    }
}

// The glitch filter ignores input pulses shorter than its threshold (APB
// cycles, 80 MHz): half the step pulse, so a real pulse always counts and
// noise far shorter than one does not.
static void pv_set_filter(uint32_t ch) {
    uint32_t thres = (_pulse_ns ? _pulse_ns : 1000) * 80 / 1000 / 2;
    thres          = thres > 1023 ? 1023 : thres < 8 ? 8 : thres;
    pcnt_ll_set_glitch_filter_thres(&PCNT, ch, thres);
    pcnt_ll_enable_glitch_filter(&PCNT, ch, true);
}

// The channel's STEP pad is also read back (input enabled on the output pad)
// into PCNT unit ch, which counts its active edges. Set again at every motion
// start (start_timer()), in case anything re-configured the pad.
// The control input is the motor's DIR pad, also read back: the count goes
// up with DIR HIGH and down with DIR LOW at each STEP edge, so a step taken
// with DIR on the wrong level is a mismatch too (each one is 2 off in the
// net count). The level is read from the pad here, at each motion start.
static void pv_connect(uint32_t ch) {
    gpio_input_enable(gpio_num_t(_pv_pin[ch]));
    const auto& sig = pcnt_periph_signals.groups[0].units[ch].channels[0];
    esp_rom_gpio_connect_in_signal(_pv_pin[ch], sig.pulse_sig, false);
    if (_pv_dir[ch] != INVALID_PINNUM) {
        gpio_input_enable(gpio_num_t(_pv_dir[ch]));
        esp_rom_gpio_connect_in_signal(_pv_dir[ch], sig.control_sig, false);
        _pv_dirlvl[ch] = gpio_get_level(gpio_num_t(_pv_dir[ch]));
        pcnt_ll_set_level_action(&PCNT, ch, 0, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
    } else {
        esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, sig.control_sig, false);
        _pv_dirlvl[ch] = true;  // no DIR pin: always counted up
        pcnt_ll_set_level_action(&PCNT, ch, 0, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_KEEP);
    }
}

static void bind_dir(uint32_t step_id, pinnum_t dir_pin) {
    if (step_id < RMT_ID) {
        return;
    }
    uint32_t ch = step_id - RMT_ID;
    if (ch >= RMT_N_TX_CHANNELS || !(isr_trace.pv_on & (1u << ch))) {
        return;
    }
    _pv_dir[ch] = dir_pin;
    pv_connect(ch);
    pcnt_ll_clear_count(&PCNT, ch);
    _pv_expect[ch] = 0;
}

static void pv_init(uint32_t ch, pinnum_t pin, bool inverted) {
    if (ch >= SOC_PCNT_UNITS_PER_GROUP) {
        return;
    }
    pcnt_group_init();
    pcnt_ll_stop_count(&PCNT, ch);
    pcnt_ll_disable_all_events(&PCNT, ch);
    pcnt_ll_enable_intr(&PCNT, 1u << ch, false);
    // Channel 0: +1 on the active edge (rising, falling for an inverted STEP
    // pin), the control input ignored; channel 1 unused
    auto inc  = PCNT_CHANNEL_EDGE_ACTION_INCREASE;
    auto hold = PCNT_CHANNEL_EDGE_ACTION_HOLD;
    pcnt_ll_set_edge_action(&PCNT, ch, 0, inverted ? hold : inc, inverted ? inc : hold);
    _pv_dir[ch] = INVALID_PINNUM;  // until bind_dir(); pv_connect() sets the level action
    pcnt_ll_set_edge_action(&PCNT, ch, 1, hold, hold);
    pcnt_ll_set_level_action(&PCNT, ch, 1, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_KEEP);
    pcnt_ll_set_high_limit_value(&PCNT, ch, 32767);
    pcnt_ll_set_low_limit_value(&PCNT, ch, -32768);
    _pv_pin[ch] = pin;
    pv_set_filter(ch);
    pv_connect(ch);
    pcnt_ll_clear_count(&PCNT, ch);
    pcnt_ll_start_count(&PCNT, ch);
    _pv_expect[ch] = 0;
    isr_trace.pv_on = isr_trace.pv_on | (1u << ch);
}

// Step ISR, start of a pass, after start_step()'s wait for the last pulse:
// nothing is in flight, so pulses counted must equal pulses started.
static void IRAM_ATTR pv_check() {
    uint32_t on = isr_trace.pv_on;
    for (uint32_t ch = 0; ch < _n_channels; ch++) {
        if (!(on & (1u << ch))) {
            continue;
        }
        int32_t cnt = pcnt_ll_get_count(&PCNT, ch);
        int32_t exp = _pv_expect[ch];
        if (cnt != exp) {
            isr_trace.pv_ch              = ch;
            isr_trace.pv_expect          = exp;
            isr_trace.pv_count           = cnt;
            isr_trace.pv_mismatch_ch[ch] = isr_trace.pv_mismatch_ch[ch] + 1;
            isr_trace.pv_mismatch        = isr_trace.pv_mismatch + 1;
        }
        isr_trace.pv_total[ch] = isr_trace.pv_total[ch] + uint32_t(cnt < 0 ? -cnt : cnt);  // the sustained rate ($SST)
        pcnt_ll_clear_count(&PCNT, ch);
        _pv_expect[ch] = 0;
    }
    isr_trace.pv_checks = isr_trace.pv_checks + 1;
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
    _pulse_rmt    = (_pulse_ns * RMT_TICKS_PER_US + 999) / 1000;  // round up to 0.1 us
    _rmt_tick_cpu = int32_t(ticks_per_us / RMT_TICKS_PER_US);
    if (_rmt_tick_cpu < 1) {
        _rmt_tick_cpu = 1;
    }

    rmt_group_init();
    // Channels set up before (none today: Stepping::init() runs first) get
    // the pulse length now.
    for (uint32_t ch = 0; ch < _n_channels; ch++) {
        rmt_load_pulse(ch);
        if (isr_trace.pv_on & (1u << ch)) {
            pv_set_filter(ch);
        }
    }
    return _pulse_delay_us;
}

static uint32_t init_step_pin(pinnum_t step_pin, bool step_inverted) {
    if (_n_channels >= RMT_N_TX_CHANNELS) {
        // No RMT channel left: plain GPIO, pulse timed by a spin loop.
        // The pin is already an output (StandardStepper::init()); just make
        // sure it starts at its idle level.
        gpio_write(step_pin, step_inverted);
        _n_gpio++;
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
    pv_init(ch, step_pin, step_inverted);

    return RMT_ID + ch;
}

// Longest a pulse (with its lead) can still be going: lead up to the DIR
// setup or a LOW time, plus the pulse, plus a margin.
static inline int32_t IRAM_ATTR max_busy_ticks() {
    return nsToCpuTicks(2 * _pulse_ns + _dir_delay_us * 1000 + 1000);
}

// The pulse that was started last must be LOW (finished) before a DIR pin
// changes. Normally it ended long ago; this only waits after a late ISR.
static void IRAM_ATTR set_dir_pin(pinnum_t pin, bool level) {
    if (_rmtPulseActive) {
        _rmtPulseActive = false;
        spin_bounded(_rmtPulseEnd, max_busy_ticks());
    }
    gpio_write(pin, level);
    for (uint32_t ch = 0; ch < _n_channels; ch++) {
        if (_pv_dir[ch] == pin) {
            _pv_dirlvl[ch] = level;  // the step pulse check's expected direction
        }
    }
}

// Some drivers need time between a DIR change and the next STEP edge
// (DM856: 5 us). RMT outputs: noted here, the pulses of this pass start that
// much later by themselves (the lead, start_step()). With a GPIO fallback
// motor, spun out as before.
static void IRAM_ATTR finish_dir() {
    if (!_dir_delay_us) {
        return;
    }
    if (_n_gpio) {
        delay_us(_dir_delay_us);
        return;
    }
    _dirReady   = getCpuTicks() + int32_t(_dir_delay_us * ticks_per_us);
    _dirPending = true;
}

// Before the pulses of this pass: the previous pulse must be over before its
// channel is restarted (only after a late ISR; at most one pulse + lead), then
// the lead covers what is still missing of the minimum LOW time (pulse_us
// after the previous pulse) and of the DIR setup time.
static void IRAM_ATTR start_step() {
    if (_rmtPulseActive) {
        int32_t left = _rmtPulseEnd - getCpuTicks();
        if (left > 0) {
            spin_bounded(_rmtPulseEnd, max_busy_ticks());
        }
    }
    // Only with nothing in flight: the wait above is bounded, so after an
    // anomaly (bad_end) the last pulse may still be going - then compare on
    // a later pass, never against a pulse whose edge may not be counted yet.
    if (++_pv_pass >= PV_EVERY && (!_rmtPulseActive || getCpuTicks() - _rmtPulseEnd >= 0)) {
        _pv_pass = 0;
        pv_check();
    }
    int32_t now  = getCpuTicks();
    int32_t lead = 0;
    int32_t maxw = max_busy_ticks();
    // Both stay pending until a pulse actually starts (finish_step()): a pass
    // can change DIR without a step (AMASS), and the next pulse must still
    // wait out the rest of the DIR setup.
    if (_lowPending) {
        int32_t l = _lowEnd - now;
        if (l > 0 && l <= maxw) {
            lead = l;
        }
    }
    if (_dirPending) {
        int32_t l = _dirReady - now;
        if (l > 0 && l <= maxw && l > lead) {
            lead = l;
        }
    }
    if (_n_gpio && lead > 0) {
        // GPIO fallback motors cannot be delayed by the RMT: spin, as Timed
        spinUntil(now + lead);
        lead = 0;
    }
    // In RMT ticks, rounded up, plus the 1-tick minimum lead
    _lead_rmt = 1 + uint32_t((lead + _rmt_tick_cpu - 1) / _rmt_tick_cpu);
    if (_lead_rmt > 0x7FFF) {
        _lead_rmt = 0x7FFF;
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
    // The lead for this pass (normally the same as last time: no write)
    if (_chan_lead[ch] != _lead_rmt) {
        _chan_lead[ch]                              = _lead_rmt;
        RMTMEM[ch * SOC_RMT_MEM_WORDS_PER_CHANNEL] = _sym_pulse[ch] | _lead_rmt;
    }
    // Rewind the channel's read pointer, then latch and start it: two plain
    // stores (the WT bits self-clear), no read-modify-write.
    RMT.chnconf0[ch].val = _conf0_rewind[ch];
    RMT.chnconf0[ch].val = _conf0_start[ch];
    _pv_expect[ch]       = int16_t(_pv_expect[ch] + (_pv_dirlvl[ch] ? 1 : -1));
    _stepped_rmt         = true;
}

static void IRAM_ATTR finish_step() {
    int32_t now = getCpuTicks();
    int32_t end = now + nsToCpuTicks(_pulse_ns);
    if (_stepped_rmt) {
        // The RMT pulses started (lead + pulse) after their kick, which was
        // before now: this end is on the late side, never early.
        int32_t rend    = now + int32_t(_lead_rmt + _pulse_rmt) * _rmt_tick_cpu;
        _stepped_rmt    = false;
        _dirPending     = false;  // this pulse waited out the DIR setup (its lead)
        _rmtPulseEnd    = rend;
        _rmtPulseActive = true;
        _lowEnd         = rend + nsToCpuTicks(_pulse_ns);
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

// Called only from Stepper::wake_up() (foreground), at each motion start.
static void IRAM_ATTR start_timer() {
    // Step pulse check: read the pads back again (in case anything
    // re-configured one), and start the counts from zero with nothing in
    // flight (the last pulse ended long ago, or within one pulse + lead).
    if (_rmtPulseActive) {
        spin_bounded(_rmtPulseEnd, max_busy_ticks());
    }
    uint32_t on = isr_trace.pv_on;
    for (uint32_t ch = 0; ch < _n_channels; ch++) {
        if (on & (1u << ch)) {
            pv_connect(ch);
            pcnt_ll_clear_count(&PCNT, ch);
            _pv_expect[ch] = 0;
        }
    }
    _pv_pass = 0;
    stepTimerStart();
}

// Motion ends: compare once more after the last pulse. The check runs every
// PV_EVERY passes, and the tail of a move (fewer than PV_EVERY passes) used
// to be cleared uncompared at the next start_timer() - a tail that never
// left the pin would have gone unseen. Now it is counted here, after the
// stop: the pulse in flight ends within one pulse + lead. Only for the
// step ISR's own end of motion: a stop from a task (reset, abort) already
// marks the position lost, and could race a pass already under way.
static void IRAM_ATTR stop_timer() {
    stepTimerStop();
    if (isr_trace.pv_on && xPortInIsrContext()) {
        if (_rmtPulseActive) {
            spin_bounded(_rmtPulseEnd, max_busy_ticks());
        }
        _pv_pass = 0;
        pv_check();
    }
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
    NULL,
    bind_dir,
};

REGISTER_STEP_ENGINE(RMT, &engine);
