// Copyright (c) 2020 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include <atomic>
#include <cstdint>

#include "SpindleDatatypes.h"
#include "Machine/Macros.h"
#include "Configuration/Configurable.h"
#include "Configuration/GenericFactory.h"
#include "GCode.h"  // MaxToolNumber
#include "Module.h"
#include "ToolChangers/atc.h"

// ===============  No floats! ===========================
// ================ NO FLOATS! ==========================

namespace Spindles {
    class Spindle;
    using SpindleList = std::vector<Spindle*>;

    // This is the base class. Do not use this as your spindle
    class Spindle : public Configuration::Configurable {
    private:
        const char* _name;
        std::string _atc_info = "";

        // _zero_speed_with_disable forces speed to 0 when disabled
        bool _zero_speed_with_disable = false;

    protected:
        ATCs::ATC* _atc       = nullptr;
        uint32_t   _last_tool = 0;

    public:
        // _disable_with_zero_speed forces a disable when speed is 0
        bool _disable_with_zero_speed = false;

        Spindle(const char* name) : _name(name) {}

        Spindle(const Spindle&)            = delete;
        Spindle(Spindle&&)                 = delete;
        Spindle& operator=(const Spindle&) = delete;
        Spindle& operator=(Spindle&&)      = delete;

        bool     _defaultedSpeeds;
        uint32_t offSpeed() { return _speeds[0].offset; }
        uint32_t maxSpeed();
        uint32_t mapSpeed(SpindleState state, SpindleSpeed speed);
        void     setupSpeeds(uint32_t max_dev_speed);
        void     shelfSpeeds(SpindleSpeed min, SpindleSpeed max);
        void     linearSpeeds(SpindleSpeed maxSpeed, float maxPercent);

        // Make s the spindle the step ISR drives (sets s->_isr_fn, then spindle_isr).

        static void publishToIsr(Spindle* s);

        static void switchSpindle(uint32_t new_tool, SpindleList spindles, Spindle*& spindle, bool& stop_spindle, bool& new_spindle);

        void         spindleDelay(SpindleState state, SpindleSpeed speed) { spindleDelay(state, speed, _current_state); }
        void         spindleDelay(SpindleState state, SpindleSpeed speed, SpindleState from);  // from: what it did before
        virtual void init() = 0;  // not in constructor because this also gets called when $$ settings change
        virtual void init_atc();
        std::string  atc_info() { return _atc_info; };

        // The only way to switch a spindle. On is refused in an alarm and while
        // the E-stop is pressed (protocol_outputs_locked), whoever asks: a line
        // that was waiting, an override, the end of a hold (T-r3-034).
        void setState(SpindleState state, uint32_t speed);
        // In setState(), waiting for the speed or for the stop (protocol task)
        static bool changing() { return _changing > 0; }
        // Off now, without waiting for it to stand still: an alarm or a reset
        // does not wait, and takes no other command, before everything is off.
        void offNow();

        // Switched off by setState() or offNow() and not on again. The step ISR
        // leaves it alone then: it wrote the enable pin and speed from the
        // program's M3 with every motion, so the lift of parking: and the
        // handwheel rewind started a spindle that the door or the operator had
        // stopped. Not for a laser, its power comes from the ISR.
        static std::atomic<bool> isr_hands_off;
        void setHandsOff(bool off);

    protected:
        // What the spindle type does for setState()
        virtual void applyState(SpindleState state, uint32_t speed) = 0;
        static int   _changing;
        static bool  _no_wait;  // in offNow(): no spin-down delay, no speed sync

    public:
        SpindleState   get_state() { return _current_state; };
        void           stop() { setState(SpindleState::Disable, 0); }
        virtual void   config_message() = 0;
        virtual bool   isRateAdjusted();
        virtual bool   burns() { return isRateAdjusted(); }  // a laser, a torch: never on while the axes stand in an alarm
        virtual tool_t get_current_tool_num() { return _current_tool; }
        // channel: the channel whose command line (M6, M61) triggered this
        // call, threaded down to a macro/ATC that may run asynchronously so
        // that command's ack can be deferred to the macro's completion
        // instead of being sent immediately (FluidNC issue #1862). Returns
        // true if a macro/job was actually started -- the caller must know
        // this to decide whether to return Error::Deferred.
        virtual bool tool_change(uint32_t tool_number, bool pre_select, bool set_tool, Channel* channel = nullptr);

        virtual void setSpeedfromISR(uint32_t dev_speed) = 0;

        // Reaching setSpeedfromISR() through the vtable is not safe from the
        // step ISR: vtables are linked into flash, and the ISR can run while
        // the flash cache is disabled.  Any class that overrides
        // setSpeedfromISR() must also override this, returning an IRAM_ATTR
        // thunk that calls its own version non-virtually.  Stepper uses the
        // cached pointer, refreshed whenever the active spindle changes.
        using IsrSpeedFn = void (*)(Spindle*, uint32_t);
        virtual IsrSpeedFn isr_speed_fn() = 0;

