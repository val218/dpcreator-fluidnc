# RMT_Train — segment-train stepping engine for the ESP32-S3 (design)

Status: **design, experimental, opt-in** (`stepping: engine: RMT_Train`).
Timed and RMT stay as they are; no customer config changes unless it names
`RMT_Train`. It becomes a default candidate only after the test ladder at the
end passes, including a 24 h soak with zero faults.

## 1. Why

Every engine today runs the step interrupt once per step event (Bresenham).
On the R3 a pass costs ~8 µs, so above ~120 kHz core 1 is full: the
saturation guard stretches the period (RMT: 166 kHz planned ran at
113–124 kHz, `ISR_SATURATED=9668`), and a full core 1 held up the SPI bus
interrupt (SD card, W5500; fixed separately by moving it to core 0). The
interim fix caps RMT at 111 kHz (`RMT_PASS_NS`).

The pulse rate itself is not the limit — the RMT can make 178 kHz with 2.8 µs
pulses on all four channels at once. The CPU doing one interrupt per step is.

## 2. The idea

FluidNC already hands the step ISR **segments**: ~10 ms pieces of a move at
one constant step rate (`segment_t`: `n_step` events at `isrPeriod` timer
ticks, `amass_level`, block index). Inside a segment nothing changes.

RMT_Train plays a **whole segment per channel in hardware**:

- For each segment, per axis: how many steps (exactly what Bresenham would
  give over the segment's `n_step` events) and the segment's duration `T`.
- Each motor's RMT channel gets a symbol `{HIGH pulse_ns, LOW T/n − pulse_ns}`,
  **looped n times** (loop count, auto-stop at the end). Evenly spaced pulses,
  no CPU.
- All channels start on the same clock edge (`tx_sim`, synchronous start).
- One interrupt per segment (~100/s at speed) loads the next one, instead of
  one per step (~166 000/s).

And a second, independent piece of hardware **counts what actually left the
pins**: one **PCNT** unit per motor (the S3 has 4), counting STEP edges up or
down by the DIR pin.

## 3. Exactness

- **Per-segment step counts come from the same Bresenham counters** as the
  per-step ISR (`st.counter[]`, `st.steps[]` with AMASS, held counters for
  rewind / hold): the segment ISR runs the integer Bresenham loop over the
  segment's `n_step` events without pulsing (a few adds per event, ~20–40 µs
  for a 1660-event segment). So every segment ends on exactly the step the
  current engines end on, and so does every block and every job.
- **Within a segment** the pulses are evenly spaced instead of Bresenham's
  uneven minor-axis spacing. The planner already treats the segment as one
  constant rate, so this is closer to the intended motion, not further.
- **Timing rounding**: `T/n` rarely is a whole number of RMT ticks. The
  channel clock divider is chosen per segment (12.5 ns at 80 MHz up to 0.1 µs
  or coarser for slow segments, where a LOW must fit the 15-bit duration), and
  the symbol pattern uses up to k words with LOW = L or L+1 spread Bresenham-
  style, looped n/k times, so a train's length is within one tick × k of `T`.
  The next segment starts on the timer, not on the train end (§5), so rounding
  never accumulates.
- **More than 1023 steps in a segment** (loop limit; 166 kHz × 10 ms = 1660):
  the k-word pattern carries k pulses per loop pass.

## 4. Position and verification (the safety part)

- `axis_steps` (machine position) is taken from the PCNT counts, not from
  what was planned: at every segment boundary, and live for status reports.
  The PCNT counters are 16-bit with limit events; the engine extends them to
  32 bits.
- **Segment check**: at each segment boundary, every running channel's PCNT
  delta must equal its commanded steps. A mismatch (a stuck channel, a lost
  edge, a timing fault) raises an alarm at once (`ExecAlarm::AbortCycle`, a
  new `$SST` / `$Health` counter `TRAIN_MISMATCH`) — the motion-hang class of
  fault is caught within one segment, by hardware, instead of afterwards by
  the R3 Monitor.
- Every stop that can cut a segment short reads the PCNT for the true
  position, so a mid-segment stop never loses position (§6).

## 5. Timing and handover

