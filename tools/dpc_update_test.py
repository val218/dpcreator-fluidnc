#!/usr/bin/env python3
# DPC-UP/1 update engine on the host build (CI): staging (sha256 and
# signature checked before a file is kept), the inventory, the WebUI files
# install from a .tar (swap, /webui.old, rollback), $DPC/Update/Start refusals.
# The host build has no mbedTLS: its only "valid" signature is the test value
# hex("host-test"); the real ECDSA check runs on the board.
#
#   python3 tools/dpc_update_test.py .pio/build/linux_x86_64/program <empty dir>
import hashlib, http.client as httplib, io, json, os, re, subprocess, sys, tarfile, time, urllib.parse

prog, d = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
PORT = 18081
LFS = d + "/native_localfs"
os.makedirs(LFS, exist_ok=True)
os.makedirs(d + "/native_sd", exist_ok=True)
open(LFS + "/config.yaml", "w").write("name: upd\nboard: host\n")
open(LFS + "/index.html.gz", "wb").write(b"OLD-INDEX")
open(LFS + "/legacy.html.gz", "wb").write(b"LEGACY")
GOOD = "686f73742d74657374"  # hex("host-test")

fails = []
def check(ok, what, info=""):
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else "  " + str(info)))
    if not ok:
        fails.append(what)

