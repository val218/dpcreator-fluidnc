#!/usr/bin/env python3
# Who gets in without a login (T-r3-026 a, on the host build): with no password
# set, with one, after it was erased ($Auth/Clear) and after $Settings/Restore, nothing but the
# page itself and the login routes answers: not config.yaml, not the SD card, no
# command, no WebSocket, no WebDAV, no update. And no request without a login changes
# a file, though the web server reads its body before the login check answers. Telnet:
# only that it gives nothing; the host has no working telnet, try it on a board.
#
#   python3 tools/access_test.py .pio/build/linux_x86_64/program <empty dir>
import base64, http.client, os, socket, subprocess, sys, time

prog, d = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
PORT, TPORT = 18083, 18023
LFS, SDC = d + "/native_localfs", d + "/native_sd"
os.makedirs(LFS, exist_ok=True)
os.makedirs(SDC + "/.dpc", exist_ok=True)
SECRET = "SECRET-4711"
open(LFS + "/config.yaml", "w").write("name: access\nboard: %s\n" % SECRET)
open(LFS + "/index.html", "w").write("PAGE")
open(LFS + "/tools.json", "w").write(SECRET)
open(SDC + "/job.nc", "w").write("(%s)\nG21\n" % SECRET)
open(SDC + "/.dpc/tools.txt", "w").write(SECRET)
PW = "firstpass1"
fails = []

def check(ok, what, info=""):
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "  " + repr(info)[:300]))
    if not ok:
        fails.append(what)

