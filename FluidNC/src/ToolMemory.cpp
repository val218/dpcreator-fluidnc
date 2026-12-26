// ToolMemory.cpp - see ToolMemory.h
#include "ToolMemory.h"

#include "Driver/NVS.h"
#include "GCode.h"  // gc_state
#include "Job.h"
#include "JobCheck.h"  // spindle_for_tool()
#include "JobSetup.h"  // wcs_name()
#include "Logging.h"
#include "Machine/Axes.h"
#include "Machine/Homing.h"
#include "Machine/Macros.h"
#include "Planner.h"
#include "Protocol.h"  // protocol_restart_count()
#include "Settings.h"
#include "Spindles/Spindle.h"
#include "State.h"
#include "Stepper.h"  // buffered_us()
#include "ToolChangers/atc.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {
    const char*    KEY   = "ToolMemory";
    const uint32_t MAGIC = 0x314C4F54;  // "TOL1"

    struct Mem {
        uint32_t magic    = MAGIC;
        int32_t  current  = -1;  // in the spindle; -1: never told
        int32_t  selected = 0;   // last T
        float    tlo[3]   = { 0, 0, 0 };
        int32_t  has_ref  = 0;  // the tool setter's reference (machine Z), atc_manual
        float    ref      = 0;
        int32_t  wcs      = 0;                       // the active work area: 0..8, G54..G59.3
        float    g92[6]   = { 0, 0, 0, 0, 0, 0 };
    };
    Mem  _mem;
    bool _ready      = false;  // init() ran
    bool _dirty      = false;
    bool _refPending = false;  // the reference waits for homing: it is a machine position
    enum class St { Wait, Running, Done } _st = St::Wait;
    uint32_t _restarts = UINT32_MAX;
    Macro    _macro { "tool memory" };

    int n_axes() { return Machine::Axes::_numberAxis < 3 ? int(Machine::Axes::_numberAxis) : 3; }

    int n_g92() { return Machine::Axes::_numberAxis < 6 ? int(Machine::Axes::_numberAxis) : 6; }

    bool standing_still() { return plan_get_current_block() == nullptr && Stepper::buffered_us() == 0; }

    ATCs::ATC* changer() { return spindle ? spindle->changer() : nullptr; }

    void save() {
        if (nvs.set_blob(KEY, &_mem, sizeof(_mem))) {
            log_error("Tool memory: not saved");  // true = failure
        }
    }

    // The commands that bring the tool back; empty: it is there already.
    std::string restore_commands() {
        std::string        g;
        bool               m61 = false;
        float              tlo[3] = { 0, 0, 0 };
        const int          n      = n_axes();
        const int          wcs    = int(gc_state.modal.coord_select) - int(CoordIndex::G54);
        if (wcs != _mem.wcs && coords[CoordIndex::G54 + _mem.wcs]) g += std::string(JobSetup::wcs_name(_mem.wcs)) + "\n";
        Spindles::Spindle* want   = _mem.current >= 0 ? JobCheck::spindle_for_tool(uint32_t(_mem.current)) : nullptr;
        for (int i = 0; i < n; i++) tlo[i] = gc_state.tool_length_offset[i];
        if (want && (want != spindle || gc_state.current_tool != _mem.current)) {
            m61 = true;
            g += "M61 Q" + std::to_string(_mem.current) + "\n";
            for (int i = 0; i < n; i++) tlo[i] = -want->offsetAxis(i);  // what selecting it sets
        }
        bool differs = false;
        for (int i = 0; i < n; i++) differs |= std::fabs(tlo[i] - _mem.tlo[i]) > 0.0005f;
        if (differs) {
            const float k = gc_state.modal.units == Units::Inches ? 1.0f / 25.4f : 1.0f;  // a G20 start-up line
            std::string w = "G43.1";
            for (int i = 0; i < n; i++) {
                char b[24];
                snprintf(b, sizeof(b), " %c%.5f", "XYZ"[i], _mem.tlo[i] * k);
                w += b;
            }
            g += w + "\n";
        }
        const int now = m61 ? int(_mem.current) : int(gc_state.selected_tool);
        if (now != _mem.selected) g += "T" + std::to_string(_mem.selected) + "\n";
        return g;
    }

    // What the g-code parser has now. true: it differs from what we remember.
    bool track() {
        Mem m      = _mem;
        m.current  = gc_state.current_tool;
        m.selected = int32_t(gc_state.selected_tool);
        for (int i = 0; i < n_axes(); i++) m.tlo[i] = gc_state.tool_length_offset[i];
        if (!Job::active()) {  // what a job selects is the job's own
            m.wcs = int(gc_state.modal.coord_select) - int(CoordIndex::G54);
            for (int i = 0; i < n_g92(); i++) m.g92[i] = gc_state.coord_offset[i];
        }
        const bool tool = m.current != _mem.current;
        const bool diff = tool || m.selected != _mem.selected || memcmp(m.tlo, _mem.tlo, sizeof(m.tlo)) != 0 || m.wcs != _mem.wcs ||
                          memcmp(m.g92, _mem.g92, sizeof(m.g92)) != 0;
        if (tool) _refPending = false;  // a change since: the changer has its own state again
        if (diff) _mem = m;
        return diff;
    }
}

