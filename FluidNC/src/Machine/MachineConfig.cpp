// Copyright (c) 2021 -  Stefan de Bruijn
// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Driver/restart_log.h"  // restart_log_boot()
#include "Driver/isr_trace.h"    // isr_trace_boot()
#include "DpcPosition.h"         // DpcPosition::boot()
#include "MachineConfig.h"

#include "Kinematics/Kinematics.h"

#include "Motors/MotorDriver.h"
#include "Motors/NullMotor.h"

#include "Spindles/NullSpindle.h"
#include "ToolChangers/atc.h"
#include "Driver/Console.h"

#include "SettingsDefinitions.h"  // config_filename
#include "FileStream.h"

#include "Configuration/Parser.h"
#include "Configuration/ParserHandler.h"
#include "Configuration/Validator.h"
#include "Configuration/AfterParse.h"
#include "Config.h"  // ENABLE_*

#include "Driver/restart.h"
#include "CrashTrail.h"
#include "WdTrace.h"
#include "Driver/backtrace.h"
#ifdef ARDUINO_ARCH_ESP32
#    include "Driver/ram_guard.h"
#endif

#include <algorithm>
#include <cstdio>
#if __has_include(<esp_attr.h>)
#    include <esp_attr.h>  // RTC_NOINIT_ATTR
#endif
#include <cstring>
#include <atomic>
#include <memory>

Machine::MachineConfig* config;

// TODO FIXME: Split this file up into several files, perhaps put it in some folder and namespace Machine?

namespace Machine {
    void MachineConfig::group(Configuration::HandlerBase& handler) {
        // @config board
        // @default "None"
        // Descriptive text for the controller board, e.g. "ESP32 Dev Controller V4".
        // Informational only -- not validated against a list of known boards, and not
        // used to select behavior.
        handler.item("board", _board);

        // @config name
        // @default "None"
        // A basic description of the machine, e.g. "Router XYYZ 10V Spindle" -- shown in
        // startup/status messages.
        handler.item("name", _name);

        // @config meta
        // @default ""
        // @default_note empty
        // Free-form notes about the config file itself, e.g. "B. Dring 2022-03-15 Rev 2".
        handler.item("meta", _meta);

        handler.section("stepping", _stepping);

        // uart0: is allowed too: it takes UART0 (J7 on the dpCREATOR R3) away from the
        // console for a uart_channel (I/O expander); the console stays on USB.
        handler.sections("uart", 0, MAX_N_UARTS, false, _uarts);
        handler.sections("uart_channel", 1, MAX_N_UARTS, true, _uart_channels);

        // An RS485 Modbus RTU bus shared by a VFD spindle and Modbus I/O modules
        // (extenders: pinextN: modbus_io:). Optional.
        handler.section("modbus_bus", _modbus_bus);
#if MAX_N_I2SO
        // We currently support only one I2S bus
        handler.section("i2so", _i2so);
#endif
#if MAX_N_I2C
        handler.sections("i2c", 0, MAX_N_I2C, false, _i2c);
#endif
#if MAX_N_SPI
        // We currently support only one SPI bus
        handler.section("spi", _spi);
#endif

#if MAX_N_SDCARD
        handler.section("sdcard", _sdCard);
#endif

#if MAX_N_ETH
        handler.section("ethernet", _ethernet);
#endif

        handler.section("kinematics", _kinematics);
        handler.section("axes", _axes);

        handler.section("control", _control);
        handler.section("coolant", _coolant);
        handler.section("probe", _probe);
        handler.section("macros", _macros);
#if SUPPORT_PIN_EXTENDERS
        handler.section("extenders", _extenders);
#endif
        handler.section("start", _start);
        handler.section("parking", _parking);

        handler.section("user_outputs", _userOutputs);
        handler.section("user_inputs", _userInputs);

        ConfigurableModuleFactory::factory(handler);
        ATCs::ATCFactory::factory(handler);
        Spindles::SpindleFactory::factory(handler);
#if SUPPORT_LISTENERS
        Listeners::SysListenerFactory::factory(handler);
#endif

        // TODO: Consider putting these under a gcode: hierarchy level? Or motion control?

        // @config arc_tolerance_mm
        // @default 0.002
        // @tuning typical
        // Maximum deviation, in mm, allowed when tessellating G2/G3 arcs into straight-line
        // segments. Smaller values produce smoother arcs at the cost of more segments (and
        // therefore more planner/computation work). Rarely changed from the default.
        handler.item("arc_tolerance_mm", _arcTolerance, 0.001, 1.0);

        // @config junction_deviation_mm
        // @default 0.01
        // @tuning typical
        // Controls how aggressively the planner slows down at sharp corners between
        // consecutive moves (the Grbl-style "junction deviation" cornering algorithm).
        // Smaller values force more slowdown at corners; larger values allow faster
        // cornering at the cost of more deviation from the programmed path. Rarely changed
        // from the default -- see the planner source for the full derivation.
        handler.item("junction_deviation_mm", _junctionDeviation, 0.01, 1.0);

        // @config verbose_errors
        // @default true
        // @tuning typical
        // Includes descriptive text alongside the numeric error code in error responses.
        // Some GCode senders may not parse the extra text correctly.
        handler.item("verbose_errors", _verboseErrors);

        // @config report_inches
        // @default false
        // @tuning typical
        // Reports position and feed rate values in inches instead of millimeters. This
        // only affects reporting, not how input values in the GCode/config are interpreted.
        handler.item("report_inches", _reportInches);

        // @config enable_parking_override_control
        // @default false
        // @tuning typical
        // Enables the M56 GCode command, which lets a running program toggle the parking-
        // motion override on/off at runtime (M56 P0 disables parking, M56 P1 enables it).
        // This only gates whether M56 has any effect; start.deactivate_parking sets what
        // the override defaults to, and parking.enable is the separate switch for the
        // parking feature existing at all.
        handler.item("enable_parking_override_control", _enableParkingOverrideControl);

        // @config use_line_numbers
        // @default false
        // @tuning typical
        // When true, line numbers written into GCode as N<number> (e.g. N100) are tracked
        // and echoed back in status reports as Ln:100, so a report can be correlated with
        // the source line currently being executed. Reports Ln:0 when the GCode has no line
        // number information.
        handler.item("use_line_numbers", _useLineNumbers);

        // @config planner_blocks
        // @default 16
        // @tuning typical
        // Number of motion blocks held in the look-ahead planner buffer. Leave at the
        // default unless tuning for a special application.
        handler.item("planner_blocks", _planner_blocks, 10, 120);
    }

