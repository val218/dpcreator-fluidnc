#!/usr/bin/env python3
# $Health on the host build (CI): the line's keys and level rules, position
# lost (since the restart: Y, by an alarm: R), the last job's line,
# $Health/Clear and the status report's |HC: after a change.
#
#   python3 tools/health_test.py .pio/build/linux_x86_64/program <empty dir>
#
# 1. Boot: every axis lost since the restart -> POSLOST=1, POSWHY=restart,
#    not green; SINCE=boot; $Health/Job STATE=none.
# 2. $DPC/Position/Trust: POSLOST=0, POSWHY=-, the level follows the counters,
#    and the status reports carry |HC: with the new level.
# 3. A file job: STATE=running (asked while held: clients never ask in Run).
#    Resumed, then a reset while it moves (alarm 3, as in
#    homed_state_test.py): POSWHY=alarm -> R; the job line STATE=ended with
#    END and END_LINE, its level following its counters. Unlock, trust again.
# 4. $Health/Clear: SINCE=clear.
# Every $Health line: the level must be the one the rules give for its counters.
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
g = ["G21 G91"] + ["G1 X%d F600" % (1 if i % 2 == 0 else -1) for i in range(300)] + ["G90", "M2"]
open(d + "/native_sd/job.nc", "w").write("\n".join(g) + "\n")

KEYS = ["UNDERRUNS", "HANGS", "BADPULSE", "CAPPED", "CRASH24H", "CRASHJOB", "RAMLOW_KB", "POSLOST", "POSWHY", "SINCE", "OVERCAP", "UPTIME_S"]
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
    if n("CAPPED") or f["OVERCAP"] != "-" or (0 <= ram < 10) or n("CRASH24H") == 1 or n("POSLOST"):
        return "Y"
    return "G"


def health(what):
    l = ask("$Health", r"^\[HEALTH:")
    check(l is not None, what + ": $Health answers")
    if not l:
        return None, {}
    lvl, f = fields(l)
    check(list(f.keys()) == KEYS, what + ": keys " + ",".join(f.keys()))
    check(f.get("OVERCAP") == "-", what + ": OVERCAP=- (3000 mm/min x 80 steps/mm is far under any cap)")
    check(lvl == rule(f), what + ": level %s matches its counters (%s)" % (lvl, l))
    return lvl, f


def wait_state(st, wait):
    t = time.time()
    while time.time() - t < wait:
        n = len(lines)
        send("?")
        time.sleep(0.1)
        if any(x.startswith("<" + st) for x in lines[n:]):
            return True
    return False


def job_level_ok(l, what):
    jl, jf = fields(l)
    bad = int(jf["UNDERRUNS"]) or int(jf["HANGS"]) or int(jf["BADPULSE"])
    exp = "R" if bad else "Y" if int(jf["CAPPED"]) else "G"
    check(jl == exp, what + ": level %s matches its counters" % jl)


try:
    time.sleep(2.5)
    # 1
    lvl, f = health("boot")
    check(f.get("POSLOST") == "1" and f.get("POSWHY") == "restart", "boot: position lost since the restart")
    check(lvl in ("Y", "R"), "boot: not green while the position is lost (%s)" % lvl)
    check(f.get("SINCE") == "boot", "boot: SINCE=boot")
    l = ask("$Health/Job", r"^\[HEALTH_JOB:")
    check(l == "[HEALTH_JOB:G,STATE=none]", "boot: no job yet (%s)" % l)
    # 2
    ask("$DPC/Position/Trust", r"^ok")
    lvl, f = health("trusted")
    check(f.get("POSLOST") == "0" and f.get("POSWHY") == "-", "trusted: POSLOST=0, POSWHY=-")
    hc = None  # the boot's own |HC: burst may still be in the reports: wait for the new level
    t = time.time()
    while time.time() - t < 4 and hc != lvl:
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
    t = time.time()
    running = False
    while time.time() - t < 3 and not running:
        n = len(lines)
        send("?")
        time.sleep(0.1)
        running = any(x.startswith("<Run") for x in lines[n:])
    check(running, "job: the machine runs")
    # Clients ask only when the machine is not in Run: hold it, as the pendant would
    time.sleep(0.5)
    send("!")
    held = wait_state("Hold", 5)
    check(held, "job: held")
    l = ask("$Health/Job", r"^\[HEALTH_JOB:")
    check(l is not None and "STATE=running" in l, "job: running while held (%s)" % l)
    if l and "STATE=running" in l:
        job_level_ok(l, "job running")
    # Resume is ignored while the hold still decelerates (Hold:1): a client
    # resumes once the hold is complete (Hold:0), so wait for that first
    check(wait_state("Hold:0", 5), "job: hold complete")
    send("~")
    check(wait_state("Run", 5), "job: resumed")
    time.sleep(0.3)
    send("\x18")  # reset while moving: alarm 3
    time.sleep(1.0)
    lvl, f = health("reset while moving")
    check(f.get("POSLOST") == "1" and f.get("POSWHY") == "alarm" and lvl == "R", "reset while moving: POSWHY=alarm -> R")
    l = ask("$Health/Job", r"^\[HEALTH_JOB:")
    check(l is not None and "STATE=ended" in l and "END=" in l and "END_LINE=" in l, "job: ended by the reset (%s)" % l)
    if l and "STATE=ended" in l:
        job_level_ok(l, "job ended")
    ask("$X", r"^ok")
    ask("$DPC/Position/Trust", r"^ok")
    lvl, f = health("trusted again")
    check(f.get("POSWHY") == "-", "trusted again: POSWHY=-")
    # 4
    l = ask("$Health/Clear", r"^\[HEALTH:")
    check(l is not None and "SINCE=clear" in l, "clear: SINCE=clear (%s)" % l)
    health("after clear")
finally:
    p.kill()

print("FAILED: %d" % len(fails) if fails else "all ok")
sys.exit(1 if fails else 0)
