#!/usr/bin/env python3
# E-stop input (R3.1: estop_pin gpio.46) on the host build (CI):
#   a press gives ALARM:13 and Pn:E; while it stays pressed neither a reset nor
#   $X makes the machine usable (nothing moves); released + reset (+ $X after
#   a power-up with it pressed) it works again.
#
#   python3 tools/estop_test.py .pio/build/linux_x86_64/program <empty dir>
import os, re, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
for sub in ("native_localfs", "native_sd", "native_gpio"):
    os.makedirs(d + "/" + sub, exist_ok=True)
open(d + "/native_localfs/config.yaml", "w").write("name: estop\nboard: host\ncontrol:\n  estop_pin: gpio.46\n")
PIN = d + "/native_gpio/46"  # file there = high = E-stop pressed

fails = []
def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)

def run(pressed_at_power_up):
    if pressed_at_power_up:
        open(PIN, "w").close()
    elif os.path.exists(PIN):
        os.remove(PIN)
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
        time.sleep(0.2)
        st = [l for l in lines[n:] if l.startswith("<")]
        return st[-1] if st else ""
    def x(s):
        m = re.search(r"MPos:([-\d.]+)", s)
        return float(m.group(1)) if m else None
    tag = "power-up pressed" if pressed_at_power_up else "pressed later"
    try:
        time.sleep(2.5)
        if not pressed_at_power_up:
            open(PIN, "w").close()
            time.sleep(0.3)
            check(any(l == "ALARM:13" for l in lines), tag + ": ALARM:13")
        s = status()
        check(s.startswith("<Alarm") and "Pn:E" in s, tag + ": Alarm with Pn:E (%s)" % s)
        send(b"\x18")
        time.sleep(1)
        send("$X\nG0 X1\n")
        time.sleep(0.6)
        s = status()
        check(s.startswith("<Alarm") and x(s) == 0, tag + ": reset + $X while pressed: still Alarm, nothing moved (%s)" % s)
        os.remove(PIN)
        time.sleep(0.3)
        send(b"\x18")
        time.sleep(1)
        send("$X\nG0 X2\n")
        time.sleep(0.8)
        s = status()
        check(x(s) == 2, tag + ": released, reset (+$X): moves again (%s)" % s)
    finally:
        p.kill()

run(False)
run(True)
sys.exit(1 if fails else 0)