    // Crash restarts in a row (survives the restart in RTC memory).
#if __has_include(<esp_attr.h>)
    static RTC_NOINIT_ATTR uint32_t s_crash_magic;
    static RTC_NOINIT_ATTR uint32_t s_crash_streak;
#else
    static uint32_t s_crash_magic, s_crash_streak;
#endif

#ifdef DPC_WIRED_ONLY
    // The R3 / R3.1 has no Wi-Fi to fall back on, so the network must come up
    // whatever config.yaml says: no ethernet: section, no cs_pin in it, an
    // empty or faulty file, or the default config after a crash loop. The
    // W5500 is soldered to these pins (dpcreator_r3_w5500.yaml and
    // dpcreator_r3_1_w5500.yaml have the same ones). The login stays.
    // After a long crash loop it is left out: if the network itself is what
    // crashes, the USB port must still get a running controller.
    static constexpr uint32_t RESCUE_NET_MAX_STREAK = 6;

    void MachineConfig::rescue_ethernet() {
        static bool tried = false;  // afterParse() also runs after each $/...=
        if (tried || (_ethernet && _ethernet->_cs.defined())) {
            return;
        }
        tried = true;
        if (s_crash_streak >= RESCUE_NET_MAX_STREAK) {
            log_error("Network off: " << s_crash_streak << " crashes in a row. Use the USB port");
            return;
        }
        try {
            // All or nothing: a pin that something else in the config uses
            // throws, and then the config stays as it is. Pins that are not
            // kept are free again when these go out of scope.
            Pin cs    = Pin::create("gpio.14");
            Pin intr  = Pin::create("gpio.9");
            Pin sck   = _spi->_sck.defined() ? Pin() : Pin::create("gpio.12");
            Pin mosi  = _spi->_mosi.defined() ? Pin() : Pin::create("gpio.11");
            Pin miso  = _spi->_miso.defined() ? Pin() : Pin::create("gpio.13");
            Pin sd_cs = _sdCard->has_cs() ? Pin() : Pin::create("gpio.10");
            if (!_ethernet) {
                _ethernet = new EthPhy();
            }
            _ethernet->_cs           = std::move(cs);
            _ethernet->_int          = std::move(intr);
            _ethernet->_phy_type     = EthPhy::W5500;
            _ethernet->_frequency_hz = 8000000;
            if (!_spi->_sck.defined()) {
                _spi->_sck = std::move(sck);
            }
            if (!_spi->_mosi.defined()) {
                _spi->_mosi = std::move(mosi);
            }
            if (!_spi->_miso.defined()) {
                _spi->_miso = std::move(miso);
            }
            if (sd_cs.defined()) {
                // A card in the slot shares the bus: keep it deselected.
                gpio_mode(10, true, false, true, false, false);
            }
            log_warn("config.yaml has no usable ethernet: section. Network started on the board's own pins, so the controller stays reachable");
        } catch (std::exception& ex) {
            log_error("No ethernet: section, and the board's network pins are used by something else: " << ex.what());
        }
    }
#endif

