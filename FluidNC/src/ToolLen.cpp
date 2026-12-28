// ToolLen.cpp - see ToolLen.h
#include "ToolLen.h"

#include "Channel.h"
#include "DpcPosition.h"
#include "Driver/NVS.h"
#include "GCode.h"
#include "Job.h"
#include "JobCheck.h"  // spindle_for_tool()
#include "Logging.h"
#include "Machine/Axes.h"
#include "Planner.h"
#include "Recovery.h"  // recov_wait_tool()
#include "Serial.h"    // allChannels
#include "Settings.h"  // coords
#include "Spindles/Spindle.h"
#include "State.h"
#include "Stepper.h"
#include "System.h"  // get_mpos()
#include "ToolLib.h"
#include "ToolMemory.h"

#include <Arduino.h>  // millis
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_heap_caps.h>
#include <strings.h>

namespace {
    const char*    KEY       = "ToolLen";
    const uint32_t MAGIC     = 0x314E4C54;  // "TLN1"
    const int      MAX_TOOLS = 64;          // as in the tool list
    const int      N_WCS     = 9;
    const float    MAX_LEN   = 500.0f;

    struct Entry {
        uint32_t spindle;  // hash of its name; 0: free
        int32_t  tool;
        uint32_t desc;  // hash of its description: another tool under the same number is not this one
        float    len;
    };
    struct Zero {
        uint32_t spindle;  // the spindle whose tool with a known length set it; 0: none
        float    z;        // the work zero then: any other value now was set in another way
    };
    struct Data {
        uint32_t magic;
        Entry    e[MAX_TOOLS];
        Zero     zero[N_WCS];
    };
    Data* _d     = nullptr;  // PSRAM, only when a length was saved
    bool  _dirty = false;

    // The request of a command: done by poll(), on the task that owns the g-code state
    enum class Req : uint8_t { None, Touch, Forget };
    std::atomic<Req> _req { Req::None };
    std::atomic<int> _reqTool { 0 };  // -1: all
    std::atomic<float> _reqZ { 0.0f };

    uint32_t hash(const char* s) {
        uint32_t h = 2166136261u;  // FNV-1a
        for (; *s; ++s) h = (h ^ uint8_t(*s)) * 16777619u;
        return h ? h : 1;
    }

    // Only a spindle whose tools are changed by hand
    bool by_hand(Spindles::Spindle* s) { return s && !s->isRateAdjusted() && strcmp(s->changerKind(), "none") == 0; }

    bool alloc() {
        if (_d) return true;
        _d = static_cast<Data*>(heap_caps_calloc(1, sizeof(Data), MALLOC_CAP_SPIRAM));
        if (_d) _d->magic = MAGIC;
        return _d != nullptr;
    }

    Entry* find(int tool) {
        if (!_d || tool < 0) return nullptr;
        for (auto& e : _d->e) {
            if (e.spindle && e.tool == tool) return &e;
        }
        return nullptr;
    }

    bool still_the_same(const Entry& e) { return e.desc == hash(toollib_name(uint32_t(e.tool)).c_str()); }

    // Its saved length, if it is this spindle's and still the same tool
    const Entry* valid(int tool, Spindles::Spindle* s) {
        const Entry* e = find(tool);
        return e && by_hand(s) && e->spindle == hash(s->name()) && still_the_same(*e) ? e : nullptr;
    }

    bool any(Spindles::Spindle* s) {
        if (!_d) return false;
        for (const auto& e : _d->e) {
            if (e.spindle && e.spindle == hash(s->name()) && still_the_same(e)) return true;
        }
        return false;
    }

    int active_wcs() { return int(gc_state.modal.coord_select) - int(CoordIndex::G54); }

    float work_z(int wcs) {
        float v[MAX_N_AXIS] = {};
        if (coords[CoordIndex::G54 + wcs]) coords[CoordIndex::G54 + wcs]->get(v);
        return v[Z_AXIS];
    }

    // Was this Z0 set with a tool of known length (in this spindle)?
    bool zero_known(int wcs, Spindles::Spindle* s) {
        if (!_d || wcs < 0 || wcs >= N_WCS) return false;
        const Zero& z = _d->zero[wcs];
        return z.spindle && z.spindle == hash(s->name()) && z.z == work_z(wcs);
    }

    // The tool that is in, or put in now: the one a job waits for
    int tool_of(Spindles::Spindle* s) {
        const int wait = recov_wait_tool();
        if (wait >= 0 && JobCheck::spindle_for_tool(uint32_t(wait)) == s) return wait;
        return ToolMemory::tool_in(s);
    }

    void save() {
        // A flash write from internal RAM; the table itself is in PSRAM
        void* p = heap_caps_malloc(sizeof(Data), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!p) {
            log_error("Tool lengths: not saved (memory)");
            return;
        }
        memcpy(p, _d, sizeof(Data));
        if (nvs.set_blob(KEY, p, sizeof(Data))) log_error("Tool lengths: not saved");  // true = failure
        heap_caps_free(p);
    }

