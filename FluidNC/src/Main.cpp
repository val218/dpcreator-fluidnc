// Copyright (c) 2014-2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#ifndef UNIT_TEST

#    include "Main.h"
#    include "Machine/MachineConfig.h"

#    include "Config.h"
#    include "Report.h"
#    include "Settings.h"
#    include "SettingsDefinitions.h"
#    include "Limit.h"
#    include "Protocol.h"
#    include "NutsBolts.h"  // delay_ms
#    include "System.h"
#    include "Driver/Console.h"
#    include "MotionControl.h"
#    include "Platform.h"
#    include "StartupLog.h"
#    include "FwUpdate.h"
#    include "Module.h"
#    include "FluidPath.h"

#    include "Driver/localfs.h"

#    include "ToolChangers/atc.h"
#    include "PathRetrace.h"   // PathRetrace plugin (TabUI pendant)
#    include "VizGenerator.h"  // VizGenerator plugin (TabUI pendant)
#    include "DpcoreVersion.h"  // DPCORE_VERSION: the name/version the operator sees
#    include "Recovery.h"      // job recovery
#    include "ToolMemory.h"
#    include "Spindles/NullSpindle.h"
#    include "ZAdjust.h"       // live Z adjust
#    include "Rewind.h"        // handwheel rewind
#    include "Stats.h"         // job history, hour counters

#    include <Arduino.h>

extern void make_user_commands();

// UART0 handed from the console to config.yaml (esp32s3/Console.cpp). Other
// platforms have no second console, so they keep UART0 for it.
WEAK_LINK bool console_release_uart0() {
    log_error("uart0: UART0 is the only console on this board, it can't be used for a uart_channel");
    return false;
}

void setup() {
    platform_preinit();
    FwUpdate::boot();  // after a network update: a crashing new firmware goes back to the old one

    set_state(State::Starting);

    bool modules_started = false;
    bool spindles_ready  = false;
    try {
        timing_init();

        // Load settings from non-volatile storage
        settings_init();

        Console.init();  // Setup main interaction channel

        // Setup input polling loop after loading the configuration,
        // because the polling may depend on the config
        allChannels.init();

        // WebUI::WiFiConfig::reset();

        protocol_init();

        make_coordinates();

        // The name the operator sees is dpCORE; it is FluidNC underneath (GPLv3),
        // and the protocol lines ([VER:], the Grbl banner, ESP800) keep saying so.
        log_info("dpCORE " << DPCORE_VERSION << " (" << git_info << ") - based on FluidNC, " << git_url);

        if (localfs_mount()) {
            log_info("Local filesystem is " << LocalFS.prefix);
        }

        config->load();

        make_user_commands();

        log_info("Machine " << config->_name);
        log_info("Board " << config->_board);

        // The initialization order reflects dependencies between the subsystems

        // uart0: in config.yaml gives UART0 to a uart_channel (an I/O expander on
        // J7). The boot log above went to UART0; from here the console is USB only.
        if (config->_uarts[0] && !console_release_uart0()) {
            config->_uarts[0] = nullptr;  // keep the console (the reason is logged)
        }
        for (size_t i = 0; i < MAX_N_UARTS; i++) {
            if (config->_uarts[i]) {
                config->_uarts[i]->begin();
            }
        }
        for (size_t i = 1; i < MAX_N_UARTS; i++) {
            if (config->_uart_channels[i]) {
                config->_uart_channels[i]->init();
            }
        }

#    if MAX_N_I2SO
        if (config->_i2so) {
            config->_i2so->init();
        }
#    endif

#    if MAX_N_SPI
        if (config->_spi) {
            config->_spi->init();
#        if MAX_N_SDCARD
            if (config->_sdCard != nullptr) {
                config->_sdCard->init();
            }
#        endif
        }
#    endif

#    if MAX_N_I2C
        for (size_t i = 0; i < MAX_N_I2C; i++) {
            if (config->_i2c[i]) {
                config->_i2c[i]->init();
            }
        }
#    endif

        if (config->_modbus_bus) {
            config->_modbus_bus->init();  // before the extenders on it
        }

#    if SUPPORT_PIN_EXTENDERS
        // We have to initialize the extenders first, before pins are used
        if (config->_extenders) {
            config->_extenders->init();
        }
        if (config->_modbus_bus) {
            config->_modbus_bus->start();  // every Modbus module is registered now
        }
#    endif

#    if SUPPORT_LISTENERS
        auto listeners = Listeners::SysListenerFactory::objects();
        for (auto l : listeners) {
            l->init();
        }
#    endif

        Stepping::init();  // Configure stepper interrupt timers

        plan_init();

        config->_userOutputs->init();

        config->_userInputs->init();

        Axes::init();

        config->_control->init();

        config->_kinematics->init();

        limits_init();

        // Initialize system state.
        modules_started = true;
        for (auto const& module : Modules()) {
            module->init();
        }
        for (auto const& module : ConfigurableModules()) {
            module->init();
        }

        auto atcs = ATCs::ATCFactory::objects();
        for (auto const& atc : atcs) {
            atc->init();
        }

        if (!state_is(State::ConfigAlarm)) {
            auto spindles = Spindles::SpindleFactory::objects();
            for (auto const& spindle : spindles) {
                spindle->init();
            }
            spindles_ready = true;
            bool stopped_spindle, new_spindle;
            Spindles::Spindle::switchSpindle(0, spindles, spindle, stopped_spindle, new_spindle);
            gc_spindle_offset_sync(false);  // dpCREATOR: the default spindle's offset_mm

            config->_coolant->init();
            config->_probe->init();
        }

        make_proxies();

        // PathRetrace + VizGenerator plugin init (TabUI pendant)
        retrace_init();
        viz_init();
        ToolMemory::init();  // before recov_init(): a job that was cut off knows its tool better
        recov_init();
        zadj_init();
        rewind_init();
        stats_init();

    } catch (std::exception& ex) {
        // Log exception:
        log_config_error("Critical error in setup(): " << ex.what());
        // An I/O expander that does not answer ends setup() at the first pin on
        // it, before the network: the machine was locked (right: ConfigAlarm)
        // with no WebUI to say why (bench, 26 Dec 2026, IO16 unplugged). Start
        // what does not touch the machine - network and web server - and leave
        // axes, spindles and outputs as they are.
        if (!modules_started) {
            for (auto const& module : Modules()) {
                try {
                    module->init();
                } catch (std::exception& ex2) { log_error("Module " << module->name() << ": " << ex2.what()); }
            }
        }
    }

    // A mistake in config.yaml, or an IO16 that does not answer, ends the set-up
    // before the spindles got their pins, tasks and queues, but "spindle" already
    // points to the first one. A reset stops the spindle: with a VFD that waited
    // on a queue that did not exist, and the R3 crashed and restarted (bench
    // 27 Dec 2026). The machine is locked here; what is stopped is nothing.
    if (!spindles_ready) {
        static Spindles::Null none("NoSpindle");
        spindle = &none;
        Spindles::Spindle::publishToIsr(spindle);
    }

    poll_gpios();  // Initial poll to send events for initial pin states

    allChannels.ready();
    allChannels.deregistration(&startupLog);
    protocol_send_event(&startEvent);
    FwUpdate::setup_done();  // the self-test 60 s after a new firmware's first start checks this
}

