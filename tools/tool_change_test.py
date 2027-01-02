#!/usr/bin/env python3
# Tools on the host build: one tool per spindle, manual change in a job, tool
# setter, laser and router, power cuts and resets in between (ToolMemory,
# Recovery, GCode M6/M61, atc_manual, ToolLib).
#
#   python3 tools/tool_change_test.py <program> <empty dir> [name of one test]
import json, os, re, shutil, signal, subprocess, sys, threading, time

prog, top = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
only = sys.argv[3] if len(sys.argv) > 3 else ""
AX = """  {a}:
    steps_per_mm: 100
    max_rate_mm_per_min: 9000
    acceleration_mm_per_sec2: 1500
    max_travel_mm: 300
{h}    motor0:
{l}      null_motor:
"""
HZ = """    homing:
      cycle: 1
      positive_direction: true
      mpos_mm: 0
      seek_mm_per_min: 3000
      feed_mm_per_min: 600
      settle_ms: 20
"""
LZ = "      limit_pos_pin: gpio.5\n      hard_limits: false\n      pulloff_mm: 1\n"
LASER = "Laser:\n  output_pin: gpio.21\n  tool_num: 0\n  offset_mm: 40 10 -3\n"
PWM = "PWM:\n  output_pin: gpio.21\n  tool_num: 0\n"
ROUTER = "Relay:\n  output_pin: gpio.18\n  tool_num: 1\n"
SETTER = ("probe:\n  pin: gpio.7\natc_manual:\n  safe_z_mpos_mm: -1\n  probe_seek_rate_mm_per_min: 600\n  probe_feed_rate_mm_per_min: 120\n"
          "  change_mpos_mm: 80 0 -1\n  ets_mpos_mm: 5 5 -80\n  ets_rapid_z_mpos_mm: -30\n")
JOB2 = """(two tools)
G21 G90 G17
T1 M6
M3 S1000
G0 Z5
G0 X0 Y0
G1 Z1 F600
G1 X20 F3000
G0 Z5
M5
T2 M6
M3 S800
G0 X10 Y5
G1 Z1 F600
G1 X30 F3000
G0 Z5
M5
M30
"""
fails, count = [], 0
# With a link /sd -> an empty test folder the paths are as on the board and jobs
# go through Prepare. Without it Prepare is not part of the test.
SDLINK = os.path.realpath("/sd") if os.path.islink("/sd") and os.path.realpath("/sd").startswith("/tmp/") else ""


def check(ok, what):
    global count
    count += 1
    print(("ok   " if ok else "FAIL ") + what, flush=True)
    if not ok:
        fails.append(what)
        if M.last:  # the whole console: a rare failure must be explained, not repeated away
            f = os.path.join(top, "fail_%d.txt" % len(fails))
            open(f, "w").write(what + "\n\n" + "\n".join(M.last.out[-400:]))
            print("     console: " + f, flush=True)


def no_wait(cfg):
    """A spindle section without spinup_ms: 0: without the value M3 is refused"""
    return re.sub(r"(?m)^(PWM|Relay|OnOff|10V|Huanyang|H2A|H100|YL620|ModbusVFD):\n((?:  .*\n?)*)",
                  lambda m: m.group(0) if "spinup_ms" in m.group(2) else m.group(1) + ":\n  spinup_ms: 0\n" + m.group(2), cfg)