        // This object's own thunk, stored in the object itself (set by
        // switchSpindle before the object is handed to the step ISR). The ISR
        // reads one pointer (spindle_isr) and calls its _isr_fn, so the
        // function and the object it is given always belong together. Before,
        // the ISR read the spindle and the thunk from two separate globals;
        // a mismatch (VFD object, PWM thunk) made the PWM thunk dispatch
        // through the VFD's vtable and jump to address 0 (bench R3, 17 Dec
        // 2026: PC 0x0, ExcCause 20, in pwm_speed_thunk).
        // Spindle objects must stay in internal RAM: the ISR reads them while
        // the flash/PSRAM cache can be off. They are made at config load on
        // the main task, where new still means internal RAM.
        IsrSpeedFn _isr_fn = nullptr;

        void spinDown() { setState(SpindleState::Disable, 0); }

        bool                  is_reversable;
        volatile SpindleState _current_state = SpindleState::Unknown;
        volatile SpindleSpeed _current_speed = 0;

        // scaler units are ms/rpm * 2^16.
        // The computation is deltaRPM * scaler >> 16
        uint32_t _spinup_ms   = 0;

        static constexpr uint32_t SPINUP_MISSING  = UINT32_MAX;  // only while config.yaml is read
        bool                      _delays_read    = false;
        bool                      _spinup_missing = false;  // refused to start, see check_spinup()
        void                      check_spinup();
        // Runs up to one speed whatever S says: a relay. Its start always takes
        // the whole time. With an enable pin it also turns at S0 (M3 without S).
        virtual bool              fixedSpeed() { return false; }
        virtual bool              turnsAtZero() { return false; }
        virtual bool              measuresSpeed() { return false; }  // a drive that reports its speed: waited for, not timed
        uint32_t _spindown_ms = 0;

        int32_t _tool = 0;

        std::vector<Configuration::speedEntry> _speeds;

        bool _off_on_alarm = false;

        Macro       _m6_macro;
        Macro       _m6_run { "m6_macro" };  // it plus the line that tells which tool is in now
        std::string _atc_name = "";

        // dpCREATOR: exact tool numbers for this spindle ("2" or "2 9") and the
        // position of its tool point relative to the main spindle (X Y Z mm).
        std::string        _tools_str;
        // dpCREATOR: the tool offset (X Y Z) while another spindle is selected:
        // the length of the tool in this one, and the offset_mm in it.
        float _kept_tlo[3]     = { 0, 0, 0 };
        float _kept_applied[3] = { 0, 0, 0 };
        bool  _kept            = false;
        float _tool_len        = 0;  // saved length of the tool in it (ToolLen.h), 0: none
        std::vector<float> _offset = { 0.0f, 0.0f, 0.0f };
        bool               ownsTool(uint32_t tool);  // tool is in _tools_str
        // dpCREATOR: what M6 does on this spindle - atc (atc:), macro (m6_macro:), none
        ATCs::ATC*  changer() const { return _atc; }
        const char* changerKind() const { return _atc ? "atc" : (!_m6_macro._gcode.empty() ? "macro" : "none"); }
        bool               hasToolList();
        // offset_mm, for Z with the saved length of its tool: a longer tool sits higher
        float              offsetAxis(int axis) { return (axis < (int)_offset.size() ? _offset[axis] : 0.0f) - (axis == 2 ? _tool_len : 0.0f); }

        // Name is required for the configuration factory to work.
        const char* name() { return _name; }
        // dpCREATOR: what the operator reads. name() is the section in
        // config.yaml: "Huanyang" is the protocol, not the machine's spindle.
        virtual const char* label() { return _name; }

        // Configuration handlers:
        void afterParse() override;

