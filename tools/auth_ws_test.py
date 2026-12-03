#!/usr/bin/env python3
# Login and live connections on the host build (CI):
#   a logout closes that login's WebSocket (close code 4001), not the others';
#   a password change closes every WebSocket; a socket with no login is refused.
# (Telnet is not emulated on the host build: its login is checked on the board.)
#
#   python3 tools/auth_ws_test.py .pio/build/linux_x86_64/program <empty dir>
import base64, http.client as httplib, json, os, socket, struct, subprocess, sys, time

prog, d = os.path.abspath(sys.argv[1]), sys.argv[2]
PORT = 18080
os.makedirs(d + "/native_localfs", exist_ok=True)
os.makedirs(d + "/native_sd", exist_ok=True)
open(d + "/native_localfs/config.yaml", "w").write("name: auth\nboard: host\n")

fails = []
def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        fails.append(what)

def start():
    p = subprocess.Popen([prog, "-"], cwd=d, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(3)
    return p

def http(method, path, body=None, cookie=None):
    c = httplib.HTTPConnection("127.0.0.1", PORT, timeout=5)
    h = {"Content-Type": "application/x-www-form-urlencoded"}
    if cookie:
        h["Cookie"] = cookie
    c.request(method, path, body=body, headers=h)
    r = c.getresponse()
    data = r.read()
    key = None
    for k, v in r.getheaders():
        if k.lower() == "set-cookie" and v.startswith("dpc_key=") and not v.startswith("dpc_key=;"):
            key = v.split(";")[0]
    return r.status, data, key

class WS:
    def __init__(self, cookie):
        self.s = socket.create_connection(("127.0.0.1", PORT), timeout=5)
        k = base64.b64encode(os.urandom(16)).decode()
        req = (f"GET / HTTP/1.1\r\nHost: 127.0.0.1:{PORT}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {k}\r\nSec-WebSocket-Version: 13\r\n" + (f"Cookie: {cookie}\r\n" if cookie else "") + "\r\n")
        self.s.sendall(req.encode())
        head = b""
        while b"\r\n\r\n" not in head:
            c = self.s.recv(1)
            if not c:
                break
            head += c
        self.status = int(head.split(b" ")[1]) if head else 0
        self.buf = b""
    # Reads frames for up to t seconds; returns the close code (or None: still open)
    def close_code(self, t):
        self.s.settimeout(0.2)
        end = time.time() + t
        while time.time() < end:
            try:
                c = self.s.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                return -1
            if not c:
                return -1
            self.buf += c
            while len(self.buf) >= 2:
                op, n = self.buf[0] & 15, self.buf[1] & 127
                hl = 2
                if n == 126:
                    if len(self.buf) < 4: break
                    n, hl = struct.unpack(">H", self.buf[2:4])[0], 4
                elif n == 127:
                    if len(self.buf) < 10: break
                    n, hl = struct.unpack(">Q", self.buf[2:10])[0], 10
                if len(self.buf) < hl + n:
                    break
                payload, self.buf = self.buf[hl:hl + n], self.buf[hl + n:]
                if op == 8:
                    return struct.unpack(">H", payload[:2])[0] if len(payload) >= 2 else 1005
        return None

p = start()
try:
    p.stdin.write(f"$HTTP/Port={PORT}\n$Auth/Set=firstpass1\n".encode())
    p.stdin.flush()
    time.sleep(1)
finally:
    p.kill()
    p.wait()

p = start()
try:
    st, _, a = http("POST", "/dpc/auth/login", "password=firstpass1")
    _, _, b = http("POST", "/dpc/auth/login", "password=firstpass1")
    check(st == 200 and a and b, "two logins")
    nologin = WS(None)
    check(nologin.status == 401, "WebSocket without a login refused (%d)" % nologin.status)
    wa, wb = WS(a + "; sessionId=AAAA"), WS(b + "; sessionId=BBBB")  # two browsers
    check(wa.status == 101 and wb.status == 101, "WebSockets open with the logins (%d, %d)" % (wa.status, wb.status))
    http("POST", "/dpc/auth/logout", "", a)
    ca, cb = wa.close_code(3), wb.close_code(1)
    check(ca == 4001, "logout A closes A's WebSocket (close code %s)" % ca)
    check(cb is None, "B's WebSocket stays open (%s)" % cb)
    st, _, b2 = http("POST", "/dpc/auth/change", "old=firstpass1&password=secondpass2", b)
    check(st == 200, "password changed (%d)" % st)
    cb = wb.close_code(3)
    check(cb == 4001, "password change closes B's WebSocket too (close code %s)" % cb)
    wn = WS(b2 + "; sessionId=BBBB")
    check(wn.status == 101 and wn.close_code(2) is None, "the new login's WebSocket opens and stays (%d)" % wn.status)
    st, _, _ = http("GET", "/command?plain=%3F", None, a)
    check(st == 401, "the logged-out key is refused on HTTP too (%d)" % st)
finally:
    p.kill()
sys.exit(1 if fails else 0)
