#!/usr/bin/env python3
# Handwheel rewind on the host build (CI): smooth motion, Continue, reset.
#
#   python3 tools/rewind_test.py .pio/build/linux_x86_64/program <empty dir>
#
# 1. A job of arcs and lines, held; $Rewind/Move as the pendant sends it (every
#    150 ms): the tool keeps moving (no stop between the requests), follows the
#    wheel exactly, and stops soon after the wheel stops.
# 2. Z +0.1, Continue: the job re-cuts to the hold point and ends where it
#    should, 0.1 mm higher.
# 3. Reset while the rewind moves: ALARM:3 (position may be lost), and the next
#    job runs normally.
# 4. Safety door opened while rewound, closed, cycle start: back to Hold with
#    the rewind still on (the job does not resume from the rewound position);
#    Continue then ends the job where it should.
import os, re, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
os.makedirs(d + "/native_localfs", exist_ok=True)
os.makedirs(d + "/native_sd", exist_ok=True)
axis = """  {a}:
    steps_per_mm: 80
    max_rate_mm_per_min: 6000
    acceleration_mm_per_sec2: 500
    max_travel_mm: 1000
    motor0:
      null_motor:
"""
os.makedirs(d + "/native_gpio", exist_ok=True)
door = d + "/native_gpio/5"  # the safety door input: file there = high = closed
open(door, "w").close()
open(d + "/native_localfs/config.yaml", "w").write("name: rewind\nboard: host\ncontrol:\n  safety_door_pin: gpio.5:low\naxes:\n" +
                                                   "".join(axis.format(a=a) for a in "xyz"))
g = ["G21 G90", "G0 X0 Y0", "G1 X10 Y0 F1200"] + ["G2 X10 Y0 I-10 J0"] * 2 + ["G1 X30 Y0", "G1 X30 Y20", "G1 X0 Y20", "G1 X0 Y0", "G0 Z5", "M2"]
open(d + "/native_sd/rw.nc", "w").write("\n".join(g) + "\n")

fails = []
def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)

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
            lines.append((time.time(), b.decode(errors="replace").strip()))
            b = b""
threading.Thread(target=rd, daemon=True).start()
def send(s):
    p.stdin.write(s if isinstance(s, bytes) else s.encode())
    p.stdin.flush()
def status():
    n = len(lines)
    send("?")
    time.sleep(0.12)
    st = [l for t, l in lines[n:] if l.startswith("<")]
    return st[-1] if st else ""
def wait_state(state, maxs):
    t = time.time()
    while time.time() - t < maxs:
        s = status()
        if s.startswith("<" + state):
            return s
        time.sleep(0.2)
    return status()
def mpos(s):
    m = re.search(r"MPos:([-\d.]+),([-\d.]+),([-\d.]+)", s)
    return tuple(float(v) for v in m.groups()) if m else None