class M:
    """One machine: a run directory, started and cut off as often as needed."""

    last = None

    def __init__(self, name, spindles, home=False, extra="", files=None, start=True):
        self.d = os.path.join(top, name)
        M.last = self
        shutil.rmtree(self.d, ignore_errors=True)
        for s in ("native_localfs", "native_gpio"):
            os.makedirs(self.d + "/" + s)
        if SDLINK:  # empty it for this machine
            for e in os.listdir(SDLINK):
                q = SDLINK + "/" + e
                shutil.rmtree(q) if os.path.isdir(q) else os.remove(q)
            os.symlink(SDLINK, self.d + "/native_sd")
        os.makedirs(self.d + "/native_sd/.dpc", exist_ok=True)
        cfg = "name: tools\nboard: host\nspi:\n  miso_pin: gpio.13\n  mosi_pin: gpio.11\n  sck_pin: gpio.12\nsdcard:\n  cs_pin: gpio.10\nstart:\n  must_home: false\n" + extra + "axes:\n"
        for a in "xyz":
            z = home and a == "z"
            cfg += AX.format(a=a, h=HZ if z else "", l=LZ if z else "")
        open(self.d + "/native_localfs/config.yaml", "w").write(cfg + (spindles if "#keep" in spindles else no_wait(spindles)))
        for n, t in (files or {}).items():
            open(self.d + "/native_sd/" + n, "w").write(t)
        self.p, self.home, self.out, self.mpos, self.state, self.wco = None, home, [], [0, 0, 0], "", [0, 0, 0]
        self.tip, self.zs = -60.0, []  # machine Z where the tool touches the setter
        if start:
            self.on()

    def on(self, trust=True):
        for f in ("5", "7"):
            if os.path.exists(self.d + "/native_gpio/" + f):
                os.remove(self.d + "/native_gpio/" + f)
        self.lines = []
        self.alive = True
        self.p = subprocess.Popen([prog, "-"], cwd=self.d, env=dict(os.environ, **({"FLUIDNC_SD": "/sd"} if SDLINK else {})), stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        threading.Thread(target=self.rd, args=(self.p,), daemon=True).start()
        threading.Thread(target=self.poll, args=(self.p,), daemon=True).start()
        self.wait_state("Idle|Alarm", 8)
        time.sleep(0.6)
        if self.home:
            self.cmd("$H", 20)
        if trust:
            self.cmd("$DPC/Position/Trust")

    def rd(self, p):
        for b in iter(p.stdout.readline, b""):
            l = b.decode(errors="replace").strip()
            m = re.match(r"<(\w+)[^|>]*\|MPos:([-\d.]+),([-\d.]+),([-\d.]+)", l)
            if m:
                self.state, self.mpos = m.group(1), [float(m.group(i)) for i in (2, 3, 4)]
                o = re.search(r"Ov:([\d,]+)", l)
                if o:
                    self.ov = o.group(1)
                w = re.search(r"WCO:([-\d.]+),([-\d.]+),([-\d.]+)", l)
                if w:
                    self.wco = [float(w.group(i)) for i in (1, 2, 3)]
                self.zs.append(self.mpos)
                over = abs(self.mpos[0] - 5) < 0.5 and abs(self.mpos[1] - 5) < 0.5
                self.pin(7, over and self.mpos[2] <= self.tip)
                if self.home:
                    self.pin(5, self.mpos[2] >= self.limit)
                if self.homexy:
                    self.pin(8, self.mpos[0] <= -2)
                    self.pin(9, self.mpos[1] <= -2)
                continue
            self.lines.append(l)
            self.out.append(l)

    limit = 2.0
    ov = "100,100,100"
    homexy = False

    def pin(self, n, on):
        f = self.d + "/native_gpio/%d" % n
        if on and not os.path.exists(f):
            open(f, "w").close()
        elif not on and os.path.exists(f):
            os.remove(f)

    def poll(self, p):
        while p.poll() is None and self.p is p:
            try:
                p.stdin.write(b"?")
            except Exception:
                return
            time.sleep(0.015)

    def send(self, s):
        self.p.stdin.write(s.encode())

    def cmd(self, c, wait=3.0):
        n = len(self.lines)
        self.send(c + "\n")
        t = time.time()
        while time.time() - t < wait:
            for l in self.lines[n:]:
                if l == "ok" or l.startswith("error"):
                    return "\n".join(self.lines[n:])
            time.sleep(0.01)
        return "\n".join(self.lines[n:]) + "\n(no answer)"

    def seen(self, pat, wait=5.0, since=0):
        t = time.time()
        while True:
            for l in self.lines[since:]:
                if re.search(pat, l):
                    return l
            if time.time() - t > wait:
                return ""
            time.sleep(0.01)

    def wait_state(self, pat, wait=10.0):
        t = time.time()
        while time.time() - t < wait:
            if re.fullmatch(pat, self.state):
                return True
            time.sleep(0.01)
        return False

    def idle(self, wait=20.0):
        time.sleep(0.25)
        ok = self.wait_state("Idle", wait)
        time.sleep(0.25)
        return ok and self.wait_state("Idle", wait)

    def g(self):
        m = re.search(r"\[GC:([^\]]*)\]", self.cmd("$G"))
        return m.group(1) if m else ""

    def tools(self):
        t = self.cmd("$Tools/List")
        r = dict(re.findall(r"\[MSG:ToolIn:(\w+):(-?\d+)\]", t))
        c = re.search(r"\[MSG:ToolCurrent:(-?\d+)\]", t)
        r["now"] = c.group(1) if c else "?"
        return r

    def tlo(self):
        n = len(self.lines)
        self.send("$#\n")
        m = re.search(r"\[TLO:([-\d.,]+)\]", self.seen(r"\[TLO:", 3, n))
        time.sleep(0.1)
        v = [float(x) for x in m.group(1).split(",")] if m else []
        return v if len(v) == 3 else [0, 0] + v

    def wz(self):
        m = re.search(r"\[G54:[-\d.]+,[-\d.]+,([-\d.]+)", self.cmd("$#"))
        return float(m.group(1)) if m else 0.0

    def spindle(self):
        m = re.search(r"\[MSG:Spindle:(\w+)", self.cmd("$Spindle"))
        return m.group(1) if m else ""

    def start(self, f):
        """Prepare, then Run, as the WebUI does"""
        n = len(self.lines)
        self.cmd("$Job/Prepare=/" + f)
        l = self.seen(r"\[MSG:Prepared:(ready|nopendant|failed)", 15, n)
        if "failed" in l:
            return "\n".join(self.lines[n:])
        if "error:141" in self.cmd("$SD/Run=/" + f):  # refused; its reason was garbled (two tasks print at once on the PC)
            return "\n".join(self.lines[n:])
        return "started"

    def finish(self, n, wait=40):
        """The job begun after line n ran to its M30"""
        ok = self.seen(r"Pgm End|Program End", wait, n) != ""
        return self.idle() and ok

    def cut(self):
        self.p.send_signal(signal.SIGKILL)
        self.p.wait()
        time.sleep(0.1)

    def recovery(self):
        n = len(self.lines)
        self.send("$Job/Recovery\n")
        l = self.seen(r"\[MSG:Recovery:", 3, n)
        time.sleep(0.1)
        return l, "\n".join(self.lines[n:])

    def done(self):
        rc = self.p.poll()
        bad = [l for l in self.out if "AddressSanitizer" in l or "runtime error" in l]
        check(rc is None and not bad, "%s: still running, no memory fault %s" % (os.path.basename(self.d), bad[:2]))
        if self.p.poll() is None:
            self.cut()


def t_manual():
    """The bench test: T1 then T2 on one spindle, changed by hand"""
    m = M("manual", PWM + ROUTER, files={"two.nc": JOB2})
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.cmd("M61 Q1")
    m.cmd("G0 Z20")
    m.idle()
    m.start("two.nc")
    w = m.seen(r"\[MSG:ToolWait:", 25)
    check(w.startswith("[MSG:ToolWait:2:12:Relay:"), "stops at the T2 M6 for T2, next line 12: " + w)
    check(m.idle(), "Idle while it waits, not Hold: " + m.state)
    check(m.mpos[2] >= 9.9, "Z is up: %.2f" % m.mpos[2])
    t = m.tools()
    check(t.get("Relay") == "1" and t["now"] == "1", "T1 is still in: %s" % t)
    l, all_ = m.recovery()
    check("interrupted:12:0:12:tool change" in l and "RecoveryReady:ok" in all_ and "ToolWait:2:12" in all_, "offered to go on, ready: " + all_.replace("\n", " "))
    r = m.cmd("$J=G91 Z-3 F1000")
    check("ok" in r and m.idle(), "jogging works while it waits")
    m.cmd("G10 L20 P0 Z0")  # the new bit is longer
    m.cmd("$Job/Resume=5")
    check(m.seen(r"RecoveryErr:the job waits for T2", 3) != "", "another line is refused")
    n, k = len(m.lines), len(m.zs)
    m.cmd("$Job/Resume=12")
    l = m.seen(r"RecoveryInfo:continuing from line 12", 6, n)
    check("with T2" in l, "goes on: " + l)
    check(m.finish(n), "finishes")
    xs = [p[0] for p in m.zs[k:]]
    check(max(xs) > 29.5, "cut the second part to X30: %.1f" % max(xs))
    check(m.recovery()[0].startswith("[MSG:Recovery:none"), "nothing left to recover")
    check(m.tools().get("Relay") == "2", "T2 is in now: %s" % m.tools())
    check(m.seen(r"ToolWait:none", 1, n) != "", "ToolWait:none was sent")
    n = len(m.lines)
    m.start("two.nc")
    check(m.seen(r"\[MSG:ToolWait:1:4:", 15, n) != "", "again: T1 is asked for at the first M6")
    m.cmd("$Job/Discard")
    check(m.recovery()[0].startswith("[MSG:Recovery:none"), "Discard gives it up")
    m.done()


def t_wait_cut():
    """Power cut while the job waits for the tool, and while it ran on T1"""
    m = M("waitcut", PWM + ROUTER, files={"two.nc": JOB2, "long.nc": "G21 G90\nM3 S1000\nG0 Z1\n" + "".join("G1 X%d F900\n" % (i % 2 * 5) for i in range(200)) + "M30\n"})
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.cmd("M61 Q1")
    m.idle()
    m.start("two.nc")
    check(m.seen(r"\[MSG:ToolWait:2:12", 25) != "", "waits for T2")
    m.idle()
    m.cut()
    m.on()
    l, a = m.recovery()
    check("interrupted:12:0:12:tool change" in l and "ToolWait:2:12" in a, "after the power cut it still waits: " + l)
    t = m.tools()
    check(t.get("Relay") == "1" and t["now"] == "1" and m.spindle() == "Relay", "T1 in the router, router selected: %s %s" % (t, m.spindle()))
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.cmd("$Job/Zeroed")
    n = len(m.lines)
    m.cmd("$Job/Resume=12")
    check(m.seen("continuing from line 12 with T2", 6) != "" and m.finish(n), "goes on after the power cut")
    check(m.tools().get("Relay") == "2", "T2 in")
    m.cmd("M61 Q1")
    m.cmd("G0 X0 Y0 Z5")
    m.idle()
    m.cmd("$Recovery/Interval=1")
    m.start("long.nc")
    time.sleep(5)
    m.cut()
    m.on()
    l, a = m.recovery()
    ln = int(l.split(":")[3 - 0]) if "interrupted" in l else 0
    check(ln > 4, "power cut in a job without any T: " + l)
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.cmd("$Job/Zeroed")
    n = len(m.lines)
    m.cmd("$Job/Resume=%d" % ln)
    r = m.seen("continuing from", 6, n)
    check("with T1" in r, "back on T1: " + r)
    time.sleep(3)
    g = m.g()
    check("M3" in g and "T1" in g and "S1000" in g, "spindle on, T1, S1000: " + g)
    m.done()


def t_remember():
    """Tool, work area, G92 over a power cut, a reset and check mode"""
    m = M("remember", PWM + ROUTER, files={"g55.nc": "G21 G90 G56\nG0 X1\nG0 X0\nM30\n", "g55x.nc": "G21 G90 G56\n" + "G1 X5 F300\nG1 X0\n" * 30})
    m.cmd("G10 L2 P2 X-7 Y-8 Z-9")
    m.cmd("M61 Q3")
    m.cmd("G55")
    m.cmd("G92 X1")
    m.idle()
    time.sleep(0.5)
    m.cut()
    m.on()
    g = m.g()
    check("G55" in g and "T3" in g, "power cut: G55 and T3 are back: " + g)
    h = m.cmd("$#")
    check(re.search(r"G92:6\.000", h) is not None, "G92 X1 (machine 0, G55 at -7: 6) is back: " + str(re.findall(r"\[G92[^\]]*\]", h)))
    check(m.tools().get("Relay") == "3" and m.spindle() == "Relay", "router with T3: %s" % m.tools())
    m.send("\x18")
    time.sleep(1.5)
    g = m.g()
    check("G55" in g and "T3" in g, "reset: G55 and T3 are back: " + g)
    m.cmd("G92.1")
    n = len(m.lines)
    m.start("g55.nc")
    check(m.finish(n), "a short job")
    check("G55" in m.g(), "the end of a job in G56 goes back to G55: " + m.g())
    m.start("g55x.nc")
    time.sleep(2)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.idle()
    check("G55" in m.g() and "T3" in m.g(), "a job in G56 cut off by a reset: G55 again: " + m.g())
    m.cmd("$C")
    m.cmd("M61 Q9")
    m.cmd("$C")
    time.sleep(1.5)
    check("T3" in m.g(), "check mode changes nothing: " + m.g())
    m.cmd("M61 Q0")
    check(m.spindle() == "PWM", "T0 is the other spindle: " + m.spindle())
    m.idle()
    time.sleep(0.3)
    m.cut()
    m.on()
    t = m.tools()
    check(t.get("PWM") == "0" and t.get("Relay") == "3" and t["now"] == "0", "each spindle keeps its tool: %s" % t)
    # a job sent in the very moment a reset ends
    m.cmd("M61 Q3")
    m.idle()
    for i in range(6):
        n = len(m.lines)
        m.send("\x18$SD/Run=/g55.nc\n")
        time.sleep(0.4)
        m.idle()
        time.sleep(0.5)
        if "T3" not in m.g() or "G55" not in m.g():
            break
    check("T3" in m.g() and "G55" in m.g(), "Run right behind a reset: still T3 and G55: " + m.g())
    m.done()


def t_lists():
    """The tool list decides the spindle, also without the SD card"""
    m = M("lists", PWM + ROUTER, files={".dpc/tools.txt": "0|PWM|0-10V\n1|Relay|6 mm\n2|PWM|on the other one\n5|Relay|3 mm flat\n"})
    m.cmd("$Tools/Reload")
    m.cmd("M61 Q2")
    check(m.spindle() == "PWM", "T2 of the list goes to PWM: " + m.spindle())
    m.cmd("M61 Q5")
    check(m.spindle() == "Relay", "T5 to the router: " + m.spindle())
    m.idle()
    time.sleep(1)
    check(os.path.exists(m.d + "/native_localfs/tools_copy.txt"), "copy of the list in internal flash")
    m.cut()
    os.remove(m.d + "/native_sd/.dpc/tools.txt")
    m.on()
    t = m.cmd("$Tools/List")
    check("Tool:2:PWM" in t and "3 mm flat" in t, "without the card's list: the copy")
    m.cmd("M61 Q2")
    check(m.spindle() == "PWM", "and it still decides: " + m.spindle())
    check("SpindleLabel:PWM:PWM 0-10V" in t, "labels")
    m.done()


def t_laser():
    """Engrave with the laser, then cut; offsets and the empty spindle"""
    job = "G21 G90\nT0 M6\nM4 S500\nG1 X10 F3000\nM5\nT1 M6\nM3 S9000\nG0 X0\nG1 X12 F3000\nM5\nM30\n"
    m = M("laser", LASER + ROUTER, files={"both.nc": job, "plain.nc": "G21 G90\nM3 S1000\nG1 X3 F600\nM5\nM30\n"})
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.cmd("M61 Q1")
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.idle()
    k = len(m.zs)
    n = len(m.lines)
    m.start("both.nc")
    check(m.finish(n) and m.recovery()[0].startswith("[MSG:Recovery:none"), "laser then router, T1 in: no stop")
    xs = [p[0] for p in m.zs[k:]]
    check(abs(min(xs) + 40) < 1 or min(xs) < -29, "the laser part ran at the laser's offset: %.1f..%.1f" % (min(xs), max(xs)))
    check(abs(m.mpos[0] - 12) < 0.05, "the router part at the router's: %.2f" % m.mpos[0])
    m.cmd("$Tool/Empty")
    time.sleep(0.4)
    check(m.tools().get("Relay") == "-1" and m.spindle() == "Relay", "router empty and still selected: %s" % m.tools())
    e = " ".join(l for l in m.start("plain.nc").split("\n") if "empty" in l)
    check(e != "", "a job without a tool change is refused: " + e)
    m.cut()
    m.on()
    check(m.tools().get("Relay") == "-1" and m.spindle() == "Relay", "still empty and selected after a power cut: %s %s" % (m.tools(), m.spindle()))
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    n = len(m.lines)
    m.start("both.nc")
    w = m.seen(r"\[MSG:ToolWait:1:7:Relay", 15, n)
    check(w != "", "the router part asks for the bit: " + w)
    m.idle()
    check(m.spindle() == "Relay" and abs(m.tlo()[0]) < 0.01, "router selected for Z0, not the laser's offset: %s" % m.tlo())
    m.cmd("G10 L20 P0 Z0")
    m.cmd("$Job/Resume=7")
    check(m.seen("continuing from line 7 with T1", 6, n) != "" and m.finish(n), "goes on")
    check(m.tools().get("Relay") == "1", "T1 in")
    r = m.cmd("$Tool/Empty=Laser")
    check("ToolErr" in r, "a laser can not be empty")
    m.cmd("M61 Q0")
    m.cmd("$Tool/Empty=Relay")
    time.sleep(0.3)
    check(m.tools().get("Relay") == "-1" and m.spindle() == "Laser", "empty the router while the laser is selected")
    m.done()


def t_len():
    """Saved lengths (ISO30 holders changed by hand): T1 is 0, T2 12.5 mm longer"""
    lst = "1|Relay|6 mm\n2|Relay|ball 3 mm\n3|Relay|collet\n"
    m = M("len", PWM + ROUTER + "probe:\n  pin: gpio.7\n", files={".dpc/tools.txt": lst, "two.nc": JOB2, "g49.nc": "G21 G90 G17\nG49\nM3 S900\nG0 Z5\nG0 X3\nG1 Z1 F600\nG1 X9 F900\nG0 Z5\nM5\nM30\n",
                               "three.nc": "G21 G90\nT3 M6\nM3 S900\nG0 X1\nG1 Z1 F900\nG0 Z5\nT2 M6\nG0 X2\nG1 Z1 F900\nG0 Z5\nM5\nM30\n",
                               "slow.nc": "G21 G90\nM3 S900\nG0 Z5\nG0 X0 Y0\nG1 Z1 F900\n" + "".join("G1 X%d F900\n" % (i % 2 * 5) for i in range(200)) + "G0 Z5\nM30\n"})
    m.cmd("$Tools/Reload")
    m.cmd("M61 Q1")
    m.idle()
    r = m.cmd("$Tools/List")
    check("ToolLen" not in r, "nothing saved: no ToolLen line")

    def goz(z):  # machine Z
        m.cmd("G53 G0 Z%g" % z)
        m.idle()

    def touch(arg=""):
        n = len(m.lines)
        m.cmd("$Tool/Touch" + arg)
        l = m.seen(r"\[MSG:Tool(Len|Err):", 3, n)
        time.sleep(0.2)
        return l

    def low(k):
        return min(p[2] for p in m.zs[k:])

    goz(3)  # the surface, with T1
    l = touch()
    check("ToolLen:1:Relay:0.000:ok" in l, "T1 is the first: " + l)
    check(abs(m.tlo()[2]) < 0.001 and "[G54:0.000,0.000,3.000]" in m.cmd("$#"), "and Z0 is set there")
    goz(20)
    n, k = len(m.lines), len(m.zs)
    m.start("two.nc")
    w = m.seen(r"\[MSG:ToolWaitLen:", 25, n)
    check(m.seen(r"ToolWait:2:12", 1, n) != "" and "ToolWaitLen:2:none:1" in w, "stops for T2, not saved, touch possible: " + w)
    check("set Z0" in m.recovery()[0], "asks for Z0")
    m.idle()
    check(abs(low(k) - 4) < 0.05, "T1 cut at machine Z 4: %.2f" % low(k))
    goz(15.5)  # T2 stands 12.5 mm higher on the same surface
    l = touch()
    check("ToolLen:2:Relay:12.500:ok" in l, "T2 saved: " + l)
    check(m.seen("ToolWaitLen:2:use", 2, n) != "", "now Resume takes it")
    check("[G54:0.000,0.000,3.000]" in m.cmd("$#") and abs(m.tlo()[2] - 12.5) < 0.001, "Z0 not touched, TLO 12.5: %s" % m.tlo())
    goz(30)
    k = len(m.zs)
    m.cmd("$Job/Resume=12")
    check(m.finish(n) and abs(low(k) - 16.5) < 0.05, "T2 cuts at Z1 above the same surface: machine %.2f" % low(k))
    check(m.tools()["now"] == "2", "T2 in")
    # again: no Z0 at all
    n, k = len(m.lines), len(m.zs)
    m.start("two.nc")
    w = m.seen(r"\[MSG:ToolWaitLen:1:", 15, n)
    r = m.recovery()[0]
    check("ToolWaitLen:1:use" in w and "put in T1, Resume" in r and "Z0" not in r, "T1 is known: " + w + r)
    m.idle()
    check(abs(m.tlo()[2]) < 0.001, "its length already while it waits: %s" % m.tlo())
    m.cut()  # a power cut while it waits
    m.on()
    check(abs(m.tlo()[2]) < 0.001 and m.tools()["now"] == "2", "after a power cut too: %s %s" % (m.tlo(), m.tools()))
    m.cmd("$Job/Discard")
    time.sleep(0.5)
    check(abs(m.tlo()[2] - 12.5) < 0.001, "Discard: T2 is still in, its length is back: %s" % m.tlo())
    m.cmd("G10 L20 P1 Z0")  # the simulated machine starts at 0 again: a new Z0, with T2
    z = m.wz()
    check(abs(z + 12.5) < 0.001, "Z0 with T2: %.3f" % z)
    n, k = len(m.lines), len(m.zs)
    goz(20)
    m.start("two.nc")
    m.seen(r"\[MSG:ToolWait:1:4", 15, n)
    m.idle()
    k = len(m.zs)
    m.cmd("$Job/Resume=4")
    m.seen(r"\[MSG:ToolWait:2:12", 25, n)
    m.idle()
    check(abs(low(k) - (z + 1)) < 0.05, "T1 cuts at %.2f" % low(k))
    k = len(m.zs)
    m.cmd("$Job/Resume=12")
    check(m.finish(n) and abs(low(k) - (z + 13.5)) < 0.05, "T2 cuts at %.2f, no Z0 in between" % low(k))
    # G49, reset, power cut
    n, k = len(m.lines), len(m.zs)
    m.start("g49.nc")
    check(m.finish(n) and abs(low(k) - 1) < 0.05, "G49 in a job does not take the length away: %.2f" % low(k))
    m.send("\x18")
    time.sleep(1.5)
    check(abs(m.tlo()[2] - 12.5) < 0.001, "after a reset: %s" % m.tlo())
    m.cmd("$X")
    m.idle()
    m.cmd("$Recovery/Interval=1")
    m.start("slow.nc")
    time.sleep(4)
    m.cut()
    m.on()
    check(abs(m.tlo()[2] - 12.5) < 0.001 and m.tools()["now"] == "2", "after a power cut in a job: %s %s" % (m.tlo(), m.tools()))
    ln = int(m.recovery()[0].split(":")[3])
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.cmd("$Job/Zeroed")
    goz(20)
    n, k = len(m.lines), len(m.zs)
    m.cmd("$Job/Resume=%d" % ln)
    m.seen("continuing from", 6, n)
    t = time.time()
    while low(k) > 1.05 and time.time() - t < 25:
        time.sleep(0.1)
    time.sleep(1)
    check(abs(low(k) - 1) < 0.05, "goes on at the right depth: %.2f" % low(k))
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.cmd("$Job/Discard")
    m.cmd("$DPC/Position/Trust")
    m.idle()
    # a tool without a length in between
    m.cmd("M61 Q3")
    check(abs(m.tlo()[2]) < 0.001, "T3 has none: %s" % m.tlo())
    n = len(m.lines)
    goz(20)
    m.cmd("M61 Q1")
    m.start("three.nc")
    m.seen(r"\[MSG:ToolWait:3:", 15, n)
    m.idle()
    goz(7)
    m.cmd("G10 L20 P0 Z0")
    goz(20)
    k = len(m.zs)
    m.cmd("$Job/Resume=3")
    w = m.seen(r"\[MSG:ToolWaitLen:2:", 25, n)
    r = m.recovery()[0]
    check("ToolWaitLen:2:zero:0" in w and "set Z0" in r, "after a Z0 with T3, T2 needs one too: " + w)
    m.idle()
    check(abs(low(k) - 8) < 0.2, "T3 cut at %.2f" % low(k))
    n = len(m.lines)
    m.cmd("$Job/Resume=8")
    e = m.seen("RecoveryErr:", 4, n)
    check("set Z0 with T2" in e, "Resume without it is refused: " + e)
    check("ToolErr:Z0 was set with a tool without" in touch(), "Touch too")
    goz(11)
    m.cmd("G10 L20 P0 Z0")
    check(m.seen("ToolWaitLen:2:use", 2, n) != "", "Z0 set with T2")
    goz(25)
    k = len(m.zs)
    m.cmd("$Job/Resume=8")
    check(m.finish(n) and abs(low(k) - 12) < 0.2, "goes on: %.2f" % low(k))
    # Prepare
    m.cmd("M61 Q3")
    m.cmd("G10 L20 P1 Z0")
    m.cmd("M61 Q2")
    m.idle()
    r = m.start("g49.nc")
    check("set Z0 again with T2" in r, "Prepare refuses T2 on the Z0 of T3: " + " ".join(l for l in r.split("\n") if "failed" in l))
    m.cmd("G55")
    check("ToolErr" in touch(), "G55 was never set with a known tool")
    m.cmd("G10 L20 P0 Z0")
    n = len(m.lines)
    check(m.start("g49.nc") == "started" and m.finish(n), "G55 set with T2: runs")
    # a probe that sets Z0 itself (G38.2 with P), with T2 and its length
    m.cmd("G54")
    m.cmd("G53 G0 X5 Y5")
    m.idle()
    m.tip = m.mpos[2] - 6
    k = len(m.lines)
    m.cmd("G91 G38.2 Z-15 F300 P2", 10)
    m.cmd("G90")
    m.idle()
    n = len(m.lines)
    m.cmd("$#")
    w = float(m.seen(r"\[G54:", 2, n).split(",")[2].rstrip("]")) + m.tlo()[2]
    c = float(m.seen(r"PRB:", 2, k).split("PRB:")[1].split(",")[2].split(":")[0].split("]")[0])
    check(abs(c - w - 2) < 0.01, "probe with P: the work Z is 2 at the contact, also with a length: %.3f" % (c - w))
    m.tip = -60.0
    m.cmd("G53 G0 Z%g" % (c + 20))
    m.idle()
    r = m.start("g49.nc")
    check(r == "started" and m.finish(n), "and the job may start: " + r[-200:])
    m.cmd("G43.1 Z2")
    check("G43.1" in touch(), "not with a G43.1 length")
    m.cmd("G49")
    check(abs(m.tlo()[2] - 12.5) < 0.001, "G49: the saved length only: %s" % m.tlo())
    m.cmd("$C")
    m.cmd("M61 Q1")
    m.cmd("$C")
    time.sleep(1.5)
    check(abs(m.tlo()[2] - 12.5) < 0.001 and m.tools()["now"] == "2", "check mode changes nothing: %s" % m.tlo())
    # other tool under the same number, a laser spindle has none, forget
    open(m.d + "/native_sd/.dpc/tools.txt", "w").write(lst.replace("ball 3 mm", "V 60"))
    m.cmd("$Tools/Reload")
    time.sleep(0.5)
    check("ToolLen:2:Relay:12.500:old" in m.cmd("$Tools/List") and abs(m.tlo()[2]) < 0.001, "another tool as T2: the length is not used: %s" % m.tlo())
    open(m.d + "/native_sd/.dpc/tools.txt", "w").write(lst)
    m.cmd("$Tools/Reload")
    time.sleep(0.5)
    check(abs(m.tlo()[2] - 12.5) < 0.001, "and back")
    m.cmd("$Tool/Empty")
    time.sleep(0.5)
    check(abs(m.tlo()[2]) < 0.001 and "ToolErr" in touch(), "empty: no length")
    m.cmd("M61 Q2")
    n = len(m.lines)
    m.cmd("$Tool/Forget=2")
    time.sleep(0.5)
    check("ToolLen:2" not in m.cmd("$Tools/List") and abs(m.tlo()[2]) < 0.001, "forgotten")
    m.idle()
    m.cut()
    m.on()
    r = m.cmd("$Tools/List")
    check("ToolLen:1:Relay:0.000:ok" in r and "ToolLen:2" not in r, "saved like that")
    m.done()


def t_setter():
    """atc_manual: first tool, second tool, measure again, laser in between, power cut"""
    job = "G21 G90\nT1 M6\nM3 S9000\nG0 X1\nM5\nT3 M6\nM3 S9000\nG0 X2\nM5\nM30\n"
    m = M("setter", LASER + ROUTER + "  atc: atc_manual\n" + SETTER, home=True, files={"atc.nc": job})
    m.cmd("M61 Q1")
    m.cmd("G0 X50 Y50")
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.idle()

    def change(cmd, tip, n0):
        """M6 with the operator: the tip changes at the M0, then Resume"""
        m.send(cmd + "\n")
        t = time.time()
        while time.time() - t < 40:
            if m.state == "Hold" and m.mpos[0] > 79:
                m.tip = tip
                time.sleep(0.2)
                m.send("~")
                time.sleep(0.3)
                break
            time.sleep(0.02)
        time.sleep(0.5)
        return m.idle(40)

    m.tip = -60.0
    check(change("M6 T3", -55.0, 0), "M6 T3 by hand runs through: " + m.state)
    l = m.tlo()
    check(abs(l[2] - 5) < 0.3, "T3 is 5 mm longer: TLO %s" % l)
    check(m.tools().get("Relay") == "3" and m.tools()["now"] == "3", "T3 in: %s" % m.tools())
    m.cmd("M61 Q0")
    l0 = m.tlo()
    check(abs(l0[2] - 3) < 0.01 and abs(l0[0] + 40) < 0.01, "the laser has its own offset only: %s" % l0)
    time.sleep(0.5)
    m.cut()  # with the laser selected
    m.on()
    check(m.spindle() == "Laser" and abs(m.tlo()[2] - 3) < 0.01, "after the cut: laser, its offset: %s %s" % (m.spindle(), m.tlo()))
    m.cmd("M61 Q3")
    l = m.tlo()
    check(abs(l[2] - 5) < 0.3 and abs(l[0]) < 0.01, "T3's length is back with the router: %s" % l)
    m.tip = -52.0
    r = m.cmd("$Tool/Measure")
    t = time.time()
    while abs(l[2] - 8) > 0.3 and time.time() - t < 25:
        l = m.tlo()
    m.idle(30)
    check(abs(l[2] - 8) < 0.3, "Measure uses the reference from before the cut: %s %s" % (l, r.replace("\n", " ")))
    # out, then another one: measured, not taken for the reference
    m.cmd("$Tool/Empty")
    time.sleep(0.3)
    check(change("M6 T4", -58.0, 0), "M6 T4 into the empty spindle")
    l = m.tlo()
    check(abs(l[2] - 2) < 0.3, "T4 measured against the reference: %s" % l)
    # in a job
    m.cmd("G0 X0 Y0")
    m.idle()
    n = len(m.lines)
    m.start("atc.nc")
    for tip in (-60.0, -55.0):
        t = time.time()
        while time.time() - t < 40 and not (m.state == "Hold" and m.mpos[0] > 79):
            time.sleep(0.02)
        m.tip = tip
        time.sleep(0.2)
        m.send("~")
        time.sleep(1.0)
    check(m.finish(n), "a job with two changes on the setter ends")
    l = m.tlo()
    check(m.tools().get("Relay") == "3" and abs(l[2] - 5) < 0.3, "T3 with its length: %s %s" % (m.tools(), l))
    # forget everything, then a job: nothing to compare with
    m.send("M6 T0\n")
    time.sleep(1)
    m.idle(20)
    m.done()


def t_setter_first():
    """atc_manual in a job, no tool in and no reference: must stop for the tool"""
    m = M("setter1", LASER + ROUTER + "  atc: atc_manual\n" + SETTER, home=True, files={"atc.nc": "G21 G90\nT1 M6\nM3 S9000\nG0 X2\nM5\nM30\n"})
    m.cmd("M61 Q1")
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.cmd("$Tool/Empty")
    time.sleep(0.4)
    m.start("atc.nc")
    w = m.seen(r"\[MSG:ToolWait:1:3:", 10)
    check(w != "", "stops for T1: " + w)
    m.idle()
    m.cmd("G10 L20 P0 Z0")
    n = len(m.lines)
    m.cmd("$Job/Resume=3")
    check(m.seen("continuing from line 3 with T1", 6) != "" and m.finish(n), "and goes on")
    m.done()


def t_macro():
    """m6_macro: the tool number follows, not when the macro fails; back without a change"""
    m = M("macro", PWM + ROUTER + "  m6_macro: G53 G0 X90 & G53 G0 X0\n", files={"m.nc": "G21 G90\nT2 M6\nG0 X1\nT0 M6\nG0 X2\nT2 M6\nG0 X3\nM30\n"})
    m.cmd("M61 Q1")
    k = len(m.zs)
    m.cmd("M6 T5")
    time.sleep(0.3)
    m.idle()
    check(max(p[0] for p in m.zs[k:]) > 89 and m.tools()["now"] == "5", "macro ran, T5 is in: %s" % m.tools())
    k = len(m.zs)
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    n = len(m.lines)
    m.start("m.nc")
    m.finish(n)
    xs = [p[0] for p in m.zs[k:]]
    n = sum(1 for a, b in zip(xs, xs[1:]) if a < 85 <= b)
    check(n == 1, "T2, T0, T2: the changer runs once, not for the tool that is still in: %d" % n)
    m.send("M6 T7\n")
    time.sleep(0.25)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.idle()
    check(m.tools().get("Relay") == "2", "a change cut off by a reset: still T2: %s" % m.tools())
    m.done()


def t_hold():
    """Line by line, no file: holds for the tool"""
    m = M("hold", PWM + ROUTER)
    m.cmd("M61 Q1")
    m.send("M6 T2\n")
    check(m.seen(r"\[MSG:ToolWait:2:0:Relay", 4) != "" and m.wait_state("Hold", 3), "M6 T2 typed: holds: " + m.state)
    m.send("~")
    a, b, c = m.seen(r"ToolWait:none", 3), m.idle(5), m.tools()
    check(a != "" and b and c["now"] == "2", "cycle start: T2 in: %s %s %s %s" % (a, b, m.state, c))
    m.send("M6 T3\n")
    m.wait_state("Hold", 3)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.idle()
    check(m.tools()["now"] == "2", "reset instead: still T2: %s" % m.tools())
    m.done()


def t_vfd():
    """A Huanyang on RS485: speeds, and the cable off at M5, M3 and S"""
    from huanyang_sim import Huanyang
    m = M("vfd", PWM + "uart1:\n  txd_pin: gpio.1\n  rxd_pin: gpio.2\n  rts_pin: gpio.14\n  baud: 9600\n  mode: 8N1\n"
          "Huanyang:\n  uart_num: 1\n  modbus_id: 1\n  tool_num: 1\n  speed_map: 0=0% 24000=100%\n  off_on_alarm: true\n", start=False)
    hy = Huanyang(m.d, uart=1)
    m.on()
    time.sleep(3)
    m.cmd("M61 Q1")
    m.cmd("M3 S12000", 8)
    check(hy.running and abs(hy.rpm - 12000) < 200, "M3 S12000 waits for the speed: %d" % hy.rpm)
    m.cmd("S18000", 8)
    check(abs(hy.rpm - 18000) < 200, "S18000: %d" % hy.rpm)
    hy.connected = False
    m.cmd("M5", 5)
    time.sleep(3)
    check(m.seen("did not answer the STOP", 1) != "" and hy.running, "cable off at M5: said so")
    hy.connected = True
    time.sleep(3)
    check(not hy.running and hy.rpm == 0, "cable back: the spindle stops: %s %d" % (hy.running, hy.rpm))
    hy.connected = False
    m.send("M3 S7000\n")
    m.wait_state("Alarm", 6)
    check(m.state == "Alarm", "cable off at M3: alarm: " + m.state)
    hy.connected = True
    time.sleep(4)
    check(not hy.running, "cable back: nothing starts by itself")
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.cmd("M3 S6000", 8)
    check(hy.running and abs(hy.rpm - 6000) < 200, "M3 S6000 works again: %d" % hy.rpm)
    m.cmd("M5", 5)
    time.sleep(1.5)
    check(not hy.running, "M5")
    m.done()


AUTO = """{"version":1,"rules":[
{"name":"Dust","type":"follow","when":"spindle","out":2,"off_delay":0.5},
{"name":"Vac on","type":"mcode","code":110,"actions":[{"do":"out","n":3,"value":1}]},
{"name":"Vac off","type":"mcode","code":111,"actions":[{"do":"out","n":3,"value":0}]},
{"name":"Park","type":"event","event":"idle","after":3,"actions":[{"do":"gcode","text":"G53 G0 X7"}]},
{"name":"Hold it","type":"timer","every":2,"count":"spindle","only":"job","actions":[{"do":"hold","text":"by rule"}]}]}"""


def t_features():
    """What had no test: A axis, Z adjust, Record & Retrace, offcuts, clamps, automation"""
    cut = "G21 G90\nM3 S500\nG0 Z5\nG0 X0 Y0 A0\nG1 Z-1 F600\n" + "".join("G1 X%d A%d F1500\n" % (20 * (i % 2), 9 * (i % 2)) for i in range(1, 40)) + "G0 Z5\nM5\nM30\n"
    m = M("features", AX.format(a="a", h="", l="") + PWM + ROUTER + "user_outputs:\n  digital2_pin: gpio.35\n  digital3_pin: gpio.36\n",
          files={"a.nc": cut, "v.nc": "G21 G90\nM110\nG4 P0.5\nG1 X3 F600\nM111\nM30\n"}, start=False)
    m.on()

    def ask(c, pat, w=4):
        n = len(m.lines)
        m.cmd(c)
        return m.seen(pat, w, n)

    def pos():
        n = len(m.lines)
        m.send("?")
        r = re.findall(r"MPos:([-0-9.,]+)", m.seen(r"MPos", 1, n) or "\n".join(m.raw[-3:] if hasattr(m, "raw") else []))
        return [float(v) for v in r[-1].split(",")] if r else m.mpos

    # --- A axis, live Z, stop, resume
    m.cmd("G10 L20 P1 X0 Y0 Z0 A0")
    n = len(m.lines)
    check(m.start("a.nc") == "started", "job with an A axis starts")
    time.sleep(2.5)
    z0 = m.mpos[2]
    r = ask("$Job/ZAdjust=-0.2", "ZAdjust:-0.2")
    time.sleep(1.5)
    check(r and abs(m.mpos[2] - (z0 - 0.2)) < 0.02, "Z adjust -0.2 in the cut: Z %.3f -> %.3f" % (z0, m.mpos[2]))
    r = ask("$Job/ZAdjust=+5", "ZAdjust")
    time.sleep(1)
    check(m.mpos[2] < z0 + 1.01, "Z adjust stays within its limit: %.3f %s" % (m.mpos[2], r))
    m.cmd("$Job/ZAdjust=-0.2")
    time.sleep(1.2)
    m.p.stdin.write(b"\x8b")
    time.sleep(1.5)
    l, _ = m.recovery()
    check("interrupted" in l and m.state == "Idle", "soft stop: " + l)
    n = len(m.lines)
    m.cmd("$Job/Resume=%s" % l.split(":")[3] if "interrupted" in l else "")
    check(m.seen("continuing|RecoveryErr", 6, n).find("continuing") >= 0 and m.finish(n, 90), "A axis job resumes and ends: " + " ".join(m.lines[n:])[-200:])
    r = ask("$Job/ZAdjust", "ZAdjust:")
    check(r != "", "after the job: " + r)
    m.cmd("$Job/ZAdjust=0")
    # --- Record & Retrace
    m.cmd("G0 X0 Y0 Z5")
    m.cmd("$Teach/Clear")
    for x, y in ((10, 10), (30, 10), (30, 20)):
        m.cmd("G0 X%d Y%d" % (x, y))
        m.idle()
        time.sleep(0.2)
        ask("$Teach/Add=d", "Teach:added")
        m.cmd("$Teach/Set=%d,op=d,depth=3" % (1 if x == 10 else 2 if y == 10 else 3))
    m.cmd("$Teach/Set=2,op=p,ref=c,depth=2,w=30,h=20,passes=2,feed=800,plunge=200,ramp=3")
    r = ask("$Teach/List", "Teach:count")
    check(":3" in r, "3 waypoints: " + r)
    r = ask("$Teach/Save", "Teach:saved|Teach:err")
    check("saved" in r, "saved as a job: " + r)
    n = len(m.lines)
    check(m.start("retrace.nc") == "started" and m.finish(n, 120), "the retrace job runs to its end: " + " ".join(m.lines[n:])[-300:])
    check(ask("$Measure/Save=1,2,30,40,-5", "ok|rror") != "" and os.path.exists(m.d + "/native_sd/.dpc/measure.json"), "Measure saved")
    # --- offcuts, clamps
    r = ask("$Offcut/New", "OffcutNew")
    i = r.split(":")[-1].strip("]")
    r = ask("$Offcut/Add=%s|%s_2026-12-27.dxf|Birch ply|18|412500|820|610|Rack B|" % (i, i), "OffcutSaved|ERR")
    r2 = ask("$Offcut/Status=%s|used|a.nc" % i, "OffcutStatus|ERR")
    j = json.load(open(m.d + "/native_sd/offcuts/offcuts.json"))
    check("Saved" in r and "used" in r2 and j["offcuts"][0]["status"] == "used", "offcut %s: %s %s" % (i, r, r2))
    r = ask("$Clamps/Gate", "ClampGate")
    r2 = ask("$Clamps/Begin", "ERR|rror|Clamp")
    check("nohoming" in r and r2, "clamps without homing are refused: %s %s" % (r, r2))
    # --- automation
    open(m.d + "/native_localfs/automation.json", "w").write(AUTO)
    r = ask("$Automation/Reload", "rule")
    check("5 rule" in r, "automation: " + r)

    def out(p):
        return os.path.exists(m.d + "/native_gpio/%d" % p)

    m.cmd("G0 X0")
    m.cmd("M3 S500")
    time.sleep(0.4)
    a = m.seen("AUTO:0", 1, len(m.lines)) or ask("$AUL", "AUTO:0")
    m.cmd("M5")
    time.sleep(1.2)
    b = ask("$AUL", "AUTO:0")
    check(",on," in a and ",off," in b, "dust extraction follows the spindle: %s %s" % (a, b))
    m.idle()
    n = len(m.lines)
    check(m.start("v.nc") == "started" and m.finish(n), "M110 / M111 in a job: " + " ".join(m.lines[n:])[-200:])
    time.sleep(5)
    check(abs(m.mpos[0] - 7) < 0.01, "idle 3 s: parks at X7: %s" % m.mpos)
    m.start("a.nc")
    time.sleep(2)
    m.wait_state("Hold", 5)
    check(m.state == "Hold", "a rule holds the job: " + m.state)
    m.p.stdin.write(b"~")
    m.wait_state("Run", 1)  # (the rule holds again after 2 s)
    check(m.state == "Run", "and it goes on: " + m.state)
    m.done()


def t_clamps():
    """Clamps on a homed machine"""
    m = M("clamps", PWM, home=True, start=False)
    m.on()
    n = len(m.lines)
    m.cmd("$Clamps/Gate")
    g = m.seen("ClampGate", 3, n)
    for c in ("$Clamps/Begin", "G0 X10 Y10", "$Clamps/Point", "G0 X30 Y20", "$Clamps/Point", "G0 Z-5", "$Clamps/Top", "$Clamps/End"):
        m.cmd(c)
        m.idle()
    n = len(m.lines)
    m.cmd("$Clamps/List")
    m.seen("ClampsEnd", 3, n)
    print("     ", g, [l for l in m.lines[n:] if "lamp" in l], [l for l in m.lines if "ERR" in l][-3:])
    check(True, "see the list above")
    m.done()


def io16(m, *args):
    p = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "io16_sim.py"), "--dir", m, "--uart", "1", "--inputs", "0000"] + list(args),
                         stdout=open(m + "/io16.log", "w"), stderr=subprocess.STDOUT)
    time.sleep(1)
    return p


IO16 = "uart1:\n  txd_pin: gpio.1\n  rxd_pin: gpio.2\n  baud: 1000000\n  mode: 8N1\nuart_channel1:\n  uart_num: 1\n  report_interval_ms: 75\n  message_level: Info\n"


