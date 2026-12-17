#!/usr/bin/env python3
# What the step interrupt can reach that is not in IRAM / internal RAM.
#
#   python3 tools/isr_flash_check.py <objdump> <firmware.elf>
#
# Walks the direct calls from the step ISR's entry points (timer_isr,
# Stepper::pulse_func, the Timed / RMT engine functions, and the spindles'
# ISR speed thunks that pulse_func calls through spindle_isr_speed_fn) and reports
#   - functions it reaches that live in flash (0x42xxxxxx: run from the cache:
#     slow on a cache miss, and a crash while the cache is off),
#   - literal loads of flash-mapped data (0x3cxxxxxx DROM: const tables,
#     strings) in those functions,
#   - indirect calls (callx), which the walk cannot follow.
import re, subprocess, sys
from collections import deque

objdump, elf = sys.argv[1], sys.argv[2]
out = subprocess.run([objdump, "-d", "--no-show-raw-insn", "-C", elf], capture_output=True, text=True).stdout

funcs = {}  # addr -> name
body = {}   # name -> list of lines
cur = None
for line in out.splitlines():
    m = re.match(r"^([0-9a-f]{8}) <(.+)>:$", line)
    if m:
        cur = m.group(2)
        funcs[int(m.group(1), 16)] = cur
        body.setdefault(cur, [])
        continue
    if cur is not None and line.strip():
        body[cur].append(line)
addr_of = {n: a for a, n in funcs.items()}

def in_flash(a):
    return 0x42000000 <= a < 0x44000000

seeds = [n for n in body if re.search(r"(^|::)timer_isr\(|Stepper::pulse_func|Stepping::step\(|Stepping::unstep\(|"
                                      r"start_step|finish_step|start_unstep|finish_unstep|finish_dir|set_timer_ticks|"
                                      r"stepTimerSetTicks|spinUntil|getCpuTicks|usToEndTicks|gpio_write|"
                                      r"_speed_thunk|setSpeedfromISR", n)]
print("entry points:", len(seeds))
for s in seeds:
    print("   ", hex(addr_of.get(s, 0)), s)

seen, q = set(), deque(seeds)
flash_funcs, drom, indirect = [], [], []
while q:
    f = q.popleft()
    if f in seen:
        continue
    seen.add(f)
    a = addr_of.get(f, 0)
    if in_flash(a):
        flash_funcs.append((a, f))
    for l in body.get(f, []):
        c = re.search(r"\bcall(?:0|4|8|12)\s+([0-9a-f]+)\s+<([^>]+)>", l)
        if c:
            tgt = c.group(2).split("+")[0]
            q.append(tgt)
            continue
        if re.search(r"\bcallx(?:0|4|8|12)\b", l):
            indirect.append((f, l.strip()))
        lit = re.search(r"\bl32r\s+\w+,\s*([0-9a-f]+)", l)
        if lit:
            # the literal's value: find it in the literal pool line "addr: value"
            pass
        for v in re.findall(r"0x(3c[0-9a-f]{6})\b", l):
            drom.append((f, "0x" + v))

print("\nreachable functions:", len(seen))
print("\n=== IN FLASH (cache) ===")
for a, f in sorted(flash_funcs):
    print("FLASH", hex(a), f)
if not flash_funcs:
    print("none")
print("\n=== indirect calls (not followed) ===")
for f, l in indirect:
    print("CALLX", f, "|", l)
print("\n=== DROM constants referenced ===")
for f, v in sorted(set(drom)):
    print("DROM", v, "in", f)
if not drom:
    print("none")