        void group(Configuration::HandlerBase& handler) override {
            // Shared field set every spindle type (PWM, Laser, 0-10V, ModbusVFD, etc.)
            // inherits via Spindle::group() -- annotated once here, not repeated per type.
            // spinup_ms/spindown_ms are NOT here -- see groupDelaySettings() below.

            // @config tool_num
            // @default 0
            // @tuning typical
            // Sets the tool-number range this spindle responds to for M6 Tn tool changes.
            // With a single spindle, the value doesn't matter (conventionally 0). With
            // multiple spindles, give each a distinct number -- ranges are implied by
            // relative order, e.g. a relay spindle at tool_num: 0 and a laser at
            // tool_num: 100 makes M6 T0-T99 select the relay and M6 T100+ select the laser.
            handler.item("tool_num", _tool, 0, MaxToolNumber);

            // @config tools
            // @default ""
            // @default_note empty
            // @tuning typical
            // dpCREATOR: exact tool numbers that select this spindle, separated by
            // spaces, e.g. tools: 2 makes M6 T2 select it while T1, T3... stay on the
            // tool_num spindle. A spindle with a tools: list is left out of the
            // tool_num ranges. Use it for a laser or a drag knife mounted next to the
            // router, with no tool changer needed.
            handler.item("tools", _tools_str, 0, 64);

            // @config offset_mm
            // @default 0 0 0
            // @ignore_drift a float list: { 0.0f, 0.0f, 0.0f } is written 0 0 0 in config.yaml
            // @tuning typical
            // dpCREATOR: where this spindle's tool point is relative to the main
            // spindle's (X Y Z in mm, e.g. a laser 42.5 mm right of and 18 mm behind
            // the router: 42.5 18 0). While it is selected the offset is applied like
            // a tool offset (G43.1), so work coordinates mean the laser spot: the same
            // job zero works for both. Z: focus height above the router's tool tip.
            handler.item("offset_mm", _offset);

            // @config speed_map
            // @default ""
            // @default_note empty
            // @tuning typical
            // Maps GCode S values to actual spindle speeds/PWM duty -- lets the S-to-speed
            // relationship be linearized or clamped to a minimum speed. See the wiki
            // documentation for the full syntax.  The default value is empty, which
            // automatically creates a typical speed map for the individual spindle type.
            handler.item("speed_map", _speeds);

            // @config off_on_alarm
            // @default false
            // @tuning typical
            // Turns the spindle off whenever an alarm occurs. Worth enabling with a safety
            // door in use, since the parking feature doesn't operate while in alarm state.
            handler.item("off_on_alarm", _off_on_alarm);

            // @config atc
            // @default ""
            // @default_note empty
            // @tuning typical
            // Names an atc_manual:/ATC section (defined elsewhere in the config) to
            // associate with this spindle for automatic tool changes.
            handler.item("atc", _atc_name);

            // @config m6_macro
            // @default ""
            // @default_note empty
            // @tuning typical
            // A macro (one config-file line, same syntax as macros:) to run for this
            // spindle's M6 tool change, instead of the built-in tool-change behavior.
            handler.item("m6_macro", _m6_macro);

            // @config s0_with_disable
            // @default false
            // @tuning typical
            // When true, an M5 (spindle off) also forces the speed signal to S0 (zero) --
            // by default the speed output stays at its last commanded value even during M5.
            handler.item("s0_with_disable", _zero_speed_with_disable);

            // @config disable_with_s0
            // @default false
            // @tuning typical
            // When true, commanding S0 (zero speed) also disables the spindle, the same as
            // M5 -- by default, only M5 itself disables it.
            handler.item("disable_with_s0", _disable_with_zero_speed);
        }

        // spinup_ms/spindown_ms only make sense for spindle types with a mechanical
        // ramp-up/down to wait out. Not called from group() itself -- subclasses that
        // want these fields call this explicitly (OnOff::group(), HBridge::group(),
        // VFDSpindle::group()); Laser/PlasmaSpindle simply never call it.
        void groupDelaySettings(Configuration::HandlerBase& handler) {
            // dpCREATOR: no default. With 0 the job cuts at once with a spindle
            // that does not turn yet; with 5 s a laser on PWM: burns that long
            // in one place (review of 72f49d78, 2 Jan 2027). Without the value
            // M3 and M4 are refused. Laser: and a drive that reports its speed
            // don't need it.
            const auto type = handler.handlerType();
            if (type == Configuration::HandlerType::Parser && !_delays_read) {
                _delays_read = true;
                _spinup_ms   = SPINUP_MISSING;
            }

            // @config spinup_ms
            // @default 0
            // @default_note must be written: without it M3 is refused (error:142). 0 for a laser on PWM:
            // @tuning typical
            // Time given for the spindle to reach the commanded RPM (per the speed
            // map) before the following GCode line executes. Proportional to the RPM
            // change -- a half-scale speed change only waits half of this value.
            if (_spinup_missing && type == Configuration::HandlerType::Generator) {
                // not written as 0: it would count as set after a save
            } else {
                _spinup_missing = _spinup_missing && !handler.writes("spinup_ms");
                handler.item("spinup_ms", _spinup_ms, 0, 60000);
            }

            // @config spindown_ms
            // @default 0
            // @tuning typical
            // Same as spinup_ms, but applied when the commanded RPM decreases.
            handler.item("spindown_ms", _spindown_ms, 0, 60000);

            if (type == Configuration::HandlerType::AfterParse) {
                check_spinup();
            }
        }

        // Virtual base classes require a virtual destructor.
        virtual ~Spindle() {}

    protected:
        tool_t _current_tool = 0;
    };

    using SpindleFactory = Configuration::GenericFactory<Spindle>;
}
extern Spindles::Spindle* spindle;

// The spindle the step ISR drives: published only by switchSpindle(), after
// the object's own _isr_fn is set. The ISR calls spindle_isr->_isr_fn(), so it
// never reads a vtable out of flash and never pairs an object with another
// spindle's function. Null before setup finishes.
extern std::atomic<Spindles::Spindle*> spindle_isr;