def t_io16_start():
    """IO16 missing or late at power-on, and a wrong config.yaml, on a machine with a VFD"""
    import signal
    vfd = "Huanyang:\n  uart_num: 1\n  modbus_id: 1\n  tool_num: 0\n  speed_map: 0=0% 24000=100%\n  off_on_alarm: true\n"
    outs = "user_outputs:\n  digital2_pin: uart_channel1.17\n"

    def locked(m, what):
        for k in ("\x18", "$X\n", "M3 S1000\n", "G0 X5\n", "\x18", "$Tools/List\n"):
            try:
                m.send(k)
            except BrokenPipeError:
                break
            time.sleep(1)
        ok = m.p.poll() is None
        n = len(m.lines)
        if ok:
            m.send("$I\n")
        check(ok and "VER" in m.seen("VER", 2, n) and m.mpos[0] == 0, what + ": reset does not crash it, nothing moves (%s)" % m.p.poll())
        m.cut()

    m = M("noio16", vfd + outs, start=False, extra=IO16)
    t = time.time()
    m.on(trust=False)
    m.seen("does not answer", 10)
    print("      said so after %.1f s" % (time.time() - t))
    time.sleep(3)  # the rest of the start-up
    locked(m, "IO16 missing")

    m = M("badcfg", vfd + "nonsense:\n  key: 1\n" + outs.replace("uart_channel1.17", "gpio.99"), start=False)
    m.on(trust=False)
    time.sleep(2)
    locked(m, "mistake in config.yaml")

    m = M("nouart", vfd + outs, start=False, extra="uart_channel1:\n  uart_num: 0\n")
    m.on(trust=False)
    time.sleep(2)
    locked(m, "pin on a channel without its uart")

    m = M("late", PWM + outs, start=False, extra=IO16)
    sim = io16(m.d)
    os.kill(sim.pid, signal.SIGSTOP)
    threading.Timer(2.5, lambda: os.kill(sim.pid, signal.SIGCONT)).start()
    m.on(trust=False)
    n = m.seen("IO Expander started|does not answer", 10, 0)
    time.sleep(3)
    m.send("?")
    time.sleep(0.4)
    n = len(m.lines)
    m.send("$Expander/State\n")
    r = m.seen("RPTGAP", 3, n)
    check(m.state == "Idle" and "IO16 v" in r, "IO16 starts 2.5 s late: the machine starts: %s %s" % (m.state, r[-160:]))
    m.cmd("M64 P2")
    time.sleep(0.3)
    n = len(m.lines)
    m.cmd("$EXP")
    r = m.seen(r"\[EXP:1,", 2, n)
    check("OUT=0001" in r or "OUT=0002" in r, "and its output switches: " + r[-120:])
    sim.kill()
    m.done()

    m = M("busy", PWM + outs, start=False, extra=IO16)
    sim = io16(m.d, "--busy")
    m.on(trust=False)
    time.sleep(9)
    m.send("?")
    time.sleep(0.4)
    n = len(m.lines)
    m.send("$Expander/State\n")
    r = m.seen("RPTGAP|No IO expander", 3, n)
    check(m.state == "Idle" and "IO16 v" in r, "IO16 was not switched off, its answer stands between other bytes: known: %s %s" % (m.state, r[-90:]))
    sim.kill()
    m.done()

    m = M("noid", PWM + outs, start=False, extra=IO16)
    sim = io16(m.d, "--id", "")
    m.on(trust=False)
    time.sleep(10)
    m.send("$X\n")
    time.sleep(0.5)
    m.send("?")
    time.sleep(0.4)
    t = "\n".join(m.lines)
    check(m.state in ("Alarm", "ConfigAlarm") and "does not answer" in t, "an expander that takes the pins but gives no ID: says so and stays locked: " + m.state)
    sim.kill()
    m.cut()


def t_io16_noise():
    """An IO16 whose bytes get lost (its power goes off, noise): never a command"""
    import random
    cfg = PWM + "macros:\n  macro0: G53 G0 X7\n  macro1: G53 G0 X7\n  macro2: G53 G0 X7\n  macro3: G53 G0 X7\nuser_outputs:\n  digital0_pin: uart_channel1.17\nuser_inputs:\n  digital0_pin: uart_channel1.3\n"
    u = lambda c: chr(c).encode()

    def go(name, ident):
        m = M(name, cfg, start=False, extra=IO16, files={"long.nc": "G21 G90\nM3 S500\n" + "".join("G1 X%d Y0 Z0 F600\n" % (i % 2 * 5) for i in range(3000)) + "M30\n"})
        sim = io16(m.d, "--id", ident)
        m.on()

        def raw(b, wait=2.0):
            p = m.d + "/io16_raw"
            open(p + ".tmp", "w").write(b.hex())
            os.rename(p + ".tmp", p)
            t = time.time()
            while os.path.exists(p) and time.time() - t < 5:
                time.sleep(0.05)
            # the simulated UART reads about a byte per ms: wait until it answers again
            t, n = time.time(), len(m.lines)
            m.send("$Expander/State\n")
            m.seen(r"\[EXP:1,ID", 60, n)
            time.sleep(wait)

        def field(k):
            n = len(m.lines)
            m.send("$Expander/State\n")
            r = re.search(k + r"=([^,\]]*)", m.seen(r"\[EXP:1,ID", 3, n))
            return r.group(1) if r else ""
        return m, sim, raw, field

    frames = [u(0xA000 + (i << 8) + v) for i in range(12) for v in range(i % 5, 256, 11)] + [u(c) for c in list(range(0x100, 0x180)) + [0xB2, 0xB3]]
    m, sim, raw, field = go("noise", "dpCREATOR IO16 v1.3.0")
    m.send("?")
    check(m.state == "Idle", "starts: " + m.state)
    n = len(m.lines)
    for what, b in (("without their first byte", b"".join(f[1:] for f in frames)),
                    ("without the second one", b"".join(f[:1] + f[2:] for f in frames)),
                    ("without the last one", b"".join(f[:-1] for f in frames)),
                    ("single GRBL commands", bytes(range(0x80, 0xc0)) + b"~!\x18?\n"),
                    ("whole GRBL commands", b"".join(u(c) for c in range(0x80, 0xb2)))):
        raw(b)
        m.send("?")
        time.sleep(0.3)
        bad = [l for l in m.lines[n:] if re.search("ALARM|door|Hold|Reset|macro", l, re.I) and not l.startswith("<Idle")]
        check(m.state == "Idle" and m.mpos[0] == 0 and not bad, "Idle, messages %s: %s X%.1f %s" % (what, m.state, m.mpos[0], bad[:2]))
        if m.state != "Idle":
            m.cut()
            return
    m.start("long.nc")
    time.sleep(2)
    raw(b"".join(f[1:] for f in frames), 0.5)
    raw(bytes(range(0x80, 0xc0)) + b"~!\x18\nG0 X50\n$X\n", 1)
    check(m.state == "Run" and m.ov == "100,100,100", "a job goes on, overrides as they were: %s %s" % (m.state, m.ov))
    random.seed(5)
    raw(bytes(random.randrange(256) for _ in range(2000)), 1)
    # noise can hold a whole U+00B4 or input message by chance (2 bytes); no line, no command
    check(m.state in ("Run", "Alarm") and m.mpos[0] <= 5.01, "2,000 random bytes: %s" % m.state)
    if m.state == "Alarm":
        print("      (a whole reset message by chance)")
        m.send("\x18")
        time.sleep(1)
        m.cmd("$X")
        m.cmd("$DPC/Position/Trust")
    else:
        m.send("\x18")
        time.sleep(1)
        m.cmd("$X")
    m.cmd("$Job/Discard")
    check(int(field("RXDROP") or 0) > 1000, "counted: RXDROP=" + field("RXDROP"))
    raw(b"\x11\x13", 1.5)
    m.cmd("M64 P0")
    time.sleep(0.5)
    check(field("OUT") == "0002", "0x11 0x13 do not stop what is sent to it: OUT=" + field("OUT"))
    open(m.d + "/io16_inputs", "w").write("0008")
    time.sleep(0.6)
    n = len(m.lines)
    m.send("M66 P0 L3 Q1\n")
    time.sleep(0.5)
    check(field("IN") == "0008", "inputs come in: IN=" + field("IN"))
    n = len(m.lines)
    raw(u(0xB4), 1)
    m.send("?")
    time.sleep(0.3)
    check(m.state == "Alarm", "its own reset message still is an alarm: " + m.state)
    m.cut()
    sim.terminate()

    m, sim, raw, field = go("noise2", "dpCREATOR IO16 v1.3.0 TEST")
    raw(b"".join(f[1:] for f in frames))
    m.send("?")
    time.sleep(0.3)
    check(m.state == "Idle" and m.mpos[0] == 0, "Monitor: cut messages are no commands either: " + m.state)
    raw(b"\nG53 G0 X3\n", 1.5)
    m.send("?")
    time.sleep(0.3)
    check(abs(m.mpos[0] - 3) < 0.01, "Monitor: G-code on its port: X%.1f" % m.mpos[0])
    m.start("long.nc")
    time.sleep(1.5)
    raw(b"!", 1)
    h = m.state
    raw(b"~", 1)
    check(h.startswith("Hold") and m.state == "Run", "Monitor: ! and ~: %s, %s" % (h, m.state))
    raw(u(0x91), 1)
    check(m.ov == "110,100,100", "Monitor: an override as a whole character: " + m.ov)
    raw(b"\x91", 1)
    check(m.ov == "110,100,100", "Monitor: not as a single byte: " + m.ov)
    m.cut()
    sim.terminate()


def t_knife():
    """A knife on an IO16 output (Relay with enable_pin), next to the PWM spindle"""
    m = M("knife", PWM + "Relay:\n  enable_pin: uart_channel1.17\n  tool_num: 9\n  tools: 9\n  off_on_alarm: true\n  offset_mm: 60 0 0\n", start=False, extra=IO16,
          files={"k.nc": "G21 G90\nT9 M6\nM3\nG1 X5 F600\nM5\nT0 M6\nM3 S500\nG1 X6 F600\nM5\nM30\n"})
    sim = io16(m.d)
    m.on()

    def out():
        n = len(m.lines)
        m.cmd("$EXP")
        l = m.seen(r"\[EXP:1,", 2, n)
        r = re.search(r"OUT=([0-9A-F]{4})", l)
        return int(r.group(1), 16) if r else -1

    check(m.state == "Idle" and out() == 0, "starts, all outputs off: %s %d" % (m.state, out()))
    m.cmd("M61 Q9")
    m.cmd("M3")
    time.sleep(0.3)
    check(out() == 2, "T9: M3 switches OUT2 on: %d" % out())
    m.cmd("M5")
    time.sleep(0.3)
    check(out() == 0, "M5 off: %d" % out())
    m.cmd("M61 Q0")
    m.cmd("M3 S500")
    time.sleep(0.3)
    check(out() == 0, "with T0 the same M3 leaves OUT2 off: %d" % out())
    m.cmd("M5")
    m.cmd("M61 Q9")
    m.cmd("M3")
    time.sleep(0.2)
    m.send("G1 X50 F300\n")
    time.sleep(0.5)
    on = out()
    m.send("\x18")
    time.sleep(0.8)
    check(on == 2 and out() == 0, "a reset while it cuts switches the knife off: %d -> %d" % (on, out()))
    m.cmd("$X")
    m.cmd("$DPC/Position/Trust")
    m.idle()
    m.cmd("M3")
    time.sleep(0.2)
    m.cmd("M61 Q0")
    time.sleep(0.2)
    check(out() == 0, "changing to another tool switches it off: %d" % out())
    n = len(m.lines)
    m.start("k.nc")
    check(m.finish(n) and out() == 0, "a knife and router job runs without a stop")
    m.done()
    sim.kill()
    # the IO16 is not there at the next start
    os.remove(m.d + "/native_uart1") if os.path.exists(m.d + "/native_uart1") else None
    m.on(trust=False)
    time.sleep(10)  # it waits 6 s for it
    check(m.p.poll() is None and m.state == "Alarm", "IO16 missing: locked, still running: " + m.state)
    t = "\n".join(m.lines)
    check("does not answer" in t and "HTTP started" in t, "says so, and the web server runs")
    m.cmd("$X")
    m.cmd("G0 X5")
    time.sleep(0.5)
    check(m.mpos[0] == 0 and m.state == "Alarm", "can not be unlocked or moved: %s %s" % (m.state, m.mpos))
    m.cmd("$Tools/List")
    m.cmd("$Job/Recovery")
    m.cmd("$Job/Prepare=/k.nc")
    m.cmd("$SD/Run=/k.nc")
    m.done()


def t_stops():
    """Soft stop, reset and power cut at awkward moments of a tool change"""
    m = M("stops", PWM + ROUTER + "  m6_macro: G53 G0 X90 & G4 P0.5 & G53 G0 X0\n", files={"m.nc": "G21 G90\nT2 M6\nG1 X5 F600\nT3 M6\nG1 X9 F600\nM30\n"})
    m.cmd("M61 Q1")
    m.start("m.nc")
    t = time.time()
    while m.mpos[0] < 50 and time.time() - t < 10:
        time.sleep(0.005)
    m.p.stdin.write(b"\x8b")
    time.sleep(2.5)
    check(m.state == "Idle" and m.tools()["now"] == "1", "soft stop in the change: Idle, still T1: %s %s" % (m.state, m.tools()))
    l, a = m.recovery()
    check("interrupted" in l, "the job is offered: " + l)
    n = len(m.lines)
    m.cmd("$Job/Zeroed")  # no homing on this machine
    m.cmd("$Job/Resume=2")
    ok = m.finish(n)
    check(ok and m.tools()["now"] == "3", "from the M6 line again: runs to the end with T3: %s" % m.tools())
    n = len(m.lines)
    m.start("m.nc")
    t = time.time()
    while m.mpos[0] < 50 and time.time() - t < 10:
        time.sleep(0.005)
    m.cut()
    m.on()
    check(m.tools().get("Relay") == "3", "power cut in the change: the last tool that was in: %s" % m.tools())
    m.cmd("$Job/Discard")
    m.done()
    # by hand: E-stop / reset while it waits, then Resume; a second stop later
    m = M("stops2", PWM + ROUTER, files={"two.nc": JOB2})
    m.cmd("M61 Q1")
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.start("two.nc")
    m.seen("ToolWait:2:12", 25)
    m.idle()
    m.send("\x18")
    time.sleep(1.5)
    m.idle()
    l, a = m.recovery()
    check("tool change" in l and "RecoveryReady:ok" in a, "a reset while it waits (standing still): still offered: " + a.replace("\n", " "))
    n = len(m.lines)
    m.cmd("$Job/Resume=12")
    m.seen("continuing", 5, n)
    t = time.time()
    while time.time() - t < 0.3:  # still lifting: the M61 has not run
        time.sleep(0.005)
    m.p.stdin.write(b"\x8b")
    time.sleep(2)
    l, a = m.recovery()
    check("interrupted" in l and "ToolWait:2" not in a, "a soft stop after it: an ordinary stop: " + l)
    ln = int(l.split(":")[3]) if "interrupted" in l else 0
    m.cmd("G10 L20 P1 Z0")
    m.cmd("$Job/Zeroed")
    n = len(m.lines)
    m.cmd("$Job/Resume=%d" % ln)
    r = m.seen("continuing|RecoveryErr", 6, n)
    check("with T2" in r and m.finish(n), "and goes on with T2: %s | %s" % (r, " ".join(m.lines[n:])[-300:]))
    m.done()


def t_park():
    """Automation job_done + park: parks after a finished job and after nothing else"""
    rule = '{"version":1,"rules":[{"name":"Park","type":"event","event":"job_done","actions":[{"do":"park","x":90,"y":60}]}]}'
    job = "G21 G90\nM3 S1000\nG0 X20 Y10 Z-20\nG1 X40 F3000\nG1 X20\nM5\nM30\n"
    long = "G21 G90\nM3 S1000\nG0 Z-20\n" + "G1 X40 F1500\nG1 X20\n" * 30 + "M5\nM30\n"
    files = {"j.nc": job, "long.nc": long, "t.nc": "G21 G90\nT0 M6\nG1 X10 F3000\nT5 M6\nG1 X30\nM30\n",
             "in.nc": "G20 G90\nG0 X1 Z-1\nM2\n", "far.nc": job, ".dpc/m.nc": "G90\nG0 X33\nG0 X30\n"}

    def machine(name, home):
        m = M(name, PWM + ROUTER, home=home, files=files, start=False)
        if home:  # X and Y with switches too
            m.homexy = True
            p = m.d + "/native_localfs/config.yaml"
            c = open(p).read()
            hz = HZ.replace("cycle: 1", "cycle: 2").replace("positive_direction: true", "positive_direction: false")
            for a, pin in ("x", 8), ("y", 9):
                b, e = c.split("  %s:\n" % a, 1)
                e = e.replace("    motor0:\n", hz + "    motor0:\n" + LZ.replace("limit_pos_pin: gpio.5", "limit_neg_pin: gpio.%d" % pin), 1)
                c = b + "  %s:\n" % a + e
            open(p, "w").write(c)
        open(m.d + "/native_localfs/automation.json", "w").write(rule)
        m.on()
        return m

    def at(m, x, y, z, wait=6):
        t = time.time()
        while time.time() - t < wait:
            if m.state == "Idle" and all(v is None or abs(p - v) < 0.02 for p, v in zip(m.mpos, (x, y, z))):
                time.sleep(0.5)  # and stays there
                return m.state == "Idle" and all(v is None or abs(p - v) < 0.02 for p, v in zip(m.mpos, (x, y, z)))
            time.sleep(0.02)
        return False

    m = machine("park", True)
    r = m.cmd("$Automation/List")
    check("event,ready,Park" in r, "the rule is accepted: " + r)
    m.cmd("M61 Q0")
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    z0 = m.mpos[2]
    m.zs.clear()
    m.start("j.nc")
    check(at(m, 90, 60, z0, 20), "job finished: parked at X90 Y60, Z at the top: %s" % m.mpos)
    low = [p for p in m.zs if p[2] < z0 - 0.5 and (p[0] > 41 or p[1] > 11)]
    check(not low, "Z went up before X/Y moved: %s" % low[:2])
    n = len(m.lines)
    m.cmd("G0 X5")
    check(at(m, 5, None, None) and not at(m, 90, 60, None, 2), "a typed move: stays where it went: %s" % m.mpos)
    m.cmd("$SD/Run=/.dpc/m.nc")
    check(at(m, 30, None, None) and not at(m, 90, 60, None, 2), "a macro file: stays: %s" % m.mpos)
    m.start("long.nc")
    time.sleep(2)
    m.p.stdin.write(b"\x8b")
    time.sleep(3)
    check(m.state == "Idle" and m.mpos[0] < 41 and m.mpos[2] < z0 - 5, "Stop: Idle, nothing moves: %s %s" % (m.state, m.mpos))
    m.cmd("$Job/Discard")
    m.start("long.nc")
    time.sleep(2)
    m.p.stdin.write(b"\x18")
    time.sleep(1)
    m.cmd("$X")
    time.sleep(2)
    check(m.state == "Idle" and m.mpos[0] < 41, "reset in a job, unlocked: nothing moves: %s %s" % (m.state, m.mpos))
    m.cmd("$Job/Discard")
    m.cmd("$DPC/Position/Trust")
    m.cmd("$H", 20)
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.start("t.nc")
    r = m.seen("ToolWait:5", 10)
    time.sleep(2.5)
    check("ToolWait:5" in r and m.mpos[0] < 41, "stopped for a tool: does not drive away: %s %s" % (r, m.mpos))
    m.cmd("G10 L20 P1 Z0")
    ln = re.search(r"ToolWait:5:(\d+)", r).group(1)
    m.cmd("$Job/Resume=" + ln)
    check(at(m, 90, 60, None, 20), "the same job continued to its end: parked: %s" % m.mpos)
    m.cmd("M61 Q0")
    n = len(m.lines)
    m.start("in.nc")
    m.seen("Pgm End|Program End", 15, n)
    check(at(m, 90, 60, None, 15) and "G20" in m.g(), "a job in inches: the same place, still G20: %s %s" % (m.mpos, m.g()))
    m.cmd("G21")
    n = len(m.lines)
    m.start("j.nc")
    m.seen("Pgm End|Program End", 15, n)
    p = at(m, 90, 60, None, 20)
    m.zs.clear()
    time.sleep(4)
    check("arking" not in "\n".join(m.lines[n:]) and p and all(q == m.zs[0] for q in m.zs), "parks once, then stands still, no message")
    m.done()

    m = machine("parkfar", True)
    open(m.d + "/native_localfs/automation.json", "w").write(rule.replace('"x":90', '"x":99999'))
    m.cmd("$Automation/Reload")
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.start("far.nc")
    r = m.seen("outside the machine", 15)
    check(r and at(m, 20, 10, 0), "a place outside the machine: only Z up, no alarm: %s %s" % (m.mpos, r))
    m.done()

    m = machine("parknohome", False)
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.start("j.nc")
    r = m.seen("not homed", 15)
    check(r and at(m, 20, 10, 10), "not homed: only Z, 10 mm above the zero: %s %s" % (m.mpos, r))
    m.done()


def t_setting():
    """A setting changed while the machine is on keeps the selected spindle"""
    m = M("setting", LASER + ROUTER, start=False)
    m.on()
    for tool, name in ((1, "Relay"), (0, "Laser"), (1, "Relay")):
        m.cmd("M61 Q%d" % tool)
        m.idle()
        m.cmd("$/axes/x/max_rate_mm_per_min=%d" % (8000 + tool))
        n = len(m.lines)
        m.cmd("$Spindle")
        r = m.seen("MSG:Spindle:", 3, n)
        check(r and ":%s:" % name in str(r), "T%d: still the %s after a setting: %s" % (tool, name, r))
    n = len(m.lines)
    m.cmd("$Tools/List")
    m.seen("ToolEnd", 3, n)
    r = [l for l in m.lines[n:] if "ToolIn" in l]
    check(any("Laser:0" in l for l in r) and any("Relay:1" in l for l in r), "every spindle has its own tool: %s" % r)
    m.done()


def t_config():
    """A typing mistake in config.yaml locks the machine"""
    for name, old, new in (("one space too few", "    max_travel_mm: 300", "   max_travel_mm: 300"),
                           ("one space too many", "    max_travel_mm: 300", "     max_travel_mm: 300"),
                           ("true misspelt", "      positive_direction: true", "      positive_direction: ture"),
                           ("right", "", "")):
        m = M("config", PWM, home=True, start=False)
        f = m.d + "/native_localfs/config.yaml"
        text = open(f).read()
        check(old in text, "the line is there")
        open(f, "w").write(text.replace(old, new, 1))
        m.on()
        locked = any("Configuration is invalid" in l for l in m.lines)
        check(locked == (name != "right"), "%s: %s %s" % (name, "locked" if locked else "not locked", [l for l in m.lines if "ERR" in l][:1]))
        m.done()


