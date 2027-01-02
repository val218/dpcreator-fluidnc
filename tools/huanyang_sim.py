#!/usr/bin/env python3
"""A simulated Huanyang HY inverter on a pseudo terminal, for the host build:
it ramps to the set frequency, and can be taken off the cable.

    from huanyang_sim import Huanyang
    hy = Huanyang(run_dir, uart=2)     # before the program starts
    hy.connected = False               # the RS485 cable pulled
    hy.running, hy.target, hy.rpm      # what the motor does
"""
import os, pty, select, threading, time, tty


def crc16(d):
    c = 0xFFFF
    for b in d:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ 0xA001 if c & 1 else c >> 1
    return bytes((c & 0xFF, c >> 8))


class Huanyang:
    def __init__(self, run_dir, uart=2, ident=1, ramp=24000.0):
        self.fd, s = pty.openpty()
        tty.setraw(self.fd)
        tty.setraw(s)
        self._keep = s
        open("%s/native_uart%d" % (run_dir, uart), "w").write(os.ttyname(s))
        self.id, self.ramp = ident, ramp  # ramp: rpm per second
        self.connected, self.running, self.target, self.rpm = True, False, 0.0, 0.0
        self.limit = 1e9  # its own highest speed, rpm
        self.log = []  # (time, function, data)
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self):
        buf, last = b"", time.time()
        while True:
            r, _, _ = select.select([self.fd], [], [], 0.01)
            now = time.time()
            want, step = (min(self.target, self.limit) if self.running else 0.0), self.ramp * (now - last)
            self.rpm += max(-step, min(step, want - self.rpm))
            last = now
            if not r:
                buf = b""  # silence ends a frame
                continue
            try:
                buf += os.read(self.fd, 256)
            except OSError:
                time.sleep(0.05)
                continue
            if len(buf) < 4 or len(buf) < 3 + buf[2] + 2:
                continue
            f, buf = buf[: 3 + buf[2] + 2], b""
            if not self.connected or f[0] != self.id or crc16(f[:-2]) != f[-2:]:
                continue
            fn, d = f[1], f[3:-2]
            self.log.append((now, fn, d))
            if fn == 3:
                self.running = bool(d[0] & 1) and not d[0] & 8
            elif fn == 5:
                self.target = (d[0] << 8 | d[1]) * 60 / 100
            elif fn == 1:  # PD005 max 400 Hz, PD011 min 0
                v = 40000 if d[0] == 5 else 0
                d = bytes((d[0], v >> 8, v & 0xFF))
            elif fn == 4:
                v = int(self.rpm * 100 / 60)
                d = bytes((d[0], v >> 8, v & 0xFF))
            a = bytes((self.id, fn, len(d))) + d
            os.write(self.fd, a + crc16(a))
