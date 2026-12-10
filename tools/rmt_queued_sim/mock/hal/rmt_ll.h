#pragma once
#include "soc/rmt_struct.h"
#include "hal/rmt_types.h"
#define rmt_ll_enable_bus_clock(g, e) (void)0
#define rmt_ll_reset_register(g) (void)0
inline void rmt_ll_enable_periph_clock(rmt_dev_t*, bool) {}
inline void rmt_ll_mem_force_power_on(rmt_dev_t*) {}
inline void rmt_ll_set_group_clock_src(rmt_dev_t*, uint32_t, rmt_clock_source_t, uint32_t, uint32_t, uint32_t) {}
inline void rmt_ll_enable_group_clock(rmt_dev_t*, bool) {}
inline void rmt_ll_enable_mem_access_nonfifo(rmt_dev_t*, bool) {}
inline void rmt_ll_enable_interrupt(rmt_dev_t*, uint32_t, bool) {}
inline void rmt_ll_clear_interrupt_status(rmt_dev_t*, uint32_t) {}
void sim_sync_enable(bool);
void sim_sync_clear();
void sim_sync_add(uint32_t mask);
void sim_tx_start(uint32_t ch);
void sim_tx_stop(uint32_t ch);
void sim_tx_reset_pointer(uint32_t ch);
void sim_wrap(uint32_t ch, bool en);
inline void rmt_ll_tx_enable_sync(rmt_dev_t*, bool en) { sim_sync_enable(en); }
inline void rmt_ll_tx_clear_sync_group(rmt_dev_t*) { sim_sync_clear(); }
inline void rmt_ll_tx_sync_group_add_channels(rmt_dev_t*, uint32_t m) { sim_sync_add(m); }
inline void rmt_ll_tx_stop(rmt_dev_t*, uint32_t ch) { sim_tx_stop(ch); }
inline void rmt_ll_tx_start(rmt_dev_t*, uint32_t ch) { sim_tx_start(ch); }
inline void rmt_ll_tx_reset_pointer(rmt_dev_t*, uint32_t ch) { sim_tx_reset_pointer(ch); }
inline void rmt_ll_tx_set_channel_clock_div(rmt_dev_t*, uint32_t, uint32_t) {}
inline void rmt_ll_tx_set_mem_blocks(rmt_dev_t*, uint32_t, uint8_t) {}
inline void rmt_ll_tx_enable_loop(rmt_dev_t*, uint32_t, bool) {}
inline void rmt_ll_tx_enable_wrap(rmt_dev_t*, uint32_t ch, bool en) { sim_wrap(ch, en); }
inline void rmt_ll_tx_enable_carrier_modulation(rmt_dev_t*, uint32_t, bool) {}
inline void rmt_ll_tx_fix_idle_level(rmt_dev_t*, uint32_t, uint8_t, bool) {}
inline void rmt_ll_tx_reset_channels_clock_div(rmt_dev_t*, uint32_t) {}
