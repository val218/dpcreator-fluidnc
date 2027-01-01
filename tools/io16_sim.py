#!/usr/bin/env python3
"""A simulated dpCREATOR IO16 expander on a pseudo terminal, for the host build
(pio run -e linux_x86_64).

    python3 tools/io16_sim.py [--dir <run dir>] [--uart 1] [--inputs 00A0] [--id <ID>] [--quiet]

It writes the pty's name to <dir>/native_uart<uart>, so the host build's uartN
(the uart_num of a uart_channel) talks to it. Speaks the expander protocol of
the real firmware (val218/dpcreator-io16, src/proto.c):

  [EXP:ID]         -> "(EXP,dpCREATOR IO16 v1.0.0)"
  [EXP:io.N=...]   -> ACK (U+00B2)
  [EXP:MON=1/0]    monitor stream on/off (no ACK); [EXP:STATE] one frame (no ACK)
  [EXP:BOOT]       ACK, then "bootloader": silent, counts the bytes it gets
                   (written to <dir>/io16_boot_rx on exit)
  [MSG:RST]        drop the configuration
  <...> lines      heartbeat (status reports); outputs drop after 1 s without
  U+0100+N/0140+N  output N off / on;  U+10000+(N<<10)+duty  PWM

An ID of v1.4.0 or newer also speaks [EXP:MON=2] (setup fingerprint, sticky
flags). v1.3.1 or newer drops an "on" while its E-stop input is open (PinRST).
<dir>/io16_cmd: "restart" (power dip), "silent 1/0", "estop 1/0" (1 = open),
"lose N" (the next N output changes get lost),
"damage N" (a wrong byte in the next N state frames), "forget" (setup gone, nothing said).

Monitor frame: 5 x U+A000 + (index<<8) + byte (IN1-8, IN9-16, OUT1-8,
OUT9-16, flags). Inputs come from <dir>/io16_inputs (hex, re-read every
100 ms; --inputs sets the start value); an input change on a configured
input is sent to FluidNC as U+0140+N / U+0100+N. Ctrl-C to stop.
"""
import argparse
import os
import pty
import select
import time
import tty

ID = "dpCREATOR IO16 v1.0.0"
HB_TIMEOUT = 1.0
MON_MIN = 0.020
MON_PERIOD = 1.0


def cp(c):
    return chr(c).encode("utf-8")


