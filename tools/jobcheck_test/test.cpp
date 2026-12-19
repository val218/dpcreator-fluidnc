// Host test for JobCheck.cpp - see run.sh.
// Host test for JobCheck: stub machine, real scanner.
#include "JobCheck.h"
#include "GCode.h"
#include "Settings.h"
#include "Limit.h"
#include "Machine/Axes.h"
#include "State.h"
#include "DpcPosition.h"
#include "FluidPath.h"
#include "Driver/ram_guard.h"
#include "Spindles/VFD/VFDProtocol.h"
#include <cstdio>
#include <cassert>
#include <string>
parser_state_t gc_state;
static float g_lo[3]={0,0,-100}, g_hi[3]={1220,2440,0};
float limitsMinPosition(axis_t a){return g_lo[a];}
float limitsMaxPosition(axis_t a){return g_hi[a];}
axis_t Machine::Axes::_numberAxis = axis_t(3);
State sys_state_stub = State::Idle;
bool state_is(State s){ return s==State::Idle; }
namespace DpcPosition { AxisMask lost_axes(){return 0;} std::string lost_letters(){return "";} }
bool ram_tight(){return false;}
namespace Spindles{namespace VFD{ bool VFDProtocol::health(Health&){return false;} }}
// Coordinates stubs
static float g_wcs[CoordIndex::End][MAX_N_AXIS];
Coordinates* coords[CoordIndex::End];
// FluidPath: open real files from cwd, path "/sd/x" -> "x"
FluidPath::FluidPath(const std::string_view name, const Volume& fs, std::error_code* ec) : stdfs::path(std::string(name)) { if (ec) ec->clear(); }
Volume SD { "sd" };
// Spindles: none configured in this test (the tool list is checked by tools_report)
Spindles::Spindle* spindle = nullptr;
bool Spindles::Spindle::ownsTool(uint32_t) { return false; }
bool Spindles::Spindle::hasToolList() { return false; }
void Coordinates::set(float* v){ memcpy(_currentValue, v, sizeof(_currentValue)); }