void ToolMemory::init() {
    Mem    m;
    size_t len = sizeof(m);
    if (!nvs.get_blob(KEY, &m, &len) && len == sizeof(m) && m.magic == MAGIC && m.current >= -1 && m.selected >= 0 && m.wcs >= 0 &&
        m.wcs <= 8) {
        bool ok = std::isfinite(m.ref);
        for (float v : m.tlo) ok = ok && std::isfinite(v);
        for (float v : m.g92) ok = ok && std::isfinite(v);
        if (ok) _mem = m;
    }
    _refPending = _mem.has_ref != 0;
    _ready      = true;
}

void ToolMemory::from_job(int tool, const float* tlo) {
    if (_mem.current == tool && memcmp(_mem.tlo, tlo, sizeof(_mem.tlo)) == 0) return;
    if (_mem.current != tool) _mem.selected = tool;
    _mem.current = tool;
    memcpy(_mem.tlo, tlo, sizeof(_mem.tlo));
    _dirty = true;
}

int ToolMemory::work_area() {
    return _mem.wcs;
}

bool ToolMemory::restored() {
    return !_ready || (_st == St::Done && _restarts == protocol_restart_count());
}

void ToolMemory::poll() {
    if (!_ready) return;
    const uint32_t restarts = protocol_restart_count();
    if (restarts != _restarts) {  // a start or a reset cleared the tool
        _restarts = restarts;
        _st       = St::Wait;
    }
    if (_st == St::Wait) {
        if (!state_is(State::Idle) || Job::active()) return;
        // G92 has no command that sets the offset itself: directly
        bool g92 = false;
        for (int i = 0; i < n_g92(); i++) {
            g92 |= gc_state.coord_offset[i] != _mem.g92[i];
            gc_state.coord_offset[i] = _mem.g92[i];
        }
        if (g92) {
            coords[CoordIndex::G92]->set(gc_state.coord_offset);
            gc_ngc_changed(CoordIndex::G92);
            gc_wco_changed();
        }
        std::string g = restore_commands();
        if (g.empty()) {
            _st = St::Done;
        } else {
            log_info("Remembered: T" << (_mem.current >= 0 ? _mem.current : _mem.selected) << ", " << JobSetup::wcs_name(_mem.wcs));
            _st = St::Running;
            _macro.set(g);
            _macro.run(nullptr);
        }
        return;
    }
    if (_st == St::Running) {
        if (Job::active() || !state_is(State::Idle)) return;
        _st = St::Done;
        if (_mem.current >= 0 && gc_state.current_tool != _mem.current) {
            log_error("Tool memory: T" << _mem.current << " could not be selected again - tell the R3 which tool is in the spindle");
        }
    }
    if (_refPending && bitnum_is_true(Machine::Homing::homed_since_boot(), Z_AXIS)) {
        _refPending = false;
        if (auto* c = changer()) c->set_reference(_mem.ref);
    }
    if (state_is(State::CheckMode)) return;  // nothing really changes there
    if (track()) _dirty = true;
    if (_dirty && standing_still()) {
        _dirty = false;
        if (!_refPending) {
            float z      = 0;
            auto* c      = changer();
            _mem.has_ref = c && c->get_reference(z);
            _mem.ref     = _mem.has_ref ? z : 0;
        }
        save();
    }
}
