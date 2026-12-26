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
#include "Serial.h"  // allChannels
#include "Settings.h"
#include "Spindles/Spindle.h"
#include "State.h"
#include "Stepper.h"  // buffered_us()
#include "ToolChangers/atc.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {
    const char*    KEY   = "ToolMemory";
    const uint32_t MAGIC = 0x314C4F54;  // "TOL1"

    const int MAX_SPINDLES = 6;
    struct In {
        uint32_t spindle = 0;  // hash of its name in config.yaml; 0: free
        int32_t  tool    = -1;
        int32_t  has_len = 0;  // the tool offset kept for it (Spindle::_kept)
        float    tlo[3]     = { 0, 0, 0 };
        float    applied[3] = { 0, 0, 0 };
        float    offset[3]  = { 0, 0, 0 };
    };

    struct Mem {
        uint32_t magic    = MAGIC;
        int32_t  current  = -1;  // in the spindle; -1: never told
        int32_t  selected = 0;   // last T
        float    tlo[3]   = { 0, 0, 0 };
        float    applied[3] = { 0, 0, 0 };  // of that, taken from the spindle's offset_mm; NAN: not known
        float    offset[3]  = { 0, 0, 0 };  // that spindle's offset_mm then: config.yaml may change
        int32_t  has_ref  = 0;  // the tool setter's reference (machine Z), atc_manual
        float    ref      = 0;
        int32_t  wcs      = 0;                       // the active work area: 0..8, G54..G59.3
        float    g92[6]   = { 0, 0, 0, 0, 0, 0 };
        uint32_t active   = 0;      // the selected spindle, for when it has no tool
        In       in[MAX_SPINDLES];  // the tool in each spindle
    };
    Mem  _mem;
    bool _ready      = false;  // init() ran
    bool _known      = false;  // _mem holds something: not the first start with this firmware
    bool _dirty      = false;
    bool _refPending = false;  // the reference waits for homing: it is a machine position
    enum class St { Wait, Running, Done } _st = St::Wait;
    uint32_t _restarts = UINT32_MAX;
    Macro    _macro { "tool memory" };

    uint32_t name_hash(const char* s) {
        uint32_t h = 2166136261u;  // FNV-1a
        for (; *s; ++s) h = (h ^ uint8_t(*s)) * 16777619u;
        return h ? h : 1;
    }

    float offset_of(Spindles::Spindle* s, int i) { return s && i < int(Machine::Axes::_numberAxis) ? s->offsetAxis(i) : 0.0f; }

    // The entry of this spindle, a new one if it has none
    In& entry(Mem& m, Spindles::Spindle* s) {
        const uint32_t h    = name_hash(s->name());
        In*            slot = nullptr;
        for (auto& i : m.in) {
            if (i.spindle == h) slot = &i;
        }
        for (auto& i : m.in) {
            if (!slot && !i.spindle) slot = &i;
        }
        if (!slot) {  // six other names: from spindles no longer in config.yaml
            for (int k = 1; k < MAX_SPINDLES; k++) m.in[k - 1] = m.in[k];
            slot = &m.in[MAX_SPINDLES - 1];
        }
        if (slot->spindle != h) {
            *slot         = In();
            slot->spindle = h;
        }
        return *slot;
    }

    // The lengths of the tools in the spindles that are not selected
    void keep_lengths(Mem& m) {
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (s == spindle || !s->_kept) continue;
            In& e     = entry(m, s);
            e.has_len = 1;
            memcpy(e.tlo, s->_kept_tlo, sizeof(e.tlo));
            memcpy(e.applied, s->_kept_applied, sizeof(e.applied));
            for (int i = 0; i < 3; i++) e.offset[i] = offset_of(s, i);
        }
    }

    void restore_kept() {
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (s == spindle) continue;
            s->_kept    = false;
            const In& e = entry(_mem, s);
            if (!e.has_len) continue;
            for (int i = 0; i < 3; i++) {
                const bool same     = e.offset[i] == offset_of(s, i);  // else: offset_mm was changed
                s->_kept_applied[i] = same ? e.applied[i] : -offset_of(s, i);
                s->_kept_tlo[i]     = e.tlo[i] + s->_kept_applied[i] - e.applied[i];
            }
            s->_kept = true;
        }
    }

    Spindles::Spindle* by_hash(uint32_t h) {
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (name_hash(s->name()) == h) return s;
        }
        return nullptr;
    }

    std::atomic<Spindles::Spindle*> _takeOut { nullptr };

    void do_take_out(Spindles::Spindle* s) {
        if (s == spindle) {
            gc_tool_out();
        } else {
            for (int i = 0; i < 3; i++) s->_kept_tlo[i] = s->_kept_applied[i] = -offset_of(s, i);
            s->_kept = true;
        }
        if (s->changer()) s->changer()->tool_out();
        entry(_mem, s).tool = ToolMemory::EMPTY;
        _dirty              = true;
        allChannels.print((std::string("[MSG:ToolIn:") + s->name() + ":-1]\n").c_str());
    }

    int n_g92() { return Machine::Axes::_numberAxis < 6 ? int(Machine::Axes::_numberAxis) : 6; }

    bool standing_still() { return plan_get_current_block() == nullptr && Stepper::buffered_us() == 0; }

    // The tool changer, also while the laser is selected
    ATCs::ATC* changer() {
        if (spindle && spindle->changer()) return spindle->changer();
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (s->changer()) return s->changer();
        }
        return nullptr;
    }

    void save() {
        if (nvs.set_blob(KEY, &_mem, sizeof(_mem))) {
            log_error("Tool memory: not saved");  // true = failure
        }
    }

    // The commands that bring the tool back; empty: it is there already.
    std::string restore_commands() {
        std::string        g;
        bool               m61 = false;
        const int          wcs    = int(gc_state.modal.coord_select) - int(CoordIndex::G54);
        if (wcs != _mem.wcs && coords[CoordIndex::G54 + _mem.wcs]) g += std::string(JobSetup::wcs_name(_mem.wcs)) + "\n";
        Spindles::Spindle* want   = _mem.current >= 0 ? JobCheck::spindle_for_tool(uint32_t(_mem.current)) : nullptr;
        if (want && (want != spindle || gc_state.current_tool != _mem.current)) {
            m61 = true;
            g += "M61 Q" + std::to_string(_mem.current) + "\n";
        }
        const int now = m61 ? int(_mem.current) : int(gc_state.selected_tool);
        if (now != _mem.selected) g += "T" + std::to_string(_mem.selected) + "\n";
        return g;
    }

    // The tool length, with the tool's spindle selected. Directly: G43.1 would
    // turn that spindle's own offset into a length and keep it for the next one.
    void restore_length() {
        float now[3], applied[3];
        gc_get_tool_offset(now, applied);  // applied: what this spindle has
        for (int i = 0; i < 3; i++) {
            const float offset = i < int(Machine::Axes::_numberAxis) && spindle ? spindle->offsetAxis(axis_t(i)) : 0.0f;
            if (!std::isfinite(_mem.applied[i])) {
                // from a job's record: the sum only, with this spindle's offset in it
            } else if (_mem.offset[i] == offset) {
                applied[i] = _mem.applied[i];
            } else {
                _mem.tlo[i] += applied[i] - _mem.applied[i];  // offset_mm was changed: the length plus the new one
            }
            _mem.applied[i] = applied[i];
            _mem.offset[i]  = offset;
        }
        gc_set_tool_offset(_mem.tlo, applied);
        restore_kept();
    }

    // What the g-code parser has now. true: it differs from what we remember.
    bool track() {
        Mem m      = _mem;
        m.current  = gc_state.current_tool;
        m.selected = int32_t(gc_state.selected_tool);
        gc_get_tool_offset(m.tlo, m.applied);
        for (int i = 0; i < 3 && i < int(Machine::Axes::_numberAxis); i++) m.offset[i] = spindle ? spindle->offsetAxis(axis_t(i)) : 0.0f;
        if (!Job::active()) {  // what a job selects is the job's own
            m.wcs = int(gc_state.modal.coord_select) - int(CoordIndex::G54);
            for (int i = 0; i < n_g92(); i++) m.g92[i] = gc_state.coord_offset[i];
        }
        // Not while a changer works: the new spindle is selected, the tool number
        // is still the one in the other spindle.
        if (m.current >= 0 && JobCheck::spindle_for_tool(uint32_t(m.current)) == spindle) entry(m, spindle).tool = m.current;
        m.active = spindle ? name_hash(spindle->name()) : 0;
        keep_lengths(m);
        const bool tool = m.current != _mem.current;
        const bool diff = tool || m.selected != _mem.selected || memcmp(m.tlo, _mem.tlo, sizeof(m.tlo)) != 0 ||
                          memcmp(m.applied, _mem.applied, sizeof(m.applied)) != 0 ||
                          memcmp(m.offset, _mem.offset, sizeof(m.offset)) != 0 || m.wcs != _mem.wcs || m.active != _mem.active ||
                          memcmp(m.g92, _mem.g92, sizeof(m.g92)) != 0 || memcmp(m.in, _mem.in, sizeof(m.in)) != 0;
        if (tool && m.current == 0 && spindle && spindle->changer()) _refPending = false;  // M6 T0 forgets the reference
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
        _known = ok;
    }
    _refPending = _mem.has_ref != 0;
    _ready      = true;
}

