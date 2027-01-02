#!/usr/bin/env python3
"""dpCREATOR: a careless operator at random, and rules that must always hold.

    python3 tools/operator_fuzz.py <program> <folder> <first seed> <number of seeds>

Runs the PC build with a job and presses E-stop, door, Hold, Start, Stop, reset,
spindle stop, overrides, the drive's cable and a trip at random moments. Ten
times a second and more it checks what the machine really does (the simulated
drive, the output pins, the position):

  A  E-stop pressed: drive, K1 and coolant off, nothing moves
  B  no cut with a spindle that stands still
  C  door open: the spindle goes off, X and Y stand
  D  after Hold nothing in X or Y moves until Start
  E  the tool never leaves the path of the job, never cuts at a wrong depth
  F  it always answers
  K  the parser's M3/M5 and the spindle agree
  J  no spindle alarm with a drive that is fine
  I  no job goes on without its IO16
  H  nothing moves in an alarm or after a reset
  G  afterwards: released and reset it works again, and a job runs to its end
"""
import os, sys, time, random, threading
HERE = os.path.dirname(os.path.abspath(__file__))
prog, top, first, seeds = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
src = open(HERE + "/tool_change_test.py").read()
sys.argv = [sys.argv[0], prog, top, "none"]
sys.path.insert(0, HERE)
exec(compile(src[:src.index("for name, f in list(globals().items()):")], "tool_change_test.py", "exec"))
from huanyang_sim import Huanyang

Y = (0, 4, 8, 12)
JOB = "G21 G90 G17\nG0 Z5\nG0 X0 Y0\nM3 S24000\nM8\n"
for k, y in enumerate(Y):
    JOB += "G0 X%d Y%d\nG1 Z-2 F600\nG1 X%d F1500\nG0 Z5\n" % (0, y, 60)
    if k == 1:
        JOB += "M0\n"
    if k == 2:
        JOB += "M5\nG0 X30\nM3 S18000\n"
JOB += "M5\nM9\nG0 X0 Y0\nM30\n"
DOOR = "control:\n  estop_pin: gpio.15\n  safety_door_pin: gpio.16\ncoolant:\n  flood_pin: gpio.39\n"
PARK = "parking:\n  enable: true\n  axis: Z\n  target_mpos_mm: -1\n  rate_mm_per_min: 800\n  pullout_distance_mm: 3\n  pullout_rate_mm_per_min: 300\n"
PWMC = "#keep\nPWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  spinup_ms: 1000\n  spindown_ms: 1000\n  speed_map: 0=0% 24000=100%\n  off_on_alarm: true\n"
OFF = "  off_on_alarm: true\n"