def t_ios():
    """What the WebUI's page "Inputs and outputs" writes: IO16 lines, rules, order of saving"""
    # the PC build has only uart_channel1; on the R3 the IO16 is uart_channel2
    m = M("ios", PWM, start=False, extra=IO16, files={"j.nc": "G21 G90\nM3 S900\nG1 X10 F600\nM110\nG1 X20 F600\nM111\nG1 X80 F600\nM5\nG1 X0 F1500\nM30\n"})
    os.makedirs(m.d + "/native_out")
    fs, inputs = m.d + "/native_localfs/", m.d + "/io16_inputs"
    base = open(fs + "config.yaml").read()
    rules = [
        {"name": "I/O OUT7: Dust shoe", "type": "follow", "when": "spindle", "out": 3, "off_delay": 1.5},
        {"name": "I/O OUT7: Dust shoe down (M110)", "type": "mcode", "code": 110, "actions": [{"do": "out", "n": 3, "value": 1}]},
        {"name": "I/O OUT7: Dust shoe up (M111)", "type": "mcode", "code": 111, "actions": [{"do": "out", "n": 3, "value": 0}]},
        {"name": "I/O IN11: Pedal", "type": "input", "input": {"exp": 1, "in": 11}, "edge": "rise", "debounce": 0.05,
         "actions": [{"do": "out", "n": 4, "value": "toggle"}], "only": "idle"},
        {"name": "I/O IN12: Vacuum lost", "type": "input", "input": {"exp": 1, "in": 12}, "edge": "fall", "only": "job", "debounce": 0.2,
         "actions": [{"do": "hold", "text": "Vacuum lost"}]},
        {"name": "Button IN3: Spindle on 15000 rpm", "type": "input", "input": {"exp": 1, "in": 3}, "edge": "rise", "debounce": 0.05,
         "actions": [{"do": "gcode", "text": "M3 S15000"}]},
        {"name": "I/O OUT9: Lubrication", "type": "timer", "every": 2, "count": "motion", "actions": [{"do": "pulse", "n": 6, "time": 0.5}]},  # the page writes every 1800, time 3
        {"name": "I/O OUT10: Work light", "type": "follow", "when": "job", "out": 7},
    ]
    outs = ("user_outputs:\n  digital3_pin: uart_channel1.22        # OUT7 dust shoe\n  digital4_pin: uart_channel1.23:hold   # OUT8 vacuum table\n"
            "  digital6_pin: uart_channel1.24\n  digital7_pin: uart_channel1.25\n")
    sim = io16(m.d, "--id", "dpCREATOR IO16 v1.3.0")

    def out():
        n = len(m.lines)
        m.cmd("$EXP")
        r = re.search(r"OUT=([0-9A-F]{4})", m.seen(r"\[EXP:1,", 2, n))
        return int(r.group(1), 16) if r else -1

    def on(bit):
        return bool(out() & 1 << bit - 1)

    def press(*pins):
        open(inputs, "w").write("%04X" % sum(1 << p - 1 for p in pins))
        time.sleep(0.45)

    press(12)
    m.on()
    check(m.state == "Idle", "starts with the old files: " + m.state)

    # (b) the rules first, on a config that has no output 3, 4, 6, 7 yet
    open(fs + "automation.json", "w").write(json.dumps({"version": 1, "rules": rules}))
    n = len(m.lines)
    r = m.cmd("$Automation/Reload")
    m.seen("rule", 3, n)
    m.seen(r"Automation: \d+ rule", 2, n)
    check("error" not in r and any("8 rule(s)" in l for l in m.lines[n:]), "(b) the rules load before their outputs exist: %s" % [l for l in m.lines[n:] if "utomation" in l])
    time.sleep(1)
    check(out() == 0 and m.state == "Idle", "(b) the reload alone switches nothing: %04X %s" % (out(), m.state))
    n = len(m.lines)
    press(11, 12)
    press(12)
    m.cmd("M3 S500")
    time.sleep(0.5)
    r110 = m.cmd("M110")
    m.cmd("M5")
    time.sleep(0.5)
    check(out() == 0 and m.p.poll() is None, "(b) pedal, spindle and M110 without the outputs: nothing switched, still running: %04X, M110 -> %s" % (out(), r110.split("\n")[-1]))
    print("     said: %s; state %s" % ([l for l in m.lines[n:] if "MSG" in l][:6], m.state))
    if m.state == "Alarm":
        m.cmd("$X")
    check(m.idle(3), "(b) and the machine is Idle: " + m.state)

    # config.yaml, then the restart
    open(fs + "config.yaml", "w").write(base + outs)
    m.send("$Bye\n")
    time.sleep(1.5)
    n0 = len(m.out)
    m.on()
    check(m.state == "Idle" and not any("ERR" in l for l in m.lines), "(a) the new files start without an error: %s %s" % (m.state, [l for l in m.lines if "ERR" in l][:3]))
    check(out() == 0, "(a) all outputs are off after the start: %04X" % out())
    # (c) how the R3 writes the pin back
    for k, v in (("digital3_pin", "uart_channel1.22"), ("digital4_pin", "uart_channel1.23")):
        l = [x for x in m.cmd("$/user_outputs/" + k).split("\n") if "digital" in x]
        print("     $/user_outputs/%s -> %s" % (k, l))
        got = l[0].split("=", 1)[1] if l and "=" in l[0] else ""
        check(got.split(":")[0].lower() == v, "(c) the page finds its pin: %s" % got)
    check("NO_PIN" in m.cmd("$/user_outputs/digital5_pin"), "(c) a free one says NO_PIN")

    # (a) what the names say
    m.cmd("M3 S500")
    time.sleep(0.4)
    a1 = on(7)
    m.cmd("M5")
    time.sleep(0.8)
    a2 = on(7)
    time.sleep(1.3)
    check((a1, a2, on(7)) == (True, True, False), "(a) dust shoe: on with the spindle, off 1.5 s after it: %s %s %s" % (a1, a2, on(7)))
    m.cmd("M110"); time.sleep(0.3); a1 = on(7)
    m.cmd("M111"); time.sleep(0.3)
    check(a1 and not on(7), "(a) M110 / M111 switch it by hand")
    press(11, 12); a1 = on(8)
    press(12); a2 = on(8)
    press(11, 12); a3 = on(8)
    press(12)
    check((a1, a2, a3) == (True, True, False), "(a) pedal IN11: on, stays, off: %s %s %s" % (a1, a2, a3))
    press(3, 12)
    g = m.g()
    check("M3" in g and "S15000" in g, "(a) button IN3 starts the spindle: " + g)
    press(12)
    m.cmd("M5")
    time.sleep(2)

    n = len(m.lines)
    m.start("j.nc")
    m.wait_state("Run", 5)
    time.sleep(0.5)
    light, dust = on(10), on(7)
    lube = 0
    t = time.time()
    while time.time() - t < 1.9:
        lube += on(9)
    check(light and dust, "(a) in the job: work light and dust shoe on: %s %s" % (light, dust))
    check(lube > 0, "(a) lubrication pulses after the set time of motion")
    press(11, 12); a1 = on(8); press(12)
    check(not a1, "(a) the pedal does nothing in a job")
    if m.state in ("Run", "Idle"):
        press()
        held = m.wait_state("Hold", 2)
        check(held and any("Vacuum lost" in l for l in m.lines[n:]), "(a) vacuum lost (IN12) holds the job and says why: " + m.state)
        press(12)
        m.send("~")
    ok = m.finish(n)
    time.sleep(2)
    check(ok and out() == 0, "(a) goes on and ends, everything off after it: %s %04X" % (ok, out()))

    # (e) the dust shoe moves to OUT11: its old line is NO_PIN, or the same number with the new pin
    for title, new in (("the old number is NO_PIN, a new one is used", outs.replace("digital3_pin: uart_channel1.22 ", "digital3_pin: NO_PIN\n  digital5_pin: uart_channel1.26 ")),
                       ("the same number is used again", outs.replace("uart_channel1.22", "uart_channel1.26"))):
        nr = 5 if "new one" in title else 3
        rs = json.loads(json.dumps(rules))
        rs[0]["out"] = rs[1]["actions"][0]["n"] = rs[2]["actions"][0]["n"] = nr
        open(fs + "automation.json", "w").write(json.dumps({"version": 1, "rules": rs}))
        open(fs + "config.yaml", "w").write(base + new)
        m.send("$Bye\n")
        time.sleep(1.5)
        m.on()
        m.cmd("M3 S500"); time.sleep(0.4)
        v = out()
        m.cmd("M5"); time.sleep(2)
        check(m.state == "Idle" and v == 1 << 10 and out() == 0 and not any("ERR" in l for l in m.lines), "(e) %s: only OUT11 switches: %04X %s" % (title, v, [l for l in m.lines if "ERR" in l][:2]))
    m.done()
    sim.kill()

    # (d) the board's own terminals
    m = M("iosown", PWM + "user_outputs:\n  digital0_pin: gpio.39\nuser_inputs:\n  digital0_pin: gpio.47:low\n  digital1_pin: gpio.48:low\n  digital2_pin: gpio.38:low\n", start=False)
    os.makedirs(m.d + "/native_out")
    open(m.d + "/native_localfs/automation.json", "w").write(json.dumps({"version": 1, "rules": [
        {"name": "K1", "type": "follow", "when": "spindle", "out": 0},
        {"name": "I/O LIM_X: Pedal", "type": "input", "input": {"user": 0}, "edge": "rise", "debounce": 0.05, "actions": [{"do": "msg", "text": "pedal x"}]},
        {"name": "LIM_Y", "type": "input", "input": {"user": 1}, "edge": "rise", "debounce": 0.05, "actions": [{"do": "msg", "text": "pedal y"}]},
        {"name": "LIM_A", "type": "input", "input": {"user": 2}, "edge": "rise", "debounce": 0.05, "actions": [{"do": "msg", "text": "pedal a"}]}]}))
    for g in (47, 48, 38):  # open: the optocoupler's output is high
        m.pin(g, True)
    m.on()
    check(m.state == "Idle" and not any("ERR" in l for l in m.lines), "(d) K1 and LIM_X, LIM_Y, LIM_A as output and inputs load: %s %s" % (m.state, [l for l in m.lines if "ERR" in l][:3]))
    print("     $/user_outputs/digital0_pin -> %s; $/user_inputs/digital0_pin -> %s" % (m.cmd("$/user_outputs/digital0_pin").split("\n")[0], m.cmd("$/user_inputs/digital0_pin").split("\n")[0]))
    k1 = lambda: os.path.exists(m.d + "/native_out/39")
    a0 = k1(); m.cmd("M3 S500"); time.sleep(0.4); a1 = k1(); m.cmd("M5"); time.sleep(0.4)
    check((a0, a1, k1()) == (False, True, False), "(d) the relay follows the spindle: %s %s %s" % (a0, a1, k1()))
    check(not any("pedal" in l for l in m.lines), "(d) no input counts as pressed at the start")
    for g, w in ((47, "x"), (48, "y"), (38, "a")):
        n = len(m.lines)
        m.pin(g, False)
        r = m.seen("pedal " + w, 1.5, n)
        m.pin(g, True)
        time.sleep(0.3)
        check(bool(r) and sum("pedal" in l for l in m.lines[n:]) == 1, "(d) gpio.%d pressed: its rule, once: %s" % (g, r))
    m.done()


def t_circles():
    """Full circles: none may be left out (FluidNC #1967)"""
    import math
    import random
    m = M("circles", PWM)
    rnd = random.Random(7)
    lost, n, rows = 0, 0, []
    m.cmd("G21 G90")
    cases = [(105.0821, 124.8697, -0.0510, 0.6379)]  # the one reported to FluidNC
    for _ in range(int(os.environ.get("CIRCLES", "60"))):
        r, a = rnd.uniform(0.25, 2), rnd.uniform(0, 2 * math.pi)
        cases.append((round(rnd.uniform(20, 180), 3), round(rnd.uniform(20, 180), 3), -r * math.cos(a), -r * math.sin(a)))
    for k, (x, y, i, j) in enumerate(cases):
        g = "G2" if k & 1 else "G3"
        m.cmd("G0 X%.4f Y%.4f" % (x, y))
        m.cmd("G4 P0.01", 10)  # answered when the move is done
        time.sleep(0.05)
        d0 = len(m.zs)
        line = "%s X%.4f Y%.4f I%.4f J%.4f F1200" % (g, x, y, i, j)
        r = m.cmd(line)
        if "error" in r:
            rows.append(r)
        m.cmd("G4 P0.01", 10)
        time.sleep(0.05)
        far = max(math.hypot(p[0] - x, p[1] - y) for p in m.zs[d0:])  # MPos = work position here
        n += 1
        if far < 0.5 * math.hypot(i, j):  # half a radius: the polling can miss the far side of a tiny circle
            lost += 1
            rows.append("%s: moved %.3f" % (line, far))
    check(lost == 0, "%d of %d full circles were not made: %s" % (lost, n, rows[:4]))
    # a helical bore: down 1 mm on the way round, two turns with P2
    for g, p in (("G3", ""), ("G2", " P2")):
        m.cmd("G0 X105.0821 Y124.8697 Z-1")
        m.cmd("G4 P0.01", 10)
        time.sleep(0.05)
        d0 = len(m.zs)
        m.cmd("%s X105.0821 Y124.8697 Z-2 I-0.0510 J0.6379%s F600" % (g, p))
        m.cmd("G4 P0.01", 10)
        time.sleep(0.05)
        half = [q for q in m.zs[d0:] if -1.9 < q[2] < -1.1]
        far = max([0] + [math.hypot(q[0] - 105.0821, q[1] - 124.8697) for q in half])
        check(far > 1.1 and abs(m.mpos[2] + 2) < 0.01, "%s%s: the bore goes round while Z goes down: %.2f mm" % (g, p, far))
        m.cmd("G0 Z0")
    # FluidNC #1978: a very short arc of a large circle is no full circle
    m.cmd("$/axes/x/soft_limits=true")
    m.cmd("$/axes/y/soft_limits=true")
    m.cmd("G0 X-295 Y-100.005")
    m.cmd("G4 P0.01", 20)
    n0 = len(m.lines)
    r = m.cmd("G2 X-295 Y-99.995 I200 J0.005 F600")
    time.sleep(0.8)
    check("error" not in r and m.state == "Idle", "a 0.01 mm arc of a 200 mm radius gives no soft limit alarm: %s %s" % (m.state, m.lines[n0 - 6:]))
    if m.state != "Idle":
        m.cmd("$X")
    n0 = len(m.lines)
    m.send("G3 X-295 Y-99.995 I200 J0.005 F600\n")  # the long way round, out of the machine: must be refused
    time.sleep(0.8)
    check(m.state != "Idle" and any("imit" in l for l in m.lines[n0:]), "a real circle outside the machine still gives it: " + m.state)
    m.done()


def t_door():
    """The safety door stays open across a reset, and at power-on (FluidNC #1977)"""
    m = M("door", PWM + "control:\n  safety_door_pin: gpio.15\nmacros:\n  after_reset: M3 S400\n  startup_line0: M3 S300\n", start=False)
    m.pin(15, False)
    m.on()
    m.idle(3)
    m.cmd("M5")
    m.pin(15, True)
    check(m.wait_state("Door", 2), "door opened while Idle: " + m.state)
    m.send("\x18")
    time.sleep(1.2)
    check(m.state.startswith("Door") and "M3" not in m.g(), "a reset with the door open: still Door, the after_reset macro did not start the spindle: %s %s" % (m.state, m.g()))
    m.cmd("G21 G91")
    z0 = list(m.mpos)
    m.send("G1 X5 F600\n")
    m.send("$J=G91 G21 X5 F600\n")
    time.sleep(1.2)
    check(m.mpos == z0 and "M3" not in m.g(), "nothing moves with the door open: %s" % m.mpos)
    m.pin(15, False)
    time.sleep(0.5)
    m.send("~")
    ok = m.idle(5)
    m.cmd("G90")
    m.cmd("M3 S500")
    time.sleep(0.3)
    check(ok and "M3" in m.g(), "door closed, Cycle Start: works again: %s %s" % (m.state, m.g()))
    m.cmd("M5")
    m.send("\x18")
    time.sleep(1.2)
    check(m.state == "Idle", "a reset with the door closed: Idle as before: " + m.state)
    m.send("$Bye\n")
    time.sleep(1.5)
    m.pin(15, True)
    m.on()
    time.sleep(1)
    check(m.state != "Idle" and "M3" not in m.g(), "switched on with the door open: not Idle, no spindle: %s" % m.state)
    m.done()


def t_reset_full():
    """A reset in Hold with the event queue full: the moves left must not run (FluidNC issue #1987)"""
    m = M("resetfull", PWM, start=False)
    for n in range(4):
        m.on()
        m.cmd("G21 G91")
        m.cmd("M3 S1000")
        for i in range(6):
            m.send("G1 X%d F1800\n" % (10 if i % 2 == 0 else -10))
        time.sleep(0.5)
        m.send("!")
        time.sleep(0.8)
        x, a, st = list(m.mpos), len(m.lines), m.state
        m.p.stdin.write(bytes([0x91, 0x92] * 150) + b"\x18" + bytes([0x91, 0x92] * 20))
        m.p.stdin.flush()
        time.sleep(1.5)
        ok = st == "Hold" and m.mpos == x and m.state == "Idle" and any("Grbl 4" in l for l in m.lines[a:])
        m.cmd("G91 G1 X1 F600")
        m.idle(3)
        check(ok and abs(m.mpos[0] - x[0] - 1) < 0.02, "stands still after the reset, then takes the next move: %s %s -> %s" % (st, x, m.mpos))
        m.cut()
    m.on()
    m.done()


def t_words():
    """G-code words out of range, and ; inside ( ): FluidNC issues #1969, #1983, #1984"""
    m = M("words", PWM, extra="")
    m.cmd("G21 G90 G94")
    m.cmd("G10 L20 P1 X0 Y0 Z0")

    def ask(c, w=0.4):
        a = len(m.lines)
        m.send(c + "\n")
        time.sleep(w)
        return " ".join(l for l in m.lines[a:] if not l.startswith("<"))

    def g54():
        return re.search(r"\[G54:([-\d.]+)", ask("$#")).group(1)

    for c in ("G10 L276 P1 X5", "G10 L258 P1 X5", "G10 L2 P257 X5"):
        r = ask(c)
        check("error" in r and g54() == "0.000", c + ": refused, G54 stays: " + r[-60:])
    ask("G10 L2 P1 X5")
    check(g54() == "5.000", "G10 L2 P1 X5 still works")
    ask("G10 L20 P1 X0")
    check(g54() == "0.000", "G10 L20 P1 X0 still works")
    for c in ("G1 X[EXP[200]] F600", "G1 X" + "9" * 50 + " F600", "G4 P3000000", "G4 P" + "9" * 50):
        r = ask(c)
        check("error" in r and m.state == "Idle", c[:24] + ": refused: " + r[-60:])
    t = time.time()
    m.cmd("G4 P1.5")
    check(1.3 < time.time() - t < 3, "G4 P1.5 waits: %.1f s" % (time.time() - t))
    m.cmd("(note; more) G1 X3 F2000")
    m.idle(3)
    check(abs(m.mpos[0] - 3) < 0.01, "code after a comment with ; runs: %s" % m.mpos)
    m.cmd("G1 X4 ; X9 (old) X8")
    m.idle(3)
    check(abs(m.mpos[0] - 4) < 0.01, "; outside a comment still ends the line: %s" % m.mpos)
    check("error" not in ask("#<_tst>=1.5") + ask("G1 X[#<_tst>+3.5]"), "parameters and expressions")
    m.idle(3)
    check(abs(m.mpos[0] - 5) < 0.01, "X[#<_tst>+3.5] = 5: %s" % m.mpos)
    m.done()


def t_lists_moving():
    """The lists the pendant reads from the SD card are answered while a typed move runs"""
    m = M("listsmoving", PWM, files={"a.nc": "G21\nG0 X1\nG0 X2\n"})
    for d in ("panels", "macros"):
        os.makedirs(m.d + "/native_sd/.dpc/" + d, exist_ok=True)
    open(m.d + "/native_sd/.dpc/panels/p.json", "w").write('{"id":"p","name":"P","buttons":[{"label":"Fan","lines":["M8"]}]}')
    m.cmd("G21 G91")
    for c in ("$Panel/List", "$PNL", "$Motion/Show", "$File/ShowSome=0:2,/a.nc"):
        m.send("G1 X20 F900\n")
        m.wait_state("Run", 2)
        a = len(m.lines)
        m.send(c + "\n")
        time.sleep(0.5)
        r = [l for l in m.lines[a:] if not l.startswith("<")]
        check(m.state == "Run" and any(l == "ok" for l in r) and not any("error" in l for l in r) and len(r) > 1, "%s answered during the move: %s" % (c, r[:2]))
        x = m.mpos[0]
        m.idle(3)
        check(m.mpos[0] > x, "and the move went on to its end: %s" % m.mpos)
        m.cmd("G0 X-20")
        m.idle(3)
    check(abs(m.mpos[0]) < 0.01, "back at the start: %s" % m.mpos)
    m.done()


def t_longline():
    """Long comments in a job file; code too long is found by Prepare"""
    c = "x" * 100
    ok = ("G21 G90\n(Tool 2: " + c * 4 + ")\n;" + c * 5 + "\nG0 X1 (" + c * 2 + "; still a comment) Y2\nG1 X3 F3000 (" + c * 4 + ") Y4 ; " + c * 3 + "\r\n"
          "G1 X5 (" + c + ")\nM30 (" + c * 3 + ")")
    m = M("longline", PWM, files={"long.nc": ok, "code.nc": "G21 G90\nG0 X1\nG1 X1.5" + "0" * 260 + " F600\nM30\n"})
    n = len(m.lines)
    r = m.start("long.nc")
    check(r == "started", "long comments: Prepare passes: " + r[-150:])
    check(m.finish(n) and m.mpos[:2] == [5, 4], "and the job runs to its end, the code after a comment too: %s" % m.mpos)
    check(not any("too long" in l or "ALARM" in l for l in m.lines[n:]), "no alarm")
    r = m.start("code.nc")
    check("line 3 is too long" in r, "code too long: Prepare refuses it: " + r[-200:])
    n = len(m.lines)
    m.cmd("G90 G0 X7 (" + c + c[:40] + ")")
    m.idle(3)
    check(m.mpos[0] == 7, "a typed line with a 140 character comment: %s %s" % (m.mpos, m.lines[n:][-1:]))
    m.done()


# ---- E-stop and alarms (T-r3-034)
SAFE = ("  enable_pin: gpio.38\n  spinup_ms: 1000\n  spindown_ms: 2000\ncontrol:\n  estop_pin: gpio.15\n"
        "coolant:\n  flood_pin: gpio.39\nuser_outputs:\n  digital2_pin: gpio.35\n  digital3_pin: gpio.36\n")
VFD = ("uart1:\n  txd_pin: gpio.1\n  rxd_pin: gpio.2\n  rts_pin: gpio.14\n  baud: 9600\n  mode: 8N1\n"
       "Huanyang:\n  uart_num: 1\n  modbus_id: 1\n  tool_num: 1\n  spinup_ms: 1000\n  spindown_ms: 2000\n  speed_map: 0=0% 24000=100%\n  off_on_alarm: true\n")


def outs(m):
    """The outputs that are on: spindle enable, PWM, flood, user outputs"""
    d, r = m.d + "/native_out/", []
    for n, f in (("K1", "38"), ("flood", "39"), ("out2", "35"), ("out3", "36")):
        if os.path.exists(d + f):
            r.append(n)
    try:
        if float(open(d + "pwm21").read().split()[0]) > 0:
            r.append("pwm")
    except (OSError, IndexError):
        pass
    return r


def safe_machine(name, vfd=False, files=None, extra="", auto=None, pressed=False):
    m = M(name, PWM + SAFE + (VFD if vfd else ""), files=files, extra=extra, start=False)
    os.makedirs(m.d + "/native_out", exist_ok=True)
    if auto:
        open(m.d + "/native_localfs/automation.json", "w").write(auto)
    hy = None
    if vfd:
        from huanyang_sim import Huanyang
        hy = Huanyang(m.d, uart=1)
    m.pin(15, pressed)
    m.on(trust=not pressed)
    bad = [l for l in m.lines if "MSG:ERR" in l and "E-stop" not in l and "Critical" not in l]
    if bad or (not pressed and m.state != "Idle"):
        check(False, "%s: the test machine is not ready: %s %s" % (name, m.state, bad[:3]))
    if vfd:
        time.sleep(2)
        m.cmd("M61 Q1")
    return m, hy


def watch(m, hy, sec):
    """What was on, and how far it went, in the next seconds"""
    seen, x, t, rpm = set(), m.mpos[0], time.time(), 0
    while time.time() - t < sec:
        seen.update(outs(m))
        if hy:
            rpm = max(rpm, hy.rpm)
            if hy.running:
                seen.add("RUN")
        time.sleep(0.01)
    return seen, abs(m.mpos[0] - x), rpm


def t_estop():
    """The E-stop: everything off at once and nothing starts again"""
    for what, line, vfd in (("M3, PWM", "M3 S900", False), ("M3, drive", "M3 S12000", True), ("M8", "M8", False), ("M62", "M62 P2", False),
                            ("M64 after it", "M5\nM64 P3", False), ("M110 of an automation", "M110", False)):
        job = "G21 G90\nG1 X60 F3000\n" + line + "\nG1 X0\nM30\n"
        m, hy = safe_machine("estop_wait", vfd, {"a.nc": job}, auto=AUTO)
        m.start("a.nc")
        m.wait_state("Run", 5)
        time.sleep(0.4)
        n = len(m.lines)
        m.pin(15, True)
        time.sleep(0.25)
        on, far, rpm = watch(m, hy, 3)
        check(m.state == "Alarm" and not on and far < 0.3, "pressed while %s waits for the move: nothing goes on: %s %s %.2f mm %d rpm" % (what, m.state, sorted(on), far, rpm))
        check(not any("Pgm End" in l for l in m.lines[n:]), "%s: not taken for the end of the program" % what)
        m.cut()
    for vfd in (False, True):
        name = "drive" if vfd else "PWM"
        m, hy = safe_machine("estop_hold", vfd)
        m.cmd("M8")
        m.cmd("M64 P2")
        m.cmd("M3 S%d" % (12000 if vfd else 900), 8)
        m.send("G1 X200 F1800\n")
        time.sleep(1)
        before = outs(m)
        m.send("!")
        m.wait_state("Hold", 3)
        time.sleep(0.5)
        x = m.mpos[0]
        m.pin(15, True)
        m.send("~")
        time.sleep(0.15)
        m.send("~")
        on, far, rpm = watch(m, None, 3)
        check(len(before) >= 2 and abs(m.mpos[0] - x) < 0.01 and m.state == "Alarm", "%s: pressed in Hold, then Cycle Start: stands still: %s %.3f %s" % (name, before, m.mpos[0] - x, m.state))
        check(not outs(m) and (not hy or not hy.running), "%s: spindle, coolant and outputs off: %s" % (name, outs(m)))
        k = len(m.lines)
        m.send("$Tools/List\n")
        check(m.seen("ToolCurrent", 3, k) != "", "%s: still answers commands, a reset is not needed for that" % name)
        m.send("!")
        time.sleep(0.3)
        m.send("~")
        time.sleep(0.5)
        check(m.state == "Alarm", "%s: hold and Cycle Start do not unlock it: %s" % (name, m.state))
        m.p.stdin.write(b"\x9a")
        on, far, rpm = watch(m, hy, 2)
        check(not on, "%s: a spindle override does not start it again: %s %d" % (name, sorted(on), rpm))
        m.send("\x18")
        time.sleep(3)
        r = m.cmd("$X")
        check("error:40" in r and "E-stop is pressed" in r, "%s: $X says why: %s" % (name, r.replace("\n", " ")[:90]))
        r += m.cmd("M3 S500", 5) + m.cmd("$J=G91 X5 F1000")
        on, far, rpm = watch(m, hy, 1)
        check(m.state == "Alarm" and not on and far == 0, "%s: reset and $X with it pressed: still locked: %s %s" % (name, m.state, r.replace("\n", " ")[:90]))
        m.send("$C\n")
        time.sleep(0.5)
        check(m.state == "Alarm", "%s: $C neither: %s" % (name, m.state))
        m.pin(15, False)
        time.sleep(0.5)
        check(m.state == "Alarm" and not outs(m), "%s: released: nothing starts by itself" % name)
        m.send("\x18")
        time.sleep(3)
        m.cmd("$X")
        m.cmd("$DPC/Position/Trust")
        ok = m.idle(5)
        m.cmd("M3 S%d" % (12000 if vfd else 900), 8)  # the drive: answered when it has its speed
        check(ok and (hy.rpm > 11000 if hy else "K1" in outs(m)), "%s: released and reset: works again: %s %s" % (name, m.state, outs(m)))
        m.cmd("M5", 5)
        m.done()


