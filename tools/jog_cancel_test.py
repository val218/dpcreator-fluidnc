#!/usr/bin/env python3
# Jog cancel drops the $J= lines already received (Jog.h), host build (CI).
#
#   python3 tools/jog_cancel_test.py .pio/build/linux_x86_64/program <empty dir>
#
# 1. Many back-and-forth jogs sent at once (more than the planner holds), then
#    Stop (0x85): the machine stops and stays - the jogs still waiting in the
#    input do not run afterwards (before Dec 2026 they did).
# 2. A jog sent after the Stop runs.
# 3. Stop while Idle (nothing queued), then a jog: it runs.
# 4. $Jog/KeepAlive=300: a jog keeps going while "?" comes every 100 ms, and
#    stops when the sender goes quiet; 0 (off) lets a jog run to its end.
import os, re, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
os.makedirs(d + "/native_localfs", exist_ok=True)
axis = """  {a}:
    steps_per_mm: 80
    max_rate_mm_per_min: 6000
    acceleration_mm_per_sec2: 200
    max_travel_mm: 1000
    motor0:
      null_motor:
"""
open(d + "/native_localfs/config.yaml", "w").write("name: jog\nboard: host\naxes:\n" + "".join(axis.format(a=a) for a in "xyz"))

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
            lines.append(b.decode(errors="replace").strip())
            b = b""


threading.Thread(target=rd, daemon=True).start()


def send(s):
    p.stdin.write(s if isinstance(s, bytes) else s.encode())
    p.stdin.flush()


def status():
    n = len(lines)
    send("?")
    t = time.time()
    while time.time() - t < 2:
        for l in lines[n:]:
            if l.startswith("<"):
                return l
        time.sleep(0.02)
    return ""


def xpos():
    m = re.search(r"MPos:([-\d.]+)", status())
    return float(m.group(1)) if m else None


def wait_idle(secs):
    t = time.time()
    while time.time() - t < secs:
        s = status()
        if s.startswith("<Idle"):
            return s
        time.sleep(0.1)
    return status()


time.sleep(2.0)
try:
    # 1. Back and forth sent at once, then Stop
    n = len(lines)
    jogs = ["$J=G91 G21 X%d F3000" % (40 if i % 2 == 0 else -40) for i in range(60)]  # more than the planner holds: the rest wait in the input buffer
    send("".join(j + "\n" for j in jogs))
    time.sleep(0.5)
    send(b"\x85")
    time.sleep(0.05)
    s = wait_idle(5)
    x1 = xpos()
    time.sleep(2.0)
    x2 = xpos()
    st = status()
    check(st.startswith("<Idle"), "stopped: Idle (%s)" % st[:30])
    check(x1 is not None and x2 is not None and abs(x2 - x1) < 0.001, "stays where it stopped: X %s then %s" % (x1, x2))
    check(x2 is not None and 0 < x2 < 40, "stopped part way along the first jog (X %s)" % x2)
    # (More lines than the input queue holds: FluidNC drops the overflow
    # itself, unanswered - so no count here, only no errors.)
    errs = [l for l in lines[n:] if l.startswith("error") or "ALARM" in l]
    check(not errs, "no errors (%s)" % errs)

    # 2. A non-jog line ends the window: the next jog runs
    send("$G\n")
    time.sleep(0.3)
    send("$J=G91 G21 X5 F3000\n")
    time.sleep(0.2)
    wait_idle(5)
    x3 = xpos()
    check(x3 is not None and abs(x3 - (x2 + 5)) < 0.01, "a jog sent after the Stop runs (X %s, expected %s)" % (x3, x2 + 5 if x2 is not None else None))

    # 3. Stop while Idle: a jog 0.3 s later runs
    send(b"\x85")
    time.sleep(0.3)
    send("$J=G91 G21 X5 F3000\n")
    time.sleep(0.2)
    wait_idle(5)
    x4 = xpos()
    check(x4 is not None and abs(x4 - (x3 + 5)) < 0.01, "Stop while Idle, then a jog: it runs (X %s)" % x4)

    # 4. Jog keep-alive ($Jog/KeepAlive): a "?" every 100 ms keeps a long jog
    #    going; when the sender goes quiet the jog stops
    n = len(lines)
    send("$Jog/KeepAlive\n")
    time.sleep(0.3)
    check(any("KeepAlive=500" in l for l in lines[n:]), "it is on by default, 500 ms (%s)" % lines[n:])
    send("$Jog/KeepAlive=300\n")
    time.sleep(0.3)
    n = len(lines)
    send("$J=G91 G21 X500 F1000\n")
    for i in range(12):
        time.sleep(0.1)
        send("?")
    time.sleep(0.1)
    st = status()
    check(st.startswith("<Jog"), "keep-alive coming: still jogging (%s)" % st[:30])
    time.sleep(2.5)  # quiet (host ticks are simulated and can run slower than real time)
    stopped = [l for l in lines[n:] if "Jog stopped" in l]
    st = status()
    check(st.startswith("<Idle") and stopped, "sender quiet: the jog stopped (%s, %s)" % (st[:30], stopped))
    # A step: no signal, or one "?" by the way, or a slow poll: runs to its end
    for title, gaps in (("no signal", ()), ("one '?'", (0.3,)), ("a poll every 0.6 s", (0.3, 0.6, 0.6))):
        n = len(lines)
        x0 = xpos()
        send("$J=G91 G21 X%d F1000\n" % (40 if len(gaps) == 3 else 25))
        for g in gaps:
            time.sleep(g)
            send("?")
        time.sleep(4.5)  # no status(): its "?" would be a signal
        d = xpos() - x0
        check(abs(d - (40 if len(gaps) == 3 else 25)) < 0.01 and not [l for l in lines[n:] if "Jog stopped" in l], "a step jog with %s runs to its end (%.3f)" % (title, d))
    # A step right after a held jog was let go
    send("$J=G91 G21 X500 F1000\n")
    for i in range(6):
        time.sleep(0.1)
        send("?")
    send(b"\x85")
    time.sleep(0.25)
    n = len(lines)
    x0 = xpos()
    send("$J=G91 G21 X25 F1000\n")
    time.sleep(4.5)
    check(abs(xpos() - x0 - 25) < 0.01 and not [l for l in lines[n:] if "Jog stopped" in l], "a step right after a held jog runs to its end (%.3f)" % (xpos() - x0))
    send("$Jog/KeepAlive=0\n")
    time.sleep(0.3)
    n = len(lines)
    send("$J=G91 G21 X5 F1000\n")
    time.sleep(0.2)
    s = wait_idle(5)
    check(not [l for l in lines[n:] if "Jog stopped" in l], "keep-alive off: a jog runs to its end")
finally:
    try:
        p.stdin.close()
    except Exception:
        pass
    try:
        p.wait(timeout=3)
    except subprocess.TimeoutExpired:
        p.kill()

print("%d fails" % len(fails))
sys.exit(1 if fails else 0)
