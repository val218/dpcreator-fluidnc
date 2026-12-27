#!/usr/bin/env python3
# Commissioning helpers on the host build (CI): $DPC/Config/Validate against
# the R3 pin map, $DPC/Inputs, $DPC/BootLog, $DPC/Config/Backup / Restore.
#
#   python3 tools/dpc_commission_test.py .pio/build/linux_x86_64/program <empty dir>
import json, os, re, subprocess, sys, time

prog, d = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
LFS = d + "/native_localfs"
os.makedirs(LFS, exist_ok=True)
os.makedirs(d + "/native_sd", exist_ok=True)
open(LFS + "/config.yaml", "w").write("name: commission\nboard: host\n")

fails = []
def check(ok, what, info=""):
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "  " + str(info)[:600]))
    if not ok:
        fails.append(what)

SIMPLE = "name: commission\nboard: host\n"

def run(lines, wait=2.5, after=1.5, before=None, until=None):
    open(LFS + "/config.yaml", "w").write(SIMPLE)  # what the program starts with
    log = open(d + "/out.txt", "w+")
    # line-buffered output: the answers are in the file when they are sent
    p = subprocess.Popen(["stdbuf", "-oL", "-eL", prog, "-"], cwd=d, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT)
    # started when it answers a status request (a busy CI runner can take a while)
    time.sleep(2)  # nothing on its input while it starts
    end = time.time() + 15
    while time.time() < end:
        p.stdin.write(b"?"); p.stdin.flush(); time.sleep(0.5)
        log.seek(0)
        t = log.read()
        if "<Idle" in t or "<Alarm" in t:
            break
    if before:
        before()  # e.g. the config text to check, written after the start
    for l in lines:
        p.stdin.write((l + "\n").encode()); p.stdin.flush(); time.sleep(0.3)
    end = time.time() + (10 if until else after)
    while time.time() < end:
        time.sleep(0.2)
        log.seek(0)
        if until and re.search(until, log.read()):
            time.sleep(0.2)
            break
    p.kill(); p.wait()
    log.seek(0)
    return log.read()

def validate(yaml_text):
    # Validate reads the config file as it is now on the flash; the running
    # (host) config stays the simple one
    out = run(["$DPC/Config/Validate"], before=lambda: open(LFS + "/config.yaml", "w").write(yaml_text), until=r"\[JSON:\{\"file\"")
    m = re.search(r"\[JSON:(\{\"file\".*\})\]", out)
    if not m:
        return None, out
    return json.loads(m.group(1)), out

r3 = open(ROOT + "/example_configs/dpcreator_r3_w5500.yaml").read()
r31 = open(ROOT + "/example_configs/dpcreator_r3_1_w5500.yaml").read()

j, out = validate(r3)
check(j is not None and [p for p in j["problems"] if p["path"]] == [], "the R3 example config: no problems", j or out)
j, out = validate(r31)
probs = [p for p in j["problems"] if p["path"]] if j else None
check(probs is not None and len(probs) == 1 and probs[0]["path"] == "control/estop_pin" and "R3.1" in probs[0]["msg"],
      "the R3.1 config on a board that is not R3.1: GPIO46 flagged", probs)

def has(j, path, level, text, fix=None):
    for p in j["problems"]:
        if p["path"] == path and p["level"] == level and text in p["msg"]:
            return fix is None or p.get("fix") == fix
    return False