void ToolMemory::from_job(int tool, const float* tlo) {
    if (_mem.current < 0) {  // no tool in: the record then has the spindle's own number
        for (const auto& i : _mem.in) {
            if (i.spindle && i.spindle == _mem.active && i.tool == EMPTY) return;
        }
    }
    if (_mem.current == tool && memcmp(_mem.tlo, tlo, sizeof(_mem.tlo)) == 0) return;
    if (_mem.current != tool) _mem.selected = tool;
    _mem.current = tool;
    memcpy(_mem.tlo, tlo, sizeof(_mem.tlo));
    for (float& a : _mem.applied) a = NAN;
    _known = true;
    _dirty = true;
}

int ToolMemory::tool_in(Spindles::Spindle* s) {
    if (!s) return -1;
    if (s == spindle && gc_state.current_tool >= 0 && restored()) return gc_state.current_tool;  // newer than the last poll
    const uint32_t h = name_hash(s->name());
    for (const auto& i : _mem.in) {
        if (i.spindle == h) return i.tool;
    }
    return -1;
}

void ToolMemory::take_out(Spindles::Spindle* s) {
    _takeOut = s;
}

void ToolMemory::set_work_area(int wcs) {
    if (wcs < 0 || wcs > 8 || _mem.wcs == wcs) return;
    _mem.wcs = wcs;
    _dirty   = true;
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
        if (!_known) {  // the first start with this firmware: what is set now
            _known = true;
            track();
            _dirty = true;
            _st    = St::Done;
            return;
        }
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
        if (_mem.current < 0) {  // the selected spindle has no tool: nothing for M61
            if (auto* s = by_hash(_mem.active)) gc_select_spindle(s);
        }
        std::string g = restore_commands();
        if (g.empty()) {
            restore_length();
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
        } else {
            restore_length();
        }
    }
    if (_refPending && bitnum_is_true(Machine::Homing::homed_since_boot(), Z_AXIS)) {
        _refPending = false;
        if (auto* c = changer()) c->set_reference(_mem.ref);
    }
    if (state_is(State::CheckMode)) return;  // nothing really changes there
    if (Spindles::Spindle* s = _takeOut.exchange(nullptr)) {
        if (state_is(State::Idle) && !Job::active()) do_take_out(s);
    }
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
