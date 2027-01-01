// ToolLib.cpp - see ToolLib.h
#include "ToolLib.h"

#include "FileStream.h"
#include "FluidPath.h"
#include "Channel.h"
#include "Serial.h"
#include "GCode.h"
#include "Spindles/Spindle.h"
#include <atomic>
#include <mutex>
#include "Job.h"
#include "Machine/Axes.h"
#include "Machine/Homing.h"
#include "ToolChangers/atc.h"
#include "ToolMemory.h"
#include "ToolLen.h"
#include "Logging.h"
#include "State.h"  // state_is(): the first read only while standing still

#include <Arduino.h>  // millis
#include <esp_heap_caps.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <strings.h>

namespace {
    const char* FILE_PATH = "/.dpc/tools.txt";
    const char* COPY_PATH = "/tools_copy.txt";  // internal flash: the list without the card

    struct Tool {
        uint32_t n;
        char     spindle[24];
        char     desc[48];
    };
    constexpr int MAX_TOOLS = 64;
    Tool*         _tools    = nullptr;  // PSRAM, allocated at the first read
    int           _count    = 0;
    bool          _loaded   = false;
    uint32_t      _lastTry  = 0;
    bool          _copy     = false;  // the list in RAM came from the copy
    bool          _copyRead = false;
    std::string   _toCopy;            // a new list to copy, once nothing moves
    std::atomic<bool> _copyDue { false };
    std::mutex    _copyMx;            // $Tools/Reload is not on the task that writes the copy

    void copy(char* d, size_t n, const char* s, size_t len) {
        if (len >= n) len = n - 1;
        memcpy(d, s, len);
        d[len] = 0;
        for (char* p = d; *p; ++p) {
            if (*p == ']' || *p == '\r' || *p == '\n') *p = ' ';  // keeps [MSG:...] lines whole
        }
    }

    bool have_room() {
        if (!_tools) _tools = (Tool*)heap_caps_calloc(MAX_TOOLS, sizeof(Tool), MALLOC_CAP_SPIRAM);
        return _tools != nullptr;
    }

    void read_text(const char* path, const Volume& fs, std::string& text) {
        FileStream f(path, "r", fs);  // throws when it is not there
        char       buf[256];
        int        n;
        while ((n = f.read(buf, sizeof(buf))) > 0 && text.size() < 8192) text.append(buf, n);
    }

    void parse(const std::string& text);

    // The copy in internal flash: used until the card's list is read, and when
    // the card has none (a new card, a card that does not start).
    void load_copy() {
        if (_copyRead || !have_room()) return;
        _copyRead = true;
        std::string text;
        try {
            read_text(COPY_PATH, LocalFS, text);
        } catch (...) { return; }  // none yet
        parse(text);
        _copy = true;
    }

    // Read the file. No card = not loaded; a card without the file: the copy.
    bool load() {
        if (!have_room()) return false;
        if (sd_unavailable()) return false;
        std::string text;
        try {
            read_text(FILE_PATH, SD, text);
        } catch (const ErrorException&) {
            load_copy();
            if (!_copy && !_loaded) _count = 0;  // the card is there, the file is not
            _loaded = true;
            return true;
        } catch (...) {
            return false;  // the card did not mount
        }
        parse(text);
        _copy    = false;
        _loaded  = true;
        {
            std::lock_guard<std::mutex> lk(_copyMx);
            _toCopy  = text;
            _copyDue = true;
        }
        return true;
    }

    void write_copy() {
        std::string text;
        {
            std::lock_guard<std::mutex> lk(_copyMx);
            text.swap(_toCopy);
            _copyDue = false;
        }
        std::string old;
        bool        same = false;
        try {
            read_text(COPY_PATH, LocalFS, old);
            same = old == text;
        } catch (...) {}
        if (!same) {
            try {
                FileStream f(COPY_PATH, "w", LocalFS);
                f.write(reinterpret_cast<const uint8_t*>(text.data()), text.size());
            } catch (...) { log_warn("Tool list: no copy in internal flash"); }
        }
    }

    void parse(const std::string& text) {
        int    count = 0;
        size_t pos   = 0;
        while (pos < text.size() && count < MAX_TOOLS) {
            size_t eol = text.find('\n', pos);
            if (eol == std::string::npos) eol = text.size();
            const char* l   = text.c_str() + pos;
            size_t      len = eol - pos;
            pos             = eol + 1;
            const char* a   = (const char*)memchr(l, '|', len);
            if (!a) continue;
            const char* b = (const char*)memchr(a + 1, '|', len - (a + 1 - l));
            if (!b) continue;
            char* e;
            long  num = strtol(l, &e, 10);
            if (e == l || num < 0 || num > 99999) continue;
            Tool& t = _tools[count];
            t.n     = (uint32_t)num;
            copy(t.spindle, sizeof(t.spindle), a + 1, b - a - 1);
            size_t dl = len - (b + 1 - l);
            copy(t.desc, sizeof(t.desc), b + 1, dl);
            // trim the spindle name
            char* s = t.spindle;
            while (*s == ' ') ++s;
            memmove(t.spindle, s, strlen(s) + 1);
            for (int k = (int)strlen(t.spindle) - 1; k >= 0 && t.spindle[k] == ' '; --k) t.spindle[k] = 0;
            ++count;
        }
        _count = count;
    }