// An exception out of the main loop (an assertion, std::bad_alloc when
// internal RAM ran out) used to put the machine in ConfigAlarm without
// stopping the motion already queued, and a second one at any later time -
// a week later - stalled the board for good (while (1) {}). Now it stops
// motion the way a reset does (Stepper::reset() and an alarm if it was
// moving: the job cannot be trusted past that point), says why, and runs
// on. Only repeated failures (3 within a minute) lock the machine in
// ConfigAlarm, which still answers and can be restarted.
static void loop_failed(const char* what) {
    static uint32_t first_ms = 0;
    static int      recent   = 0;
    uint32_t        now      = millis();
    if (recent == 0 || now - first_ms > 60000) {
        first_ms = now;
        recent   = 0;
    }
    ++recent;
    if (recent > 3) {
        delay_ms(1000);  // failing on every pass: no log storm, the board stays reachable
        return;
    }
    try {
        protocol_send_event(&rtResetEvent);  // first thing on the next pass
        if (recent >= 3) {
            log_config_error("Critical error in loop(): " << what << " (" << recent << " within a minute) - restart the controller");
        } else {
            log_error("Critical error in loop(): " << what << " - motion stopped");
        }
    } catch (...) {}
}

void loop() {
    vTaskPrioritySet(NULL, 2);
    try {
        // Start the main loop. Processes program inputs and executes them.
        // This can exit on a system abort condition, in which case loop()
        // is re-executed by an enclosing loop.  It can also exit via a
        // throw that is caught and handled below.
        protocol_main_loop();
    } catch (std::exception& ex) {
        loop_failed(ex.what());
    } catch (...) {
        loop_failed("unknown exception");
    }
}
#endif

void WEAK_LINK machine_init() {}

