#!/usr/bin/env python3
# A job stopped part way through a block must end exactly where it would
# without the stop, to the step (host build, CI):
#
#   python3 tools/hold_resume_test.py .pio/build/linux_x86_64/program <empty dir>
#
# A job of diagonal lines and arcs (every block steps X and Y on different
# event counts, so the Bresenham counters of a block stopped part way
# matter) is held at several moments, then
#   a) resumed (~),
#   b) rewound by the wheel and continued ($Rewind/Continue),
#   c) rewound, raised 0.1 mm ($Rewind/Z, a Z move in between), continued.
# Each run must end at the job's last point (Z 0.1 higher after c), exactly:
# the reported position is compared to the step (steps_per_mm 80: 0.0125 mm).
# Before Dec 2026 the rest of a block resumed after motion in between (the
# rewind, its Z move, safety-door parking) started with fresh Bresenham
# counters, and b)/c) ended one step off about every other run.
import os, re, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
os.makedirs(d + "/native_localfs", exist_ok=True)
os.makedirs(d + "/native_sd", exist_ok=True)
SPM = 80
axis = """  {a}:
    steps_per_mm: 80
    max_rate_mm_per_min: 6000
    acceleration_mm_per_sec2: 500
    max_travel_mm: 1000
    motor0:
      null_motor:
"""
open(d + "/native_localfs/config.yaml", "w").write("name: holdresume\nboard: host\naxes:\n" + "".join(axis.format(a=a) for a in "xyz"))
# ~7 s at F1200: diagonals with odd ratios, arcs both ways (end points on
# their circles to 0.1 um), ends at 2.2554,7.4739,5
g = ["G21 G90", "G0 X0 Y0 Z0", "G1 X17.3 Y5.9 F1200", "G1 X3.1 Y21.7", "G2 X13.1 Y21.7 I5 J0", "G3 X19.8658 Y12.0375 I0 J-7.2",
     "G1 X-4.7 Y9.3", "G2 X2.2554 Y7.4739 I4.4 J2.6", "G0 Z5", "M2"]
open(d + "/native_sd/hr.nc", "w").write("\n".join(g) + "\n")
END = (2.2554, 7.4739, 5.0)

p = subprocess.Popen([prog, "-"], cwd=d, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
lines = []


def rd():
    b = b""
    while True:
        c = p.stdout.read(1)
        if not c:
            return
        b += c
        if c == b"\n":
            lines.append(b.decode(errors="replace").strip())
            b = b""


threading.Thread(target=rd, daemon=True).start()


def send(s):
    p.stdin.write(s.encode())
    p.stdin.flush()


def status():
    n = len(lines)
    send("?")
    for _ in range(40):
        time.sleep(0.05)
        for l in lines[n:]:
            if l.startswith("<"):
                return l
    return ""


def wait_state(st, maxs):
    t = time.time()
    s = ""
    while time.time() - t < maxs:
        s = status()
        if s.startswith("<" + st):
            return s
        time.sleep(0.1)
    return s


def mpos(s):
    m = re.search(r"MPos:([-\d.]+),([-\d.]+),([-\d.]+)", s)
    return tuple(float(v) for v in m.groups()) if m else None


fails = []


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)


try:
    time.sleep(2.5)
    send("$DPC/Position/Trust\n")  # no homing here: say the position is right, or jobs are refused (DpcPosition.h)
    # The job alone, as the reference
    send("$SD/Run=/hr.nc\n")
    time.sleep(1.0)
    m = mpos(wait_state("Idle", 30))
    check(m is not None and all(abs(m[i] - END[i]) < 0.5 / SPM for i in range(3)), "the job alone ends at %s (%s)" % (END, m))
    for mode in ("resume", "rewind", "rewind+z"):
        for t in (1.3, 1.7, 2.4, 3.1, 3.8, 4.4, 5.0):
            send("G90 G0 X0 Y0 Z0\n")
            wait_state("Idle", 20)
            n0 = len(lines)
            send("$SD/Run=/hr.nc\n")
            time.sleep(t)
            send("!")
            wait_state("Hold:0", 5)
            dz = 0.0
            if mode == "resume":
                send("~")
            else:
                send("$Rewind/Start\n")
                time.sleep(0.3)
                for i in range(4):
                    send("$Rewind/Move=-1.5\n")
                    time.sleep(0.15)
                time.sleep(1.0)
                if mode == "rewind+z":
                    send("$Rewind/Z=+0.1\n")
                    time.sleep(0.8)
                    dz = 0.1
                send("$Rewind/Continue\n")
            time.sleep(0.5)
            s = wait_state("Idle", 30)
            m = mpos(s)
            want = (END[0], END[1], END[2] + dz)
            ok = m is not None and all(abs(m[i] - want[i]) < 0.5 / SPM for i in range(3))
            check(ok, "%s, held at %.1f s: ends at %s (%s)" % (mode, t, want, m))
            if not ok:
                print("     last messages: %s" % [l for l in lines[n0:] if "Rewind" in l or "error" in l or "ALARM" in l][-6:])
                send("\x18")  # reset, so the next run starts clean
                time.sleep(1.5)
                send("$X\n")
                time.sleep(0.5)
    errs = [l for l in lines if "RewindErr" in l or "ALARM" in l or l.startswith("error")]
    check(not errs, "no errors (%s)" % errs[:3])
finally:
    p.kill()

print("%d fails" % len(fails))
sys.exit(1 if fails else 0)