class Run:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.kind = ("FB", "NOFB", "PWM", "IO")[seed % 4]
        self.park = self.r.random() < 0.5
        cfg = {"FB": FB + OFF, "NOFB": NOFB + OFF, "PWM": PWMC, "IO": PWMC}[self.kind]
        self.m = m = M("fuzz", cfg, files={"a.nc": JOB}, extra=(IO16 + DOOR.replace("gpio.39", "uart_channel1.20") if self.kind == "IO" else DOOR) + (PARK if self.park else ""), home=True, start=False)
        os.makedirs(m.d + "/native_out", exist_ok=True)
        self.hy = Huanyang(m.d, uart=1) if self.kind in ("FB", "NOFB") else None
        self.sim = io16(m.d, "--id", "dpCREATOR IO16 v1.4.0") if self.kind == "IO" else None
        self.gone = self.loop = None
        self.log, self.bad, self.t0 = [], [], time.time()
        self.estop = self.door = self.held = self.quiet = None  # since when
        self.k1_since = None
        self.trip = self.cause = 0
        self.age = time.time()
        m.on()
        time.sleep(1.2)
        m.cmd("$DPC/Position/Trust")
        m.cmd("G53 G0 Z-20")
        m.idle()
        m.cmd("G10 L20 P1 X0 Y0 Z5")
        self.zero = list(m.mpos[:2]) + [m.mpos[2] - 5]
        self.stop = False
        threading.Thread(target=self.watch, daemon=True).start()

    def say(self, a):
        self.log.append("%7.2f %-26s %s %s" % (time.time() - self.t0, a, self.m.state, [round(v, 2) for v in self.w()]))

    def w(self):
        return [self.m.mpos[i] - self.zero[i] for i in range(3)]

    def fault(self, rule, text):
        self.bad.append(rule)
        self.say("FAULT " + rule + ": " + text)

    def spinning(self):
        return self.hy.running if self.hy else ("K1" in outs(self.m))

    def watch(self):
        m = self.m
        last, k, age, standing = list(m.mpos), len(m.zs), time.time(), 0
        still, seen = 0, len(m.lines)
        while not self.stop:
            time.sleep(0.01)
            t = time.time()
            n = len(m.zs)
            if n == k:
                if t - age > 2.5:
                    self.fault("F", "no status for 2.5 s")
                    age = t
                continue
            age, k = t, n
            p, st = list(m.mpos), m.state
            d = max(abs(p[0] - last[0]), abs(p[1] - last[1]))
            dz = abs(p[2] - last[2])
            on = self.spinning()
            if not self.hy:
                self.k1_since = (self.k1_since or t) if on else None
            w = self.w()
            # A
            if self.estop and t - self.estop > 0.5:
                if on or "flood" in outs(m):
                    time.sleep(0.05)
                    if self.estop and (self.spinning() or "flood" in outs(m)):
                        self.fault("A", "E-stop pressed for %.2f s and on: %s %s" % (t - self.estop, on, outs(m)))
                if d > 0.005 or dz > 0.005:
                    self.fault("A", "E-stop pressed for %.2f s and it moves" % (t - self.estop))
            # B
            if st == "Run" and w[2] < -0.05 and d > 0.02 and t - self.trip > 6:
                turns = self.hy.rpm > 1500 if self.hy else (self.k1_since and t - self.k1_since > 0.2)
                standing = 0 if turns else standing + 1
                if standing == 3:  # a stop shows up in two reports
                    self.fault("B", "cuts with a standing spindle (%s)" % (int(self.hy.rpm) if self.hy else "K1"))
            # C
            if self.door and t - self.door > 1.5 and d > 0.005:
                self.fault("C", "door open for %.1f s and X/Y move" % (t - self.door))
            if self.door and t - self.door > 7 and on:
                self.fault("C", "door open for %.1f s and the spindle is on" % (t - self.door))
            # D
            if self.held and t - self.held > 1.2 and d > 0.005:
                self.fault("D", "Hold pressed %.1f s ago and X/Y move" % (t - self.held))
            # J
            new = m.lines[seen:]
            seen += len(new)
            if any(l.startswith("ALARM:10") for l in new) and t - self.cause > 15:
                self.fault("J", "spindle alarm, and the drive was fine")
            # I
            for since, why in ((self.gone, "the IO16 is silent"), (self.loop, "the IO16's E-stop loop is open")):
                if since and t - since > 5 and st in ("Run", "Jog") and d > 0.005:
                    self.fault("I", "%s for %.1f s and the job goes on" % (why, t - since))
            # H
            still = still + 1 if st == "Alarm" else 0
            if still > 25 and (d > 0.005 or dz > 0.005):
                self.fault("H", "moves in an alarm")
            if self.quiet and t - self.quiet > 0.6 and (d > 0.005 or dz > 0.005):
                self.fault("H", "moves %.1f s after a reset" % (t - self.quiet))
            # E
            if st in ("Run", "Hold", "Door") and w[2] < -0.05 and self.job:
                if min(abs(w[1] - y) for y in Y) > 0.06:
                    self.fault("E", "off the path")
                if st == "Run" and d > 0.05 and dz < 0.001 and abs(w[2] + 2) > 0.03:
                    self.fault("E", "cuts at depth %.2f" % w[2])
            last = p

    job = False

    def io(self, c):
        f = self.m.d + "/io16_cmd"
        open(f + ".tmp", "w").write(c)
        os.rename(f + ".tmp", f)
        time.sleep(0.12)

    def rt(self, b):
        self.m.p.stdin.write(b)

    def act(self, only=None):
        r, m = self.r, self.m
        a = r.choice(only) if only else r.choices(["hold", "start", "start2", "estop", "door", "stop", "reset", "sstop", "ovr", "ovr100", "cable", "trip", "flood", "holdstart", "starthold", "jog", "g", "fovr", "silent", "loop", "restart", "lose", "damage", "home", "probe", "mdi", "spin"],
                      [8, 14, 3, 3, 6, 2, 2, 5, 6, 3, 2, 2, 2, 3, 5, 2, 2, 3] + ([4, 4, 1, 3, 3] if self.kind == "IO" else [0] * 5) + [3, 2, 4, 2])[0]
        if a in ("cable", "trip") and not self.hy or a == "trip" and self.kind != "FB":
            a = "start"
        if a == "hold":
            self.say("!"); m.send("!"); self.held = time.time()
        elif a in ("start", "start2"):
            self.held = None
            self.say("~"); m.send("~" if a == "start" else "~~")
        elif a == "holdstart":
            m.send("!"); time.sleep(r.random() * 0.3); self.held = None; self.say("! then ~"); m.send("~")
        elif a == "starthold":
            self.held = None; m.send("~"); time.sleep(r.random() * 2.0); self.say("~ then !"); m.send("!"); self.held = time.time()
        elif a == "estop":
            self.say("E-STOP"); m.pin(15, True); self.sim and self.io("estop 1"); self.estop = time.time()
            self.held = None
            for _ in range(r.randint(0, 3)):
                time.sleep(r.random() * 0.4)
                c = r.choice(["~", "!", "\x18", "$X\n", "M3 S9000\n", "$J=G91 X3 F1000\n", "M8\n"])
                self.say("  " + repr(c)); m.send(c)
            time.sleep(0.6 + r.random())
            self.estop = None
            self.say("  released"); m.pin(15, False); self.sim and self.io("estop 0")
            time.sleep(0.3)
            if self.spinning() or "flood" in outs(m):
                self.fault("A", "on again by itself after the release")
            self.job = False
        elif a == "door":
            self.say("door open"); m.pin(16, True); self.door = time.time(); self.held = None
            for _ in range(r.randint(0, 2)):
                time.sleep(r.random())
                c = r.choice(["~", "!", b"\x9a", b"\x9e", "~"])
                self.say("  " + repr(c)); self.rt(c if isinstance(c, bytes) else c.encode())
            time.sleep(r.random() * 5)
            self.door = None
            self.say("  closed"); m.pin(16, False); time.sleep(r.random() * 0.6)
        elif a == "stop":
            self.held = None
            self.say("$Job/Stop"); m.send("$Job/Stop\n"); self.job = False
        elif a == "reset":
            self.held = None
            self.say("reset"); m.send("\x18"); self.job = False; self.quiet = time.time()
        elif a == "sstop":
            self.say("spindle stop"); self.rt(b"\x9e")
        elif a == "ovr":
            c = r.choice([b"\x9a", b"\x9b", b"\x9b\x9b\x9b", b"\x9a\x9a"]); self.say("S ovr %r" % c); self.rt(c)
        elif a == "ovr100":
            self.say("S ovr 100"); self.rt(b"\x99")
        elif a == "fovr":
            c = r.choice([b"\x91", b"\x92", b"\x90"]); self.say("F ovr %r" % c); self.rt(c)
        elif a == "flood":
            self.say("flood"); self.rt(b"\xa0")
        elif a == "cable":
            s = r.random() * 4
            self.say("cable off %.1f s" % s); self.hy.connected = False; time.sleep(s); self.hy.connected = True; self.cause = time.time(); self.say("  on")
        elif a == "trip":
            self.say("drive trips"); self.trip = self.cause = time.time(); self.hy.running = False
        elif a == "silent":
            n = r.random() * 7
            self.say("IO16 silent %.1f s" % n); self.io("silent 1"); self.gone = time.time(); time.sleep(n); self.io("silent 0"); self.gone = None
        elif a == "loop":
            n = r.random() * 7
            self.say("IO16 loop open %.1f s" % n); self.io("estop 1"); self.loop = time.time()
            for _ in range(r.randint(0, 3)):
                time.sleep(r.random() * n / 3)
                c = r.choice(["~", "!", "\x18", "\xa0"]); self.say("  " + repr(c)); self.rt(c.encode("latin1"))
                if c == "\x18":
                    self.job, self.quiet = False, time.time()
            time.sleep(r.random() * n); self.io("estop 0"); self.loop = None; self.say("  closed")
        elif a in ("restart", "lose", "damage"):
            self.say("IO16 " + a); self.io(a + ("" if a == "restart" else " 1"))
        elif a == "spin":
            # starts and stops with keys in their waits; then the parser and the spindle must agree
            self.held = self.quiet = None
            if m.state != "Idle":
                return
            for line in r.sample(["M3 S20000", "M5", "M3 S8000", "M5", "S15000", "M3 S20000"], 4) + ["M5"] * r.randint(0, 1):
                self.say(line); m.send(line + "\n")
                for _ in range(r.randint(0, 5)):
                    time.sleep(r.random() * 0.5)
                    c = r.choice([b"\x9a", b"\x9b", b"\x99", b"\x9e", b"!", b"~", b"!~", b"door", b"\xa0"])
                    self.say("  %r" % c)
                    if c == b"door":
                        m.pin(16, True); time.sleep(r.random()); m.pin(16, False)
                    else:
                        self.rt(c)
            for _ in range(40):  # let it go on, and come to rest
                time.sleep(0.25)
                if m.state in ("Hold",) or m.state.startswith("Door"):
                    m.send("~")
                elif _ > 30 and m.state == "Idle":
                    break
            if m.state == "Idle":
                g = m.g()
                time.sleep(0.3)
                if ("M5" in g) == self.spinning():
                    self.fault("K", "the parser has %s, the spindle is %s" % (g, "on" if self.spinning() else "off"))
        elif a == "home":
            self.say("$HZ"); self.held = self.quiet = None; m.send("$HZ\n")
        elif a == "probe":
            self.say("probe"); self.held = self.quiet = None; m.send("G91 G38.3 Z-4 F200\nG90\n")
        elif a == "mdi":
            c = r.choice(["M3 S12000\nG4 P1\nG0 X5\nM5\n", "G4 P2\nG0 X3\n", "M8\nG0 Z8\nM9\n", "G0 X20 Y2\nG0 X0\n"])
            self.say("typed " + repr(c)); self.held = self.quiet = None; m.send(c)
        elif a == "jog":
            self.say("jog"); self.held = self.quiet = None; m.send("$J=G91 G21 Z1 F600\n")
        elif a == "g":
            self.say("$G"); m.send("$G\n")

    def recover(self):
        """Released, reset, unlocked: everything off, then ready"""
        m = self.m
        self.held = self.job = self.quiet = None
        m.pin(15, False); m.pin(16, False)
        if self.sim:
            self.io("silent 0"); self.io("estop 0")
        self.say("-- recover")
        for _ in range(3):
            m.send("\x18")
            time.sleep(4 if self.sim else 2.5)
            if m.state.startswith("Door"):
                m.send("~")
                time.sleep(1)
            m.cmd("$X", 5)
            if m.wait_state("Idle", 4):
                break
        time.sleep(1.5)
        if m.state != "Idle":
            return self.fault("G", "not ready after the reset: " + m.state)
        if self.spinning() or "flood" in outs(m):
            self.fault("G", "ready, and still on: %s" % outs(m))
        m.cmd("$DPC/Position/Trust")
        m.cmd("$Job/Discard")
        self.rt(b"\x99\x90")
        m.cmd("G90 G21 G54")
        m.cmd("G0 Z5", 8)
        m.idle(20)

    def good_job(self):
        m = self.m
        n, k = len(m.lines), len(m.zs)
        if m.start("a.nc") != "started":
            return self.fault("G", "the job does not start: " + " | ".join(m.lines[n:])[-300:])
        self.job, t, xmax = True, time.time(), {}
        self.say("-- a whole job")
        while time.time() - t < 90 and not any("Pgm End" in l or "Program End" in l for l in m.lines[n:]):
            if m.state == "Hold":
                m.send("~")
                time.sleep(0.5)
            time.sleep(0.02)
        ok = m.idle(10)
        for p in m.zs[k:]:
            if p[2] - self.zero[2] < -1.9:
                y = min(Y, key=lambda y: abs(p[1] - self.zero[1] - y))
                a = xmax.setdefault(y, [99, -99])
                a[0], a[1] = min(a[0], p[0] - self.zero[0]), max(a[1], p[0] - self.zero[0])
        whole = all(y in xmax and xmax[y][0] < 3 and xmax[y][1] > 57 for y in Y)
        if not ok or not whole:
            self.fault("G", "the job did not run whole: %s %s" % (m.state, xmax))
        if self.spinning():
            self.fault("G", "spindle on after the job")
        self.job = False