    void say_err(const char* why) { allChannels.print((std::string("[MSG:ToolErr:") + why + "]\n").c_str()); }

    void print_len(Channel& c, const Entry& e) {
        const char* name = "?";
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (hash(s->name()) == e.spindle) name = s->name();
        }
        char m[100];
        snprintf(m, sizeof(m), "[MSG:ToolLen:%d:%s:%.3f:%s]\n", int(e.tool), name, e.len, still_the_same(e) ? "ok" : "old");
        c.print(m);
    }

    // Why the length can not be saved now; nullptr: it can
    const char* touch_refusal(Spindles::Spindle* s, int tool) {
        if (!by_hand(s)) return "this spindle has a tool changer or is a laser: no length to save";
        if (tool < 0) return "no tool in the spindle - select it first";
        if (Machine::Axes::_numberAxis <= Z_AXIS) return "no Z axis";
        if (bitnum_is_true(DpcPosition::lost_axes(), Z_AXIS)) return "the position of Z is lost - set Z0 first";
        if (std::fabs(gc_state.coord_offset[Z_AXIS]) > 0.0001f) return "a G92 offset is active on Z - clear it first (G92.1)";
        float tlo[3], applied[3];
        gc_get_tool_offset(tlo, applied);
        if (std::fabs(tlo[Z_AXIS] - applied[Z_AXIS]) > 0.0001f) return "a G43.1 tool length is active - clear it first (G49)";
        if (any(s) && !zero_known(active_wcs(), s)) return "Z0 was set with a tool without a saved length - put in one that has it and set Z0 first";
        return nullptr;
    }

    void touch(float at) {
        Spindles::Spindle* s    = spindle;
        const int          tool = s ? tool_of(s) : -1;
        if (const char* why = touch_refusal(s, tool)) return say_err(why);
        const int   wcs   = active_wcs();
        const float mpos  = get_mpos()[Z_AXIS];
        const float bare  = s->offsetAxis(Z_AXIS) + s->_tool_len;  // offset_mm alone
        const bool  first = !any(s);
        // work Z = machine Z - work zero - (length - offset_mm)
        const float len = first ? 0.0f : mpos - work_z(wcs) + bare - at;
        if (!std::isfinite(len) || std::fabs(len) > MAX_LEN) return say_err("the tip is too far from Z0 - jog it down to the surface first");
        if (!alloc()) return say_err("no memory");
        Entry* e = find(tool);
        for (auto& f : _d->e) {
            if (!e && !f.spindle) e = &f;
        }
        if (!e) return say_err("the table is full (64 tools) - forget one first");
        e->spindle = hash(s->name());
        e->tool    = tool;
        e->desc    = hash(toollib_name(uint32_t(tool)).c_str());
        e->len     = len;
        if (first) {
            // The others are compared with this one, and with the Z0 it sets now
            for (auto& z : _d->zero) {
                if (z.spindle == e->spindle) z = Zero();
            }
            float v[MAX_N_AXIS] = {};
            coords[CoordIndex::G54 + wcs]->get(v);
            v[Z_AXIS] = mpos + bare - at;
            coords[CoordIndex::G54 + wcs]->set(v);
            gc_state.coord_system[Z_AXIS] = v[Z_AXIS];
            gc_wco_changed();
            DpcPosition::found(bitnum_to_mask(Z_AXIS));
            _d->zero[wcs] = { e->spindle, work_z(wcs) };
        }
        _dirty = true;
        ToolLen::sync();
        log_info("Tool length saved: T" << tool << " " << len << " mm");
        print_len(allChannels, *e);
        allChannels.print("[MSG:Tools:changed]\n");
    }

    void forget(int tool) {
        bool some = false;
        if (_d) {
            for (auto& e : _d->e) {
                if (!e.spindle || (tool >= 0 && e.tool != tool)) continue;
                e    = Entry();
                some = true;
            }
        }
        if (!some) return say_err("no length saved for it");
        _dirty = true;
        ToolLen::sync();
        allChannels.print("[MSG:Tools:changed]\n");
    }
}

void ToolLen::init() {
    size_t len = sizeof(Data);
    void*  p   = heap_caps_malloc(sizeof(Data), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!p) return;
    if (!nvs.get_blob(KEY, p, &len) && len == sizeof(Data) && static_cast<Data*>(p)->magic == MAGIC && alloc()) {
        memcpy(_d, p, sizeof(Data));
        for (auto& e : _d->e) {
            if (!std::isfinite(e.len) || std::fabs(e.len) > MAX_LEN) e = Entry();
        }
    }
    heap_caps_free(p);
}