    void MachineConfig::afterParse() {
        if (_axes == nullptr) {
            log_info("Axes: using defaults");
            _axes = new Axes();
        }

        if (_coolant == nullptr) {
            _coolant = new CoolantControl();
        }

        if (_kinematics == nullptr) {
            _kinematics = new Kinematics();
        }

        if (_probe == nullptr) {
            _probe = new Probe();
        }

        if (_userOutputs == nullptr) {
            _userOutputs = new UserOutputs();
        }

        if (_userInputs == nullptr) {
            _userInputs = new UserInputs();
        }

#if MAX_N_SDCARD
        if (_sdCard == nullptr) {
            _sdCard = new SDCard();
        }
#endif

#if MAX_N_SPI
        if (_spi == nullptr) {
            _spi = new SPIBus();
        }
#endif

        if (_stepping == nullptr) {
            _stepping = new Stepping();
        }

        // We do not auto-create an I2SO bus config node
        // Only if an i2so section is present will config->_i2so be non-null

        if (_control == nullptr) {
            _control = new Control();
        }

        if (_start == nullptr) {
            _start = new Start();
        }

        if (_parking == nullptr) {
            _parking = new Parking();
        }

        auto& spindles = Spindles::SpindleFactory::objects();
        if (spindles.size() == 0) {
            spindles.push_back(new Spindles::Null("NoSpindle"));
            //            Spindles::SpindleFactory::add(new Spindles::Null());
        }

        std::sort(spindles.begin(), spindles.end(), [](Spindles::Spindle* s1, Spindles::Spindle* s2) { return s1->_tool < s2->_tool; });

        // Precaution in case the full spindle initialization does not happen
        // due to a configuration error. Only at the start: this also runs after
        // every "$/...=" while the machine is on (WebUI Tuning), and it then
        // selected the first spindle behind the back of the g-code parser: the
        // tool and its length stayed, but M3 started the other spindle.
        // (Bench soaks, Dec 2026: ToolIn of the VFD went from 0 to 2, T-r3-021.)
        if (std::find(spindles.begin(), spindles.end(), spindle) == spindles.end()) {
            spindle = spindles[0];
        }

        int32_t last_tool = -1;
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (last_tool == -1 && s->_tool != 0) {  // first must be 0
                log_warn(s->name() << " spindle set to tool 0");
                s->_tool = 0;
            } else if (s->_tool <= last_tool) {
                s->_tool = last_tool + 100;
                log_warn(s->name() << " spindle tool set to:" << s->_tool);
            }
            last_tool = s->_tool;
        }

