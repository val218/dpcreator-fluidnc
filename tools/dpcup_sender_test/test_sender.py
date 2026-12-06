#!/usr/bin/env python3
"""Host test of the R3's DPC-UP/1 sender (FluidNC/src/DpcUp/DpcUpSender.cpp)
against a fake device that drops answers, asks for other offsets, refuses and
resumes.   python3 tools/dpcup_sender_test/test_sender.py"""
import hashlib, os, struct, subprocess, sys, tempfile, threading, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.abspath(os.path.join(HERE, "..", "..", "FluidNC", "src"))
W = tempfile.mkdtemp()
BIN = os.path.join(W, "sender")
subprocess.check_call(["g++", "-std=gnu++17", "-O1", "-I" + SRC, os.path.join(HERE, "sender_main.cpp"), os.path.join(SRC, "DpcUp/DpcUpSender.cpp"), "-o", BIN])

def cobs(d):
    out, blk = bytearray(), bytearray()
    for b in d:
        if b == 0:
            out += bytes([len(blk) + 1]) + blk; blk = bytearray()
        else:
            blk.append(b)
            if len(blk) == 254: out += bytes([255]) + blk; blk = bytearray()
    return bytes(out + bytes([len(blk) + 1]) + blk) + b"\0"
def uncobs(e):
    out, i = bytearray(), 0
    while i < len(e):
        c = e[i]; i += 1
        out += e[i:i + c - 1]; i += c - 1
        if c != 255 and i < len(e): out.append(0)
    return bytes(out)

class Device:
    """A receiver per DPC-UP/1 with knobs: drop the answer to the Nth DATA,
    answer BAD_OFFSET once, refuse BEGIN, keep a transfer for a resume."""
    def __init__(self, drop=(), bad_offset_at=None, begin_status=0, end_status=0, keep=None):
        self.drop, self.bad_offset_at, self.begin_status, self.end_status = set(drop), bad_offset_at, begin_status, end_status
        self.t = keep or {}
        self.data_n = 0
        self.log = []
        self.last = {}
    def answer(self, t, seq, p):
        f = struct.pack("<BHH", t, seq, len(p)) + p
        return cobs(f + struct.pack("<I", zlib.crc32(f)))
    def handle(self, f):
        t, seq, n = struct.unpack("<BHH", f[:5]); p = f[5:5 + n]
        if zlib.crc32(f[:5 + n]) != struct.unpack("<I", f[5 + n:9 + n])[0]: return None
        key = (t, seq)
        if key in self.last: self.log.append("repeat %x" % t); return self.last[key]
        r = None
        if t == 0x01: r = self.answer(0x02, seq, b"type=2 hw=TC1-A fw=1.0.0 proto=1 mode=app id=X rec=1.0.0 maxblk=4096")
        elif t == 0x10:
            size = struct.unpack("<I", p[:4])[0]; sha = p[4:36]
            if self.begin_status: r = self.answer(0x11, seq, struct.pack("<BI", self.begin_status, 0))
            else:
                if self.t.get("sha") == sha and self.t.get("size") == size: resume = self.t["next"]; self.log.append("resume %d" % resume)
                else: self.t = {"sha": sha, "size": size, "next": 0, "data": bytearray()}; resume = 0
                r = self.answer(0x11, seq, struct.pack("<BI", 0, resume))
        elif t == 0x12:
            self.data_n += 1
            off = struct.unpack("<I", p[:4])[0]
            if off == self.bad_offset_at and "bo" not in self.t:
                self.t["bo"] = 1; self.log.append("bad_offset")
                r = self.answer(0x13, seq, struct.pack("<BI", 3, self.t["next"]))
            elif off != self.t["next"]: r = self.answer(0x13, seq, struct.pack("<BI", 3, self.t["next"]))
            else:
                self.t["data"] += p[4:]; self.t["next"] += len(p) - 4
                r = self.answer(0x13, seq, struct.pack("<BI", 0, self.t["next"]))
            if self.data_n in self.drop:
                self.drop.discard(self.data_n); self.log.append("dropped"); self.last[key] = r; return None  # answer lost: the sender must repeat
        elif t == 0x14:
            ok = hashlib.sha256(bytes(self.t["data"])).digest() == self.t["sha"] and p[1:1 + p[0]] == b"SIGNATURE-DER"
            r = self.answer(0x15, seq, bytes([self.end_status or (0 if ok else 5)]))
        elif t == 0x16: self.log.append("abort"); r = self.answer(0x16, seq, b"\0")
        elif t == 0x17: self.log.append("reboot"); return None
        self.last[key] = r
        return r

def run(dev, img, abort_at=None, sig=b"SIGNATURE-DER"):
    path = os.path.join(W, "img.bin"); open(path, "wb").write(img)
    args = [BIN, path, hashlib.sha256(img).hexdigest(), sig.hex(), "1.1.0"] + ([str(abort_at)] if abort_at is not None else [])
    p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    buf = bytearray()
    while True:
        b = p.stdout.read(1)
        if not b: break
        if b != b"\0": buf += b; continue
        r = dev.handle(uncobs(bytes(buf))); buf = bytearray()
        if r: p.stdin.write(r); p.stdin.flush()
    err = p.stderr.read().decode(); p.wait()
    return p.returncode, err

fails = []
def check(ok, what, info=""):
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "  " + str(info)))
    if not ok: fails.append(what)

img = os.urandom(100000)
d = Device(); rc, err = run(d, img)
check(rc == 0 and bytes(d.t["data"]) == img and "reboot" in d.log and "HELLO 1 type=2" in err, "a clean transfer", err + str(d.log))
d = Device(drop=[3, 10]); rc, err = run(d, img)
check(rc == 0 and bytes(d.t["data"]) == img and d.log.count("repeat 12") == 2, "lost answers: repeated with the same seq, written once", d.log)
d = Device(bad_offset_at=8192); rc, err = run(d, img)
check(rc == 0 and bytes(d.t["data"]) == img and "bad_offset" in d.log, "BAD_OFFSET: continues where the device is", d.log)
d = Device(begin_status=7); rc, err = run(d, img)
check(rc == 1 and "WRONG_DEVICE" in err, "refused at BEGIN", err)
d = Device(); rc, err = run(d, img, sig=b"OTHER")
check(rc == 1 and "END: HASH_MISMATCH" in err and "reboot" not in d.log, "END refused: no REBOOT", err)
d = Device(); rc, err = run(d, img, abort_at=40)
check(rc == 1 and "aborted" in err and "abort" in d.log, "abort sends UPD_ABORT", err + str(d.log))
keep = d.t; d2 = Device(keep=keep); rc, err = run(d2, img)
check(rc == 0 and any(l.startswith("resume") for l in d2.log) and bytes(d2.t["data"]) == img, "a second start resumes", d2.log)
small = os.urandom(5000); d = Device(); rc, err = run(d, small)
check(rc == 0 and bytes(d.t["data"]) == small, "an image smaller than a block")

print("\n%d failed" % len(fails) if fails else "\nall checks passed")
sys.exit(1 if fails else 0)