def start():
    p = subprocess.Popen([prog, "-"], cwd=d, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(3)
    return p

def usb(p, line):
    p.stdin.write((line + "\n").encode())
    p.stdin.flush()
    time.sleep(.7)

def req(method, path, body=None, **h):
    c = http.client.HTTPConnection("127.0.0.1", PORT, timeout=10)
    try:
        c.request(method, path, body=body, headers={k.replace("_", "-"): v for k, v in h.items()})
        r = c.getresponse()
        return r.status, r.read()
    except (OSError, http.client.HTTPException) as e:
        return 0, repr(e).encode()   # closed without an answer
    finally:
        c.close()

def telnet(lines):
    out = b""
    try:
        s = socket.create_connection(("127.0.0.1", TPORT), 5)
        s.settimeout(1.5)
        for l in [None] + lines:
            if l is not None:
                s.sendall(l.encode() + b"\r\n")
            try:
                while True:
                    b = s.recv(4096)
                    if not b:
                        break
                    out += b
            except socket.timeout:
                pass
        s.close()
    except OSError as e:
        out += repr(e).encode()
    return out

UP = {"Connection": "Upgrade", "Upgrade": "websocket", "Sec_WebSocket_Version": "13", "Sec_WebSocket_Key": "dGhlIHNhbXBsZSBub25jZQ=="}
WRONG = "Basic " + base64.b64encode(b"x:wrongpass9").decode()
PROBES = [
    ("GET", "/config.yaml"), ("GET", "/config.yaml.gz"), ("GET", "/tools.json"), ("GET", "/files"), ("GET", "/files?path=/"),
    ("GET", "/upload?path=/"), ("GET", "/SD/job.nc"), ("GET", "/sd/job.nc"), ("GET", "/sd/.dpc/tools.txt"), ("GET", "/SD/.dpc/tools.txt"),
    ("GET", "/flash/config.yaml"), ("GET", "//config.yaml"), ("GET", "/./config.yaml"), ("GET", "/x.html/../config.yaml"),
    ("GET", "/config.yaml?x=.html"), ("GET", "/config.yaml%00.html"), ("GET", "/sd/job.nc?.html"), ("GET", "/%73d/job.nc"),
    ("HEAD", "/config.yaml"), ("GET", "/command?plain=%24CD"), ("GET", "/command?plain=%24SD%2FShow%3Djob.nc"), ("GET", "/command_silent?plain=%24X"),
    ("GET", "/command?plain=%24Auth%2FSet%3Dhackhack1"), ("GET", "/trace"), ("GET", "/restart_reload"), ("GET", "/dpc/auth/key"),
    ("GET", "/dpc/inventory"), ("GET", "/dpc/update"), ("GET", "/dpc/update/prefs"), ("GET", "/dpc/viz"), ("POST", "/dpc/update?target=host&size=1&sig=00&ver=9.9.9"),
    ("POST", "/dpc/stage"), ("POST", "/dpc/webui"), ("POST", "/files"), ("POST", "/upload"), ("POST", "/updatefw"), ("GET", "/updatefw"),
    ("PROPFIND", "/flash/"), ("PROPFIND", "/sd/"), ("GET", "/flash/tools.json"), ("PUT", "/sd/evil.nc"), ("PUT", "/flash/config.yaml"),
    ("DELETE", "/sd/job.nc"), ("MKCOL", "/sd/evil"), ("MOVE", "/sd/job.nc"), ("COPY", "/sd/job.nc"), ("OPTIONS", "/sd/"),
]

def snapshot():
    out = {}
    for top in (LFS, SDC):
        for base, _, names in os.walk(top):
            for n in names:
                f = os.path.join(base, n)
                out[f[len(d):]] = open(f, "rb").read()
        for base, dirs, _ in os.walk(top):
            for n in dirs:
                out[os.path.join(base, n)[len(d):] + "/"] = b""
    return out

def form(name, content, path="/"):
    b = "----x9"
    out = "".join('--%s\r\nContent-Disposition: form-data; name="%s"\r\n\r\n%s\r\n' % (b, k, v) for k, v in (("path", path), (path + name + "S", len(content))))
    out += '--%s\r\nContent-Disposition: form-data; name="myfile[]"; filename="%s"\r\nContent-Type: application/octet-stream\r\n\r\n%s\r\n--%s--\r\n' % (b, path + name, content, b)
    return out.encode(), {"Content_Type": "multipart/form-data; boundary=" + b}

# A request's body reaches a handler before the login check has answered: every
# request that carries one, small and in many pieces (LoginGate, WebUIServer.cpp)
def writes(**h):
    for size in (4, 60000):
        x = "E" * size
        for m, u in (("PUT", "/flash/config.yaml"), ("PUT", "/sd/job.nc"), ("PUT", "/sd/evil.nc"), ("PUT", "/flash/evil.html"), ("PUT", "/flash/index.html")):
            req(m, u, x.encode(), **h)
        for u, n in (("/upload", "evil.nc"), ("/upload", "job.nc"), ("/files", "tools.json"), ("/files", "config.yaml"), ("/files?path=/", "evil.nc")):
            b, t = form(n, x)
            req("POST", u, b, **t, **h)
        b, t = form("evil.bin", "\xe9" + x)
        for u in ("/dpc/update?target=host&size=%d&sig=00&ver=99.0.0" % (size + 1), "/dpc/stage", "/dpc/webui", "/updatefw"):
            req("POST", u, b, **t, **h)
        req("POST", "/dpc/update/prefs", b'{"evil":1}', Content_Type="application/json", **h)
    time.sleep(.5)

def closed(when, password_set):
    leaks = []
    before = snapshot()
    for m, path in PROBES:
        for h in ({}, {"Authorization": WRONG}, {"X_DPC_Key": "0" * 48}, {"Cookie": "dpc_key=" + "0" * 48}):
            if len(h) and m not in ("GET", "PROPFIND"):
                continue
            if h.get("Authorization") and password_set and path != "/config.yaml":
                continue   # each wrong password counts towards the lock-out
            st, b = req(m, path, b"x" if m in ("PUT", "POST") else None, **h)
            if path == "/dpc/auth/key" and b.startswith(b'{"set":') and b'"ok":false' in b:
                continue   # answered by GET /dpc/auth: only says whether a password is set
            if SECRET.encode() in b or 200 <= st < 400:
                leaks.append((m, path, h, st, b[:60]))
    check(not leaks, when + ": %d addresses, nothing without a login" % len(PROBES), leaks)
    st, b = req("GET", "/", **UP)
    check(st == 401, when + ": WebSocket refused", (st, b))
    st, b = req("GET", "/")
    check(st == 200 and SECRET.encode() not in b, when + ": the page itself opens", (st, b))
    t = telnet(["$CD"])
    check(SECRET.encode() not in t and b"<Idle" not in t and b"<Alarm" not in t, when + ": telnet gives nothing", t)
    writes()
    writes(X_DPC_Key="0" * 48)
    after = snapshot()
    check(before == after, when + ": no file changed, added or removed", sorted(k for k in set(before) | set(after) if before.get(k) != after.get(k)))

p = start()
usb(p, "$HTTP/Port=%d" % PORT)
usb(p, "$Telnet/Port=%d" % TPORT)
usb(p, "$Telnet/Enable=ON")
p.kill(); p.wait()
p = start()
try:
    st, b = req("GET", "/dpc/auth")
    check(b'"set":false' in b, "a new controller: no password", b)
    closed("no password", False)
    usb(p, "$Auth/Set=" + PW)
    st, b = req("GET", "/dpc/auth")
    check(b'"set":true' in b, "set over USB", b)
    KEY = {"Authorization": "Basic " + base64.b64encode(b"x:" + PW.encode()).decode()}
    st, b = req("GET", "/config.yaml", **KEY)
    check(st == 200 and SECRET.encode() in b, "control: with the password config.yaml comes", (st, b))
    big = b"G1 X1\n" * 20000
    st, b = req("PUT", "/sd/good.nc", big, **KEY)
    check(200 <= st < 300 and open(SDC + "/good.nc", "rb").read() == big, "control: with the password a PUT writes the file", (st, b))
    # (the host's file system can't tell the free space of a new file, so an upload
    # over an old one ends with the old one gone: enough to see it had been let in)
    b, h = form("good.nc", "G21\n" * 9000)
    st, b = req("POST", "/upload", b, **h, **KEY)
    check(not os.path.exists(SDC + "/good.nc") or open(SDC + "/good.nc", "rb").read() == b"G21\n" * 9000, "control: with the password an upload replaces the file", (st, b))
    st, b = req("POST", "/dpc/auth/setup", "password=hackhack1", Content_Type="application/x-www-form-urlencoded")
    check(st == 409, "a second first password refused", (st, b))
    closed("password set", True)
    for r in ("$Settings/Restore=settings", "$Settings/Restore=*"):
        usb(p, r)
        usb(p, "$HTTP/Port=%d" % PORT)
        usb(p, "$Telnet/Port=%d" % TPORT)
        p.kill(); p.wait()
        p = start()
        st, b = req("GET", "/dpc/auth")
        check(b'"set":true' in b, "after %s: the password stays" % r, b)
        closed("after " + r, True)
    # $Auth/Clear works only from the board's own USB port; on the host the same
    # by hand: it erases this storage
    p.kill(); p.wait()
    for n in os.listdir(d + "/native_nvs"):
        if n.startswith("dpcauth."):
            os.remove(d + "/native_nvs/" + n)
    p = start()
    st, b = req("GET", "/dpc/auth")
    check(b'"set":false' in b, "the password erased, as $Auth/Clear does", b)
    closed("after the password was erased", False)
finally:
    p.kill(); p.wait()
print("\n%d failed" % len(fails) if fails else "\nall checks passed")
sys.exit(1 if fails else 0)