time.sleep(2.5)
send("$DPC/Position/Trust\n")  # no homing here: say the position is right, or jobs are refused (DpcPosition.h)
try:
    # 1. Smooth rewind
    send("$SD/Run=/rw.nc\n")
    time.sleep(4.0)
    send("!")
    wait_state("Hold:0", 5)
    send("$Rewind/Start\n")
    time.sleep(0.3)
    polling = [True]
    def poll():
        while polling[0]:
            send("?")
            time.sleep(0.01)
    t0 = time.time()
    threading.Thread(target=poll, daemon=True).start()
    for i in range(16):  # 2 mm per 150 ms = 13 mm/s, slower than the path feed (20 mm/s)
        send("$Rewind/Move=-2\n")
        time.sleep(0.15)
    wheel_stop = time.time()
    time.sleep(1.5)
    polling[0] = False
    time.sleep(0.2)
    pos = []
    for t, l in lines:
        m = mpos(l)
        if m and t >= t0 and l.startswith("<"):
            pos.append((t, m))
    # Speed over windows of at least 80 ms of arrival time: status lines can
    # reach this script in bursts (pipe buffering on a busy CI runner), and a
    # speed over two lines that arrived together is meaningless - one such
    # outlier as the "peak" made every other sample look slow (99 %).
    sp = []
    j = 0
    for i in range(len(pos)):
        t, a = pos[i]
        while j + 1 < i and t - pos[j + 1][0] >= 0.08:
            j += 1
        t1, b = pos[j]
        if t - t1 >= 0.08:
            sp.append((t, ((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2) ** 0.5 / (t - t1)))
    moving = [x for x in sp if x[1] > 0.5]
    a, b = moving[0][0], moving[-1][0]
    mid = [v for t, v in sp if a + 0.6 <= t <= b - 0.3]  # after the wheel's pace is known, before it ends
    peak = sorted(mid)[int(0.9 * (len(mid) - 1))]  # 90th percentile: robust to a stray sample
    slow = sum(1 for v in mid if v < 0.5 * peak) / len(mid)  # stop-and-go spends much of its time slow
    gaps = sorted(pos[i][0] - pos[i - 1][0] for i in range(1, len(pos)))
    print("     (rewind speed: %d windows, 90th pct %.1f mm/s, median %.1f mm/s, max %.1f; status line gaps median %.3f s, max %.3f s)" %
          (len(mid), peak, sorted(mid)[len(mid) // 2], max(mid), gaps[len(gaps) // 2], gaps[-1]))
    check(slow < 0.1, "rewind by hand keeps moving between the wheel's requests (%.0f %% of the time below half speed)" % (slow * 100))
    rw = [l for t, l in lines if l.startswith("[MSG:Rewind:active")]
    s_back = float(rw[-1].split(":")[3]) if rw else -1
    check(abs(s_back - 32.0) < 0.01, "follows the wheel: 32 mm back (%.3f)" % s_back)
    check(b - wheel_stop < 0.5, "stops %.2f s after the wheel" % (b - wheel_stop))

    # 2. Z +0.1, Continue: the job ends 0.1 mm higher
    send("$Rewind/Z=+0.1\n")
    time.sleep(0.8)
    send("$Rewind/Continue\n")
    end = wait_state("Idle", 60)
    m = mpos(end)
    check(m is not None and abs(m[0]) < 0.01 and abs(m[1]) < 0.01 and abs(m[2] - 5.1) < 0.01, "Continue: job ends at 0,0,5.1 (%s)" % (m,))
    errs = [l for t, l in lines if "RewindErr" in l or "ALARM" in l or l.startswith("error")]
    check(not errs, "no errors (%s)" % errs)

    # 3. Reset while the rewind moves
    send("$SD/Run=/rw.nc\n")
    time.sleep(4.0)
    send("!")
    wait_state("Hold:0", 5)
    send("$Rewind/Start\n")
    time.sleep(0.3)
    for i in range(4):
        send("$Rewind/Move=-3\n")
        time.sleep(0.15)
    send(b"\x18")
    time.sleep(1.5)
    check(any("ALARM:3" in l for t, l in lines), "reset while rewinding: ALARM:3")
    send("$X\n")
    time.sleep(0.5)
    # A reset while moving loses the position (DpcPosition.h): the next job is
    # refused until the zero is set again or the operator trusts it
    n = len(lines)
    send("$SD/Run=/rw.nc\n")
    time.sleep(0.5)
    check(any("error:140" in l for t, l in lines[n:]), "after the reset: a job is refused (position lost)")
    send("$DPC/Position/Trust\n")
    time.sleep(0.3)
    send("$SD/Run=/rw.nc\n")
    time.sleep(1.0)
    end = wait_state("Idle", 60)
    m = mpos(end)
    check(m is not None and abs(m[0]) < 0.01 and abs(m[1]) < 0.01 and abs(m[2] - 5.0) < 0.01, "next job runs normally (%s)" % (m,))

    # 4. Safety door while rewound
    send("$SD/Run=/rw.nc\n")
    time.sleep(4.0)
    send("!")
    wait_state("Hold:0", 5)
    send("$Rewind/Start\n")
    time.sleep(0.3)
    for i in range(5):
        send("$Rewind/Move=-2\n")
        time.sleep(0.15)
    time.sleep(1.0)
    before = mpos(status())
    os.remove(door)
    s = wait_state("Door", 5)
    check(s.startswith("<Door"), "door opened: Door (%s)" % s)
    time.sleep(0.5)
    open(door, "w").close()
    time.sleep(0.5)
    send("~")
    time.sleep(1.5)
    s = status()
    check(s.startswith("<Hold") and mpos(s) == before, "door closed, cycle start: Hold where it was rewound to (%s)" % s)
    n = len(lines)
    send("$Rewind\n")
    time.sleep(0.3)
    check(any("Rewind:active" in l for t, l in lines[n:]), "rewind still on")
    send("$Rewind/Continue\n")
    time.sleep(1.0)
    end = wait_state("Idle", 60)
    m = mpos(end)
    check(m is not None and abs(m[0]) < 0.01 and abs(m[1]) < 0.01 and abs(m[2] - 5.0) < 0.01, "then Continue: job ends at 0,0,5 (%s)" % (m,))
finally:
    p.kill()
sys.exit(1 if fails else 0)