def start():
    p = subprocess.Popen([prog, "-"], cwd=d, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(3)
    return p

def http(method, path, body=None, cookie=None, ctype="application/x-www-form-urlencoded"):
    c = httplib.HTTPConnection("127.0.0.1", PORT, timeout=15)
    h = {"Content-Type": ctype}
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

def multipart(fields, fname, content):
    b = "----dpcboundary7"
    out = b""
    for k, v in fields.items():
        out += f"--{b}\r\nContent-Disposition: form-data; name=\"{k}\"\r\n\r\n{v}\r\n".encode()
    out += f"--{b}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{fname}\"\r\nContent-Type: application/octet-stream\r\n\r\n".encode()
    out += content + f"\r\n--{b}--\r\n".encode()
    return out, "multipart/form-data; boundary=" + b

def cmd(c, line):
    st, data, _ = http("GET", "/command?plain=" + urllib.parse.quote(line), None, c)
    return st, data.decode(errors="replace")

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
    st, _, ck = http("POST", "/dpc/auth/login", "password=firstpass1")
    check(st == 200 and ck, "login")

    # ---- inventory
    st, data, _ = http("GET", "/dpc/inventory", None, ck)
    inv = json.loads(data) if st == 200 else {}
    check(st == 200 and inv.get("r3", {}).get("type") == 1 and inv["r3"]["hw"] == "R3-S3-8M" and inv.get("devices") == [] and
          inv.get("webui") == "-" and inv.get("webui_hw") == "webui-full" and inv.get("commissioned") is False, "GET /dpc/inventory", data)
    st, _, _ = http("GET", "/dpc/inventory", None, None)
    check(st == 401, "inventory needs the login", st)

    # ---- the update card's settings (/dpc/update/prefs)
    st, data, _ = http("GET", "/dpc/update/prefs", None, ck)
    check(st == 200 and json.loads(data) == {}, "GET /dpc/update/prefs: {} before any save", data)
    prefs = {"channel": "stable", "auto": False, "devices": ["r3", "pendant"]}
    st, data, _ = http("POST", "/dpc/update/prefs", json.dumps(prefs), ck, "application/json")
    check(st == 200 and json.loads(data).get("ok") is True, "POST /dpc/update/prefs", data)
    st, data, _ = http("GET", "/dpc/update/prefs", None, ck)
    check(st == 200 and json.loads(data) == prefs, "GET /dpc/update/prefs: what was saved", data)
    st, _, _ = http("GET", "/dpc/update/prefs", None, None)
    check(st == 401, "prefs need the login", st)
    st, _, _ = http("POST", "/dpc/update/prefs", json.dumps({"x": "y" * 2100}), ck, "application/json")
    check(st == 413, "prefs over 2 KB refused", st)
    st, _, _ = http("POST", "/dpc/update/prefs", "[1,2]", ck, "application/json")
    check(st == 400, "prefs must be a JSON object", st)
    st, data, _ = http("GET", "/dpc/update/prefs", None, ck)
    check(st == 200 and json.loads(data) == prefs, "a refused save keeps the old settings", data)
    st, data, _ = http("GET", "/dpc/update", None, ck)
    check(st == 200 and b'"how"' in data, "GET /dpc/update still answers", data)
    # ---- versions (DPC-UP/1 sections 5 and 9). The host has no program slot: a
    # version that passes ends with "USB only on this board"
    FW = re.search(r'define DPC_FW_VERSION "([^"]+)"', open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../FluidNC/src/DpcoreVersion.h")).read()).group(1)
    base_v, n = FW.split("-dpc.")
    check(inv["r3"]["fw"] == FW and "build" in inv["r3"], "inventory: fw is a DPC-UP version", inv.get("r3"))
    st, out = cmd(ck, "$DPC/Firmware/Info")
    check(" fw=%s " % FW in out, "$DPC/Firmware/Info: the same version", out)
    def update(ver):
        body, ct = multipart({}, "firmware.bin", b"\xe9" + os.urandom(3000))
        q = {"target": "host", "size": 3001, "sig": GOOD, "hw": inv["r3"]["hw"]}
        if ver is not None:
            q["ver"] = ver
        st, data, _ = http("POST", "/dpc/update?" + urllib.parse.urlencode(q), body, ck, ct)
        return st, data.decode()
    NEWER = [FW, base_v + "-dpc.%d" % (int(n) + 1), base_v + "-dpc.1000", "99.0.0"]
    OLDER = [base_v, base_v + "-dpc.0", "4.1.0", "4.0.9-dpc.99", "1.0.0"]
    for v in NEWER:
        st, out = update(v)
        check(st == 400 and "USB only" in out, "update: %s over %s accepted" % (v, FW), out)
    for v in OLDER:
        st, out = update(v)
        check(st == 400 and "DOWNGRADE_REFUSED" in out, "update: %s over %s refused" % (v, FW), out)
    for v in [None, "", "v4.1.1", "4.1", "4.1.1-rc1", "4.1.1-dpc.", "4.1.1-dpc.9x", "4.1.1-dpc.9 ", "9" * 40]:
        st, out = update(v)
        check(st == 400 and "version missing or not valid" in out, "update: version %r refused" % v, out)
    st, out = cmd(ck, "$DPC/Service/AllowDowngrade")
    check("Only over USB" in out, "AllowDowngrade refused over the network", out)
    st, out = update(OLDER[0])
    check("DOWNGRADE_REFUSED" in out, "... and changes nothing", out)

    os.makedirs(d + "/native_sd/.dpc", exist_ok=True)
    open(d + "/native_sd/.dpc/commissioned.json", "w").write("{}")
    st, data, _ = http("GET", "/dpc/inventory", None, ck)
    check(json.loads(data).get("commissioned") is True, "commissioned flag from /sd/.dpc/commissioned.json", data)
    st, out = cmd(ck, "$DPC/Inventory")
    check('"r3":{' in out, "$DPC/Inventory", out)

    # ---- staging
    img = os.urandom(70000)
    sha = hashlib.sha256(img).hexdigest()
    base = {"sha256": sha, "sig": GOOD, "dev_type": "2", "hw": "TC1-A", "version": "1.1.0"}
    def stage(fields, content=img, name="pendant-1.1.0.bin"):
        body, ct = multipart(fields, name, content)
        st, data, _ = http("POST", "/dpc/stage", body, ck, ct)
        return st, json.loads(data) if data.startswith(b"{") else data
    st, r = stage(base)
    staged = r.get("file", "") if isinstance(r, dict) else ""
    check(st == 200 and r.get("ok") and staged.endswith("pendant-1.1.0.bin"), "stage a good image", r)
    local = os.path.join(LFS, "dpc/stage/pendant-1.1.0.bin")
    check(os.path.exists(local) and open(local, "rb").read() == img, "staged in /dpc/stage")
    rec = open(local + ".dpc").read().split()
    check(rec[:4] == ["2", "TC1-A", "1.1.0", sha] and rec[4] == GOOD, "its record", rec)
    for name, f, want in [
        ("wrong sha256 refused", dict(base, sha256="00" * 32), "sha256"),
        ("wrong signature refused", dict(base, sig="11" * 40), "not signed"),
        ("bad version refused", dict(base, version="1.1"), "version"),
        ("no hw refused", dict(base, hw=""), "hw"),
        ("signature not hex/base64 refused", dict(base, sig="!!"), "not signed"),
    ]:
        st, r = stage(f, name="bad.bin")
        check(st == 400 and want in str(r) and not os.path.exists(os.path.join(LFS, "dpc/stage/bad.bin")), name, r)
    st, r = stage(base, name="../../evil.bin")
    check(st == 200 and r["file"].endswith("/dpc/stage/evil.bin") and not os.path.exists(os.path.join(d, "evil.bin")), "file name cleaned", r)

    # ---- $DPC/Update
    st, out = cmd(ck, "$DPC/Update/Start=uart1," + staged)
    check("no device port" in out, "start: no such port on the host", out)
    st, out = cmd(ck, "$DPC/Update/Start=uart1,/nope.bin")
    check("not a staged file" in out, "start: not a staged file", out)
    st, out = cmd(ck, "$DPC/Update/Start=uart1")
    check("$DPC/Update/Start=<port>" in out, "start: usage", out)
    st, out = cmd(ck, "$DPC/Update/Status")
    check("[DPC:UPD state=none" in out, "status before any update", out)
    st, out = cmd(ck, "G90")
    check("error" not in out.lower() and "being updated" not in out, "G-code allowed when no update runs", out)

    # ---- WebUI files
    def tar(files):
        bio = io.BytesIO()
        with tarfile.open(fileobj=bio, mode="w", format=tarfile.USTAR_FORMAT) as t:
            for n, c in files.items():
                ti = tarfile.TarInfo(n)
                ti.size = len(c)
                t.addfile(ti, io.BytesIO(c))
        return bio.getvalue()
    def webui(t, version="2.3.0", sig=GOOD, sha=None, hw="webui-full"):
        f = {"sha256": sha or hashlib.sha256(t).hexdigest(), "sig": sig, "version": version}
        if hw:
            f["hw"] = hw
        body, ct = multipart(f, "webui-2.3.0.tar", t)
        st, data, _ = http("POST", "/dpc/webui", body, ck, ct)
        return st, data
    t = tar({"index.html.gz": b"NEW-INDEX" * 3000, "./assets/app.js": b"JS" * 5000})
    st, data = webui(t, sig="22" * 40)
    check(st == 400 and open(LFS + "/index.html.gz", "rb").read() == b"OLD-INDEX" and not os.path.exists(LFS + "/webui.new"),
          "bad signature: nothing changed", data)
    st, data = webui(t, hw="webui-lite")
    check(st == 400 and b"this package is for webui-lite, this board takes webui-full" in data and
          open(LFS + "/index.html.gz", "rb").read() == b"OLD-INDEX", "a webui-lite package refused on an R3 build", data)
    st, data = webui(t)
    check(st == 200, "install WebUI files (webui-full)", data)
    check(open(LFS + "/index.html.gz", "rb").read() == b"NEW-INDEX" * 3000 and open(LFS + "/assets/app.js", "rb").read() == b"JS" * 5000,
          "new files in place")
    check(open(LFS + "/webui.old/index.html.gz", "rb").read() == b"OLD-INDEX", "old index kept in /webui.old")
    check(open(LFS + "/legacy.html.gz", "rb").read() == b"LEGACY", "legacy.html.gz left alone")
    check(not os.path.exists(LFS + "/webui.new"), "/webui.new removed")
    st, data, _ = http("GET", "/dpc/inventory", None, ck)
    check(json.loads(data).get("webui") == "2.3.0", "inventory: webui version", data)
    st, data = webui(tar({"index.html.gz": b"OLDER"}), version="2.2.9")
    check(st == 400 and b"DOWNGRADE_REFUSED" in data and open(LFS + "/index.html.gz", "rb").read() == b"NEW-INDEX" * 3000 and
          not os.path.exists(LFS + "/webui.new"), "an older WebUI package refused, nothing changed", data)
    st, data = webui(tar({"../x.txt": b"x"}))
    check(st == 400 and b"not allowed" in data and not os.path.exists(d + "/x.txt"), "path outside refused", data)
    st, data = webui(b"not a tar" * 100)
    check(st == 400, "not a tar refused", data)
    st, out = cmd(ck, "$DPC/WebUI/Rollback")
    check(open(LFS + "/index.html.gz", "rb").read() == b"OLD-INDEX", "rollback restores the old files", out)
    st, data, _ = http("GET", "/dpc/inventory", None, ck)
    check(json.loads(data).get("webui") == "-", "rollback: version back", data)
    st, out = cmd(ck, "$DPC/WebUI/Rollback")
    check("nothing to go back to" in out, "second rollback: nothing left", out)

    # ---- the exception, at the machine: until the next start
    p.stdin.write(b"$DPC/Service/AllowDowngrade\n")
    p.stdin.flush()
    time.sleep(1)
    st, out = update(OLDER[0])
    check("USB only on this board" in out, "after AllowDowngrade at the terminal: an older version accepted", out)
    st, out = update("v4.1.1")
    check("not valid" in out, "... but not something that is no version", out)
    p.kill()
    p.wait()
    p = start()
    st, out = update(OLDER[0])
    check("DOWNGRADE_REFUSED" in out, "refused again after a restart", out)
finally:
    p.kill()
    p.wait()

print("\n%d failed" % len(fails) if fails else "\nall checks passed")
sys.exit(1 if fails else 0)