total = 0
for seed in range(first, first + seeds):
    R = Run(seed)
    m = R.m
    for episode in range(3):
        if m.start("a.nc") != "started":
            R.fault("G", "the job does not start: " + " | ".join(m.lines[-4:]))
            break
        R.job = True
        R.say("-- episode")
        time.sleep(R.r.random() * 3)
        for _ in range(R.r.randint(8, 30)):
            R.act()
            total += 1
            time.sleep(R.r.choice((0.02, 0.1, 0.4, 1, 2)) * R.r.random())
        R.recover()
        if m.state == "Idle":  # the same without a job: homing, probing, typed lines
            R.say("-- by hand")
            for _ in range(3):
                R.act(only=("home", "probe", "mdi", "jog", "spin", "spin"))
                time.sleep(R.r.random() * 1.5)
                R.act(only=("estop", "door", "hold", "reset", "stop", "starthold", "sstop", "ovr"))
                time.sleep(R.r.random())
                R.act(only=("start", "start", "hold", "mdi", "reset"))
                total += 3
                time.sleep(R.r.random() * 2)
            R.recover()
    R.good_job()
    R.stop = True
    time.sleep(0.05)
    dead = m.p.poll() is not None or any("AddressSanitizer" in l or "runtime error" in l or "panic" in l.lower() for l in m.out)
    if dead:
        R.bad.append("crash")
    print("%s seed %d %s%s: %d actions so far%s" % ("FAIL" if R.bad else "ok  ", seed, R.kind, " parking" if R.park else "", total, "" if not R.bad else " " + str(R.bad[:6])), flush=True)
    if R.bad:
        open(top + "/fuzz_%d.log" % seed, "w").write("\n".join(R.log) + "\n\n" + "\n".join(m.out[-600:]))
        i = next(i for i, l in enumerate(R.log) if "FAULT" in l) if any("FAULT" in l for l in R.log) else len(R.log)
        print("\n".join("      " + l for l in R.log[max(0, i - 9):i + 3]), flush=True)
    m.cut()
    if R.sim:
        R.sim.kill()
print("DONE %d actions" % total)