class IO16:
    def __init__(self, fd, inputs_path, quiet, ident=ID):
        self.fd = fd
        self.id = ident
        self.busy = False  # other bytes stand around the ID answer
        self.inputs_path = inputs_path
        self.quiet = quiet
        v = ident.split(" v")[-1].split(" ")[0].split(".")
        self.ver = tuple(int(x) for x in v) if len(v) == 3 and all(x.isdigit() for x in v) else (0, 0, 0)
        self.sticky, self.silent, self.estop, self.lose, self.damage = 1, False, False, 0, 0
        self.reset()
        self.sticky = 1
        self.inputs = self.read_inputs(0)
        self.mon_last = None
        self.mon_t = 0.0
        self.line = b""
        self.utf = b""
        self.boot = False
        self.boot_rx = 0

    def reset(self):
        self.modes = {}  # n -> "in"/"out"/"pwm"
        self.low = set()
        self.out = 0
        self.configured = False
        self.hb_t = None
        self.cfg_error = False
        self.mon = False
        self.mon_once = False
        self.mon2 = False
        self.crc = 0xFFFF
        self.reported = 0

    def log(self, *a):
        if not self.quiet:
            print("io16:", *a, flush=True)

    def send(self, b):
        os.write(self.fd, b)

    def read_inputs(self, default):
        try:
            with open(self.inputs_path) as f:
                return int(f.read().strip() or "0", 16) & 0xFFFF
        except (OSError, ValueError):
            return default

    def link(self, now):
        return self.configured and self.hb_t is not None and now - self.hb_t < HB_TIMEOUT

    def flags(self, now):
        return (1 if self.link(now) else 0) | (2 if self.configured else 0) | (4 if self.link(now) else 0) | (8 if self.cfg_error else 0) | (16 if self.ver >= (1, 2, 0) and not self.estop else 0)

    # ---- receive
    def rx(self, data):
        if self.boot:
            self.boot_rx += len(data)  # a real ROM bootloader would take these for autobaud
            return
        if self.silent:
            return
        for b in data:
            if self.utf or b >= 0xC0:
                self.utf += bytes([b])
                need = 2 if self.utf[0] < 0xE0 else 3 if self.utf[0] < 0xF0 else 4
                if len(self.utf) == need:
                    # An invalid sequence (noise, a stray byte) decodes to more
                    # than one replacement character: take each one
                    text = self.utf.decode("utf-8", "replace")
                    self.utf = b""
                    if self.line[:1] in (b"<", b"[") and not self.line.endswith((b">", b"]")):
                        continue  # a non-ASCII letter inside a text line
                    for ch in text:
                        self.codepoint(ord(ch))
                continue
            if b in (10, 13):
                if self.line:
                    self.process(self.line.decode("latin-1"))
                self.line = b""
            elif b >= 0x20 and len(self.line) < 300:
                self.line += bytes([b])

    def codepoint(self, c):
        if 0x100 <= c < 0x180:
            n, on = (c - 0x100) & 0x3F, c >= 0x140
            if 16 <= n < 32 and self.modes.get(n) == "out":
                if self.lose:
                    self.lose -= 1
                    self.log("OUT%d lost" % (n - 15))
                    return
                if self.estop and on and self.ver >= (1, 3, 1):
                    self.log("OUT%d on during the E-stop: dropped" % (n - 15))
                    self.sticky |= 4
                    self.send(cp(0xB4))
                    return
                bit = 1 << (n - 16)
                phys = on != (n in self.low)
                self.out = (self.out | bit) if phys else (self.out & ~bit)
                self.log("OUT%d %s" % (n - 15, "on" if phys else "off"))
        elif 0x10000 <= c < 0x10000 + (64 << 10):
            n, duty = (c - 0x10000) >> 10, (c - 0x10000) & 0x3FF
            if 16 <= n < 32 and self.modes.get(n) == "pwm":
                bit = 1 << (n - 16)
                self.out = (self.out | bit) if duty > 0 else (self.out & ~bit)
                self.log("OUT%d pwm %d" % (n - 15, duty))

    def process(self, s):
        if s.startswith("<"):
            self.hb_t = time.monotonic()
            return
        if s.startswith("[MSG:RST]"):
            self.log("RST")
            self.reset()
            self.sticky = 0
            return
        if not s.startswith("[EXP:"):
            return
        p = s[5:]
        self.log("<-", s)
        if p.startswith("ID]"):
            if self.id:
                front = b"".join(cp(0xA000 + (i << 8) + 0x5A) for i in range(5)) if self.busy else b""
                self.send(front + ("(EXP,%s)" % self.id).encode() + front)
        elif p.startswith("io."):
            self.config(p[3:].rstrip("]"))
        elif p.startswith("MON=1]") or (p.startswith("MON=2]") and self.ver >= (1, 4, 0)):
            self.mon = True
            self.mon2 = p[4] == "2"
            self.mon_last = None
        elif p.startswith("MON=0]"):
            self.mon = False
        elif p.startswith("STATE]"):
            self.mon_once = True
        elif p.startswith("BOOT]"):
            self.send(cp(0xB2))
            self.log("BOOT: now in the ROM bootloader (outputs off)")
            self.boot = True
            self.out = 0
        else:
            self.send(cp(0xB3))

    def config(self, spec):
        try:
            num, rest = spec.split("=", 1)
            n = int(num)
        except ValueError:
            self.send(cp(0xB3))
            return
        opts = rest.split(",")
        mode = opts[0]
        ok = (mode == "in" and n < 16) or (mode in ("out", "pwm") and 16 <= n < 32)
        if not ok:
            self.cfg_error = True
            self.send(cp(0xB3))
            return
        self.modes[n] = mode
        if "low" in opts:
            self.low.add(n)
        self.configured = True
        for c in ("[EXP:io." + spec + "]").encode():
            self.crc ^= c << 8
            for _ in range(8):
                self.crc = ((self.crc << 1) ^ 0x1021) & 0xFFFF if self.crc & 0x8000 else (self.crc << 1) & 0xFFFF
        self.send(cp(0xB2))
        if mode == "in":
            self.send_input(n)
        elif n in self.low:
            self.out |= 1 << (n - 16)  # off, its level is high

    def send_input(self, n):
        active = bool(self.inputs >> n & 1) != (n in self.low)
        self.send(cp((0x140 if active else 0x100) + n))
        if active:
            self.reported |= 1 << n
        else:
            self.reported &= ~(1 << n)

    # ---- periodic
    def poll(self, now):
        if self.boot:
            return
        raw = os.path.join(os.path.dirname(self.inputs_path), "io16_raw")  # bytes to send as they are, hex
        if os.path.exists(raw):
            data = bytes.fromhex(open(raw).read())
            os.remove(raw)
            for i in range(0, len(data), 512):
                self.send(data[i:i + 512])
                time.sleep(0.02)
        cmd = os.path.join(os.path.dirname(self.inputs_path), "io16_cmd")
        if os.path.exists(cmd):
            w = open(cmd).read().split()
            os.remove(cmd)
            self.log("cmd", *w)
            if w[0] == "restart":
                self.reset()
                self.sticky = 1
                self.send(cp(0xB4))
            elif w[0] == "forget":
                self.modes, self.crc, self.out = {}, 0xFFFF, 0
            elif w[0] == "silent":
                self.silent = w[1] == "1"
            elif w[0] == "damage":
                self.damage = int(w[1])
            elif w[0] == "lose":
                self.lose = int(w[1])
            elif w[0] == "estop":
                self.estop = w[1] == "1"
                off = sum(1 << (n - 16) for n in self.low if n >= 16)
                if self.estop and self.out != off:
                    self.out = off
                    self.sticky |= 4
                    self.send(cp(0xB4))
        if self.silent:
            return
        self.inputs = self.read_inputs(self.inputs)
        for n, m in self.modes.items():
            if m == "in":
                active = bool(self.inputs >> n & 1) != (n in self.low)
                if active != bool(self.reported >> n & 1):
                    self.send_input(n)
        if self.out and not self.link(now):
            self.log("no heartbeat: outputs off")
            self.out = 0
        if not (self.mon or self.mon_once):
            return
        f = [self.inputs & 0xFF, self.inputs >> 8, self.out & 0xFF, self.out >> 8, self.flags(now)]
        idx = [0, 1, 2, 3, 4]
        if self.mon2:
            f[4:4] = [self.crc & 0xFF, self.crc >> 8, self.sticky]
            idx[4:4] = [12, 13, 14]
        age = now - self.mon_t
        if self.mon_once or self.mon_last is None or (f != self.mon_last and age >= MON_MIN) or age >= MON_PERIOD:
            b = b"".join(cp(0xA000 + (i << 8) + v) for i, v in zip(idx, f))
            if self.damage:
                self.damage -= 1
                b = b[:-2] + b"\x00" + b[-1:]
            self.send(b)
            self.mon_last, self.mon_t, self.mon_once = f, now, False


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dir", default=".")
    ap.add_argument("--uart", type=int, default=1)
    ap.add_argument("--inputs", default=None, help="start value of the inputs, hex (bit 0 = IN1)")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--id", default=ID, help="ID reply (anything not starting with 'dpCREATOR IO' gets no monitor)")
    ap.add_argument("--busy", action="store_true", help="keeps sending state frames, as one that was not switched off with the controller")
    a = ap.parse_args()

    master, slave = pty.openpty()
    tty.setraw(slave)
    name = os.ttyname(slave)
    inputs_path = os.path.join(a.dir, "io16_inputs")
    if a.inputs is not None:
        with open(inputs_path, "w") as f:
            f.write(a.inputs + "\n")
    with open(os.path.join(a.dir, "native_uart%d" % a.uart), "w") as f:
        f.write(name + "\n")
    print("io16_sim on", name, flush=True)

    global SIM, SIM_DIR
    SIM_DIR = a.dir
    sim = SIM = IO16(master, inputs_path, a.quiet, a.id)
    sim.busy = a.busy
    while True:
        r, _, _ = select.select([master], [], [], 0.01)
        if r:
            try:
                data = os.read(master, 4096)
            except OSError:
                data = b""
            if data:
                sim.rx(data)
        sim.poll(time.monotonic())


SIM = None


def _bye(*_):
    if SIM is not None and SIM.boot:
        with open(os.path.join(SIM_DIR, "io16_boot_rx"), "w") as f:
            f.write("%d\n" % SIM.boot_rx)
    raise SystemExit(0)


if __name__ == "__main__":
    import signal
    signal.signal(signal.SIGTERM, _bye)
    try:
        main()
    except KeyboardInterrupt:
        _bye()
