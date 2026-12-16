#!/usr/bin/env python3
# Homed state on the host build (CI): the status report's |H: (axes homed since
# boot), $Homed, the E-stop input moving vs at rest, the safe lift for a Z that
# is not homed, and a recovery record of a job that ran before homing.
#
#   python3 tools/homed_state_test.py .pio/build/linux_x86_64/program <empty dir>
#
# The Z limit switch is simulated: native_gpio/5 exists while MPos Z >= 10
# (gpio.c reads an input high while its file exists). Each Prog() is a fresh
# boot with the machine at MPos 0.
#
# 1. Boot: |H: empty, $Homed lists none. $HZ: |H:Z, $Homed Z.
# 2. Restart: |H: empty again.
# 3. Not homed: #<_dpc_safe_z> is 10 mm above the work Z zero, never below the
#    tool; Park (G53 G0 Z#<_dpc_safe_z>) only goes up. Homed: 0 (the top).
# 4. Home Z, jog, E-stop while jogging: alarm, |H: empty.
# 5. Home Z, E-stop while Idle: alarm, |H: empty - the R3.1 E-stop cuts the
#    drives' power, so the position is lost at rest too.
# 6. A job started before homing, power cut: after homing, the recovery asks
#    for the zero again (RecoveryReady:rezero); $Job/Zeroed; then ok.
# 7. A job started after homing Z, power cut: X Y (no homing) need the zero again.
# 8. Position not trusted: lost at boot / alarm 3, a job refused (error:140),
#    a macro still runs, homing / G10 L20 (active WCS) / G92 / Trust clear it,
#    an E-stop at rest sets it (alarm 13), and Trust clears it again.
import os, re, signal, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
for sub in ("native_localfs", "native_sd", "native_gpio"):
    os.makedirs(d + "/" + sub, exist_ok=True)
LIMIT = d + "/native_gpio/5"
ESTOP = d + "/native_gpio/6"
cfg = """name: homed
board: host
start:
  must_home: false
control:
  estop_pin: gpio.6
axes:
  x:
    steps_per_mm: 80
    max_rate_mm_per_min: 6000
    acceleration_mm_per_sec2: 500
    max_travel_mm: 1000
    motor0:
      null_motor:
  y:
    steps_per_mm: 80
    max_rate_mm_per_min: 6000
    acceleration_mm_per_sec2: 500
    max_travel_mm: 1000
    motor0:
      null_motor:
  z:
    steps_per_mm: 80
    max_rate_mm_per_min: 3000
    acceleration_mm_per_sec2: 500
    max_travel_mm: 100
    homing:
      cycle: 1
      positive_direction: true
      mpos_mm: 0
      seek_mm_per_min: 300
      feed_mm_per_min: 60
      settle_ms: 50
    motor0:
      limit_pos_pin: gpio.5
      hard_limits: false
      pulloff_mm: 1
      null_motor:
"""
open(d + "/native_localfs/config.yaml", "w").write(cfg)
g = ["G21 G91"] + ["G1 X%d F600" % (1 if i % 2 == 0 else -1) for i in range(300)] + ["G90", "M2"]
open(d + "/native_sd/long.nc", "w").write("\n".join(g) + "\n")
open(d + "/native_sd/short.nc", "w").write("G21 G91\nG1 X1 F600\nG1 X-1\nG90\nM2\n")
os.makedirs(d + "/native_sd/.dpc", exist_ok=True)
open(d + "/native_sd/.dpc/m.nc", "w").write("G4 P0.1\n")

fails = []


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)


def setpin(path, on):
    if on and not os.path.exists(path):
        open(path, "w").close()
    elif not on and os.path.exists(path):
        os.remove(path)


