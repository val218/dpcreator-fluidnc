#!/usr/bin/env python3
"""Sign an R3 firmware file for network updates (DPC-UP/1 section 5, contracts/dpc-up.md
in val218/dpCREATOR-contracts):

  tools/dpc_sign.py <private key pem> <firmware.bin> [more files...]

  <file>.sig      hex DER, ECDSA P-256 / SHA-256 over
                  "DPC1" 0x01 hw 0x00 sha256(file) version 0x00
  <file>.sha256   hex
  <file>.json     dev_type, hw, version, size, sha256, sig: a manifest item's fields

hw and version are read from the file itself (the marker in FwUpdate.cpp). Each
signature is checked with the public key the firmware carries (FwUpdateKey.h).

  --test-set      also <file>.update-test.json for the board test of T-r3-025: a
                  signature in the old form and one for an older version; the R3
                  must refuse both. Never for a release."""
import hashlib, json, os, re, subprocess, sys, tempfile

args = [a for a in sys.argv[1:] if a != "--test-set"]
test_set = "--test-set" in sys.argv
if len(args) < 2:
    sys.exit(__doc__)
key, files = args[0], args[1:]
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def openssl(*a, data=b""):
    with tempfile.NamedTemporaryFile() as f:
        f.write(data)
        f.flush()
        return subprocess.run(["openssl", "dgst", "-sha256", *a, f.name], check=True, stdout=subprocess.PIPE).stdout


def message(hw, version, sha):
    return b"DPC1\x01" + hw.encode() + b"\0" + sha + version.encode() + b"\0"


def public_key():
    text = open(os.path.join(ROOT, "FluidNC/src/FwUpdateKey.h")).read()
    pem = re.search(r"-----BEGIN PUBLIC KEY-----.*?-----END PUBLIC KEY-----", text, re.S).group(0)
    b64 = re.sub(r'\\n|["\\\s]', "", pem.replace("-----BEGIN PUBLIC KEY-----", "").replace("-----END PUBLIC KEY-----", ""))
    return "-----BEGIN PUBLIC KEY-----\n" + "\n".join(b64[i:i + 64] for i in range(0, len(b64), 64)) + "\n-----END PUBLIC KEY-----\n"


def marker(data, path):
    m = set(re.findall(rb"DPC-HW=([A-Za-z0-9.-]{1,31});DPC-FW=(\d+\.\d+\.\d+(?:-dpc\.\d+)?);", data))
    if len(m) != 1:
        sys.exit("%s: hw and version not found in the file (%d markers)" % (path, len(m)))
    hw, version = m.pop()
    return hw.decode(), version.decode()


with tempfile.TemporaryDirectory() as tmp:
    pub = os.environ.get("DPC_SIGN_PUBLIC")  # tests only: a test key's public half
    if not pub:
        pub = os.path.join(tmp, "pub.pem")
        open(pub, "w").write(public_key())
    for path in files:
        data = open(path, "rb").read()
        sha = hashlib.sha256(data).digest()
        hw, version = marker(data, path)
        msg = message(hw, version, sha)
        sig = openssl("-sign", key, data=msg)
        sf = os.path.join(tmp, "sig")
        open(sf, "wb").write(sig)
        openssl("-verify", pub, "-signature", sf, data=msg)  # raises when it does not fit
        open(path + ".sig", "w").write(sig.hex())
        open(path + ".sha256", "w").write(sha.hex())
        item = {"dev_type": 1, "hw": hw, "version": version, "size": len(data), "sha256": sha.hex(), "sig": sig.hex()}
        json.dump(item, open(path + ".json", "w"), indent=1)
        print("%s: %s %s signed" % (path, hw, version))
        if test_set:
            old = re.sub(r"\d+$", "0", version) if "-dpc." in version else "0.0.1"
            json.dump(dict(item, old_form_sig=openssl("-sign", key, data=data).hex(), older_version=old,
                           older_sig=openssl("-sign", key, data=message(hw, old, sha)).hex()),
                      open(path + ".update-test.json", "w"), indent=1)
