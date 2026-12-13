#pragma once

// DPC_STEP_DIAG: the step ISR's measurements for the R3 Monitor tests
// ($SST ISR timing, ISR late/gap, PULSES, MIN_STEP_SPACING, GAPS_*,
// back-to-back tracking, $Test/TickWrap). They cost the ISR up to ~20 %
// of a pass, so customer builds leave them out (0); the diagnostics build
// (env wifi_s3_16m_diag, r3-16m-diag-firmware.bin) and the host builds set 1.
//
// Always in, as they do work or cost nothing until they happen: the
// saturation guard and rate cap, segment-time accounting, underrun and
// bad-pulse-end counts, the motion-hang watchdog's pass count, the crash
// trace (isr_trace) and the recovery-write stats.
#ifndef DPC_STEP_DIAG
#    define DPC_STEP_DIAG 0
#endif