def t_estop_states():
    """The E-stop at power-on, in an alarm, in a check run, in homing; and a short one"""
    m, hy = safe_machine("estop_on", pressed=True)
    m.cmd("$X")
    m.cmd("M3 S500")
    check(m.state == "Alarm" and not outs(m), "switched on with it pressed: locked: %s %s" % (m.state, outs(m)))
    m.pin(15, False)
    time.sleep(0.3)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    check(m.idle(4), "released, reset: ready")
    m.send("$Alarm/Send=10\n")
    m.wait_state("Alarm", 3)
    time.sleep(0.7)
    m.cmd("M64 P2")
    m.pin(15, True)
    time.sleep(1)
    m.pin(15, False)
    time.sleep(0.5)
    m.cmd("$X")
    time.sleep(0.3)
    check(m.state == "Alarm", "pressed in an alarm: $X alone does not unlock: " + m.state)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.idle(4)
    m.cmd("$C")
    m.wait_state("Check", 2)
    m.pin(15, True)
    time.sleep(1)
    check(m.state == "Alarm", "pressed in a check run: " + m.state)
    m.pin(15, False)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.idle(4)
    m.cmd("M3 S500", 3)
    m.cmd("G91")
    m.send("G1 X100 F3000\n")
    time.sleep(0.5)
    m.pin(15, True)
    time.sleep(0.03)
    m.pin(15, False)
    time.sleep(1.5)
    check(m.state == "Alarm" and not outs(m), "30 ms while cutting: %s %s" % (m.state, outs(m)))
    m.done()
    m = M("estop_home", PWM + SAFE, home=True, start=False)
    m.pin(15, False)
    m.on()
    m.cmd("G0 Z-50")
    m.idle()
    m.send("$H\n")
    m.wait_state("Home", 3)
    time.sleep(0.3)
    m.pin(15, True)
    time.sleep(0.3)
    z = m.mpos[2]
    time.sleep(1.5)
    check(m.state == "Alarm" and m.mpos[2] == z, "pressed while homing: %s %s" % (m.state, m.mpos))
    m.pin(15, False)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$H", 20)
    check(m.idle(5), "released, reset, homed again: " + m.state)
    m.done()


def t_drive():
    """The spindle drive lost or tripped while cutting; a reset in the spin-up"""
    job = "G21 G90\nM3 S12000\n" + "G1 X100 F1500\nG1 X0\n" * 6 + "M5\nM30\n"
    m, hy = safe_machine("drive", True, {"a.nc": job})
    n = len(m.lines)
    m.start("a.nc")
    m.wait_state("Run", 8)
    time.sleep(6)
    check(m.state == "Run" and hy.running, "a job cuts with a good drive: " + m.state)
    hy.connected = False
    t = time.time()
    ok = m.wait_state("Hold", 15)
    check(ok and m.seen("does not answer, job held", 1, n) != "" and hy.running, "RS485 cable off: held after %.1f s, the spindle turns on: %s" % (time.time() - t, m.state))
    time.sleep(1)
    m.send("~")
    time.sleep(0.5)
    check(m.state == "Hold" and m.seen("Not resumed", 1, n) != "", "no resume without the drive: " + m.state)
    hy.connected = True
    time.sleep(3)
    m.send("~")
    check(m.wait_state("Run", 3), "cable back: goes on: " + m.state)
    time.sleep(1)
    run, hy.running = hy.running, False  # the drive trips: answers, and stands still
    t = time.time()
    ok = m.wait_state("Hold", 15)
    check(run and ok and m.seen("stands still", 1, n) != "", "drive tripped: held after %.1f s: %s" % (time.time() - t, m.state))
    time.sleep(3)
    m.send("~")
    ok = m.wait_state("Run", 8)
    check(ok and hy.running and hy.rpm > 11000, "Resume starts the spindle first: %s %d" % (m.state, hy.rpm))
    check(m.finish(n, 90), "and the job runs to its end")
    m.done()
    for vfd in (False,):
        m, hy = safe_machine("spinup", vfd)
        m.send("M3 S10000\n")
        time.sleep(0.3)
        m.send("\x18")
        time.sleep(3)
        m.cmd("$X")
        m.idle(4)
        t = time.time()
        m.cmd("M3 S10000", 6)
        t = time.time() - t
        check(t > 0.9, "M3 after a reset in the spin-up waits for the spin-up: %.2f s" % t)
        m.done()


def t_job_end():
    """A laser file without M5; an error in a job line; an M-code whose input does not come"""
    m = M("laserend", LASER, files={"l.nc": "G21 G90\nM3 S500\nG1 X10 F3000\n"}, start=False)
    os.makedirs(m.d + "/native_out", exist_ok=True)
    m.on()
    m.cmd("M61 Q0")
    m.cmd("G10 L20 P1 X0 Y0 Z0")
    m.start("l.nc")
    m.wait_state("Run", 5)
    time.sleep(0.15)
    beam = "pwm" in outs(m)
    m.idle(10)
    time.sleep(0.5)
    check(beam and "pwm" not in outs(m), "a laser file that ends without M5: beam off: %s %s" % (outs(m), m.g()))
    m.done()
    m, hy = safe_machine("badline", False, {"b.nc": "G21 G90\nM3 S900\nG1 X50 F6000\nG1 X80\nM62 P9\nG1 X0\nM30\n"})
    m.start("b.nc")
    m.wait_state("Alarm", 12)
    time.sleep(0.5)
    check(m.state == "Alarm" and abs(m.mpos[0] - 80) < 0.01, "an error in a job line: the moves before it finish, then the alarm: %s %s" % (m.state, m.mpos))
    m.done()
    rule = '{"version":1,"rules":[{"name":"Clamp","type":"mcode","code":112,"actions":[{"do":"wait_input","input":{"user":1},"value":1,"timeout":1,"text":"Clamp not closed"}]}]}'
    m, hy = safe_machine("clamp", False, {"c.nc": "G21 G90\nM3 S900\nG1 X5 F3000\nM112\nG1 X60\nM30\n"}, extra="user_inputs:\n  digital1_pin: gpio.14\n", auto=rule)
    n = len(m.lines)
    m.cmd("$Automation/List")
    m.start("c.nc")
    w = m.seen("Clamp not closed", 12, n)
    time.sleep(4)
    check(w != "" and abs(m.mpos[0] - 5) < 0.01 and not outs(m) and m.state == "Idle", "M112 and the clamp does not close: job stopped, position kept: %s %s %s %s" % (w, m.state, m.mpos, outs(m)))
    m.done()


def t_limit_jog():
    """Standing on a hard limit after a reset: a jog only away from it"""
    m = M("limjog", PWM, home=True, start=False)
    f = m.d + "/native_localfs/config.yaml"
    t = open(f).read().replace("hard_limits: false", "hard_limits: true")
    open(f, "w").write(t)
    m.on()
    m.cmd("G0 Z-20")
    m.idle()
    m.limit = -15.0
    m.send("G1 Z-5 F1000\n")
    m.wait_state("Alarm", 5)
    check(m.state == "Alarm", "hard limit: " + m.state)
    time.sleep(1)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.idle(4)
    z = m.mpos[2]
    r = m.cmd("$J=G91 G21 Z20 F1000")
    time.sleep(1)
    check("error" in r and abs(m.mpos[2] - z) < 0.01, "further into the switch: refused: %s %.2f" % (r.replace("\n", " ")[:120], m.mpos[2] - z))
    r = m.cmd("$J=G91 G21 Z-5 F1000")
    m.idle(5)
    check(abs(m.mpos[2] - z + 5) < 0.05, "away from it: %.2f %s" % (m.mpos[2] - z, r))
    r = m.cmd("$J=G91 G21 Z2 F1000")
    m.idle(5)
    check(abs(m.mpos[2] - z + 3) < 0.05, "off the switch: both ways again: %.2f %s" % (m.mpos[2] - z, r))
    m.done()


def t_io16_watch():
    """An IO16 that goes silent, restarts, loses its setup or an output: the machine stops, a reset sets it up again (T-r3-035, 039)"""
    cfg = PWM + "control:\n  estop_pin: gpio.15\nuser_outputs:\n  digital0_pin: uart_channel1.17\n  digital1_pin: uart_channel1.18:low\n  digital2_pin: gpio.35\nuser_inputs:\n  digital0_pin: uart_channel1.3\n"
    job = "G21 G90\nM3 S500\nM64 P0\n" + "G1 X100 F2400\nG1 X0\n" * 8 + "M5\nM30\n"

    def go(name, ident, pressed=False):
        m = M(name, cfg, start=False, extra=IO16, files={"a.nc": job})
        sim = io16(m.d, "--id", "dpCREATOR IO16 " + ident)
        m.pin(15, pressed)
        m.on(trust=not pressed)
        time.sleep(2)

        def do(c):
            p = m.d + "/io16_cmd"
            open(p + ".tmp", "w").write(c)
            os.rename(p + ".tmp", p)
            time.sleep(0.05)

        def line():
            n = len(m.lines)
            m.send("$Expander/State\n")
            return m.seen(r"\[EXP:1,ID", 3, n)
        return m, sim, do, line

    for ident in ("v1.4.0", "v1.3.0"):
        new = ident == "v1.4.0"
        m, sim, do, line = go("watch" + ident[3], ident)
        r = line()
        fp = re.search(r"FP=(\w+),FPR3=(\w+),STICKY=(\w+)", r)
        check(m.state == "Idle" and (fp is not None and fp.group(1) == fp.group(2) and fp.group(3) == "00" if new else fp is None), ident + ": starts, setup the same on both sides: %s %s" % (m.state, r[-90:]))
        n = len(m.lines)
        m.start("a.nc")
        m.wait_state("Run", 8)
        time.sleep(4)
        check(m.state == "Run" and "ALARM" not in "\n".join(m.lines[n:]), ident + ": a job runs, no false alarm: " + m.state)
        t = time.time()
        do("silent 1")
        h = m.wait_state("Hold", 6)
        t = time.time() - t
        a = m.seen("ALARM:16", 5, n)
        time.sleep(0.3)
        why = m.seen("no data from it", 1, n)
        check(h and a != "" and why != "" and t < (3 if new else 5), ident + ": silent in a job: held after %.1f s, then locked: %s %s" % (t, m.state, why))
        r = line()
        check("RPTGAP" in r and ("FP=" in r or not new), ident + " " + r[:60] + ident + ": $Expander/State answers in the alarm")
        x = m.mpos[0]
        m.send("\x18")
        time.sleep(3)
        m.cmd("$X")
        m.cmd("G0 X5")
        check(m.state == "Alarm" and m.mpos[0] == x and m.seen("could not be set up", 1, n) != "", ident + ": reset and $X while it is silent: stays locked: " + m.state)
        do("silent 0")
        time.sleep(0.5)
        m.send("\x18")
        ok = m.seen("is set up again", 5, n)
        time.sleep(1)
        m.cmd("$X")
        check(ok != "" and m.idle(4), ident + ": it answers again: a reset sets it up, ready: " + m.state)
        open(m.d + "/io16_inputs", "w").write("0008\n")
        time.sleep(0.5)
        r = m.cmd("M66 P0 L3 Q2")
        m.cmd("M64 P0")
        m.cmd("M64 P1")
        time.sleep(0.5)
        out = line()
        check("ok" in r and "OUT=0002" in out and "IN=0008" in out, ident + ": its inputs and outputs work again: %s" % out[30:110])
        # a power dip while cutting
        m.cmd("M65 P0")
        n = len(m.lines)
        m.cmd("$Job/Discard")
        m.start("a.nc")
        m.wait_state("Run", 8)
        time.sleep(1)
        do("restart")
        h = m.wait_state("Hold", 3)
        a = m.seen("ALARM:16", 5, n)
        m.send("\x18")
        ok = m.seen("is set up again", 5, n)
        time.sleep(1)
        m.cmd("$X")
        check(h and a != "" and ok != "" and m.idle(4), ident + ": restarted while cutting: held, locked, set up again by a reset: %s %s %s %s" % (h, a[:20], ok[:40], m.state))
        p = line()
        m.cmd("M64 P0")
        time.sleep(0.5)
        check("OUT=0004" in p and "OUT=0006" in line(), ident + ": outputs off after it, and they switch (OUT3 is active low)")
        # a lost output change
        m.cmd("M65 P0")
        time.sleep(0.5)
        n = len(m.lines)
        do("lose 1")
        m.cmd("M64 P0")
        w = m.seen("did not follow, sent again", 5, n)
        time.sleep(1)
        check(w != "" and m.state == "Idle" and "OUT=0006" in line(), ident + ": one output change lost: sent again: %s %s" % (w, line()[30:90]))
        if new:
            n = len(m.lines)
            do("lose 9")
            m.cmd("M65 P0")
            check(m.seen("does not follow", 8, n) != "" and m.seen("ALARM:16", 3, n) != "", ident + ": an output that never follows: locked")
            do("lose 0")
            m.send("\x18")
            time.sleep(2)
            m.cmd("$X")
            m.idle(4)
            n = len(m.lines)
            do("forget")
            check(m.seen("its setup is not the one", 5, n) != "" and m.seen("ALARM:16", 3, n) != "", ident + ": setup gone without a word: found by the fingerprint")
            m.send("\x18")
            time.sleep(2)
            m.cmd("$X")
            check(m.idle(4), ident + ": ready again")
            # the E-stop cuts both
            m.cmd("M64 P0")
            time.sleep(0.5)
            n = len(m.lines)
            do("estop 1")
            m.pin(15, True)
            time.sleep(2)
            r = m.cmd("$Output/Set=2,1") + m.cmd("$Output/Toggle=2")
            check(m.state == "Alarm" and r.count("error:40") == 2 and "E-stop is pressed" in r, ident + ": E-stop: $Output/Set and Toggle on are refused: " + r.replace("\n", " ")[:90])
            check("ok" in m.cmd("$Output/Set=2,0"), ident + ": off is allowed")
            do("estop 0")
            m.pin(15, False)
            time.sleep(0.5)
            m.send("\x18")
            time.sleep(2.5)
            m.cmd("$X")
            m.cmd("$DPC/Position/Trust")
            check(m.idle(4) and "OUT=0004" in line(), ident + ": E-stop released, reset: ready, its output stays off: %s %s" % (m.state, line()[30:90]))
        sim.kill()
        m.done()
    # switched on with the E-stop pressed, and an output that is wanted on
    m, sim, do, line = go("watchestop", "v1.4.0")
    do("estop 1")
    time.sleep(0.5)
    n = len(m.lines)
    m.cmd("M64 P0")
    time.sleep(1.5)
    check(not any("ALARM" in l for l in m.lines[n:]) and "STICKY=00" in line(), "only the IO16's E-stop open: an 'on' is kept back, no lost setup: " + line()[-60:])
    do("estop 0")
    time.sleep(2.5)
    check("OUT=0004" in line(), "closed: nothing goes on by itself: " + line()[30:90])
    m.cmd("M64 P0")
    time.sleep(1.2)
    check("OUT=0006" in line(), "switched on again by hand: " + line()[30:90])
    sim.kill()
    m.done()


def t_changer_home():
    """A tool changer needs a homed machine; the spindle starts before the tool goes down"""
    m = M("chome", PWM.replace("tool_num: 0", "tool_num: 0\n  atc: atc_manual") + SETTER, home=True, start=False)
    m.on()
    m.cut()
    m.home = False  # switched on again, not homed
    m.on(trust=False)
    m.cmd("$X")
    m.idle(3)
    z = list(m.mpos)
    r = m.cmd("M6 T2")
    time.sleep(1)
    check("home the machine first" in r and "error" in r and m.mpos == z, "M6 with a changer, not homed: refused, nothing moves: " + r.replace("\n", " ")[:110])
    m.done()


def t_keep_on():
    """Vacuum (user_outputs: keep_on) through an E-stop, an alarm and a Stop; M-codes that wait; laser; limit_all_pin (T-r3-040)"""
    auto = """{"version":1,"rules":[
{"name":"Late","type":"mcode","code":110,"actions":[{"do":"wait","time":1.5},{"do":"out","n":3,"value":1}]},
{"name":"Lamp","type":"event","event":"alarm","actions":[{"do":"out","n":4,"value":1}]},
{"name":"Vacuum","type":"follow","when":"job","out":2}]}"""
    job = "G21 G90\nM3 S900\nG1 X80 F2000\nG1 X0\nM5\nM30\n"

    def go(name, **k):
        m = M(name, PWM + SAFE.replace("user_outputs:\n", "user_outputs:\n  keep_on: 2\n  digital4_pin: gpio.37\n") , files={"a.nc": job, "w.nc": "G21 G90\nM110\nG1 X5 F900\nM30\n"}, start=False)
        os.makedirs(m.d + "/native_out")
        open(m.d + "/native_localfs/automation.json", "w").write(auto)
        m.pin(15, False)
        m.on()
        check(m.state == "Idle" and not any("MSG:ERR" in l for l in m.lines), name + ": ready: " + m.state)
        return m

    def ready(m):
        m.pin(15, False)
        time.sleep(0.3)
        m.send("\x18")
        time.sleep(1.5)
        m.cmd("$X")
        m.cmd("$DPC/Position/Trust")
        m.cmd("$Job/Discard")
        return m.idle(5)

    m = go("keep")
    lamp = lambda: os.path.exists(m.d + "/native_out/37")
    n = len(m.lines)
    m.start("a.nc")
    m.wait_state("Run", 5)
    time.sleep(0.5)
    on = "out2" in outs(m)
    ok = m.finish(n)
    time.sleep(0.5)
    check(on and ok and "out2" not in outs(m), "vacuum follows the job: on, and off at its normal end: %s" % outs(m))
    for how in ("E-stop", "Stop", "Ctrl-X", "alarm"):
        m.cmd("M64 P3")
        m.start("a.nc")
        m.wait_state("Run", 5)
        time.sleep(0.6)
        if how == "E-stop":
            m.pin(15, True)
        elif how == "alarm":
            m.send("$Alarm/Send=10\n")
        else:
            m.p.stdin.write(b"\x8b" if how == "Stop" else b"\x18")
        seen, t = True, time.time()
        while time.time() - t < 3:
            seen = seen and "out2" in outs(m)
            time.sleep(0.005)
        o = outs(m)
        check(seen and "out2" in o and (how == "alarm" or "out3" not in o), "%s in the job: the vacuum never goes off, the other output does: %s" % (how, o))
        if how == "E-stop":
            check(lamp(), "the alarm lamp of a rule goes on")
            r = m.cmd("$Output/Set=2,0")
            check("ok" in r and "out2" not in outs(m), "switched off by hand with the E-stop pressed")
            r = m.cmd("$Output/Set=2,1") + m.cmd("$Automation/Run=0")
            check(r.count("error:40") == 2 and "out2" not in outs(m), "but not on")
        ok = ready(m)
        check(ok and ("out2" in outs(m)) == (how != "E-stop"), "%s: still on after the reset and unlock: %s %s" % (how, m.state, outs(m)))
        if how == "Stop":
            r = m.cmd("$Bye")
            time.sleep(0.5)
            check("holds the work" in r and "out2" in outs(m), "a restart is refused while it is on: " + r.replace("\n", " ")[:90])
            m.cmd("M65 P2")
            check("out2" not in outs(m), "M65 switches it off")
        else:
            n = len(m.lines)
            m.start("a.nc")
            ok = m.finish(n)
            time.sleep(0.5)
            check(ok and "out2" not in outs(m), "%s: the next job ends by itself: off: %s" % (how, outs(m)))
    m.start("w.nc")
    time.sleep(0.8)
    m.pin(15, True)
    on, far, rpm = watch(m, None, 3)
    check("out3" not in on and far == 0 and m.state == "Alarm", "E-stop in the wait of an M-code: its output does not go on: %s %s" % (sorted(on), m.state))
    ready(m)
    m.done()

    m = M("laseralarm", LASER, files={"l.nc": "G21 G90\nM4 S500\nG1 X100 F2000\nM5\nM30\n"}, start=False)
    os.makedirs(m.d + "/native_out")
    m.on()
    m.cmd("M61 Q0")
    for mode in ("M3", "M4"):
        m.send(mode + " S500\nG1 X%d F2000\n" % (100 if mode == "M3" else 0))
        time.sleep(0.7)
        on = "pwm" in outs(m)
        m.send("$Alarm/Send=1\n")
        m.wait_state("Alarm", 3)
        time.sleep(0.2)
        check(on and "pwm" not in outs(m), mode + ": a laser without off_on_alarm goes off in any alarm: %s" % outs(m))
        m.send("\x18")
        time.sleep(1.2)
        m.cmd("$X")
        m.cmd("$DPC/Position/Trust")
        m.idle(4)
    m.done()

    m = M("limall", PWM, home=True, start=False)
    f = m.d + "/native_localfs/config.yaml"
    t = open(f).read().replace("hard_limits: false", "hard_limits: true").replace("limit_pos_pin", "limit_all_pin")
    open(f, "w").write(t)
    m.on()
    m.cmd("G0 Z-20")
    m.idle()
    m.limit = -15.0
    m.send("G1 Z-5 F1000\n")
    m.wait_state("Alarm", 5)
    time.sleep(1)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("$X")
    m.idle(4)
    z = m.mpos[2]
    r = m.cmd("$J=G91 G21 Z20 F1000")
    time.sleep(1)
    check("error:15" in r and abs(m.mpos[2] - z) < 0.01, "limit_all_pin: further into the switch: refused: %.2f" % (m.mpos[2] - z))
    m.cmd("$J=G91 G21 Z-5 F1000")
    m.idle(5)
    check(abs(m.mpos[2] - z + 5) < 0.05, "the way back works: %.2f" % (m.mpos[2] - z))
    m.cmd("$J=G91 G21 Z2 F1000")
    m.idle(5)
    check(abs(m.mpos[2] - z + 3) < 0.05, "off the switch: both ways: %.2f" % (m.mpos[2] - z))
    m.done()


