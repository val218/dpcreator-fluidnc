#!/usr/bin/env python3
# Cabinet buttons on a (simulated) IO16, host build (CI). automation.json
# "button" rules:
#   jog X+ while held, a jog cancel (0x85) the moment it is let go and when the
#   IO16 link goes quiet; jog refused during a job; start only when Idle with a
#   job loaded; hold always; resume; unlock.
#
#   python3 tools/io_buttons_test.py .pio/build/linux_x86_64/program <empty dir>
import json, os, re, signal, subprocess, sys, threading, time

prog, d = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
here = os.path.dirname(os.path.abspath(__file__))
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
open(d + "/native_localfs/config.yaml", "w").write("""name: io buttons
board: host
uart1:
  txd_pin: gpio.1
  rxd_pin: gpio.2
  baud: 1000000
  mode: 8N1
uart_channel1:
  uart_num: 1
  report_interval_ms: -100
  message_level: Info
axes:
""" + "".join(axis.format(a=a) for a in "xyz"))
IN = {"hold": 1, "resume": 2, "start": 3, "jog": 4, "unlock": 6}
rules = [
    {"name": "Hold", "type": "button", "button": "hold", "input": {"exp": 1, "in": 1}},
    {"name": "Resume", "type": "button", "button": "resume", "input": {"exp": 1, "in": 2}},
    {"name": "Start", "type": "button", "button": "start", "input": {"exp": 1, "in": 3}},
    {"name": "Jog X+", "type": "button", "button": "jog", "axis": "x", "dir": 1, "feed": 1200, "input": {"exp": 1, "in": 4}},
    {"name": "Unlock", "type": "button", "button": "unlock", "input": {"exp": 1, "in": 6}},
]
open(d + "/native_localfs/automation.json", "w").write(json.dumps({"version": 1, "rules": rules}))
open(d + "/native_sd/job.nc", "w").write("G21 G90\nG53 G1 X-400 F600\nG53 G1 X-450\nG53 G0 X-500\n")
for f in ("native_uart1", "io16_inputs"):
    if os.path.exists(d + "/" + f):
        os.remove(d + "/" + f)

fails = []
def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)

sim = subprocess.Popen([sys.executable, here + "/io16_sim.py", "--dir", d, "--uart", "1", "--inputs", "0000", "--quiet"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)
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
    time.sleep(0.08)
    st = [l for t, l in lines[n:] if l.startswith("<")]
    return st[-1] if st else ""
def state(s):
    m = re.match(r"<(\w+)", s)
    return m.group(1) if m else ""
def x(s):
    m = re.search(r"MPos:([-\d.]+)", s)
    return float(m.group(1)) if m else None
inputs = 0
def press(name, on=True):
    global inputs
    bit = 1 << (IN[name] - 1)
    inputs = inputs | bit if on else inputs & ~bit
    open(d + "/io16_inputs", "w").write("%04X\n" % inputs)
def msgs_since(n):
    return [l for t, l in lines[n:] if "Automation" in l]
def wait_state(want, secs):
    end = time.time() + secs
    while time.time() < end:
        s = status()
        if state(s) == want:
            return s
    return status()

time.sleep(3)
try:
    send("$AUL\n")
    time.sleep(0.5)
    check(sum(1 for t, l in lines if l.startswith("[AUTO:") and ",button," in l) == 5, "5 button rules loaded")
    send("G53 G0 X-500\n")
    wait_state("Idle", 5)

    # 1. Jog while held, stop on release
    press("jog")
    s = wait_state("Jog", 2)
    check(state(s) == "Jog", "jog button held: Jog (%s)" % s)
    time.sleep(1.0)
    x0 = x(status())
    check(x0 is not None and x0 > -500, "moving X+ (X=%s)" % x0)
    press("jog", False)
    t0 = time.time()
    s = wait_state("Idle", 2)
    stop_s = time.time() - t0
    check(state(s) == "Idle" and stop_s < 0.5, "released: stopped after %.2f s" % stop_s)
    x1 = x(s)
    time.sleep(0.5)
    check(x(status()) == x1, "and stays stopped")

    # 2. Link lost while held: stops within ~1.5 s
    press("jog")
    wait_state("Jog", 2)
    time.sleep(0.3)
    os.kill(sim.pid, signal.SIGSTOP)  # the IO16 goes silent, the button still "held"
    t0 = time.time()
    s = wait_state("Idle", 4)
    lost_s = time.time() - t0
    check(state(s) == "Idle" and lost_s < 2.2, "IO16 silent: jog stopped after %.2f s" % lost_s)
    press("jog", False)
    os.kill(sim.pid, signal.SIGCONT)
    time.sleep(1.5)
    check(state(status()) == "Idle", "link back, button released: still Idle")

    # 3. Start: refused with no job loaded; runs the prepared job
    n = len(lines)
    press("start")
    time.sleep(0.4)
    press("start", False)
    time.sleep(0.3)
    check(any("no job loaded" in l for l in msgs_since(n)) and state(status()) == "Idle", "start with no job loaded: refused")
    send("$Job/Prepare=/sd/job.nc\n")
    time.sleep(1.0)
    press("start")
    time.sleep(0.4)
    press("start", False)
    s = wait_state("Run", 2)
    check(state(s) == "Run", "start with a job loaded: Run (%s)" % s)

    # 4. Jog refused during the job; hold always; resume
    n = len(lines)
    press("jog")
    time.sleep(0.4)
    press("jog", False)
    check(any("jog only when Idle" in l for l in msgs_since(n)) and state(status()) == "Run", "jog during a job: refused, job runs on")
    press("hold")
    time.sleep(0.3)
    press("hold", False)
    s = wait_state("Hold:0", 3)
    check(state(s) == "Hold", "hold button: Hold (%s)" % s)
    press("resume")
    time.sleep(0.3)
    press("resume", False)
    s = wait_state("Run", 2)
    check(state(s) == "Run", "resume button: Run (%s)" % s)
    s = wait_state("Idle", 30)
    check(state(s) == "Idle" and abs(x(s) + 500) < 0.01, "job done (%s)" % s)

    # 5. Unlock
    press("jog")
    wait_state("Jog", 2)
    send(b"\x18")  # reset while moving: ALARM:3
    time.sleep(1)
    check(state(status()) == "Alarm", "reset while jogging: Alarm")
    press("jog", False)
    time.sleep(0.2)
    press("unlock")
    time.sleep(0.3)
    press("unlock", False)
    s = wait_state("Idle", 2)
    check(state(s) == "Idle", "unlock button: Idle (%s)" % s)
finally:
    p.kill()
    try:
        os.kill(sim.pid, signal.SIGCONT)
    except OSError:
        pass
    sim.kill()
sys.exit(1 if fails else 0)