    Spindles::Spindle* find_spindle(const char* name) {
        for (auto s : Spindles::SpindleFactory::objects()) {
            if (strcasecmp(s->name(), name) == 0) return s;
        }
        return nullptr;
    }
}

void toollib_poll() {
    if (_copyDue && !Job::active() && (state_is(State::Idle) || state_is(State::Alarm) || state_is(State::Critical))) write_copy();
    if (_loaded) return;
    // This runs on the task that fills the step buffer: an SD read (or a
    // failing mount) must not run while anything moves - a job streamed from
    // the WebUI or the Uploader runs without the SD card.
    if (!state_is(State::Idle) && !state_is(State::Alarm) && !state_is(State::Critical)) return;
    load_copy();  // at once: the tools and their spindles before the card is up
    uint32_t now = millis();
    if (_lastTry && now - _lastTry < 10000) return;  // no card: try again in 10 s, never per pass
    _lastTry = now ? now : 1;
    load();
}

std::string toollib_name(uint32_t tool) {
    if (!_loaded && !_copy) load_copy();
    if ((!_loaded && !_copy) || !_tools) return "";
    for (int i = 0; i < _count; i++) {
        if (_tools[i].n == tool) return _tools[i].desc;
    }
    return "";
}

// Why the tool can not be measured now; nullptr: started
static const char* measure(Channel& channel) {
    if (Job::active() || !state_is(State::Idle)) return "the machine must be Idle";
    auto* changer = spindle ? spindle->changer() : nullptr;
    if (!changer) return "no tool setter for this spindle (atc_manual in config.yaml)";
    if (Machine::Axes::homingMask & ~Machine::Homing::homed_since_boot()) return "home the machine first";
    return changer->measure(&channel);
}

const char* toollib_spindle_for(uint32_t tool) {
    if ((!_loaded && !_copy) || !_tools) return nullptr;
    for (int i = 0; i < _count; i++) {
        if (_tools[i].n == tool && _tools[i].spindle[0]) return _tools[i].spindle;
    }
    return nullptr;
}

bool toollib_command(const char* line, Channel& channel) {
    if (strcasecmp(line, "$Tool/Measure") == 0) {
        if (const char* why = measure(channel)) {
            channel.print((std::string("[MSG:ToolErr:") + why + "]\n").c_str());
        }
        return true;
    }
    if (strncasecmp(line, "$Tool/Empty", 11) == 0 && (!line[11] || line[11] == '=')) {
        Spindles::Spindle* s   = line[11] ? find_spindle(line + 12) : spindle;
        const char*        why = !s                                              ? "no such spindle" :
                                 s->isRateAdjusted()                             ? "a laser has no tool to take out" :
                                 Job::active() || !state_is(State::Idle)         ? "the machine must be Idle" :
                                 !ToolMemory::restored()                         ? "wait a moment and try again" :
                                                                                   nullptr;
        if (why) {
            channel.print((std::string("[MSG:ToolErr:") + why + "]\n").c_str());
        } else {
            ToolMemory::take_out(s);
        }
        return true;
    }
    if (ToolLen::command(line, channel)) return true;
    if (strncasecmp(line, "$Tools/", 7) != 0) return false;
    const char* c = line + 7;
    char        m[160];

    if (strcasecmp(c, "Reload") == 0) {
        if (!load()) {
            channel.print("[MSG:ToolErr:no SD card - the tool list is kept on it]\n");
            return true;
        }
        allChannels.print("[MSG:Tools:changed]\n");
        return true;
    }
    if (strcasecmp(c, "List") == 0) {
        // The list read at boot or by the last $Tools/Reload (the WebUI sends
        // it after saving): not the SD card again for every pendant or WebUI
        // that asks, which may come while a job reads its file.
        load_copy();
        if (!_loaded && !load() && !_copy) {
            channel.print("[MSG:ToolErr:no SD card - the tool list is kept on it]\n");
        }
        for (auto s : Spindles::SpindleFactory::objects()) {
            snprintf(m, sizeof(m), "[MSG:ToolSpindle:%s:%d:%s]\n", s->name(), (int)s->_tool, s->changerKind());
            channel.print(m);
        }
        for (int i = 0; _tools && i < _count; i++) {
            const Tool&        t  = _tools[i];
            Spindles::Spindle* sp = find_spindle(t.spindle);
            snprintf(m, sizeof(m), "[MSG:Tool:%u:%s:%s:%s]\n", (unsigned)t.n, sp ? sp->name() : "?", sp ? sp->changerKind() : "none", t.desc);
            channel.print(m);
        }
        for (auto s : Spindles::SpindleFactory::objects()) {
            const int in = ToolMemory::tool_in(s);
            snprintf(m, sizeof(m), "[MSG:ToolIn:%s:%d]\n", s->name(), in == ToolMemory::EMPTY ? -1 : in >= 0 ? in : int(s->_tool));
            channel.print(m);
            snprintf(m, sizeof(m), "[MSG:SpindleLabel:%s:%s]\n", s->name(), s->label());
            channel.print(m);
        }
        ToolLen::list(channel);
        snprintf(m, sizeof(m), "[MSG:ToolCurrent:%d]\n", (int)gc_state.current_tool);
        channel.print(m);
        snprintf(m, sizeof(m), "[MSG:ToolEnd:%d]\n", _tools ? _count : 0);
        channel.print(m);
        return true;
    }
    return false;
}