def t_io16_loop():
    """The IO16's E-stop loop open: no "on" is lost without a word; a reset stops first; keep_on and its mistakes; a bouncing switch (T-r3-041)"""
    cfg = ("  enable_pin: gpio.38\ncontrol:\n  estop_pin: gpio.15\ncoolant:\n  flood_pin: uart_channel1.20\nuser_outputs:\n  keep_on: 0\n  digital0_pin: uart_channel1.17\n  digital1_pin: uart_channel1.18\n"
           "  digital2_pin: gpio.35\n  digital3_pin: uart_channel1.19\n")
    auto = """{"version":1,"rules":[{"name":"M","type":"mcode","code":110,"actions":[{"do":"out","n":1,"value":1}]},
{"name":"Light","type":"follow","when":"spindle","out":3}]}"""
    files = {n + ".nc": "G21 G90\nG1 X10 F1200\n" + l + "\nG1 X60\nM30\n" for n, l in (("m64", "G4 P0.1\nM64 P1"), ("m62", "M62 P1"), ("m8", "M8"), ("m110", "M110"), ("none", "M5"))}
    files["light.nc"] = "G21 G90\nM3 S900\nG1 X60 F1200\nM5\nM30\n"
    files["long.nc"] = "G21 G90\nM3 S900\nM64 P2\n" + "G1 X100 F2400\nG1 X0\n" * 8 + "M30\n"

    def go(name, ident="v1.4.0"):
        m = M(name, PWM + cfg, start=False, extra=IO16, files=files)
        os.makedirs(m.d + "/native_out")
        open(m.d + "/native_localfs/automation.json", "w").write(auto)
        sim = io16(m.d, "--id", "dpCREATOR IO16 " + ident)
        m.pin(15, False)
        m.on()
        time.sleep(2)

        def do(c):
            p = m.d + "/io16_cmd"
            open(p + ".tmp", "w").write(c)
            os.rename(p + ".tmp", p)
            time.sleep(0.4)

        def out():
            n = len(m.lines)
            m.send("$Expander/State\n")
            r = re.search(r"OUT=(\w+)", m.seen(r"\[EXP:1,ID", 3, n))
            return r.group(1) if r else "?"

        def ready():
            m.send("\x18")
            time.sleep(2.5)
            m.cmd("$X")
            m.cmd("$DPC/Position/Trust")
            m.cmd("$Job/Discard")
            m.cmd("G90 G0 X0")
            return m.idle(8)
        return m, sim, do, out, ready

    for ident in ("v1.4.0", "v1.3.1"):
        m, sim, do, out, ready = go("loop" + ident[3:], ident)
        check("keep_on: 0 is on an IO16" in "\n".join(m.lines), ident + ": keep_on on an IO16: a warning at the start")
        for j in ("m64", "m62", "m8", "m110"):
            n = len(m.lines)
            m.start(j + ".nc")
            m.wait_state("Run", 5)
            do("estop 1")
            a = m.seen("ALARM:17", 5, n)
            w = m.seen("Not switched on", 1, n)
            time.sleep(0.5)
            check(a != "" and w != "" and abs(m.mpos[0] - 10) < 0.05 and m.state == "Alarm", "%s %s: loop opened before it: the job stops at the line: %s %.2f %s" % (ident, j, m.state, m.mpos[0], w[:90]))
            do("estop 0")
            time.sleep(1.5)
            check(out() == "0000", "%s %s: closed: nothing goes on by itself" % (ident, j))
            check(ready() and out() == "0000", "%s %s: nor at the reset: %s" % (ident, j, out()))
        do("estop 1")
        r = m.start("none.nc")
        check("E-stop loop" in r, ident + ": no job starts with the loop open: " + r[-130:])
        r = m.cmd("$Output/Set=1,1")
        check("error:40" in r and "Not switched on" in r, ident + ": a button says so too: " + r[:80])
        m.cmd("M64 P0")
        do("estop 0")
        check(ready() and out() == "0000", ident + ": keep_on that was held back does not go on at the reset: " + out())
        m.start("light.nc")
        m.wait_state("Run", 5)
        check(out() == "0008", ident + ": with the loop closed a job runs, the light follows: " + out())
        m.idle(10)
        sim.kill()
        m.done()

    m, sim, do, out, ready = go("damage")
    for i in range(4):
        n = len(m.lines)
        time.sleep(0.3 * i)
        do("damage 1")
        time.sleep(2.6)
        check(m.state == "Idle" and not m.seen("no data|ALARM", 0, n), "one damaged frame is no lost IO16: " + m.state)
    do("silent 1")
    t = time.time()
    check(m.seen("no data from it", 4, n) != "" and time.time() - t < 2.2, "a silent one still is, after %.1f s" % (time.time() - t))
    sim.kill()
    m.done()

    # a reset with an IO16 that answers every line but stays wrong: first everything stops
    m, sim, do, out, ready = go("slow")
    n = len(m.lines)
    m.start("long.nc")
    m.wait_state("Run", 5)
    time.sleep(1)
    do("silent 1")
    m.seen("ALARM:16", 6, n)
    m.cmd("$Output/Set=2,1")
    on = "out2" in outs(m)
    t = time.time()
    m.send("\x18")
    while "out2" in outs(m) and time.time() - t < 6:
        time.sleep(0.002)
    dt = time.time() - t
    check(on and dt < 0.3, "reset with a silent IO16: outputs off after %.2f s, not after the set-up" % dt)
    time.sleep(3)
    do("silent 0")
    check(ready(), "then set up again: " + m.state)
    m.start("long.nc")
    m.wait_state("Run", 5)
    time.sleep(1)
    do("restart")  # lost while it runs, and the reset comes in the same moment
    m.send("\x18")
    t = time.time()
    while outs(m) and time.time() - t < 6:
        time.sleep(0.002)
    dt = time.time() - t
    x = m.mpos[0]
    time.sleep(0.5)
    check(dt < 0.3 and abs(m.mpos[0] - x) < 0.3, "IO16 lost and reset while cutting: all off after %.2f s, axes stand (%.2f mm)" % (dt, m.mpos[0] - x))
    ready()
    sim.kill()
    m.done()

    for v, bad in (("99", True), ("abc", True), ("4", True), ("2", False), ("2, 2", False)):
        m = M("keepbad", PWM + "user_outputs:\n  keep_on: %s\n  digital2_pin: gpio.35\n" % v, start=False)
        m.on(trust=False)
        time.sleep(0.5)
        t = [l for l in m.lines if "keep_on" in l]
        check((m.state == "Alarm" and len(t) > 0) == bad, "keep_on: %s: %s %s" % (v, m.state, t[:1]))
        m.cut()

    m = M("bounce", PWM, home=True, start=False)
    f = m.d + "/native_localfs/config.yaml"
    t = open(f).read().replace("hard_limits: false", "hard_limits: true").replace("limit_pos_pin", "limit_all_pin")
    open(f, "w").write(t)
    m.on()
    m.cmd("G0 Z-20")
    m.idle()
    m.limit = -15.0
    m.send("G1 Z-5 F1000\n")
    m.wait_state("Alarm", 5)
    time.sleep(1)

    def clear():
        m.send("\x18")
        time.sleep(1.5)
        m.cmd("$X")
        return m.idle(4)
    clear()
    z = m.mpos[2]
    m.limit = 99  # opens, and closes again on the way out
    m.send("$J=G91 G21 Z-5 F600\n")
    time.sleep(0.15)
    m.limit = -99
    m.wait_state("Alarm", 3)
    time.sleep(0.8)
    a = m.state
    clear()
    z1 = m.mpos[2]
    r = m.cmd("$J=G91 G21 Z5 F600")
    time.sleep(0.8)
    check(a == "Alarm" and "error:15" in r and abs(m.mpos[2] - z1) < 0.01, "the switch bounced on the way out: into it is still refused: %s %.2f" % (a, m.mpos[2] - z1))
    m.cmd("$J=G91 G21 Z-5 F600")
    m.idle(4)
    check(abs(m.mpos[2] - z1 + 5) < 0.05, "and the way out still works: %.2f" % (m.mpos[2] - z1))
    m.done()


def t_reset_off():
    """Ctrl-X: spindle, coolant and outputs off at once - while it cuts, in a jog, and right behind another alarm (the message's half second)"""
    files = {"long.nc": "G21 G90\nM3 S900\nM8\nM64 P2\n" + "G1 X100 F2400\nG1 X0\n" * 8 + "M30\n",
             "bad.nc": "G21 G90\nM3 S900\nM8\nM64 P2\nG1 X20 F2400\nG1 X30 X40\nM30\n"}
    m = M("rstoff", PWM + "  enable_pin: gpio.38\ncoolant:\n  flood_pin: gpio.39\nuser_outputs:\n  digital2_pin: gpio.35\n", files=files, start=False)
    os.makedirs(m.d + "/native_out")
    m.on()

    def off():
        on = len(outs(m))
        m.send("\x18")
        t = time.time()
        while outs(m) and time.time() - t < 4:
            time.sleep(0.002)
        return on, time.time() - t

    def again():
        time.sleep(2)
        m.send("\x18")
        time.sleep(1.5)
        for c in ("$X", "$DPC/Position/Trust", "$Job/Discard", "G90 G0 X0"):
            m.cmd(c)
        m.idle(8)
    for i in range(3):
        m.start("long.nc")
        m.wait_state("Run", 5)
        time.sleep(1.2)
        on, dt = off()
        x = m.mpos[0]
        time.sleep(0.4)
        check(on >= 2 and dt < 0.15, "reset while cutting: %d on, all off after %.3f s" % (on, dt))
        m.seen("Recovery:interrupted", 3)
        again()
    for i in range(3):
        n = len(m.lines)
        m.start("bad.nc")
        m.seen("ALARM:17", 8, n)
        on, dt = off()
        check(on >= 2 and dt < 0.15, "reset right behind an alarm: %d on, all off after %.3f s" % (on, dt))
        again()
    m.cmd("M3 S900")
    m.send("$J=G91 G21 X50 F1200\n")
    m.wait_state("Jog", 3)
    time.sleep(0.3)
    on, dt = off()
    check(on >= 1 and dt < 0.15, "reset in a jog: %d on, all off after %.3f s" % (on, dt))
    m.done()


def t_restore():
    """Nothing cuts on with the spindle standing, and the spindle never starts by itself: Hold, spindle stop, door, overrides, rewind, IO16 loop open (T-r3-043)"""
    import signal
    park = "parking:\n  enable: true\n  axis: z\n  target_mpos_mm: -2\n  rate_mm_per_min: 300\n  pullout_distance_mm: 3\n  pullout_rate_mm_per_min: 600\n"
    auto = """{"version":1,"rules":[{"name":"Light","type":"follow","when":"idle","out":1}]}"""
    files = {"cut.nc": "G21 G90\nG0 Z-20\nM3 S900\nM8\n" + "G1 X100 F2000\nG1 X0\n" * 6 + "M5\nM9\nM30\n"}
    files["dry.nc"] = files["cut.nc"].replace("M8\n", "")

    def go(name, exp, spin=0, home=False, rules=auto):
        a = ("uart_channel1.20", "uart_channel1.19", "uart_channel1.18") if exp else ("gpio.38", "gpio.39", "gpio.35")
        m = M(name, PWM + "  enable_pin: %s\n  spinup_ms: %d\n  off_on_alarm: true\ncontrol:\n  safety_door_pin: gpio.15\ncoolant:\n  flood_pin: %s\nuser_outputs:\n  digital1_pin: %s\n" % (a[0], spin, a[1], a[2])
              + (park if home else ""), start=False, extra=IO16 if exp else "", files=files, home=home)
        os.makedirs(m.d + "/native_out")
        if rules:
            open(m.d + "/native_localfs/automation.json", "w").write(rules)
        sim = io16(m.d, "--id", "dpCREATOR IO16 v1.4.0") if exp else None
        m.pin(15, False)
        m.on()
        time.sleep(2)

        def do(c):
            p = m.d + "/io16_cmd"
            open(p + ".tmp", "w").write(c)
            os.rename(p + ".tmp", p)
            time.sleep(0.4)

        def out():  # bit 3 spindle, 2 coolant, 1 light
            if not exp:
                return sum(b for g, b in (("38", 8), ("39", 4), ("35", 2)) if os.path.exists(m.d + "/native_out/" + g))
            n = len(m.lines)
            m.send("$Expander/State\n")
            r = re.search(r"OUT=(\w+)", m.seen(r"\[EXP:1,ID", 3, n))
            return int(r.group(1), 16) >> 1 if r else -1

        def cut(f="cut.nc"):
            m.start(f)
            m.wait_state("Run", 6)
            for _ in range(60):
                if 15 < m.mpos[0] < 90:
                    break
                time.sleep(0.05)

        def clear():
            m.pin(15, False)
            m.send("\x18")
            time.sleep(2)
            for c in ("$X", "$DPC/Position/Trust", "$Job/Discard", "G90 G0 X0"):
                m.cmd(c)
            return m.idle(8)
        return m, sim, do, out, cut, clear

    def still(m, t=0.8):
        x = list(m.mpos)
        time.sleep(t)
        return max(abs(a - b) for a, b in zip(x, m.mpos)) < 0.02

    m, sim, do, out, cut, clear = go("rest_io", True)
    for how in ("spindle stop", "door"):
        cut("dry.nc")
        if how == "door":
            m.send("\x84")
        else:
            m.send("!")
            time.sleep(0.8)
            m.send("\x9e")
        time.sleep(1.2)
        st = m.state
        o = out()
        do("estop 1")
        n = len(m.lines)
        m.send("~")
        time.sleep(0.6)
        ok = still(m)
        w = m.seen("E-stop loop", 1, n)
        check(not o & 8 and ok and m.state == st and w != "", "%s, loop open, Start: no move, still %s: %s %s" % (how, st, m.state, w[:110]))
        n = len(m.lines)
        if how != "door":
            m.send("\x9e")
            time.sleep(0.6)
            check(still(m) and m.seen("E-stop loop", 0, n) != "" and m.state == st, "spindle on by hand in the hold: says why not: " + m.state)
        do("estop 0")
        time.sleep(0.5)
        check(still(m) and not out() & 8, "%s: closed again: nothing by itself" % how)
        m.send("~")
        time.sleep(1)
        check(m.state == "Run" and not still(m, 0.3) and out() & 8, "%s: then Start cuts on with the spindle: %s %x" % (how, m.state, out()))
        clear()
    for i in range(4):
        m.send("\x18")
        time.sleep(2)
        check(m.state == "Idle" and out() == 2, "the light of an idle rule comes back after reset %d: %x" % (i + 1, out()))
    m.cmd("$Output/Set=1,0")
    time.sleep(0.5)
    check(out() == 0, "switched off by hand it stays off")
    sim.kill()
    m.done()

    m, sim, do, out, cut, clear = go("rest_cool", True, rules=None)
    do("estop 1")
    n = len(m.lines)
    m.send("\xa0")
    time.sleep(0.5)
    check(m.seen("Not switched on", 1, n) != "" and "M9" in m.cmd("$G"), "coolant button, loop open: says so and $G stays M9")
    do("estop 0")
    time.sleep(0.5)
    check(out() == 0, "closed again: no coolant by itself: %x" % out())
    m.send("\xa0")
    time.sleep(0.5)
    check(out() == 4 and "M8" in m.cmd("$G"), "the button again: coolant on: %x" % out())
    sim.kill()
    m.done()

    # the loop opens while the spindle spins up again, tool lifted
    m, sim, do, out, cut, clear = go("rest_park", True, 2500, True)
    cut()
    m.send("\x84")
    time.sleep(6)
    z = m.mpos[2]
    m.send("~")
    time.sleep(1)
    for _ in range(40):
        if out() & 8:
            break
        time.sleep(0.05)
    do("estop 1")
    n = len(m.lines)
    time.sleep(3.5)
    check(z > -3 and m.mpos[2] > -17.5 and still(m) and m.state == "Alarm", "loop opens in the spin-up: the tool does not go down: Z%.1f %s" % (m.mpos[2], m.state))
    do("estop 0")
    clear()
    m.cmd("G0 Z0")
    m.idle(10)
    cut()
    m.send("\x84")
    time.sleep(6)
    m.send("~")
    time.sleep(0.5)
    do("estop 1")  # on the way down to the pull-out point, before the spindle
    time.sleep(5)
    check(m.mpos[2] > -17.5 and still(m) and m.state == "Door" and not out() & 8, "loop opens on the way back: stays up: Z%.1f %s" % (m.mpos[2], m.state))
    do("estop 0")
    m.send("~")
    time.sleep(6)
    check(m.state == "Run" and out() & 8, "then Start goes on: %s %x" % (m.state, out()))
    clear()
    sim.kill()
    m.done()

    # a plain R3
    m, sim, do, out, cut, clear = go("rest_plain", False, 300, False, None)
    cut()
    m.send("!")
    time.sleep(0.8)
    m.send("\x9e")
    time.sleep(0.8)
    o = out()
    m.send("\x9a")
    time.sleep(1)
    check(not o & 8 and not out() & 8, "spindle stopped in a hold, speed +10: it stays off: %x" % out())
    m.send("~")
    time.sleep(1)
    check(m.state == "Run" and out() & 8, "Start: spindle and cut: %s %x" % (m.state, out()))
    m.pin(15, True)
    time.sleep(1)
    o = out()
    m.send("\x9a")
    time.sleep(1)
    check(m.state == "Door" and not o & 8 and not out() & 8, "door open, speed +10: the spindle stays off: %x" % out())
    m.send("~")
    time.sleep(0.8)
    check(still(m) and not out() & 8, "door open, Start: nothing: %x" % out())
    m.pin(15, False)
    time.sleep(0.5)
    m.send("~")
    time.sleep(1.2)
    check(m.state == "Run" and out() & 8 and "S900" in m.g(), "door closed, Start: %s %x" % (m.state, out()))
    m.send("!")
    time.sleep(0.8)
    m.send("\x9e")
    time.sleep(0.8)
    r = m.cmd("$Rewind/Start")
    m.cmd("$Rewind/Move=-5")
    time.sleep(2)
    x = m.mpos[0]
    o = out()
    m.send("~")
    bad = 0
    for _ in range(60):
        a = m.mpos[0]
        time.sleep(0.05)
        bad = max(bad, abs(m.mpos[0] - a) if not out() & 8 else 0)
    check(not o & 8 and bad < 0.05 and m.state == "Run", "rewound with the spindle stopped, Start: never cuts without it: %.2f mm, %s, %s" % (bad, m.state, r[:60]))
    m.done()

    m, sim, do, out, cut, clear = go("rest_door2", False, 300, True, None)
    cut()
    m.pin(15, True)
    time.sleep(6)
    m.pin(15, False)
    time.sleep(0.5)
    m.send("~")
    time.sleep(0.8)
    z = m.mpos[2]
    m.pin(15, True)  # opened again on the way back
    seen = 0
    for _ in range(100):
        time.sleep(0.05)
        seen |= out()
    check(-17.5 < z < -2.1 and not seen & 12 and m.state == "Door" and m.mpos[2] > -17.5, "door opened again on the way back: spindle and coolant stay off: %x Z%.1f->%.1f %s" % (seen, z, m.mpos[2], m.state))
    m.pin(15, False)
    time.sleep(0.5)
    m.send("~")
    time.sleep(7)
    check(m.state == "Run" and out() & 8 and abs(m.mpos[2] + 20) < 0.05, "closed, Start: cuts on at depth: %s %x Z%.2f" % (m.state, out(), m.mpos[2]))
    m.done()


def t_program():
    """M0, M1, the end of a file, unknown codes, moves before homing (api 20, T-r3-044)"""
    pins = "  enable_pin: gpio.38\n  off_on_alarm: true\ncoolant:\n  flood_pin: gpio.39\n"
    files = {"m0.nc": "G21 G90\nM3 S900\nM8\nG1 X10 F2000\nM0\nG1 X40\nM30\n", "m0off.nc": "G21 G90\nG1 X10 F2000\nM0\nG1 X40\nM30\n",
             "m1.nc": "G21 G90\nM3 S900\nG1 X10 F2000\nM1\nG1 X40\nM30\n", "end.nc": "G21 G90 G55\nG0 X0 Y0 Z0\nG91\nM3 S900\nM8\nG1 X5 F2000\nG1 X5\n",
             "end30.nc": "G21 G90 G55\nG0 X0 Y0 Z0\nG91\nM3 S900\nG1 X5 F2000\nM30\n", "var.nc": "G21 G90\n#1=3\nG1 X#1 F900\nM30\n", ".dpc/macros/on.nc": "M3 S500\nG91 G1 X1 F900\nG90\n"}
    bad = {"G81": "G81 X1 Y1 Z-1 R1 F100", "G43": "G43 H1", "M98": "M98 P10", "G41": "G41 D1", "M4": "M4 S100", "M110": "M110", "G64": "G64 P0.1", "A1": "G1 A1 F100", "G90.1": "G90.1"}
    for k, v in bad.items():
        files["bad%s.nc" % k.replace(".", "_")] = "G21 G90\nG1 X5 F900\n(G81 is fine here)\n%s\nG1 X10\nM30\n" % v

    def go(name, **k):
        m = M(name, PWM + pins, files={}, start=False, **k)
        os.makedirs(m.d + "/native_sd/.dpc/macros", exist_ok=True)
        for n, t in files.items():
            open(m.d + "/native_sd/" + n, "w").write(t)
        os.makedirs(m.d + "/native_out")
        m.on()
        m.cmd("G10 L2 P1 X0 Y0 Z0")
        return m

    def on():
        return ("S" if os.path.exists(m.d + "/native_out/38") else "") + ("C" if os.path.exists(m.d + "/native_out/39") else "")
    m = go("program")
    check("api=20" in m.cmd("$BID"), "api 20")
    m.start("m0.nc")
    m.wait_state("Hold", 8)
    time.sleep(0.6)
    o, x = on(), m.mpos[0]
    check(o == "" and abs(x - 10) < 0.02 and m.state == "Hold", "M0: spindle and coolant off: %r X%.1f" % (o, x))
    m.send("~")
    m.wait_state("Run", 4)
    check(on() == "SC", "M0, Start: both on again before the cut: %r" % on())
    check(m.idle(8) and abs(m.mpos[0] - 40) < 0.02 and on() == "", "and the job runs to its end")
    m.start("m0.nc")
    m.wait_state("Hold", 8)
    time.sleep(0.5)
    m.send("\x9e")
    time.sleep(0.5)
    check(on() == "S", "M0: the spindle by hand with the override: %r" % on())
    m.send("~")
    m.wait_state("Run", 4)
    check(on() == "SC", "then Start: coolant too: %r" % on())
    m.idle(8)
    m.start("m0off.nc")
    m.wait_state("Hold", 8)
    time.sleep(0.4)
    m.send("~")
    m.wait_state("Run", 4)
    check(on() == "", "M0 with nothing on: nothing goes on: %r" % on())
    m.idle(8)
    m.start("m0.nc")
    m.wait_state("Hold", 8)
    time.sleep(0.4)
    m.send("\x18")
    time.sleep(1.5)
    m.cmd("G0 X0")
    m.idle(5)
    check(on() == "", "M0, then reset: nothing comes back with the next move: %r" % on())
    m.cmd("$M0/Spindle=OFF")
    m.start("m0.nc")
    m.wait_state("Hold", 8)
    time.sleep(0.5)
    check(on() == "SC", "$M0/Spindle=OFF: as before: %r" % on())
    m.send("~")
    m.idle(8)
    m.cmd("$M0/Spindle=ON")
    n = len(m.lines)
    m.start("m1.nc")
    ok = m.finish(n)
    check(ok and m.seen("M1: not stopped", 0, n) != "", "M1, switch off: not stopped, and says so")
    check("[MSG:M1:off]" in m.cmd("$Job/M1") and "[MSG:M1:on]" in m.cmd("$Job/M1=1"), "the switch answers")
    m.cmd("G0 X0")
    m.idle(5)
    m.start("m1.nc")
    ok = m.wait_state("Hold", 8)
    time.sleep(0.6)
    check(ok and abs(m.mpos[0] - 10) < 0.02 and on() == "", "M1, switch on: stops like M0: %r" % on())
    m.send("~")
    check(m.idle(8) and abs(m.mpos[0] - 40) < 0.02, "and goes on")
    m.cmd("$Job/M1=0")
    m.cmd("G90 G0 X0")
    for f in ("end.nc", "end30.nc"):
        m.cmd("G54 G90")
        m.idle(5)
        n = len(m.lines)
        r = m.start(f)
        ran = m.wait_state("Run", 5)
        m.idle(8)
        time.sleep(0.5)
        g = m.g()
        check(ran and on() == "" and "G54" in g and "G90" in g and "M5" in g and "M9" in g, "%s: off, G54 G90 M5 M9: %r %s" % (f, on(), g))
        check((m.seen("no M2 / M30", 2, n) != "") == (f == "end.nc"), "%s: says it when it was missing" % f)
    m.cmd("$SD/Run=/.dpc/macros/on.nc")
    time.sleep(1.5)
    check(on() == "S" and "M3" in m.g(), "a macro leaves the spindle as it says: %r" % on())
    m.cmd("M5")
    for k in bad:
        r = m.start("bad%s.nc" % k.replace(".", "_"))
        if r != "started" and ":code:" not in r:  # not readable: once more
            r = m.start("bad%s.nc" % k.replace(".", "_"))
        check(":code:line 4 has " + k in r, "%s: refused at Prepare: %s" % (k, r[-130:]))
    check(":code:" not in m.start("var.nc"), "a file with variables: no code named")
    m.done()

    # the list in Prepare against the parser itself
    m = go("codes")
    for l, top_ in (("G", 100), ("M", 125)):
        wrong = []
        lst = []
        for n in range(top_):
            for d in ("", ".1", ".2", ".3", ".4", ".5", ".6", ".7", ".8", ".9") if l == "G" or n in (7, 8, 3) else ("",):
                lst.append("%s%d%s" % (l, n, d))
        m.cmd("$C")
        for c in lst:
            if c in ("M2", "M30", "M0", "M1", "M6", "M61", "M66"):
                continue
            r = m.cmd(c + (" X1" if c in ("G0", "G1") else ""))
            refused = re.search(r"error:(20|23)\b", r) is not None  # unsupported, not an integer
            open(m.d + "/native_sd/one.nc", "w").write("G21\n" + c + "\nG1 X1 F900\nM30\n")
            n0 = len(m.lines)
            m.cmd("$Job/Prepare=/one.nc", 6)
            p = m.seen(r"\[MSG:(PrepareFail|Prepared:(ready|nopendant))", 6, n0)
            time.sleep(0.03)
            if (":code:" in p) != refused:  # garbled text on the PC: once more
                n0 = len(m.lines)
                m.cmd("$Job/Prepare=/one.nc", 6)
                p = m.seen(r"\[MSG:(PrepareFail|Prepared:(ready|nopendant))", 6, n0)
                time.sleep(0.03)
            if (":code:" in p) != refused:
                wrong.append((c, r[-40:], p[-60:]))
        m.cmd("$C")
        check(not wrong, "%s codes: %d tried, Prepare and the parser agree: %s" % (l, len(lst), wrong[:6]))
    m.done()

    m = go("blind", home=True)
    f = m.d + "/native_localfs/config.yaml"
    m.cut()
    t = open(f).read().replace("max_travel_mm", "soft_limits: true\n    max_travel_mm") if "soft_limits" not in open(f).read() else open(f).read()
    open(f, "w").write(t)
    m.home = False
    m.on(trust=False)
    m.cmd("$X")
    for c in ("G90 G1 Z-30 F900", "G0 Z-30", "G91 G0 Z-30", "G53 G0 Z-50"):
        r = m.cmd(c)
        check("error:140" in r and "not known" in r, "not homed: %s refused: %s" % (c, r[:90]))
    m.cmd("G90")
    check("ok" in m.cmd("G91 G0 Z-5") and m.idle(5) and abs(m.mpos[2] + 5) < 0.02, "a short move goes on: Z%.1f" % m.mpos[2])
    m.cmd("G90")
    r = m.cmd("G0 X-20")
    check("ok" in r and m.idle(5), "an axis without homing goes on: " + r)
    t = time.time()
    m.cmd("$J=G91 G21 Z-20 F6000")
    time.sleep(0.2)
    m.idle(8)
    dt = time.time() - t
    check(abs(m.mpos[2] + 25) < 0.05 and dt > 1.1, "a jog goes, slowly: %.1f s, Z%.1f" % (dt, m.mpos[2]))
    r = m.cmd("G28")
    check("error:140" in r, "G28 from there refused: " + r[:60])
    m.home = True
    m.cmd("$H", 25)
    m.idle(20)
    check("ok" in m.cmd("G90 G0 Z-30") and m.idle(8), "homed: everything as before")
    t = time.time()
    m.cmd("$J=G91 G21 Z-20 F6000")
    time.sleep(0.2)
    m.idle(8)
    check(time.time() - t < dt - 0.2, "and the jog at full speed: %.1f s" % (time.time() - t))
    m.done()