        if (_macros == nullptr) {
            _macros = new Macros();
        }

#ifdef DPC_WIRED_ONLY
        rescue_ethernet();
#endif
    }

    const char defaultConfig[] = "name: Default (Test Drive)\nboard: None\n";

    // Only crashes soon after boot make a crash loop. A crash after the
    // machine had run a while is not one: 24844021 crashed in the step ISR
    // after 2.5 h, 21 min and 84 min, and the third of those booted on the
    // default config with no network (Ethernet and the pendant gone).
    static const uint32_t CRASH_LOOP_RAN_S = 120;

    static uint32_t crash_streak_update(uint32_t ran_s) {
        const uint32_t MAGIC  = 0xC0A5F00D;
        uint32_t       streak = 0;
        if (restart_was_panic()) {
            bool soon = ran_s == 0 || ran_s < CRASH_LOOP_RAN_S;  // 0: unknown, count it
            streak    = (soon && s_crash_magic == MAGIC && s_crash_streak < 100) ? s_crash_streak + 1 : 1;
        }
        s_crash_magic  = MAGIC;
        s_crash_streak = streak;
        return streak;
    }

    void MachineConfig::load() {
        // After a crash the config file used to be skipped right away, so one
        // crash at runtime left the machine on the default config (WiFi AP,
        // no Ethernet, no pendant) until the next manual reset. Now only a
        // crash loop - 3 crash restarts in a row - falls back to the default
        // config; a single crash restarts normally (the backtrace is logged
        // and $Crash reports it).
        crash_trail_boot();  // last commands of the previous run, if it crashed
        wd_boot();           // task watchdog report of the previous run, if any
#ifdef ARDUINO_ARCH_ESP32
        ram_guard_init();    // internal RAM reserve + the previous run's RAM numbers
#endif
        restart_log_boot();   // persistent history: why, how long it ran, a crash stays unread until $Crash/Clear
        uint32_t ran_s  = restart_log_count() ? restart_log_get(0)->ran_s : 0;  // the run that just ended
        uint32_t streak = crash_streak_update(ran_s);
        isr_trace_boot();     // the step interrupt's trace of the run before (isr_trace.h)
        DpcPosition::boot();  // every axis: the position counts from power-up
        if (streak > 0) {
            log_error("Restarted after a crash (" << streak << " in a row, ran " << ran_s << " s)");
            backtrace_t bt;
            if (backtrace_get(&bt)) {
                char buf[16];
                snprintf(buf, sizeof(buf), "0x%08x", bt.pc);
                log_error("Previous crash backtrace (PC=" << buf << " cause=" << bt.exccause << "):");
                std::string btLine = "Backtrace:";
                for (size_t i = 0; i < bt.num_addresses; i++) {
                    snprintf(buf, sizeof(buf), " 0x%08x", bt.addresses[i]);
                    btLine += buf;
                    btLine += ":0x00000000";
                }
                log_error(btLine.c_str());
            }
            for (int i = 0; i < wd_report_count(); i++) {
                log_error("Watchdog: " << wd_report_line(i));
            }
            if (isr_trace_kept()) {
                log_error(isr_trace_report(0));
                log_error(isr_trace_report(1));
                log_error(isr_trace_report(2));
            } else {
                log_error("ISR trace: not kept over the restart");
            }
        }
        if (streak >= 3) {
            log_error("Skipping configuration file: " << streak << " crashes within " << CRASH_LOOP_RAN_S << " s of boot in a row");
            log_info("Using default configuration");
            load_yaml(defaultConfig);
            set_state(State::ConfigAlarm);
        } else {
            load_file(config_filename->get());
        }
    }

    void MachineConfig::load_file(const std::string_view filename) {
        try {
            FileStream file(std::string { filename }, "rb", LocalFS);

            auto filesize = file.size();
            if (filesize <= 0) {
                log_config_error("Configuration file:" << filename << " is empty");
                load_yaml("");
                return;
            }

            auto buffer      = std::make_unique<char[]>(filesize + 1);
            buffer[filesize] = '\0';
            auto actual      = file.read(buffer.get(), filesize);
            if (actual != filesize) {
                log_config_error("Configuration file:" << filename << " read error - expected " << filesize << " got " << actual);
                return;
            }
            log_info("Configuration file:" << filename);
            load_yaml(std::string_view { buffer.get(), filesize });
        } catch (...) {
            log_config_error("Cannot open configuration file:" << filename);
            log_info("Using default configuration");
            load_yaml(defaultConfig);
            set_state(State::ConfigAlarm);
        }
    }

    void MachineConfig::load_yaml(std::string_view input) {
        try {
            try {
                Configuration::Parser        parser(input);
                Configuration::ParserHandler handler(parser);

                // instance() is by reference, so we can just get rid of an old instance and
                // create a new one here:
                {
                    auto& machineConfig = instance();
                    if (machineConfig != nullptr) {
                        delete machineConfig;
                    }
                    machineConfig = new MachineConfig();
                }
                config = instance();

                handler.enterSection("machine", config);

                log_debug("Running after-parse tasks");
            } catch (std::exception& ex) {
                // Log exception:
                log_config_error("Configuration parse error: " << ex.what());
            }

            try {
                Configuration::AfterParse afterParse;
                config->afterParse();
                config->group(afterParse);
            } catch (std::exception& ex) {
                // Log exception:
                log_config_error("Configuration after-parse error: " << ex.what());
            }

            try {
                log_debug("Checking configuration");

                Configuration::Validator validator;
                config->validate();
                config->group(validator);

                // log_info("Heap size after configuration load is " << uint32_t(xPortGetFreeHeapSize()));
            } catch (std::exception& ex) {
                // Log exception:
                log_config_error("Configuration validation error: " << ex.what());
            }

        } catch (...) {
            // Get rid of buffer and return
            log_config_error("Unknown error while processing config file");
        }

        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    MachineConfig::~MachineConfig() {
        delete _axes;
#if MAX_N_I2SO
        delete _i2so;
#endif
        delete _coolant;
        delete _probe;
#if MAX_N_SDCARD
        delete _sdCard;
#endif
#if MAX_N_ETH
        delete _ethernet;
#endif
#if MAX_N_SDCARD
        delete _spi;
#endif
        delete _control;
        delete _macros;
    }
}