cases = [
    ("a pin used twice", r3.replace("direction_pin: gpio.18", "direction_pin: gpio.5"),
     lambda j: any("gpio.5 is used more than once" in p["msg"] for p in j["problems"])),
    ("a step pin on a limit input", r3.replace("step_pin: gpio.15", "step_pin: gpio.47").replace("limit_all_pin: gpio.47:low", "limit_all_pin: NO_PIN"),
     lambda j: has(j, "axes/z/motor0/standard_stepper/step_pin", "error", "LIM_X input (an input): it can't be step_pin")),
    ("a pin the R3 does not have", r3.replace("direction_pin: gpio.16", "direction_pin: gpio.30"),
     lambda j: has(j, "axes/z/motor0/standard_stepper/direction_pin", "error", "flash / PSRAM")),
    ("0-10 V and a laser on one GPIO", r3 + "\n10V:\n  output_pin: gpio.21\n  tool_num: 2\nLaser:\n  output_pin: gpio.21\n  tool_num: 3\n",
     lambda j: any("0-10 V and PWM / laser can't share one output" in p["msg"] for p in j["problems"])),
    ("homing without a limit pin", r3.replace("      limit_all_pin: gpio.47:low         # LIM_X (optocoupler)", "      limit_all_pin: NO_PIN"),
     lambda j: has(j, "axes/x/homing/cycle", "error", "homing on x without a limit pin", {"path": "axes/x/homing/cycle", "value": "0"})),
    ("soft limits without homing", r3.replace("    homing:\n      cycle: 1", "    homing:\n      cycle: 0").replace("    max_travel_mm: 100.000\n    soft_limits: false", "    max_travel_mm: 100.000\n    soft_limits: true"),
     lambda j: has(j, "axes/z/soft_limits", "warn", "without homing", {"path": "axes/z/soft_limits", "value": "false"})),
    ("max_travel 0", r3.replace("max_travel_mm: 600.000", "max_travel_mm: 0"), lambda j: has(j, "axes/x/max_travel_mm", "error", "is 0")),
    ("Y2 without its own limit", r3.replace("      limit_all_pin: gpio.38:low         # LIM_A  (Y2)", "      limit_all_pin: NO_PIN"),
     lambda j: has(j, "axes/y/motor1/limit_all_pin", "warn", "square the gantry")),
    ("A motor without a step pin", r3.replace("        step_pin: gpio.17                # A driver", "        step_pin: NO_PIN"),
     lambda j: has(j, "axes/y/motor1/standard_stepper/step_pin", "error", "no step_pin")),
    ("RS485 VFD on the wrong pins", r3.replace("txd_pin: gpio.42", "txd_pin: gpio.43"),
     lambda j: has(j, "uart2/txd_pin", "error", "RS485 port", {"path": "uart2/txd_pin", "value": "gpio.42"})),
    ("probe pin on the Z limit input", r3.replace("  pin: NO_PIN\n  use_z_limit_pin: true", "  pin: gpio.3:low\n  use_z_limit_pin: false"),
     lambda j: has(j, "probe/pin", "error", "one input", {"path": "probe/use_z_limit_pin", "value": "true"})),
    ("the relay as a step pin", r3.replace("step_pin: gpio.6", "step_pin: gpio.39"),
     lambda j: has(j, "axes/y/motor0/standard_stepper/step_pin", "error", "relay K1")),
    ("W5500 CS used for the SD card", r3.replace("  cs_pin: gpio.10", "  cs_pin: gpio.14").replace("  cs_pin: gpio.14\n  int_pin", "  cs_pin: gpio.10\n  int_pin"),
     lambda j: has(j, "sdcard/cs_pin", "error", "W5500 CS")),
]
# the axes in capitals ("X:"), as the WebUI and many configs write them, are checked too
up = re.sub(r"(?m)^  ([xyz]):", lambda m: "  " + m.group(1).upper() + ":", r3)
assert "\n  X:" in up and "\n  Y:" in up
cases += [
    ("axes in capitals: no problems in the example", up, lambda j: [p for p in j["problems"] if p["path"]] == []),
    ("axes in capitals: homing without a limit pin", up.replace("      limit_all_pin: gpio.47:low         # LIM_X (optocoupler)", "      limit_all_pin: NO_PIN"),
     lambda j: has(j, "axes/X/homing/cycle", "error", "homing on x without a limit pin", {"path": "axes/X/homing/cycle", "value": "0"})),
    ("axes in capitals: Y2 without its own limit", up.replace("      limit_all_pin: gpio.38:low         # LIM_A  (Y2)", "      limit_all_pin: NO_PIN"),
     lambda j: has(j, "axes/Y/motor1/limit_all_pin", "warn", "square the gantry")),
]
for name, text, test in cases:
    j, out = validate(text)
    check(j is not None and test(j), "validate: " + name, (j or {}).get("problems", out))

# inputs, boot log
out = run(["$DPC/Inputs", "$DPC/BootLog"], after=2)
m = re.search(r"\[JSON:(\{\"limits\".*\})\]", out)
ok = bool(m)
if ok:
    i = json.loads(m.group(1))
    ok = "x" in i["limits"] and isinstance(i["probe"], bool) and i["io16"] == [] and i["estop"] is False
check(ok, "$DPC/Inputs", out[-800:])
check("FluidNC" in out or "Local filesystem" in out or "[MSG:" in out, "$DPC/BootLog prints the start messages", out[-400:])

# backup / restore
out = run(["$DPC/Config/Backup"])
b = d + "/native_sd/.dpc/config.backup.yaml"
check(os.path.exists(b) and open(b).read().startswith("# dpCREATOR config backup of config.yaml") and "name: commission" in open(b).read(), "backup", out[-300:])
out = run(["$DPC/Config/Restore"], before=lambda: open(LFS + "/config.yaml", "w").write("name: changed\nboard: host\n"))
check(open(LFS + "/config.yaml").read() == "name: commission\nboard: host\n", "restore (without the header line)", out[-300:])

print("\n%d failed" % len(fails) if fails else "\nall checks passed")
sys.exit(1 if fails else 0)