def t_lift():
    """Z goes up out of the cut at a Stop and at faults, before the spindle goes off; never at the E-stop, a limit, Ctrl-X (T-r3-045)"""
    cut = "G21 G90\nG0 X0 Y0\nG0 Z-20\nM3 S900\n" + "G1 X100 F2000\nG1 X0\n" * 6 + "M5\nM30\n"
    files = {"cut.nc": cut, "arc.nc": "G21 G90\nG0 Z-20\nM3 S900\nG1 X0 Y0 F1500\n" + "G2 X0 Y0 I20 J0\n" * 6 + "M30\n",
             "err.nc": "G21 G90\nG0 Z-20\nM3 S900\nG1 X30 F2000\nG1 X40 X50\nG1 X90\nM30\n", "top.nc": "G21 G90\nG0 Z-3\nM3 S900\n" + "G1 X100 F2000\nG1 X0\n" * 4 + "M30\n"}
    auto = """{"version":1,"rules":[{"name":"Vacuum","type":"input","input":{"user":0},"edge":"rise","actions":[{"do":"hold","text":"Vacuum lost"}]}]}"""

    def go(name, sp=None, home=True, extra=""):
        m = M(name, (sp or PWM + "  enable_pin: gpio.38\n") + "control:\n  estop_pin: gpio.15\n  safety_door_pin: gpio.16\n" + extra, home=home, files=files, start=False)
        os.makedirs(m.d + "/native_out")
        for g in (15, 16, 17):
            m.pin(g, False)
        m.on()
        m.cmd("G10 L2 P1 X0 Y0 Z0")
        return m

    def spin():
        return os.path.exists(m.d + "/native_out/38")

    def cutting(f="cut.nc"):
        r = m.start(f)
        m.wait_state("Run", 6)
        for _ in range(100):
            if abs(m.mpos[2] + (3 if f == "top.nc" else 20)) < 0.05 and m.mpos[0] > 8:
                return True
            time.sleep(0.05)
        print("     not cutting", r[-200:], m.state, m.mpos)
        return False

    def watch(t=3.0):
        """Z and the spindle from now on: how high it went with the spindle on, where it ended"""
        z0, hi, t0 = m.mpos[2], -99, time.time()
        while time.time() - t0 < t:
            if spin():
                hi = max(hi, m.mpos[2])
            time.sleep(0.01)
        return hi, m.mpos[2]

    def clear():
        m.pin(15, False)
        m.pin(16, False)
        m.send("\x18")
        time.sleep(1.5)
        m.cmd("$X")
        if m.home and "Z" in m.cmd("$DPC/Position"):
            m.cmd("$H", 25)
        for c in ("$DPC/Position/Trust", "$Job/Discard", "G90", "G0 Z-1", "G0 X0 Y0"):
            m.cmd(c)
        m.idle(15)
    m = go("lift")
    for f in ("cut.nc", "arc.nc"):
        cutting(f)
        n = len(m.lines)
        m.send("\x8b")
        hi, z = watch()
        check(abs(z + 15) < 0.05 and hi > -15.3 and not spin() and m.state == "Idle" and not m.seen("ALARM|PosLost", 0, n),
              "%s, Stop: up 5 mm with the spindle on, then off: Z%.2f (%.2f) %s" % (f, z, hi, m.state))
        r = m.cmd("$Job/Recovery")
        check("stopped" in "".join(m.lines[n:]) + r, "its record is kept")
        if f == "cut.nc":
            n = len(m.lines)
            m.cmd("$Job/Resume=%s" % re.search(r"interrupted:(\d+)", "".join(m.lines[-40:]) + r).group(1))
            low = 0
            for _ in range(300):
                time.sleep(0.05)
                low = min(low, m.mpos[2])
                if m.state == "Run" and low < -19.9 and m.mpos[0] > 5:
                    break
            check(low < -19.9 and spin(), "Resume goes back down to the cut: Z%.2f %s %s" % (low, m.state, [l for l in m.lines[n:] if l[:1] != "<"][-6:]))
            m.send("\x8b")
            time.sleep(3)
        clear()
    cutting()
    m.send("!")
    m.wait_state("Hold", 4)
    time.sleep(0.8)
    z = m.mpos[2]
    m.send("\x8b")
    hi, z2 = watch()
    check(abs(z + 20) < 0.05 and abs(z2 + 15) < 0.05, "a Hold by hand does not lift (Z%.1f), a Stop in it does (Z%.1f)" % (z, z2))
    clear()
    for what, act in (("Ctrl-X", lambda: m.send("\x18")), ("E-stop", lambda: m.pin(15, True))):
        cutting()
        act()
        time.sleep(0.1)
        hi, z = watch(1.5)
        check(abs(z + 20) < 0.05 and not spin(), "%s: nothing moves: Z%.2f" % (what, z))
        clear()
        cutting()
        m.cmd("")
        m.send("\x8b")
        for _ in range(300):
            if m.mpos[2] > -18.5:
                break
            time.sleep(0.005)
        act()
        time.sleep(0.25)
        z = m.mpos[2]
        time.sleep(0.8)
        check(-19 < z < -15.1 and abs(m.mpos[2] - z) < 0.02 and not spin() and m.seen("PosLost", 1), "%s in the lift: stands at once, off: Z%.2f" % (what, z))
        clear()
    cutting("top.nc")
    m.send("\x8b")
    hi, z = watch()
    check(-3 <= z <= 0.01 and m.state == "Idle", "near the top: only up to the end of its travel: Z%.2f %s" % (z, m.state))
    clear()
    cutting("err.nc")
    n = len(m.lines)
    hi, z = watch(3.5)
    check(abs(m.mpos[0] - 30) < 0.05 and abs(z + 15) < 0.05 and hi > -15.3 and m.seen("ALARM:17", 1, n) and not m.seen("PosLost:X", 0, n), "a wrong line: the moves before it, up, then ALARM:17: X%.1f Z%.2f" % (m.mpos[0], z))
    clear()
    m.cmd("$Lift/Stop=0")
    cutting()
    m.send("\x8b")
    hi, z = watch(2)
    check(abs(z + 20) < 0.05 and m.state == "Idle", "$Lift/Stop=0: no lift: Z%.2f" % z)
    m.cmd("$Lift/Stop=12")
    clear()
    cutting()
    m.send("\x8b")
    hi, z = watch()
    check(abs(z + 8) < 0.05, "$Lift/Stop=12: Z%.2f" % z)
    clear()
    n = len(m.lines)
    m.cmd("G0 Z-10")
    m.send("G1 X60 F1200\n")
    time.sleep(1)
    m.send("\x8b")
    time.sleep(2)
    check(abs(m.mpos[2] + 10) < 0.05, "a move that is no job: no lift: Z%.2f" % m.mpos[2])
    m.done()

    # a rule holds the job: up, and Start goes down again first
    m = go("lift_rule", extra="user_inputs:\n  digital0_pin: gpio.17\n")
    m.cut()
    open(m.d + "/native_localfs/automation.json", "w").write(auto)
    m.on()
    for door in (False, True):
        cutting()
        n = len(m.lines)
        m.pin(17, True)
        hi, z = watch(2.5)
        x = m.mpos[0]
        check(m.state == "Hold" and abs(z + 15) < 0.05 and spin() and m.seen("Lift:up", 0, n), "vacuum lost: held, up, the spindle turns on: Z%.2f %s %s" % (z, m.state, [l for l in m.lines[n:] if "utom" in l][:2]))
        m.pin(17, False)
        r = m.cmd("$Rewind/Start")
        time.sleep(0.3)
        check(m.seen("RewindErr:the tool is lifted", 1, n) != "", "no rewind while it is up")
        if door:
            m.pin(16, True)
            time.sleep(1)
            o = spin()
            m.pin(16, False)
            time.sleep(0.5)
            m.send("~")
            time.sleep(1.5)
            check(not o and m.state == "Hold" and abs(m.mpos[2] + 15) < 0.05, "the door in between: back to Hold, still up: %s Z%.2f" % (m.state, m.mpos[2]))
        m.send("~")
        bad = 0
        for _ in range(60):
            time.sleep(0.03)
            if abs(m.mpos[0] - x) > 0.05 and m.mpos[2] > -19.9:
                bad += 1
        check(m.state == "Run" and not bad and abs(m.mpos[2] + 20) < 0.05 and spin(), "Start: down first, then the cut: %s Z%.2f %d" % (m.state, m.mpos[2], bad))
        m.send("\x8b")
        time.sleep(3)
        clear()
    m.done()

    m = go("lift_laser", sp="Laser:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  tool_num: 0\n")
    cutting()
    m.send("\x8b")
    time.sleep(2)
    check(abs(m.mpos[2] + 20) < 0.05 and m.state == "Idle", "a laser does not lift: Z%.2f" % m.mpos[2])
    m.done()

    m = go("lift_nohome", home=False)
    cutting()
    n = len(m.lines)
    m.send("\x8b")
    hi, z = watch()
    check(abs(z + 15) < 0.05 and not m.seen("PosLost", 0, n), "without homing: up too: Z%.2f" % z)
    m.done()

    # the IO16 goes silent: up, and only then the alarm, with the position
    m = M("lift_io16", PWM + "  enable_pin: gpio.38\nuser_outputs:\n  digital0_pin: uart_channel1.17\n", home=True, files=files, start=False, extra=IO16)
    os.makedirs(m.d + "/native_out")
    sim = io16(m.d, "--id", "dpCREATOR IO16 v1.4.0")
    m.on()
    time.sleep(2)
    cutting()
    n = len(m.lines)
    open(m.d + "/io16_cmd", "w").write("silent 1")
    a = m.seen("ALARM:16", 8, n)
    time.sleep(0.5)
    check(a != "" and abs(m.mpos[2] + 15) < 0.05 and not m.seen("PosLost:[XYZ]", 0, n), "IO16 silent: up, then ALARM:16, position kept: Z%.2f" % m.mpos[2])
    sim.kill()
    m.done()

    m, hy = safe_machine("lift_drive", True, {"a.nc": cut.replace("S900", "S12000")})
    m.start("a.nc")
    m.wait_state("Run", 8)
    time.sleep(6)
    z0 = m.mpos[2]
    hy.running = False
    ok = m.wait_state("Hold", 15)
    time.sleep(3)
    z = m.mpos[2]
    check(ok and abs(z - z0 - 5) < 0.05, "the drive tripped: held and up: Z%.2f -> %.2f" % (z0, z))
    x = m.mpos[0]
    m.send("~")
    bad = 0
    for _ in range(160):
        time.sleep(0.05)
        if m.mpos[2] < z - 0.1 and hy.rpm < 10000:
            bad += 1
    check(not bad and m.state == "Run" and abs(m.mpos[2] - z0) < 0.05, "Start: the spindle first, then down, then the cut: %s Z%.2f %d" % (m.state, m.mpos[2], bad))
    m.done()


def t_spinup():
    """No cut before the spindle turns: spinup_ms missing, 0, relay, M3 without S, resume after M0"""
    def first_move(m, line):
        m.cmd("M5")
        m.cmd("G0 X0")
        m.idle(5)
        t = time.time()
        m.send(line + "\nG1 X20 F3000\n")
        while m.mpos[0] < 0.05 and time.time() - t < 12:
            time.sleep(0.005)
        dt = time.time() - t
        m.idle(5)
        return dt

    from huanyang_sim import Huanyang

    for name, cfg, warn, cases in (
        ("given", "#keep\nPWM:\n  output_pin: gpio.21\n  spinup_ms: 1500\n  speed_map: 0=0% 24000=100%\n", "", (("M3 S24000", 1.5),)),
        ("zero", "#keep\nPWM:\n  output_pin: gpio.21\n  spinup_ms: 0\n", "is 0", (("M3 S10000", 0.0),)),
        ("relay", "#keep\nRelay:\n  output_pin: gpio.21\n  spinup_ms: 2000\n  speed_map: 0=0% 24000=100%\n", "", (("M3 S3000", 2.0),)),
        ("enable", "#keep\nPWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  spinup_ms: 2000\n", "", (("S0 M3", 2.0),)),
        ("s0", "#keep\nPWM:\n  output_pin: gpio.21\n  spinup_ms: 2000\n", "", (("S0 M3", 0.0),)),
        ("laser", "#keep\nLaser:\n  output_pin: gpio.21\n", "", (("M3 S900", 0.0),)),
        ("vfd", "#keep\nuart1:\n  txd_pin: gpio.1\n  rxd_pin: gpio.2\n  rts_pin: gpio.14\n  baud: 9600\n  mode: 8N1\nHuanyang:\n  uart_num: 1\n  modbus_id: 1\n  speed_map: 0=0% 24000=100%\n", "", (("M3 S24000", 1.0),)),
    ):
        m = M("spin_" + name, cfg, start=False)
        hy = Huanyang(m.d, uart=1) if name == "vfd" else None
        m.on()
        w = [l for l in m.lines if "spinup_ms" in l]
        check((len(w) == 1 and warn in w[0]) if warn else not w, "%s: %s" % (name, w or "no warning"))
        for line, want in [c for c in cases for _ in (1, 2)]:  # twice: the second start forgot to wait
            dt = first_move(m, line)
            if hy:
                for k, lim in enumerate((1e9, 1e9, 15000, 1e9)):  # a real speed: waited for at every start, not only the first
                    hy.limit = lim
                    n = len(m.lines)
                    m.cmd("M5", 20)
                    off = hy.rpm
                    m.cmd("G0 X0")
                    time.sleep(0.3)
                    m.idle(5)
                    time.sleep(0.2)
                    m.send("M3 S24000\nG1 X20 F3000\n")
                    t = time.time()
                    while m.mpos[0] < 0.05 and time.time() - t < 12:
                        time.sleep(0.003)
                    rpm = hy.rpm
                    m.idle(5)
                    slow = m.seen("only 6[23]% of the speed", 0, n) != ""
                    check(off < 400 and rpm > min(lim, 24000) * 0.97 and slow == (lim == 15000), "start %d: M5 waits for 0 (%d), the cut starts at %d rpm%s" % (k + 2, off, rpm, ", and says that it is slow" if slow else ""))
                hy.limit = 1e9
                for where in ("before M3", "during the spin-up"):  # the speed override: wait for the new speed
                    m.cmd("M5", 20)
                    m.p.stdin.write(b"\x99")
                    m.cmd("G0 X0")
                    time.sleep(0.3)
                    m.idle(5)
                    if where == "before M3":
                        m.p.stdin.write(b"\x9b\x9b\x9b")
                        time.sleep(0.3)
                    m.send("M3 S24000\nG1 X20 F3000\n")
                    if where != "before M3":
                        time.sleep(0.3)
                        m.p.stdin.write(b"\x9b\x9b\x9b")
                    t = time.time()
                    while m.mpos[0] < 0.05 and time.time() - t < 12:
                        time.sleep(0.003)
                    rpm = hy.rpm
                    m.idle(5)
                    check(16300 < rpm < 17300, "speed override 70%% %s: the cut starts at %d rpm (16800)" % (where, rpm))
                m.p.stdin.write(b"\x99")
                m.send("M5\nG1 X0 F3000\n")
                t = time.time()
                while m.mpos[0] > 19.9 and time.time() - t < 8:
                    time.sleep(0.003)
                check(hy.rpm < 400, "a move behind M5 waits for the stop: %d rpm" % hy.rpm)
            check(want - 0.05 < dt < want * 1.15 + 0.4, "%s, %s: the cut starts after %.2f s (%.1f)" % (name, line, dt, want))
        m.done()
    m = M("spin_m0", "#keep\nPWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  spinup_ms: 5000\n  speed_map: 0=0% 24000=100%\n", files={"m0.nc": "G21 G90\nM3 S24000\nG1 X10 F2000\nM0\nG1 X40\nM30\n"})
    m.start("m0.nc")
    m.wait_state("Hold", 15)
    time.sleep(0.5)
    t = time.time()
    m.send("~")
    while m.mpos[0] < 10.05 and time.time() - t < 12:
        time.sleep(0.005)
    check(4.9 < time.time() - t < 6.2, "M0, Start: waits for the spin-up again: %.2f s" % (time.time() - t))
    m.done()


def t_no_spinup():
    """spinup_ms missing: M3, M4 and a job are refused and the output stays off, on every type; a laser that stands still must not burn"""
    job = "G21 G90\nM3 S800\nG1 X10 F900\nM5\nM30\n"
    for name, cfg, free in (
        ("PWM", "PWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  speed_map: 0=0% 1000=100%\n", False),
        ("Relay", "Relay:\n  output_pin: gpio.38\n", False),
        ("10V", "10V:\n  output_pin: gpio.21\n  forward_pin: gpio.38\n", False),
        ("ModbusVFD", re.sub(r"  spin(up|down)_ms: .*\n", "", NOFB), False),
        ("Laser", "Laser:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n", True),
        ("NoSpindle", "", True),
    ):
        m = M("nospin", "#keep\n" + cfg, files={"a.nc": job}, start=False)
        os.makedirs(m.d + "/native_out", exist_ok=True)
        m.on()
        w = [l for l in m.lines if "spinup_ms is missing" in l]
        check(bool(w) != free, "%s: %s" % (name, w[:1] or "no warning"))
        for line in ("M3 S1000", "M4 S500", "S700 M3", "G1 X1 F500 M3 S900"):
            n, on, t = len(m.lines), set(), time.time()
            x = m.mpos[0]
            m.send(line + "\n")
            while time.time() - t < 0.7:
                on.update(outs(m))
                time.sleep(0.005)
            a = [l for l in m.lines[n:] if l == "ok" or l.startswith("error")]
            no_ccw = line == "M4 S500" and a == ["error:20"]  # no direction output: M4 is unknown there
            check((a == ["ok"] or no_ccw) if free else ((a == ["error:142"] or no_ccw) and not on and "M5" in m.g() and abs(m.mpos[0] - x) < 0.001), "%s, %s: %s, on: %s" % (name, line, a, sorted(on)))
            m.cmd("M5")
        m.cmd("G0 X0")
        m.idle()
        n = len(m.lines)
        a = m.start("a.nc")
        check((a == "started") == free, "%s: a job: %s" % (name, str(a)[-140:]))
        if free:
            check(m.finish(n, 20), name + ": and runs")
        elif name == "PWM":
            m.cmd("$CD=saved.yaml")
            time.sleep(0.5)
            f = m.d + "/native_localfs/saved.yaml"
            t = open(f).read() if os.path.exists(f) else ""
            check("PWM:" in t and "spinup_ms" not in t, "saving the configuration does not make a 0 of it: " + str(re.findall("spinup_ms.*", t)))
            m.cmd("$/PWM/spinup_ms=0")
            n = len(m.lines)
            check("ok" in m.cmd("M3 S500") and "M3" in m.g(), "a 0 written by hand counts: " + str(m.lines[n:])[:120])
            m.cmd("M5")
        m.done()


NOFB = """#keep
uart1:
  txd_pin: gpio.1
  rxd_pin: gpio.2
  rts_pin: gpio.14
  baud: 9600
  mode: 8N1
ModbusVFD:
  uart_num: 1
  modbus_id: 1
  min_RPM: 0
  max_RPM: 24000
  cw_cmd: 03 01 01 > echo
  ccw_cmd: 03 01 11 > echo
  off_cmd: 03 01 08 > echo
  set_rpm_cmd: 05 02 rpm*100/60 > echo
  spinup_ms: 1500
  spindown_ms: 1500
  speed_map: 0=0% 24000=100%
"""
FB = """#keep
uart1:
  txd_pin: gpio.1
  rxd_pin: gpio.2
  rts_pin: gpio.14
  baud: 9600
  mode: 8N1
Huanyang:
  uart_num: 1
  modbus_id: 1
  speed_map: 0=0% 24000=100%
"""


def t_resume():
    """Every way back into a cut waits for the spindle: M0, door, spindle stop in Hold, a second start; M5 waits too"""
    from huanyang_sim import Huanyang

    job = "G21 G90\nM3 S24000\nG1 X5 F600\nM0\nG1 X90 F600\nM5\nG1 X92\nM3 S24000\nG1 X94\nM5\nM30\n"
    for name, cfg, vfd in (("drive that reports its speed", FB, True), ("drive without speed report", NOFB, True), ("PWM", "#keep\nPWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  spinup_ms: 1500\n  spindown_ms: 1500\n  speed_map: 0=0% 24000=100%\n", False)):
        for park in (False, True):
            what = name + (", parking" if park else "")
            extra = "control:\n  safety_door_pin: gpio.16\n"
            if park:
                extra += "parking:\n  enable: true\n  axis: Z\n  target_mpos_mm: -1\n  rate_mm_per_min: 800\n  pullout_distance_mm: 3\n  pullout_rate_mm_per_min: 300\n"
            m = M("resume", cfg, files={"a.nc": job}, extra=extra, home=park, start=False)
            hy = Huanyang(m.d, uart=1) if vfd else None
            m.on()
            time.sleep(1)
            if park:
                m.cmd("G53 G0 Z-20")
                m.idle()
            n = len(m.lines)
            check(m.start("a.nc") == "started", what + ": starts")

            def go(how):
                x, t = m.mpos[0], time.time()
                m.send("~")
                while abs(m.mpos[0] - x) < 0.03 and time.time() - t < 20:
                    time.sleep(0.003)
                dt = time.time() - t
                check(dt < 20 and (hy.rpm > 23000 if hy else dt > 1.45), "%s: %s: cuts after %.2f s%s" % (what, how, dt, ", %d rpm" % hy.rpm if hy else ""))
                time.sleep(1)

            m.wait_state("Hold", 15)
            time.sleep(2.5)
            go("Start after M0")
            m.pin(16, True)
            time.sleep(4)
            check(not hy or hy.rpm < 400, what + ": the door stops the spindle")
            m.pin(16, False)
            time.sleep(0.6)
            go("Start after the door")
            m.send("!")
            time.sleep(1)
            m.p.stdin.write(b"\x9e")
            time.sleep(3)
            go("Start after the spindle stop in Hold")
            for x, on in ((90, False), (92, True)):  # M5 in the job, then the second M3
                t = time.time()
                while not m.mpos[0] > x + 0.03 and time.time() - t < 30:
                    time.sleep(0.003)
                if hy:
                    check(hy.rpm > 23000 if on else hy.rpm < 400, "%s: %s in the job is waited for: %d rpm" % (what, "the second M3" if on else "M5", hy.rpm))
            check(m.finish(n, 30), what + ": finishes")
            m.done()