void ToolLen::sync(bool before_restore) {
    if (state_is(State::CheckMode)) return;  // nothing really changes there
    for (auto s : Spindles::SpindleFactory::objects()) {
        const int    tool = before_restore && recov_wait_tool() < 0 ? ToolMemory::to_restore(s) : tool_of(s);
        const Entry* e    = valid(tool, s);
        const float  len  = e ? e->len : 0.0f;
        const float  d    = len - s->_tool_len;
        if (d == 0.0f) continue;
        s->_tool_len = len;
        if (s == spindle) {
            gc_spindle_offset_sync(false);
            gc_wco_changed();
        } else if (s->_kept) {
            s->_kept_tlo[Z_AXIS] += d;
            s->_kept_applied[Z_AXIS] += d;
        }
    }
}

void ToolLen::zero_set(int wcs, float z) {
    if (!_d || wcs < 0 || wcs >= N_WCS || state_is(State::CheckMode)) return;
    const bool known = spindle && valid(tool_of(spindle), spindle);
    const Zero now   = known ? Zero { hash(spindle->name()), work_z(wcs) } : Zero();
    if (memcmp(&now, &_d->zero[wcs], sizeof(now)) == 0) return;
    _d->zero[wcs] = now;
    _dirty        = true;
}

ToolLen::Use ToolLen::use(int tool, int wcs) {
    if (!_d || tool < 0) return Use::None;
    Spindles::Spindle* s = JobCheck::spindle_for_tool(uint32_t(tool));
    if (!s || !valid(tool, s)) return Use::None;
    return zero_known(wcs < 0 ? active_wcs() : wcs, s) ? Use::Take : Use::Zero;
}

void ToolLen::wait_report(bool only_new) {
    static char last[80] = "";
    const int   tool     = recov_wait_tool();
    if (tool < 0) {
        last[0] = 0;
        return;
    }
    Spindles::Spindle* s = JobCheck::spindle_for_tool(uint32_t(tool));
    const Use          u = use(tool, -1);
    const Entry*       e = s ? valid(tool, s) : nullptr;
    char               m[80];
    snprintf(m, sizeof(m), "[MSG:ToolWaitLen:%d:%s:%d:%.3f]\r\n", tool, u == Use::Take ? "use" : u == Use::Zero ? "zero" : "none",
             s == spindle && !touch_refusal(s, tool), e ? e->len : 0.0f);
    if (only_new && !strcmp(m, last)) return;
    strcpy(last, m);
    allChannels.print(m);
}

void ToolLen::list(Channel& channel) {
    if (!_d) return;
    for (const auto& e : _d->e) {
        if (e.spindle) print_len(channel, e);
    }
}

bool ToolLen::command(const char* line, Channel& channel) {
    Req   r    = Req::None;
    int   tool = -1;
    float at   = 0;
    if (strncasecmp(line, "$Tool/Touch", 11) == 0 && (!line[11] || line[11] == '=')) {
        r = Req::Touch;
        if (line[11]) {
            char* end;
            at = strtof(line + 12, &end);
            if (end == line + 12 || *end || !std::isfinite(at) || std::fabs(at) > 200) {
                channel.print("[MSG:ToolErr:bad number]\n");
                return true;
            }
        }
    } else if (strncasecmp(line, "$Tool/Forget=", 13) == 0) {
        r = Req::Forget;
        if (strcasecmp(line + 13, "all") != 0) {
            char* end;
            long  n = strtol(line + 13, &end, 10);
            if (end == line + 13 || *end || n < 0 || n > 99999) {
                channel.print("[MSG:ToolErr:bad tool number]\n");
                return true;
            }
            tool = int(n);
        }
    } else {
        return false;
    }
    if (Job::active() || !state_is(State::Idle)) {
        channel.print("[MSG:ToolErr:the machine must be Idle]\n");
        return true;
    }
    if (!ToolMemory::restored()) {
        channel.print("[MSG:ToolErr:wait a moment and try again]\n");
        return true;
    }
    _reqTool = tool;
    _reqZ    = at;
    _req     = r;
    return true;
}

void ToolLen::poll() {
    if (Job::active() || !state_is(State::Idle)) {
        if (_req.exchange(Req::None) != Req::None) say_err("the machine must be Idle");
        return;
    }
    if (plan_get_current_block() || Stepper::buffered_us()) return;  // a jog that is about to start
    if (!ToolMemory::restored()) return;
    static uint32_t looked = 0;
    const Req       r      = _req.exchange(Req::None);
    if (r == Req::None && !_dirty && millis() - looked < 50) return;
    looked = millis();
    if (r == Req::Touch) touch(_reqZ);
    if (r == Req::Forget) forget(_reqTool);
    if (_d) sync();  // put in, taken out, given up, another tool list
    wait_report(true);
    if (_dirty) {
        _dirty = false;
        save();
    }
}
