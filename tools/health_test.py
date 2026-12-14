#!/usr/bin/env python3
# $Health on the host build (CI): the line's keys and level rules, the
# position-lost fault, the last job's line, $Health/Clear and the status
# report's |HC: after a change.
#
#   python3 tools/health_test.py .pio/build/linux_x86_64/program <empty dir>
#
# 1. Boot: every axis "position lost" since the restart -> POSLOST=1,
#    POSWHY=restart (Y, not R), SINCE=boot;
#    $Health/Job STATE=none.
# 2. $DPC/Position/Trust: POSLOST=0, the level follows the counters, and
#    the status reports carry |HC: with the new level within ~2 s.
# 3. A file job: STATE=running while it runs, then STATE=ended with END and
#    END_LINE; the job's level follows its counters.
# 5. An alarm while moving: POSWHY=alarm -> R. Unlock and trust again.
# 4. $Health/Clear: SINCE=clear.
# Every line: the level must be the one the rules give for its counters.
import os, re, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
for sub in ("native_localfs", "native_sd"):
    os.makedirs(d + "/" + sub, exist_ok=True)
ax = """  {a}:
    steps_per_mm: 80
    max_rate_mm_per_min: 3000
    acceleration_mm_per_sec2: 500
    max_travel_mm: 1000
    motor0:
      null_motor:
"""
open(d + "/native_localfs/config.yaml", "w").write("name: health\nboard: host\naxes:\n" + "".join(ax.format(a=a) for a in "xyz"))
g = ["G21 G91"] + ["G1 X%d F1500" % (2 if i % 2 == 0 else -2) for i in range(40)] + ["G90", "M2"]
open(d + "/native_sd/job.nc", "w").write("\n".join(g) + "\n")

KEYS = ["UNDERRUNS", "HANGS", "BADPULSE", "CAPPED", "CRASH24H", "CRASHJOB", "RAMLOW_KB", "POSLOST", "POSWHY", "SINCE"]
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


def ask(cmd, pat, wait=3.0):
    n = len(lines)
    send(cmd + "\n")
    t = time.time()
    while time.time() - t < wait:
        for l in lines[n:]:
            if re.search(pat, l):
                return l
        time.sleep(0.02)
    return None


def fields(line):
    body = line[line.index(":") + 1 : line.rindex("]")]
    parts = body.split(",")
    return parts[0], dict(x.split("=", 1) for x in parts[1:])


def rule(f):
    n = lambda k: int(f[k])
    if n("UNDERRUNS") or n("HANGS") or n("BADPULSE") or n("CRASHJOB") or n("CRASH24H") >= 2 or f["POSWHY"] == "alarm":
        return "R"
    ram = n("RAMLOW_KB")
    if n("CAPPED") or (0 <= ram < 10) or n("CRASH24H") == 1 or n("POSLOST"):
        return "Y"
    return "G"


def health(what):
    l = ask("$Health", r"^\[HEALTH:")
    check(l is not None, what + ": $Health answers")
    if not l:
        return None, {}
    lvl, f = fields(l)
    check(list(f.keys()) == KEYS, what + ": keys " + ",".join(f.keys()))
    check(lvl == rule(f), what + ": level %s matches its counters (%s)" % (lvl, l))
    return lvl, f


try:
    time.sleep(2.5)
    # 1
    lvl, f = health("boot")
    check(f.get("POSLOST") == "1" and f.get("POSWHY") == "restart", "boot: position lost since the restart")
    check(lvl in "YR", "boot: not green while the position is lost (%s)" % lvl)
    check(f.get("SINCE") == "boot", "boot: SINCE=boot")
    l = ask("$Health/Job", r"^\[HEALTH_JOB:")
    check(l == "[HEALTH_JOB:G,STATE=none]", "boot: no job yet (%s)" % l)
    # 2
    send("$DPC/Position/Trust\n")
    time.sleep(0.3)
    lvl, f = health("trusted")
    check(f.get("POSLOST") == "0" and f.get("POSWHY") == "-", "trusted: POSLOST=0, POSWHY=-")
    hc = None
    t = time.time()
    while time.time() - t < 3 and not hc:
        n = len(lines)
        send("?")
        time.sleep(0.1)
        for x in lines[n:]:
            m = re.search(r"\|HC:([GYR])", x)
            if m:
                hc = m.group(1)
    check(hc == lvl, "status report |HC:%s after the change (expected %s)" % (hc, lvl))
    # 3
    ok = ask("$SD/Run=/job.nc", r"^ok|error")
    check(ok == "ok", "job starts (%s)" % ok)
    time.sleep(0.5)
    l = ask("$Health/Job", r"^\[HEALTH_JOB:")
    check(l is not None and "STATE=running" in l, "job: running (%s)" % l)
    t = time.time()
    while time.time() - t < 30:
        l = ask("$Health/Job", r"^\[HEALTH_JOB:")
        if l and "STATE=ended" in l:
            break
        time.sleep(0.5)
    check(l is not None and "STATE=ended" in l and "END=" in l and "END_LINE=" in l, "job: ended (%s)" % l)
    if l and "STATE=ended" in l:
        jl, jf = fields(l)
        bad = int(jf["UNDERRUNS"]) or int(jf["HANGS"]) or int(jf["BADPULSE"])
        exp = "R" if bad else "Y" if int(jf["CAPPED"]) else "G"
        check(jl == exp, "job: level %s matches its counters" % jl)
    # 5 (before the clear: an alarm while moving loses the position for real)
    send("$J=G91 X100 F1000\n")
    time.sleep(0.4)
    send("$Alarm/Send=3\n")
    time.sleep(0.8)
    lvl, f = health("alarm while moving")
    check(f.get("POSLOST") == "1" and f.get("POSWHY") == "alarm" and lvl == "R", "alarm while moving: POSWHY=alarm -> R")
    send("$X\n$DPC/Position/Trust\n")
    time.sleep(0.5)
    # 4
    l = ask("$Health/Clear", r"^\[HEALTH:")
    check(l is not None and "SINCE=clear" in l, "clear: SINCE=clear (%s)" % l)
    health("after clear")
finally:
    p.kill()

print("FAILED: %d" % len(fails) if fails else "all ok")
sys.exit(1 if fails else 0)