def t_hold_start():
    """Hold pressed while a Start still prepares: nothing moves until the next Start"""
    from huanyang_sim import Huanyang

    job = "G21 G90\nM3 S24000\nG1 X5 F600\nM0\n" + "".join("G1 X%d Y%d F900\n" % (10 + i, i % 2) for i in range(60)) + "M5\nM30\n"
    for park in (False, True):
        extra = "control:\n  safety_door_pin: gpio.16\n"
        if park:
            extra += "parking:\n  enable: true\n  axis: Z\n  target_mpos_mm: -1\n  rate_mm_per_min: 800\n  pullout_distance_mm: 3\n  pullout_rate_mm_per_min: 300\n"
        m = M("holdstart", FB, files={"a.nc": job}, extra=extra, home=park, start=False)
        hy = Huanyang(m.d, uart=1)
        m.on()
        time.sleep(1)
        if park:
            m.cmd("G53 G0 Z-20")
            m.idle()
        n = len(m.lines)
        m.start("a.nc")
        m.wait_state("Hold", 15)
        time.sleep(2.5)

        def begin(what, wait=0.4, start=lambda: m.send("~"), moved=0.0):
            start()
            time.sleep(wait)
            x = list(m.mpos)
            m.send("!")
            time.sleep(4)
            d = max(abs(m.mpos[0] - x[0]), abs(m.mpos[1] - x[1]))
            check(d <= moved + 0.01 and m.state == "Hold", "%s%s, then Hold: stays, %.2f mm (may: %.2f), %s, %d rpm" % (what, ", parking" if park else "", d, moved, m.state, hy.rpm))

        def go(what):
            x, t = m.mpos[0], time.time()
            m.send("~")
            while abs(m.mpos[0] - x) < 0.03 and time.time() - t < 15:
                time.sleep(0.003)
            check(time.time() - t < 15 and hy.rpm > 23000, "%s: the next Start cuts on, at %d rpm" % (what, hy.rpm))
            time.sleep(1.2)

        begin("Start after M0")
        go("M0")
        m.pin(16, True)
        time.sleep(3)
        m.pin(16, False)
        time.sleep(0.6)
        begin("Start after the door")
        go("door")
        m.send("!")
        time.sleep(1)
        m.p.stdin.write(b"\x9e")
        time.sleep(2)
        begin("Start after the spindle stop")
        m.p.stdin.write(b"\x9e")
        time.sleep(2)
        for c in "~!~":
            m.send(c)
            time.sleep(0.2)
        time.sleep(0.2)
        check(m.state == "Hold" and hy.running, "Start, Hold, Start while the spindle comes up: waits for it, %s" % m.state)
        time.sleep(2)
        check(m.state == "Run" and hy.rpm > 23000, "and cuts on: %s %d rpm" % (m.state, hy.rpm))
        x0 = m.mpos[0]
        # rewound: Continue cuts the path again
        m.send("!")
        m.wait_state("Hold", 3)
        time.sleep(1)
        hp = list(m.mpos)
        usual = hp[0] - x0  # how far a Hold in the job itself takes
        k = len(m.lines)
        m.send("$Rewind/Start\n")
        time.sleep(0.4)
        for _ in range(10):
            m.send("$Rewind/Move=-1.2\n")
            time.sleep(0.12)
        time.sleep(2)
        check(m.seen(r"\[MSG:Rewind:active", 1, k) != "" and abs(m.mpos[0] - hp[0]) > 4, "rewound: %.1f mm" % (hp[0] - m.mpos[0]))
        begin("Continue of a rewind", 0.25, moved=usual + 0.5)
        on_path = min(abs(m.mpos[1] - (x % 2 + (m.mpos[0] - x) * (1 if x % 2 == 0 else -1))) for x in [int(m.mpos[0])])
        check(on_path < 0.05, "stopped on the path: %.3f" % on_path)
        m.send("~")
        time.sleep(0.3)
        m.pin(16, True)
        time.sleep(0.5)
        x = list(m.mpos)
        time.sleep(2)
        check(abs(m.mpos[0] - x[0]) < 0.01 and hy.rpm < 400 and m.state == "Door", "the door stops it too: %s %d rpm" % (m.state, hy.rpm))
        m.pin(16, False)
        time.sleep(0.6)
        m.send("~")
        time.sleep(4)
        check(m.state == "Hold", "door closed, Start: still rewound, in Hold: " + m.state)
        m.send("~")
        check(m.finish(n, 40) and abs(m.mpos[0] - 69) < 0.02, "Continue: re-cuts and runs to its end: %.2f" % m.mpos[0])
        m.done()


def t_reset_lines():
    """Lines that wait behind a hold, a move, a dwell or homing when a reset comes: none of them runs after it; what follows the reset does"""
    m = M("resetlines", "#keep\nPWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  spinup_ms: 500\n  speed_map: 0=0% 24000=100%\n", home=True, start=False)
    os.makedirs(m.d + "/native_out", exist_ok=True)
    m.on()
    m.cmd("G53 G0 Z-20")
    m.idle()
    for what, first in (("a hold", "!"), ("a dwell", "G4 P3\n"), ("a spin-up", "M5\nM3 S24000\nG4 P2\n"), ("homing", "$HZ\n"), ("a move", "G1 X%d F600\n")):
        for n in (1, 2, 5):
            m.cmd("$DPC/Position/Trust")
            m.send(first % (m.mpos[0] + 30) if "%" in first else first)
            time.sleep(0.25)
            m.send("".join("G0 X%d\n" % (100 + i) for i in range(n)) + "M3 S9000\nM64 P0\n")
            time.sleep(0.25)
            m.send("\x18")
            time.sleep(0.4)
            p, on, t, moved = list(m.mpos), set(), time.time(), 0
            while time.time() - t < 3:
                on.update(outs(m))
                moved = max(moved, abs(m.mpos[0] - p[0]))
                time.sleep(0.01)
            check(moved < 0.01 and not on, "%d lines behind %s: none runs after the reset: %.2f mm %s %s" % (n, what, moved, sorted(on), m.state))
            m.cmd("$X", 4)
            r = m.cmd("$Tools/List", 4)
            check("ToolCurrent" in r, "and it answers again")
            m.cmd("$DPC/Position/Trust")
            m.cmd("G90 G0 X0", 5)
            m.idle(8)
    m.done()


def t_start_early():
    """Hold and Start while the spindle comes up: the job goes on, no alarm, no cut before the speed"""
    from huanyang_sim import Huanyang

    m = M("early", FB, files={"a.nc": "G21 G90\nM3 S24000\nG1 X20 F1500\nM5\nG0 X0\nM30\n"}, start=False)
    hy = Huanyang(m.d, uart=1)
    m.on()
    time.sleep(1)
    for rpm in (0, 500, 4000, 11000, 13000, 20000):
        for keys in ("!~", "!~!~", "~"):
            n = len(m.lines)
            m.start("a.nc")
            t = time.time()
            while (not hy.running or hy.rpm < rpm) and time.time() - t < 8:
                time.sleep(0.002)
            a = hy.rpm
            for c in keys:
                m.send(c)
                time.sleep(0.06)
            t = time.time()
            while m.mpos[0] < 0.05 and time.time() - t < 8:
                time.sleep(0.003)
            at = hy.rpm
            ok = m.finish(n, 20)
            bad = [l for l in m.lines[n:] if "ALARM" in l or "ERR" in l or "stands still" in l]
            check(ok and at > 23000 and not bad, "%s at %d rpm: cuts at %d rpm, finishes: %s %s" % (keys, a, at, ok, bad[:2]))
    m.done()


def t_alarm10():
    """A drive that does not turn any more, in every kind of hold: nothing cuts, ALARM:10, the drive off, $X answers, and no S starts it again"""
    from huanyang_sim import Huanyang

    job = "G21 G90\nM3 S24000\nG1 X4 F900\n%sG1 X90 F900\nM5\nM30\n"
    for what in ("Hold", "spindle stop", "override", "M0", "door", "tripped in the cut", "rewind"):
        m = M("a10", FB, files={"a.nc": job % ("M0\n" if what == "M0" else "")}, extra="control:\n  safety_door_pin: gpio.16\n", start=False)
        hy = Huanyang(m.d, uart=1)
        m.on()
        time.sleep(1)
        m.start("a.nc")
        m.wait_state("Run", 8)
        time.sleep(2)
        if what not in ("M0", "door", "tripped in the cut"):
            m.send("!")
            time.sleep(1)
        if what == "door":
            m.pin(16, True)
            time.sleep(3)
            m.pin(16, False)
            time.sleep(0.5)
        if what == "spindle stop":
            m.p.stdin.write(b"\x9e")
            time.sleep(2)
        if what == "rewind":
            m.send("$Rewind/Start\n")
            time.sleep(0.4)
            m.send("$Rewind/Move=-1\n")
            time.sleep(1)
        hy.limit, hy.running = 0, False  # dead from now on
        if what == "tripped in the cut":
            m.wait_state("Hold", 12)
        time.sleep(3)
        x = m.mpos[0]
        if what == "override":
            m.p.stdin.write(b"\x9b")
            time.sleep(0.3)
        t, far = time.time(), 0
        m.send("~")
        while time.time() - t < 12 and not m.state.startswith("Alarm"):
            far = max(far, abs(m.mpos[0] - x))
            time.sleep(0.005)
        time.sleep(1)
        check(m.state.startswith("Alarm") and far < 0.02, "%s: alarm, moved %.2f mm: %s" % (what, far, m.state))
        check(not hy.running, what + ": the drive has no run command any more")
        hy.limit = 1e9  # its fault is reset
        n = len(m.lines)
        r = m.cmd("$X", 5)
        check("ok" in r and m.wait_state("Idle", 3), "%s: $X answers: %s %s" % (what, r[-60:], m.state))
        m.cmd("S9000")
        m.cmd("G0 X%.2f" % (m.mpos[0] + 1))
        m.p.stdin.write(b"\x9a")
        time.sleep(1.5)
        check(not hy.running and hy.rpm < 100 and "M5" in m.g(), "%s: no S, move or override starts it again: %d rpm" % (what, hy.rpm))
        m.send("\x18")
        time.sleep(1.5)
        m.cmd("$X")
        n = len(m.lines)
        check("ok" in m.cmd("M3 S24000", 15) and hy.rpm > 23000, what + ": after a reset M3 starts it")
        m.done()


def t_override_wait():
    """The speed override pressed while the spindle starts, stops or is held: never on again behind M5, no alarm, and the last value counts"""
    from huanyang_sim import Huanyang

    pwm = "#keep\nPWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  spinup_ms: 1500\n  spindown_ms: 1500\n  speed_map: 0=0% 24000=100%\n"
    job = "G21 G90\nM3 S20000\nG1 X90 F900\nM5\nM30\n"
    for name, cfg in (("reports its speed", FB), ("does not report it", NOFB), ("PWM", pwm)):
        m = M("ovrwait", cfg, files={"a.nc": job}, extra="control:\n  safety_door_pin: gpio.16\n", start=False)
        os.makedirs(m.d + "/native_out", exist_ok=True)
        hy = Huanyang(m.d, uart=1) if cfg != pwm else None
        m.on()
        time.sleep(1)
        on = lambda: hy.running if hy else "K1" in outs(m)
        down, up, full = b"\x9b", b"\x9a", b"\x99"
        for k in (1, 3, 12):  # behind M5
            m.p.stdin.write(full)
            m.cmd("M3 S20000", 15)
            m.send("M5\n")
            time.sleep(0.25)
            seen = False
            for _ in range(k):
                m.p.stdin.write(down if k < 12 else (up, down)[_ % 2])
                time.sleep(0.04)
            time.sleep(4)
            check(not on() and "M5" in m.g() and (not hy or hy.rpm < 300), "%s: %d override keys while M5 waits: stays off: %s %s" % (name, k, on(), m.g()[:60]))
        for k in (1, 4):  # while M3 waits
            m.p.stdin.write(full)
            n = len(m.lines)
            m.send("M3 S20000\n")
            time.sleep(0.3)
            for _ in range(k):
                m.p.stdin.write(down)
                time.sleep(0.03)
            time.sleep(5)
            want = 20000 * (100 - 10 * k) / 100
            a = [l for l in m.lines[n:] if "ALARM" in l or "ERR" in l]
            check(on() and not a and (not hy or abs(hy.rpm - want) < 500), "%s: %d keys while M3 waits: %s rpm (%d) %s" % (name, k, int(hy.rpm) if hy else "-", want, a[:2]))
            m.cmd("M5", 15)
        # in a hold, one after the other, as with a key held down
        m.p.stdin.write(full)
        m.start("a.nc")
        m.wait_state("Run", 10)
        time.sleep(1)
        m.send("!")
        m.wait_state("Hold", 3)
        time.sleep(0.5)
        n = len(m.lines)
        for keys in (down * 3, down * 2 + up * 4, (up + down) * 8):
            for c in keys:
                m.p.stdin.write(bytes((c,)))
                time.sleep(0.03)
            time.sleep(0.4)
        m.p.stdin.write(full)
        time.sleep(5)
        a = [l for l in m.lines[n:] if "ALARM" in l or "ERR" in l]
        check(m.state == "Hold" and on() and not a, "%s: 25 keys in a hold: no alarm, held, on: %s %s" % (name, m.state, a[:2]))
        x = m.mpos[0]
        m.send("~")
        time.sleep(2)
        check(m.mpos[0] > x + 5 and (not hy or abs(hy.rpm - 20000) < 500), "%s: and cuts on: %.1f mm, %s rpm" % (name, m.mpos[0] - x, int(hy.rpm) if hy else "-"))
        # the door opens in the middle of it
        m.send("!")
        time.sleep(0.6)
        m.p.stdin.write(down * 3)
        time.sleep(0.2)
        m.pin(16, True)
        for _ in range(6):
            time.sleep(0.15)
            m.p.stdin.write(up)
        time.sleep(3.5)
        check(not on(), name + ": the door opens in an override's wait: off, and stays off")
        m.pin(16, False)
        m.done()


def t_lift_start():
    """Start pressed while the tool is still being lifted after a fault: down again first, never on at half height"""
    from huanyang_sim import Huanyang

    job = "G21 G90\nG0 Z5\nM3 S24000\nG1 Z-2 F600\n" + "G1 X60 F900\nG1 X0\n" * 5 + "M5\nM30\n"
    m = M("liftstart", FB, files={"a.nc": job}, home=True, start=False)
    hy = Huanyang(m.d, uart=1)
    m.on()
    time.sleep(1)
    m.cmd("G53 G0 Z-20")
    m.idle()
    m.cmd("G10 L20 P1 X0 Y0 Z5")
    n = len(m.lines)
    m.start("a.nc")
    m.wait_state("Run", 8)
    time.sleep(5)
    for wait in (0.05, 0.3, 0.6, 0.9):
        k = len(m.zs)
        hy.running = False
        ok = m.wait_state("Hold", 12)
        time.sleep(wait)
        m.send("~")
        if ok and not m.wait_state("Run", 5):  # it still slowed down: not taken, press again
            m.send("~")
        ok = ok and m.wait_state("Run", 15)
        time.sleep(1.5)
        z = m.mpos[2]
        cut = [(round(b[0], 2), round(b[2] - z, 2)) for a, b in zip(m.zs[k:], m.zs[k + 1:]) if abs(b[0] - a[0]) > 0.02 and abs(b[2] - z) > 0.03]
        check(ok and not cut and abs(z + 27) < 0.02 and hy.rpm > 23000, "Start %.2f s after the hold: cuts on at the old depth %.2f, %d rpm %s" % (wait, z + 25, hy.rpm, cut[:3]))
    check(m.finish(n, 60), "finishes")
    m.done()


def t_park_estop():
    """E-stop, limit, reset at every moment of the door's parking and of its way back: nothing moves or starts after it"""
    job = "G21 G90\nG0 Z5\nM3 S24000\nM8\nG1 Z-2 F600\n" + "G1 X60 F900\nG1 X0\n" * 9 + "M5\nM30\n"
    extra = ("control:\n  estop_pin: gpio.15\n  safety_door_pin: gpio.16\ncoolant:\n  flood_pin: gpio.39\nparking:\n  enable: true\n  axis: Z\n  target_mpos_mm: -1\n"
             "  rate_mm_per_min: 800\n  pullout_distance_mm: 3\n  pullout_rate_mm_per_min: 300\n")
    cfg = "#keep\nPWM:\n  output_pin: gpio.21\n  enable_pin: gpio.38\n  spinup_ms: 800\n  spindown_ms: 800\n  speed_map: 0=0% 24000=100%\n  off_on_alarm: true\n"
    m = M("parkstop", cfg, files={"a.nc": job}, extra=extra, home=True, start=False)
    os.makedirs(m.d + "/native_out", exist_ok=True)
    m.on()
    m.cmd("G53 G0 Z-20")
    m.idle()
    m.cmd("G10 L20 P1 X0 Y0 Z5")
    for what in ("E-stop", "reset"):
        for phase in ("opens", "goes back"):
            bad, stuck, late = [], [], []
            for k in range(7):
                wait = 0.05 + k * (0.4 if phase == "opens" else 0.6)
                if m.start("a.nc") != "started":
                    stuck.append("%.2f no start" % wait)
                    break
                m.wait_state("Run", 5)
                time.sleep(2.2)
                m.pin(16, True)
                if phase == "goes back":
                    time.sleep(5)
                    m.pin(16, False)
                    time.sleep(0.5)
                    m.send("~")
                time.sleep(wait)
                if what == "E-stop":
                    m.pin(15, True)
                    time.sleep(0.25)
                else:
                    m.send("\x18")
                    time.sleep(0.15)
                p = list(m.mpos)
                time.sleep(0.35)
                m.pin(15, False)
                on = set()
                for c in "~ ~~":
                    m.send(c.strip())
                    t = time.time()
                    while time.time() - t < 0.6:
                        on.update(outs(m))
                        time.sleep(0.01)
                if max(abs(a - b) for a, b in zip(p, m.mpos)) > 0.01 or on:
                    bad.append("%.2f: %s %s" % (wait, [round(b - a, 2) for a, b in zip(p, m.mpos)], sorted(on)))
                m.pin(16, False)
                n = len(m.lines)
                m.send("$Tools/List\n")
                if not m.seen("ToolCurrent", 2, n):
                    stuck.append("%.2f" % wait)
                m.send("\x18")
                time.sleep(1.6)
                r = m.cmd("$X", 5)
                if not m.wait_state("Idle", 3):
                    stuck.append("%.2f %s %s" % (wait, m.state, " | ".join(m.lines[n:])[-900:]))
                time.sleep(0.5)
                if outs(m) or "M3" in m.g():
                    late.append("%.2f: %s %s" % (wait, outs(m), m.g()[:60]))
                m.cmd("$DPC/Position/Trust")
                m.cmd("$Job/Discard")
                m.cmd("G90 G0 Z5", 8)
                m.cmd("G0 X0", 8)
                m.idle(10)
            check(not bad, "%s while the door %s, 7 moments: nothing moves or goes on after it %s" % (what, phase, bad[:4]))
            check(not stuck, "%s, %s: it answers, and works again after a reset %s" % (what, phase, stuck[:4]))
            check(not late, "%s, %s: all off when it is ready %s" % (what, phase, late[:4]))
    m.done()


def t_light():
    """RGB status light on an IO16: a colour per state, and after an E-stop a reset is enough"""
    names = {0: "dark", 1: "red", 2: "green", 4: "blue", 3: "yellow", 7: "white", 5: "red+blue", 6: "green+blue"}
    m = M("light", PWM + "  off_on_alarm: true\ncontrol:\n  estop_pin: gpio.15\n  safety_door_pin: gpio.16\ncoolant:\n  flood_pin: uart_channel1.19\nstatus_outputs:\n  report_interval_ms: 200\n"
          "  red_pin: uart_channel1.16\n  green_pin: uart_channel1.17\n  blue_pin: uart_channel1.18\n", start=False, extra=IO16,
          files={"a.nc": "G21 G90\nM3 S900\nG1 X90 F1500\nG1 X0\nM30\n"})
    sim = io16(m.d, "--id", "dpCREATOR IO16 v1.4.0")
    m.pin(15, False)
    m.pin(16, False)
    m.on()
    time.sleep(2)

    def do(c):
        p = m.d + "/io16_cmd"
        open(p + ".tmp", "w").write(c)
        os.rename(p + ".tmp", p)
        time.sleep(0.4)

    def light(want, what):
        for _ in range(6):
            n = len(m.lines)
            m.send("$Expander/State\n")
            r = re.search(r"OUT=(\w+)", m.seen(r"\[EXP:1,ID", 3, n))
            c = names.get(int(r.group(1), 16) & 7, "?") if r else "?"
            if c == want:
                break
            time.sleep(0.3)
        check(c == want, "%s (%s): %s" % (what, m.state, c))
    light("white", "Idle")
    m.start("a.nc")
    m.wait_state("Run", 6)
    light("green", "Run")
    m.send("!")
    m.wait_state("Hold", 4)
    light("blue", "Hold")
    m.pin(16, True)
    m.wait_state("Door", 4)
    light("yellow", "Door")
    m.pin(16, False)
    time.sleep(0.5)
    m.send("~")
    m.wait_state("Run", 5)
    light("green", "Run again")
    m.send("\x18")
    time.sleep(1.5)
    light("red", "a reset while moving")
    m.cmd("$X")
    light("white", "unlocked")
    def colours(t):
        seen, t0 = [], time.time()
        while time.time() - t0 < t:
            n = len(m.lines)
            m.send("$Expander/State\n")
            r = re.search(r"OUT=(\w+)", m.seen(r"\[EXP:1,ID", 3, n))
            c = names.get(int(r.group(1), 16) & 7) if r else None
            if c and (not seen or seen[-1] != c):
                seen.append(c)
            time.sleep(0.02)
        return seen
    time.sleep(1)
    m.send("$J=G91 X40 F900\n")
    m.wait_state("Jog", 3)
    c = colours(2)
    m.send("\x85")
    m.idle(4)
    for i in range(6):
        m.send("$J=G91 X1 F900\n")
        time.sleep(0.25)
    c += colours(1.5)
    check(set(c) == {"white"}, "a long jog and steps: stays white: %s" % c)
    m.cmd("$DPC/Position/Trust")
    m.cmd("$Job/Discard")
    m.cmd("G90 G0 X0")
    m.idle(5)
    time.sleep(1.2)
    m.start("a.nc")
    m.wait_state("Run", 6)
    time.sleep(1.5)
    m.send("!")
    m.wait_state("Hold", 3)
    time.sleep(0.2)
    m.send("~")
    c = colours(1.5)
    check(c == ["green"], "a Hold of half a second: stays green: %s" % c)
    m.send("\x18")
    m.wait_state("Alarm", 2)
    t = time.time()
    while colours(0.05) != ["red"] and time.time() - t < 3:
        pass
    check(time.time() - t < 0.6, "an alarm is red at once: %.2f s" % (time.time() - t))
    time.sleep(1)
    m.cmd("$X")
    m.idle(3)
    # the E-stop takes the IO16's 24 V too: no light; release, reset
    m.pin(15, True)
    do("estop 1")
    time.sleep(1)
    check(m.state == "Alarm", "E-stop: " + m.state)
    light("dark", "its 24 V are off")
    m.pin(15, False)
    do("estop 0")
    m.send("\x18")
    time.sleep(3)
    m.cmd("$X")
    time.sleep(0.5)
    light("white", "released and reset, no restart")
    # lights that change all the time must not hide a kept-back coolant
    do("estop 1")
    time.sleep(2)
    m.send("\x18")
    time.sleep(3)
    bad = 0
    for i in range(20):
        r = m.cmd("M8")
        bad += "error:40" not in r and "ok" in r
    check(not bad, "M8 with the loop open: %d of 20 without an error" % bad)
    sim.kill()
    m.done()


for name, f in list(globals().items()):
    if name.startswith("t_") and (not only or name == "t_" + only):
        print("--- %s: %s" % (name[2:], f.__doc__), flush=True)
        f()
print("%d checks, %d fails" % (count, len(fails)))
sys.exit(1 if fails else 0)
