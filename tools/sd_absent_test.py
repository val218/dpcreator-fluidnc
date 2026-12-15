#!/usr/bin/env python3
# No SD card (host build, CI): one failed mount marks the card absent, and
# later SD access fails at once without trying to mount again, until
# $SD/Mount finds a card. R3 crash of 15 Dec 2026: every WebUI file list and
# job end re-ran the card init, seconds of busy SPI on the web server task.
#
#   python3 tools/sd_absent_test.py .pio/build/linux_x86_64/program <empty dir>
#
# The host's sd_mount() prints "Mounting sd from" for every attempt; it fails
# while <dir>/native_sd is missing.
# 1. Boot with no native_sd: "SD card: not answering"; SD access fails at
#    once meanwhile.
# 2. The checker looks again by itself (2, 5, 15 s), then gives up:
#    "SD card: none ... $SD/Mount". After that, $SD/List three times: errors,
#    quickly, and no new mount attempt.
# 3. A job from the SD card is refused the same way.
# 4. native_sd appears, still no mount attempt by itself; $SD/Mount ->
#    "SD card: checking", then "SD card: found"; $SD/List lists the file.
# 5. The card fails once while it is there (native_sd removed, put back 1 s
#    later): "not answering", then found again by the checker by itself.
import os, re, shutil, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
os.makedirs(d + "/native_localfs", exist_ok=True)
shutil.rmtree(d + "/native_sd", ignore_errors=True)
ax = """  {a}:
    steps_per_mm: 80
    max_rate_mm_per_min: 3000
    acceleration_mm_per_sec2: 500
    max_travel_mm: 1000
    motor0:
      null_motor:
"""
open(d + "/native_localfs/config.yaml", "w").write("name: sd\nboard: host\naxes:\n" + "".join(ax.format(a=a) for a in "xyz"))

fails = []


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)


p = subprocess.Popen([prog, "-"], cwd=d, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
lines = []


def rd():
    for l in iter(p.stdout.readline, b""):
        lines.append(l.decode(errors="replace").strip())


threading.Thread(target=rd, daemon=True).start()


def send(s):
    p.stdin.write(s.encode())
    p.stdin.flush()


def mounts():
    return sum(1 for l in lines if "Mounting sd from" in l)


def ask(cmd, pat, wait=3.0):
    n = len(lines)
    t = time.time()
    send(cmd + "\n")
    while time.time() - t < wait:
        got = lines[n:]
        for l in got:
            if re.search(pat, l):
                return l, got, time.time() - t
        time.sleep(0.02)
    return None, lines[n:], time.time() - t


def wait_for(pat, wait=5.0, start=0):
    t = time.time()
    while time.time() - t < wait:
        for l in lines[start:]:
            if re.search(pat, l):
                return l
        time.sleep(0.05)
    return None


try:
    time.sleep(2.5)
    # 1
    check(wait_for(r"SD card: not answering", 3) is not None, "boot: SD card: not answering")
    l, got, dt = ask("$SD/List", r"^error|^ok")
    check(l is not None and l.startswith("error") and dt < 1.0, "$SD/List while absent: error at once (%s, %.2f s)" % (l, dt))
    # 2
    check(wait_for(r"SD card: none.*SD/Mount", 30) is not None, "the checker looked again by itself, then gave up")
    m0 = mounts()
    check(m0 == 4, "boot attempt + 3 automatic looks (%d)" % m0)
    for i in range(3):
        l, got, dt = ask("$SD/List", r"^error|^ok")
        check(l is not None and l.startswith("error"), "$SD/List #%d without a card: %s (%.2f s)" % (i + 1, l, dt))
        check(dt < 1.0, "$SD/List #%d answered at once (%.2f s)" % (i + 1, dt))
    time.sleep(1)
    check(mounts() == m0, "no new mount attempt (%d)" % mounts())
    # 3
    ask("$DPC/Position/Trust", r"^ok")  # so the refusal is the card's, not the zero gate's
    l, got, dt = ask("$SD/Run=/x.nc", r"^error|^ok")
    check(l is not None and l.startswith("error"), "$SD/Run without a card refused (%s)" % l)
    check(mounts() == m0, "still no new mount attempt (%d)" % mounts())
    # 4
    os.makedirs(d + "/native_sd", exist_ok=True)
    open(d + "/native_sd/found.nc", "w").write("G0 X1\n")
    l, got, dt = ask("$SD/List", r"^error|^ok")
    check(l is not None and l.startswith("error"), "card put in: still absent until $SD/Mount (%s)" % l)
    check(mounts() == m0, "card put in: no mount attempt by itself (%d)" % mounts())
    n = len(lines)
    l, got, dt = ask("$SD/Mount", r"^error|^ok")
    check(l == "ok" and any("SD card: checking" in x for x in got), "$SD/Mount: ok, checking (%s)" % got)
    check(wait_for(r"SD card: found", 5, n) is not None, "$SD/Mount: SD card: found")
    l, got, dt = ask("$SD/List", r"^ok|^error")
    check(l == "ok" and any("found.nc" in x for x in got), "$SD/List after $SD/Mount lists the file (%s)" % got)
    # 5
    shutil.rmtree(d + "/native_sd")
    n = len(lines)
    l, got, dt = ask("$SD/List", r"^error|^ok")
    check(l is not None and l.startswith("error"), "card fails once: $SD/List fails (%s)" % l)
    check(wait_for(r"SD card: not answering", 2, n) is not None, "card fails once: not answering")
    time.sleep(0.5)
    os.makedirs(d + "/native_sd", exist_ok=True)
    open(d + "/native_sd/back.nc", "w").write("G0 X1\n")
    check(wait_for(r"SD card: found", 8, n) is not None, "card back: found again by the checker, no $SD/Mount")
    l, got, dt = ask("$SD/List", r"^ok|^error")
    check(l == "ok" and any("back.nc" in x for x in got), "card back: $SD/List lists it (%s)" % got)
    l, got, dt = ask("?", r"^<")
    check(l is not None, "still answering status (%s)" % l)
finally:
    p.kill()

print("FAILED: %d" % len(fails) if fails else "all ok")
sys.exit(1 if fails else 0)