- The **step timer** (TIMG0, already used) becomes the segment clock: it fires
  at each segment boundary (period = the segment's duration). Its ISR, on
  core 1: check the finished segment (PCNT), load the next one, start the
  channels together. The trains are cut slightly shorter than `T` (§3), so
  they have always ended when the boundary fires; the gap is a few µs of extra
  LOW once per 10 ms — invisible to any drive.
- No RMT interrupts are used (polling the channel state in the boundary ISR is
  enough), which keeps the interrupt picture the same as today.
- **DIR**: changes only at a segment boundary, while every channel is idle;
  the next start waits `dir_delay_us` (a lead symbol of idle level, not a CPU
  spin).
- **Empty segment buffer** (underrun or end of motion): no start, the same
  cycle-stop path as today.

## 6. Every path that stops or bends motion

| Path | Today (per-step ISR) | RMT_Train |
|---|---|---|
| Feed hold | planner decelerates through segments | same; segments always complete, counts exact |
| E-stop / reset (`Stepper::reset`) | ISR stops | channels stopped at once (`tx_stop`), position from PCNT |
| Hard limit | `mc_critical` → reset | same as reset; position from PCNT |
| Homing (incl. Y/Y2 squaring, per-motor `blocked` / `limited`) | motor skipped per step | **per-step mode** (§7) |
| Probing (`G38.x`, stop at trigger, position at trigger) | checked per step | **per-step mode** (§7) |
| Live Z adjust (extra Z steps) | injected per step | **per-step mode** while active (§7); folded into Z trains later |
| Rewind / resume (held Bresenham counters) | counters given back | same counters, used per segment (§3) |
| Laser M4 (power per segment) | set at segment load | same, set at segment start |
| Jog | per step | trains (jog cancel = hold path) |

## 7. Per-step mode: keeping the proven path for what needs it

The engine contains the current RMT engine's per-step path unchanged
(one RMT pulse per step from `Stepper::pulse_func`). It is used, and the
trains are not, while any of these holds:

- state is Homing, or a probing move is running;
- live Z adjust has steps pending;
- the planned rate is low (< ~5 kHz on every axis), where per-step costs
  nothing and trains gain nothing;
- `$Stepping/Train=Off` (test switch).

The switch happens only at a segment boundary with all channels idle, so the
two modes never overlap. Everything that needs single-step reaction keeps
exactly the behaviour that is tested today; trains carry the fast, plain
motion where the CPU limit is.

## 8. Code shape

- `FluidNC/esp32/esp32s3/rmt_train_s3.cpp`: the engine (channel setup, symbol
  patterns, divider choice, synchronous start, PCNT units, stop, counts).
- `step_engine_t` gets two optional hooks (null for every other engine):
  `play_segment(const uint32_t steps[], AxisMask dirs, uint32_t timer_ticks)`
  and `train_counts(int32_t counts[])`.
- `Stepper.cpp`: a `segment_func()` beside `pulse_func()`, selected per segment
  (§7); it reuses the segment pop, block change, AMASS and held-counter code,
  moved into shared helpers so both paths run the same lines.
- Host simulation (`tools/rmt_train_sim`, like `tools/rmt_queued_sim`): a model
  of the RMT loop and PCNT, driven by the real `Stepper.cpp` segments:
  exact totals per block, handover timing, every stop path, mode switches.

## 9. Robustness: correct by construction, checked by hardware, proven on the host

The aim: the machine tests confirm what the host already proved, instead of
finding bugs. Three layers.

### 9.1 Construction rules (things that cannot go wrong because the design excludes them)

- **Counts never depend on timing.** Every step count is fixed before the
  segment starts (§3). A late interrupt, a cache stall during a flash write, a
  slow boundary — any timing fault can only stretch time, never change a count.
  The only thing that can make a count wrong is the hardware not emitting what
  it was given, and §9.2 catches exactly that.
- **No pulse is ever closer than planned.** Each train ends with its full LOW
  after the last pulse, and the next train starts with a pulse after the
  boundary gap: the spacing across a boundary is always ≥ the previous
  segment's period. The rate cap stays `1/(2 × pulse)`: LOW ≥ HIGH everywhere.
- **Pure logic is separate from hardware.** `TrainPlan` (counts, symbol
  pattern, dither, divider, timing bounds) is a plain C++ unit with no
  registers in it, compiled for the host and the R3 alike. The hardware layer
  only copies a finished plan into registers.
- **Closed-form counts, cross-checked.** The per-segment step count is the
  closed form of the Bresenham loop (O(1), not O(n_step)). With counter
  `c` ∈ [0, E], increment `s` ≤ E, event count `E`, over `n` events, and
  F(x) = ⌊(x − 1) / E⌋ for x ≥ 1, F(0) = 0: steps = F(c + n·s) − F(c), and the
  new counter = c + n·s − E·steps. Checked against the loop: every case with
  E < 40, n < 60, plus 300 000 random cases up to E = 2²⁴, n = 4000 — zero
  mismatches (the host test keeps doing this, §9.3).
- **One mode at a time.** Train / per-step changes only at a boundary with
  every channel idle and PCNT read; each change rewrites the channel config
  completely (loop off/on, memory reset, sync group), never a partial update.
- **A constant sync group.** Every channel is started every segment; an axis
  with no steps plays one all-LOW symbol (no edge). The synchronous-start mask
  never changes, so a channel can never be left out of a start.
- **Train mode only where it is fully supported**, per segment: all motors
  step/dir pins (not driver-stepped), at most 4 motors (4 PCNT units), not
  Homing, not a probe block, no Z-adjust pending, rate above the per-step
  threshold. Anything else runs the per-step path that is tested today.

### 9.2 Hardware checks while running (fail-safe, in the customer build)

- **Per-segment PCNT check** (§4) on every channel, in both modes — the
  per-step mode gains it too. Mismatch → stop + alarm, `TRAIN_MISMATCH` in
  `$SST` and `$Health`.
- **Boundary check**: every channel must be idle when the boundary fires; one
  still running means the train was longer than planned → alarm.
- **Boot self-test (BIST)** before train mode is allowed: trains of known
  counts at the highest and lowest rate, with dither patterns, played on a
  spare pad (not a motor pin) and counted by PCNT, plus timed against the step
  timer. Failure → train mode off for this boot (per-step only), logged, `$Health`
  Y. *Open item: a GPIO that is free and unconnected on the R3 for this.*
- **No silent fallback mid-job.** A fault while moving is an alarm, never a
  quiet switch: the position is the PCNT's, the user decides.

### 9.3 Host proof before any machine run

- **Property tests of `TrainPlan`** (millions of random cases + exhaustive
  small ranges): closed-form counts = the Bresenham loop, including AMASS
  levels and held counters; train length ≤ T − margin; HIGH = pulse; every LOW
  ≥ pulse; pulses emitted = count; durations fit 15 bits for the chosen
  divider; dither spreads L / L+1 evenly.
- **Differential test with the real `Stepper.cpp`**: the existing host job
  corpus (carving, arcs, rewind, hold / resume, jog cancel, Z adjust, homing,
  probing) through the per-step path and through train mode with a modelled
  RMT + PCNT: identical per-motor step totals at every segment boundary and at
  the end; mode switches where §9.1 says.
- **Fault injection in the model**: a channel that drops a pulse, starts late,
  runs long, a PCNT that misses an edge → each must raise the alarm in the
  same segment.

### 9.4 Known hardware traps, handled

| Trap | Where it bites | Handling |
|---|---|---|
| **Errata RMT-176**: after a looped transmission stops, the idle level follows the wrapped data, not the end marker ([Espressif](https://docs.espressif.com/projects/esp-chip-errata/en/latest/esp32s3/03-errata-description/shared/rmt-idle-level-cannot-be-controlled.html)) | a STEP pin could be left HIGH after a train; the next train's first pulse then has no rising edge = a lost step | idle level from the register only (`RMT_IDLE_OUT_EN`), set to the inactive level; PCNT would catch it anyway |
| **Errata RMT-897**: false memory empty / full status when the RMT clock is asynchronous to APB | wrong status reads | APB clock source (already so in the RMT engine); no reliance on memory status flags |
| Loop count max 1023 per run | segments with > 1023 steps | k pulses per loop pass (k-word pattern), k ≤ 46 (48-word block) |
| 15-bit level duration | slow segments: LOW > 409 µs at 80 MHz | divider per channel per segment (up to 256: 105 ms); below ~10 Hz per-step mode |
| Stop in the middle of a HIGH | a cut pulse the drive may or may not take, while PCNT counted its edge | on stop, wait for the pin LOW (≤ one pulse, 2.8 µs) before `tx_stop` |
| PCNT 16-bit counter | long runs | per-segment difference (< 32768 per segment), accumulated in 32 bits |
| Noise on the counted pad | false counts | PCNT glitch filter at ~½ pulse width (≤ 1.4 µs for 2.8 µs pulses) |
| Inverted STEP (`step_invert`) | wrong idle level / wrong edge counted | symbol levels, idle level and PCNT edge all follow the motor's invert flag |
| DIR setup / hold | drives that need DIR stable around the edge | DIR only changes at a boundary, after the train's final LOW; a lead idle of `dir_delay_us` before the first pulse |
| Flash writes (cache off) | non-IRAM code stalls | boundary ISR in IRAM, its data in DRAM (as `pulse_func` today); a late boundary only adds idle time |

## 10. Test ladder (each step must pass before the next)

1. Host simulation: step totals equal to the per-step engine on the existing
   job corpus (carving, arcs, rewind), all stop paths, mode switches.
2. R3, one axis (Y), R3 Monitor: back and forth at 166 kHz sustained —
   run time as planned, `ISR_SATURATED=0`, diff 0, pulse ≥ 2.8 µs, LOW ≥ pulse,
   spacing even, `TRAIN_MISMATCH=0`.
3. R3, all axes: stress jobs, the rate sweep 100–178 kHz, diff 0.
4. Homing with Y/Y2 squaring, probing (hard and soft stop), hold / rewind /
   resume, live Z adjust, E-stop at speed (position after = PCNT), laser M4.
5. 24 h mixed soak with WebUI, pendant and SD card busy: zero faults, no stalls.
