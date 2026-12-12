#!/usr/bin/env python3
# Job recovery on the host build (CI): the record in the recovery partition
# (native_recovery.bin, NOR flash rules - capture/recflash.cpp), the fallback
# to recovery.txt, the move from recovery.txt into the partition, and a power
# cut (the program killed) in the middle of a job.
#
#   python3 tools/recovery_test.py .pio/build/linux_x86_64/program <empty dir>
#
# 1. Partition: a job cut off by a power cut is offered at the line it reached,
#    as "power off / restart"; no recovery.txt is written; $SST says
#    REC_STORE=partition and the saves took well under 1 ms.
# 2. Stays across restarts; $Job/Discard forgets it for good.
# 3. No partition (FLUIDNC_RECPART=0): the same power cut, kept in recovery.txt
#    (the running record has an empty reason field - before Dec 2026 such a
#    record was not recognised).
# 4. The partition appears (firmware update): recovery.txt is moved into it
#    and removed, the job is still offered, also after another restart.
# 5. A partition full of old file-system blocks: no false record, saves work
#    (erased first), and the junk is erased while the machine stands still.
# 6. A job that ends normally leaves nothing to recover.
import os, random, re, signal, subprocess, sys, threading, time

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
open(d + "/native_localfs/config.yaml", "w").write("name: recovery\nboard: host\naxes:\n" + "".join(axis.format(a=a) for a in "xyz"))
# ~30 s: 300 moves of 1 mm at F600 (0.1 s each)
g = ["G21 G91"] + ["G1 X%d F600" % (1 if i % 2 == 0 else -1) for i in range(300)] + ["G90", "M2"]
open(d + "/native_sd/long.nc", "w").write("\n".join(g) + "\n")
open(d + "/native_sd/short.nc", "w").write("G21 G91\nG1 X1 F600\nG1 X-1\nG90\nM2\n")
PART = d + "/native_recovery.bin"
REC_TXT = d + "/native_localfs/recovery.txt"

fails = []


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)


class Prog:
    def __init__(self, env=None):
        e = dict(os.environ)
        e.update(env or {})
        self.p = subprocess.Popen([prog, "-"], cwd=d, env=e, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        self.lines = []
        threading.Thread(target=self.rd, daemon=True).start()
        time.sleep(2.0)
        self.send("$DPC/Position/Trust\n")  # no homing here: say the position is right, or jobs are refused (DpcPosition.h)

    def rd(self):
        b = b""
        while True:
            c = self.p.stdout.read(1)
            if not c:
                return
            b += c
            if c == b"\n":
                self.lines.append(b.decode(errors="replace").strip())
                b = b""

    def send(self, s):
        self.p.stdin.write(s.encode())
        self.p.stdin.flush()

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

    def text(self):
        return "\n".join(self.lines)

    def cut(self):  # power cut: no chance to write anything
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


def recovery(env=None):
    """Boot, report the recovery state, quit."""
    pr = Prog(env)
    l = pr.ask("$Job/Recovery", r"\[MSG:Recovery:", wait=5.0)
    pr.quit()
    return l, pr


def run_and_cut(env=None, secs=6):
    pr = Prog(env)
    pr.ask("$Recovery/Interval=1", r"^ok", 1)
    pr.send("$SD/Run=/long.nc\n")
    time.sleep(secs)
    st = pr.ask("$SST", r"REC_STORE")
    pr.cut()
    return pr, st


def line_of(l):
    m = re.match(r"\[MSG:Recovery:(\w+):(\d+):", l)
    return (m.group(1), int(m.group(2))) if m else (None, 0)


try:
    # 1. Partition, power cut in the middle of the job
    pr, st = run_and_cut()
    check("REC_STORE=partition" in st, "partition in use: " + st)
    m = re.search(r"MAX_US=(\d+)", st)
    check(m is not None and int(m.group(1)) < 50000, "saves into the partition are quick: " + st)
    check(os.path.exists(PART) and os.path.getsize(PART) == 1024 * 1024, "native_recovery.bin is 1 MB")
    check(not os.path.exists(REC_TXT), "no recovery.txt with the partition")
    l, _ = recovery()
    s, n = line_of(l)
    check(s == "interrupted" and n > 5 and "power off / restart" in l and "long.nc" in l, "power cut offered at line %d: %s" % (n, l))

    # 2. Kept across restarts, Discard forgets it
    l2, _ = recovery()
    check(line_of(l2) == (s, n), "still offered after another restart: " + l2)
    pr = Prog()
    pr.ask("$Job/Discard", r"\[MSG:Recovery:none")
    pr.quit()
    l3, _ = recovery()
    check(line_of(l3)[0] == "none", "Discard is kept: " + l3)

    # 3. No partition: recovery.txt, same power cut
    nopart = {"FLUIDNC_RECPART": "0"}
    pr, st = run_and_cut(nopart)
    check("REC_STORE=file" in st, "no partition: the file: " + st)
    check(os.path.exists(REC_TXT), "recovery.txt written")
    l, _ = recovery(nopart)
    s, n = line_of(l)
    check(s == "interrupted" and n > 5 and "power off / restart" in l, "power cut without the partition offered at line %d: %s" % (n, l))

    # 4. The partition appears: recovery.txt moves into it
    pr, st = run_and_cut(nopart, secs=8)  # a newer record in the file than the partition's "none"
    l, _ = recovery(nopart)
    s4, n4 = line_of(l)
    l, pr = recovery()
    check(line_of(l) == (s4, n4) and s4 == "interrupted", "after the update: the file's record (line %d): %s" % (n4, l))
    check("moved from recovery.txt" in pr.text(), "the move is logged")
    check(not os.path.exists(REC_TXT), "recovery.txt removed after the move")
    l, _ = recovery()
    check(line_of(l) == (s4, n4), "the moved record stays after another restart: " + l)

    # 5. Junk from an old file system in the partition
    random.seed(7)
    with open(PART, "wb") as f:
        f.write(bytes(random.getrandbits(8) for _ in range(1024 * 1024)))
    l, _ = recovery()
    check(line_of(l)[0] == "none", "junk is not a record: " + l)
    pr, st = run_and_cut(secs=5)
    l, _ = recovery()
    s, n = line_of(l)
    check(s == "interrupted" and n > 3, "saves work on a partition of junk (line %d): %s" % (n, l))
    pr = Prog()
    time.sleep(6)  # standing still: the eraser cleans the junk (one sector per 100 ms)
    st = pr.ask("$SST", r"REC_STORE")
    pr.quit()
    m = re.search(r"FREE_KB=(\d+)", st)
    check(m is not None and int(m.group(1)) > 100, "junk erased while standing still: " + st)

    # 6. A job that ends normally
    pr = Prog()
    pr.ask("$Job/Discard", r"\[MSG:Recovery:none")
    pr.send("$SD/Run=/short.nc\n")
    time.sleep(3)
    pr.quit()
    l, _ = recovery()
    check(line_of(l)[0] == "none", "a finished job leaves nothing: " + l)
finally:
    pass

print("%d fails" % len(fails))
sys.exit(1 if fails else 0)