static int fails=0;
static void put(const char* name, const char* body){ FILE*f=fopen(name,"w"); fputs(body,f); fclose(f); }
static std::string run(const char* body, std::string* text=nullptr){
    put("/tmp/jc.nc", body);
    std::string why; if(!JobCheck::scan_begin("/tmp/jc.nc", why)) return "open:"+why;
    while(!JobCheck::scan_step(1000000)){}
    auto& s=JobCheck::scan();
    if(!s.ok){ if(text)*text=s.text; return s.check; }
    std::string c,t; if(!JobCheck::machine_ok(c,t,false)){ if(text)*text=t; return c; }
    return "ok";
}
#define EXPECT(body, want) do{ std::string t; std::string r=run(body,&t); if(r!=want){printf("FAIL line %d: got %s (%s), want %s\n",__LINE__,r.c_str(),t.c_str(),want);fails++;} else printf("ok   %-8s %s\n", r.c_str(), t.c_str()); }while(0)
int main(){
    for(int i=0;i<CoordIndex::End;i++){ coords[i]=new Coordinates("x"); float z[MAX_N_AXIS]={0}; coords[i]->set(z);} 
    // WCS G54 at machine X100 Y100 Z-50 (Z zero on top of the stock)
    float g54[MAX_N_AXIS]={100,100,-50}; coords[CoordIndex::G54]->set(g54);
    memcpy(gc_state.coord_system,g54,sizeof(g54));
    EXPECT("G21 G90\nG0 Z5\nG0 X0 Y0\nG1 Z-1 F100\nG1 X500 Y500\nG0 Z5\nM30\n","ok");
    EXPECT("(only comments)\nM3 S1000\nM5\n","moves");
    EXPECT("G90\nG0 X1200 Y0\n","travel");                    // 100+1200 > 1220
    EXPECT("G90\nG0 X-150 Y0\n","travel");                    // 100-150 < 0
    EXPECT("G90\nG0 Z60\n","travel");                          // -50+60 > 0 (above Z top)
    // arc: start (1000,500) centre (1050,500) r=50, CW full circle -> reaches X 1100 (machine 1200): ok
    EXPECT("G90 G17\nG0 X1000 Y500\nG2 X1000 Y500 I50 J0\n","ok");
    // same with r=70 -> X reaches 1140 -> machine 1240 > 1220: travel (endpoints alone would pass)
    EXPECT("G90 G17\nG0 X1000 Y500\nG2 X1000 Y500 I70 J0\n","travel");
    // quarter arc CCW from (1000,0) to (1100,100) about (1000,100): passes (1100,100) only; x max 1100 -> 1200 ok
    EXPECT("G90\nG0 X1000 Y0\nG3 X1100 Y100 I0 J100\n","ok");
    // R form: half circle CCW from (1000,0) to (1100,0) R50 -> centre (1050,0), CCW from 180deg to 360 goes through 270 (y=-50 -> machine 50) ok; CW goes through y=+50
    EXPECT("G90\nG0 X1000 Y0\nG3 X1100 Y0 R50\n","ok");
    // R form going below: start (0,-40)? use G54 Y offset 100: arc dips to y=-150 -> machine -50: travel
    EXPECT("G90\nG0 X300 Y-100\nG2 X400 Y-100 R50\n","ok");   // CW from 180 to 0 through 90 (y=-50)
    EXPECT("G90\nG0 X300 Y-100\nG3 X400 Y-100 R50\n","travel"); // CCW through 270 (y=-150 -> -50)
    // inches
    EXPECT("G20 G90\nG0 X40 Y1\n","ok");                      // 1016+100 = 1116
    EXPECT("G20 G90\nG0 X45 Y1\n","travel");                  // 1143+100 = 1243
    EXPECT("G21\nG91\nG0 X10\n","travel");                    // relative from unknown: can't check
    EXPECT("G91 G28 Z0\nG90\nG0 X10 Y10\n","ok");              // Fusion header: G28 Z to stored (0) ok
    EXPECT("G90\nG53 G0 Z0\nG0 X10 Y10\n","ok");
    EXPECT("G90\nG53 G0 X1300\n","travel");                   // machine X 1300
    EXPECT("G10 L2 P1 X0\nG0 X1\n","travel");                 // sets offsets
    EXPECT("G92 X0\nG0 X1\n","travel");
    EXPECT("G90\nG0 X#1\n","travel");
    EXPECT("G90 G91.1\nG0 X10 Y10\n","ok");
    EXPECT("G90\nG0X10Y10\nG1X20Y20Z-1F500\n","ok");          // no spaces
    EXPECT("N10 G90\nN20 G0 X10 Y10 ; comment X9999\nN30 (X9999) G1 X1 Y1\n","ok");
    EXPECT("G90\nG0 X1E3\n","ok");                             // not an exponent: X1 (E is another word)
    { float t[MAX_N_AXIS]={0,0,5}; memcpy(gc_state.tool_length_offset,t,sizeof(t)); }
    EXPECT("G90\nG0 Z46\n","travel");                          // -50+46+5 = 1 > 0 (tool length offset counts)
    EXPECT("G90\nG49\nG0 Z-4\n","ok");                         // after G49 the TLO (5) no longer counts: -54
    EXPECT("G90\nG0 Z-4\nG49\nG0 Z51\n","travel");          // before G49: -49; after: -50+51 = 1 > 0
    { float t[MAX_N_AXIS]={0}; memcpy(gc_state.tool_length_offset,t,sizeof(t)); }
    { float g[MAX_N_AXIS]={0,0,0}; memcpy(gc_state.coord_offset,g,sizeof(g)); g[0]=150; memcpy(gc_state.coord_offset,g,sizeof(g)); }
    EXPECT("G90\nG0 X1000\n","travel");                        // G92 offset 150 now set on the machine: 1250
    { float g[MAX_N_AXIS]={0}; memcpy(gc_state.coord_offset,g,sizeof(g)); }                    // G91.1 is not G91
    EXPECT("G90\nG55\nG0 X10\n","ok");                         // G55 offset 0 -> machine 10
    EXPECT("G90\nG55\nG0 X-10\n","travel");
    EXPECT("G90\nG18\nG0 X100 Z0\nG2 X200 Z0 I50 K0\n","ok");  // XZ arc: centre (150,0) -> Z up to +50? -> machine 0 limit
    // Tools the job uses (the tool check asks only their drives)
    run("M6 T1\nM3 S12000\nG90\nG0 X1 Y1\n"); printf("tools: %s\n", JobCheck::tools_report().c_str());
    if (JobCheck::tools_report()!="T1") fails++;
    run("G90\nM3 S1000\nG0 X1\nT2\nM6\nT0 M6\nT2 M6\n"); printf("tools: %s\n", JobCheck::tools_report().c_str());
    if (JobCheck::tools_report()!="active T2 T0") fails++;
    run("G90\nM6\nG0 X1\n"); printf("tools: %s\n", JobCheck::tools_report().c_str());
    if (JobCheck::tools_report()!="selected") fails++;
    run("G90\nG0 X1\n"); printf("tools: %s\n", JobCheck::tools_report().c_str());
    if (JobCheck::tools_report()!="none") fails++;
    // CRC check
    put("/tmp/jc.nc","123456789"); std::string w; JobCheck::scan_begin("/tmp/jc.nc",w); while(!JobCheck::scan_step(1000000)){}
    printf("crc %08x (want cbf43926), bytes %u\n", JobCheck::scan().crc, JobCheck::scan().bytes);
    if (JobCheck::scan().crc!=0xcbf43926u) fails++;
    printf(fails? "%d FAILED\n":"all passed\n", fails);
    return fails;
}
