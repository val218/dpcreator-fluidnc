#pragma once
#include <stdint.h>
// Simulated RMT registers: reads of status advance the hardware model first.
void     sim_hw_sync();          // bring the hardware model up to "now"
uint32_t sim_int_raw();
void     sim_int_clr(uint32_t);
uint32_t sim_raddr(int ch);
struct sim_raw_t { operator uint32_t() const { sim_hw_sync(); return sim_int_raw(); } };
struct sim_clr_t { sim_clr_t& operator=(uint32_t m) { sim_int_clr(m); return *this; } };
struct sim_raddr_t { int ch; operator uint32_t() const { sim_hw_sync(); return sim_raddr(ch); } };
struct sim_conf0_t { uint32_t conf_update_chn; };
struct sim_status_t { sim_raddr_t mem_raddr_ex_chn; };
struct rmt_dev_t {
    struct { sim_raw_t val; } int_raw;
    struct { sim_clr_t val; } int_clr;
    sim_status_t chnstatus[4] = { { { 0 } }, { { 1 } }, { { 2 } }, { { 3 } } };
    sim_conf0_t  chnconf0[4];
};
extern rmt_dev_t RMT;