class Prog:
    def __init__(self):
        setpin(LIMIT, False)
        setpin(ESTOP, False)
        self.p = subprocess.Popen([prog, "-"], cwd=d, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        self.lines = []
        self.switch = False  # simulate the Z switch from the reported MPos
        threading.Thread(target=self.rd, daemon=True).start()
        threading.Thread(target=self.sw, daemon=True).start()
        time.sleep(2.0)

    def rd(self):
        b = b""
        while True:
            c = self.p.stdout.read(1)
            if not c:
                return
            b += c
            if c == b"\n":
                l = b.decode(errors="replace").strip()
                self.lines.append(l)
                b = b""
                if self.switch:
                    m = re.search(r"MPos:[-\d.]+,[-\d.]+,([-\d.]+)", l)
                    if m:
                        setpin(LIMIT, float(m.group(1)) >= 10.0)

    def sw(self):
        while self.p.poll() is None:
            if self.switch:
                self.send("?")
            time.sleep(0.02)

    def send(self, s):
        try:
            self.p.stdin.write(s.encode())
            self.p.stdin.flush()
        except Exception:
            pass

    def ask(self, cmd, pat, wait=2.0):
        n = len(self.lines)
        self.send(cmd + "\n")
        t = time.time()
        while time.time() - t < wait:
            for l in self.lines[n:]:
                if re.search(pat, l):
                    return l
            time.sleep(0.05)
        return ""

    def status(self):
        n = len(self.lines)
        self.send("?")
        t = time.time()
        while time.time() - t < 2:
            for l in self.lines[n:]:
                if l.startswith("<"):
                    return l
            time.sleep(0.02)
        return ""

    def homed(self):
        m = re.search(r"\|H:([A-Z]*)", self.status())
        return m.group(1) if m else None

    def mpos_z(self):
        m = re.search(r"MPos:[-\d.]+,[-\d.]+,([-\d.]+)", self.status())
        return float(m.group(1)) if m else None

    def wait_state(self, st, secs):
        t = time.time()
        while time.time() - t < secs:
            s = self.status()
            if s.startswith("<" + st):
                return s
            time.sleep(0.1)
        return self.status()

    def home_z(self):
        self.switch = True
        n = len(self.lines)
        self.send("$HZ\n")
        t = time.time()
        ok = False
        while time.time() - t < 30:
            if any(l.startswith("[MSG:Homed:") for l in self.lines[n:]):
                ok = True
                break
            time.sleep(0.05)
        self.wait_state("Idle", 5)
        self.switch = False
        setpin(LIMIT, False)
        if not ok:
            print("     (homing output: %s)" % [l for l in self.lines[n:] if not l.startswith("<")][-8:])
        return ok

    def cut(self):
        self.p.send_signal(signal.SIGKILL)
        self.p.wait()

    def quit(self):
        try:
            self.p.stdin.close()
        except Exception:
            pass
        try:
            self.p.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()


def param(pr, name):
    l = pr.ask("(print,%%f #<%s>)" % name, r"^\[MSG:INFO: PRINT|^\[MSG:.*\d", 2)
    m = re.search(r"(-?\d+\.\d+)\s*\]?$", l)
    return float(m.group(1)) if m else None


try:
    # 1. Boot, then home Z
    pr = Prog()
    check(pr.homed() == "", "boot: |H: with no axes (%r)" % pr.homed())
    l = pr.ask("$Homed", r"HomedAxes")
    check("[MSG:HomedAxes::of=Z]" in l, "boot: $Homed none of Z (%s)" % l)
    check(pr.home_z(), "$HZ finishes")
    check(pr.homed() == "Z", "after $HZ: |H:Z (%r)" % pr.homed())
    l = pr.ask("$Homed", r"HomedAxes")
    check("[MSG:HomedAxes:Z:of=Z]" in l, "after $HZ: $Homed Z (%s)" % l)
    s = param(pr, "_dpc_safe_z")
    check(s is not None and abs(s) < 1e-3, "homed: #<_dpc_safe_z> = 0, the top (%s)" % s)
    pr.quit()

    # 2. Restart: nothing homed
    pr = Prog()
    check(pr.homed() == "", "restart: |H: with no axes (%r)" % pr.homed())

    # 3. Not homed: the safe lift is above the work zero, never down
    pr.ask("$J=G91 G21 Z5 F1000", r"^ok")
    pr.wait_state("Idle", 5)
    pr.ask("G10 L20 P1 Z0", r"^ok")  # work Z zero at MPos 5
    s = param(pr, "_dpc_safe_z")
    check(s is not None and abs(s - 15.0) < 1e-3, "not homed: #<_dpc_safe_z> = work Z0 + 10 = 15 (%s)" % s)
    pr.ask("$J=G91 G21 Z25 F3000", r"^ok")  # MPos 30: above that
    pr.wait_state("Idle", 5)
    s = param(pr, "_dpc_safe_z")
    check(s is not None and abs(s - 30.0) < 1e-3, "not homed, tool higher: #<_dpc_safe_z> = where it is (30) (%s)" % s)
    pr.ask("G53 G0 Z#<_dpc_safe_z>", r"^ok|error")
    pr.wait_state("Idle", 5)
    z = pr.mpos_z()
    check(z is not None and abs(z - 30.0) < 1e-3, "Park when not homed does not move down (MPos Z %s)" % z)

    # 4. Home Z, jog, E-stop while jogging
    check(pr.home_z(), "$HZ finishes (2)")
    check(pr.homed() == "Z", "homed again: |H:Z")
    pr.send("$J=G91 G21 X200 F3000\n")
    time.sleep(0.6)
    check(pr.status().startswith("<Jog"), "jogging")
    setpin(ESTOP, True)
    s = pr.wait_state("Alarm", 3)
    check(s.startswith("<Alarm"), "E-stop while jogging: alarm (%s)" % s[:30])
    check(pr.homed() == "", "E-stop while jogging: |H: with no axes (%r)" % pr.homed())
    setpin(ESTOP, False)
    pr.send("\x18")
    time.sleep(1.0)
    pr.quit()

    # 5. Home Z, E-stop while Idle
    pr = Prog()
    check(pr.home_z(), "$HZ finishes (3)")
    setpin(ESTOP, True)
    s = pr.wait_state("Alarm", 3)
    check(s.startswith("<Alarm"), "E-stop while Idle: alarm (%s)" % s[:30])
    check(pr.homed() == "", "E-stop while Idle: |H: with no axes (%r)" % pr.homed())
    setpin(ESTOP, False)
    pr.send("\x18")
    time.sleep(1.0)
    pr.status()
    check(pr.homed() == "", "after the reset: still not homed (%r)" % pr.homed())
    pr.quit()

    # 6. A job started before homing, cut off; homing alone is not enough
    pr = Prog()
    pr.ask("$DPC/Position/Trust", r"^ok")  # X/Y have no homing: say the position is right
    pr.ask("$Recovery/Interval=1", r"^ok", 1)
    pr.send("$SD/Run=/long.nc\n")
    time.sleep(4)
    pr.cut()
    pr = Prog()
    l = pr.ask("$Job/Recovery", r"\[MSG:Recovery:", 5)
    check(l.startswith("[MSG:Recovery:interrupted:"), "job cut off is offered (%s)" % l)
    check(pr.home_z(), "$HZ finishes (4)")
    l = pr.ask("$Job/Recovery", r"RecoveryReady", 3)
    check(l == "[MSG:RecoveryReady:rezero]", "ran before homing: asks for the zero after homing (%s)" % l)
    l = pr.ask("$Job/Resume=10", r"RecoveryErr", 3)
    check("set X/Y/Z zero again" in l, "resume refused until the zero is confirmed (%s)" % l)
    pr.ask("$Job/Zeroed", r"RecoveryReady", 3)
    l = pr.ask("$Job/Recovery", r"RecoveryReady", 3)
    check(l == "[MSG:RecoveryReady:ok]", "after $Job/Zeroed: ok (%s)" % l)
    l = pr.ask("$DPC/Position", r"JSON")
    check('"lost":""' in l, "$Job/Zeroed also trusts the position (%s)" % l)
    pr.ask("$Job/Discard", r"Recovery", 3)
    pr.quit()

    # 7. A job started after homing Z, cut off: Z homes again, but X and Y
    #    (no homing) lost their position - the zero again on X Y, then ok
    pr = Prog()
    check(pr.home_z(), "$HZ finishes (5)")
    pr.ask("G10 L20 P1 X0 Y0", r"^ok")
    pr.ask("$Recovery/Interval=1", r"^ok", 1)
    pr.send("$SD/Run=/long.nc\n")
    time.sleep(4)
    pr.cut()
    pr = Prog()
    check(pr.home_z(), "$HZ finishes (6)")
    l = pr.ask("$Job/Recovery", r"RecoveryReady", 3)
    check(l == "[MSG:RecoveryReady:rezero]", "ran homed, X Y without homing: asks for their zero (%s)" % l)
    l = pr.ask("$Job/Resume=10", r"RecoveryErr", 3)
    check("position lost on XY" in l, "resume names the axes (%s)" % l)
    pr.ask("G10 L20 P1 X0 Y0", r"^ok")
    l = pr.ask("$Job/Recovery", r"RecoveryReady", 3)
    check(l == "[MSG:RecoveryReady:ok]", "X Y zero set again: ok (%s)" % l)
    pr.ask("$Job/Discard", r"Recovery", 3)
    pr.quit()

    # 8. Position not trusted (DpcPosition.h)
    pr = Prog()
    l = pr.ask("$DPC/Position", r"JSON")
    check(l == '[JSON:{"lost":"XYZ","since":"restart"}]', "boot: every axis lost since restart (%s)" % l)
    l = pr.ask("$SD/Run=/short.nc", r"^error|PosLost|Position lost", 3)
    n = len(pr.lines)
    time.sleep(0.3)
    txt = "\n".join(pr.lines[-20:])
    check("Position lost on XYZ" in txt and "error:140" in txt, "a job is refused while lost (%s)" % l)
    l = pr.ask("$SD/Run=/.dpc/m.nc", r"^ok|^error", 3)
    check(l == "ok", "a macro still runs while lost (%s)" % l)
    time.sleep(1.0)  # the macro (a G4) finishes
    pr.wait_state("Idle", 5)
    check(pr.home_z(), "$HZ finishes (7)")
    l = pr.ask("$DPC/Position", r"JSON")
    check('"lost":"XY"' in l, "homing Z: Z trusted (%s)" % l)
    n = len(pr.lines)
    pr.ask("G10 L20 P1 X0", r"^ok")
    check("[MSG:DPC:PosLost:Y]" in pr.lines[n:], "G10 L20 X: X trusted, message (%s)" % pr.lines[n:])
    pr.ask("G10 L20 P2 Y0", r"^ok")
    l = pr.ask("$DPC/Position", r"JSON")
    check('"lost":"Y"' in l, "G10 on a WCS that is not active: Y still lost (%s)" % l)
    pr.ask("G92 Y0", r"^ok")
    l = pr.ask("$DPC/Position", r"JSON")
    check(l == '[JSON:{"lost":"","since":""}]', "G92 Y: all trusted (%s)" % l)
    pr.ask("G92.1", r"^ok")
    pr.send("$SD/Run=/long.nc\n")
    s = pr.wait_state("Run", 3)
    check(s.startswith("<Run"), "a job runs when trusted (%s)" % s[:20])
    time.sleep(0.5)
    pr.send("\x18")  # reset while moving: alarm 3
    time.sleep(1.0)
    l = pr.ask("$DPC/Position", r"JSON")
    check(l == '[JSON:{"lost":"XYZ","since":"alarm 3"}]', "reset while moving: every axis lost, alarm 3 (%s)" % l)
    pr.ask("$X", r"^ok")
    n = len(pr.lines)
    pr.ask("$DPC/Position/Trust", r"^ok")
    check("[MSG:DPC:PosLost:]" in pr.lines[n:], "$DPC/Position/Trust: all trusted, message")
    setpin(ESTOP, True)
    pr.wait_state("Alarm", 3)
    l = pr.ask("$DPC/Position", r"JSON")
    check(l == '[JSON:{"lost":"XYZ","since":"alarm 13"}]', "E-stop at rest: every axis lost, alarm 13 (%s)" % l)
    setpin(ESTOP, False)
    pr.send("\x18")
    time.sleep(1.0)
    pr.ask("$X", r"^ok|error")
    pr.ask("$DPC/Position/Trust", r"^ok")
    l = pr.ask("$DPC/Position", r"JSON")
    check(l == '[JSON:{"lost":"","since":""}]', "after an E-stop the operator can take the position (Trust) (%s)" % l)
    pr.quit()
finally:
    setpin(LIMIT, False)
    setpin(ESTOP, False)

print("%d fails" % len(fails))
sys.exit(1 if fails else 0)
