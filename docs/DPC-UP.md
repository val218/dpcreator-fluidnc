# dpCREATOR Shared Update Protocol — v1 (DPC-UP/1)

The shared contract. Copy this file unchanged into every repo as `docs/DPC-UP.md`. Any
change to it is a new protocol version, and devices report which versions they speak.

Used by:
- R3 firmware (sender)
- Link (sender)
- SmartTabUI pendant (receiver)
- IO16 (receiver)
- recovery app (receiver)
- WebUI (drives the R3)
- shop (produces the manifest and the images)

Changes from the first draft (2026-12-05):
- **Signature:** ECDSA P-256, the key the R3 already uses. Not Ed25519.
- **Signed message:** also covers `hw`, the image class (§5). The UPD_BEGIN/END payloads changed to
  match (§3.1).
- **Version order:** defined here (§9). It is not semver precedence.
- **Frame size:** the largest frame is stated (§3).
- **Timers:** the update-mode timers run around erase and flash write (§2, §3).

---

## 1. Device identity — HELLO

Every UART device answers HELLO in **both** normal mode (text) and update mode (binary).

### 1.1 Text form (normal operation, on the existing line-based link)

R3 → device. One line, sent at boot, when the device reconnects, and when the WebUI asks:
```
[DPC:HELLO?]
```
Device → R3 (one line):
```
[DPC:HELLO type=2 hw=TC1-A board=rev2 fw=1.4.2 proto=1 mode=app id=A1B2C3D4E5F6 rec=1.0.0 maxblk=4096]
```
Fields are `key=value`, in any order, with no spaces in values:

| key | meaning |
|---|---|
| `type` | dev_type (1 R3, 2 pendant, 3 IO16, 4 Link, 5 MPG, 6 HMI) |
| `hw` | image class: which firmware images this device takes (`TC1-A`; R3: `R3-S3-8M` / `R3-S3-16M`; IO16: its hw string). Compiled into the device firmware and signed into every image (§5). Not a board revision. |
| `board` | optional: board revision, for display only |
| `fw` | running firmware version (§9) |
| `proto` | highest DPC-UP version supported |
| `mode` | `app` or `recovery` |
| `id` | chip ID (eFuse MAC, 12 hex). Also the licence and registration ID. |
| `rec` | recovery app version (`-` if none) |
| `maxblk` | largest UPD_DATA data block accepted, in bytes (≤ 4096) |
| `role` | IO16 only: `master` / `slave` |

Both sides ignore lines that do not start with `[DPC:`, so this stays compatible with the
existing pendant and expander traffic. A device ignores `[DPC:` lines it does not know.

### 1.2 Binary form
`HELLO_REQ` / `HELLO_RSP` frames (§3) carry the same fields as a `key=value` string payload.
A device in **recovery mode** only speaks binary. The R3 tries binary HELLO when text HELLO
gets no answer within 500 ms, up to 3 tries.

---

## 2. Entering update mode

1. The R3 checks the preconditions (§7).
2. The R3 takes the UART away from FluidNC's normal channel handling: no status reports and
   no commands are forwarded.
3. R3 → device: `[DPC:UPDATE?]`
4. Device → R3: `[DPC:UPDATE OK proto=1]` or `[DPC:UPDATE NO reason=busy]`
5. Both switch to binary framing at the **same baud rate**. The device shows "Updating — do
   not unplug".
6. **Idle timeout.** In update mode the device counts the time since the last valid frame.
   - The time it spends erasing (UPD_BEGIN) or writing and verifying (UPD_DATA, UPD_END)
     does not count: the timer restarts when it sends that frame's ACK.
   - After **30 s** of silence it leaves update mode. Before UPD_BEGIN it returns to normal
     operation. After UPD_BEGIN it aborts the update and keeps the old firmware.

A device in recovery mode is already binary: skip steps 3–5.

---

## 3. Framing

- Encoding: **COBS**, each frame terminated by `0x00`.
- Decoded frame layout (little endian):

```
+------+-----+--------+---------+-------+
| type | seq | len    | payload | crc32 |
| u8   | u16 | u16    | len B   | u32   |
+------+-----+--------+---------+-------+
crc32 = CRC-32/ISO-HDLC (zlib) over type..payload
```
- **Largest frame.** The largest payload is UPD_DATA: 4 + maxblk bytes. The largest decoded
  frame is therefore 1 + 2 + 2 + 4 + 4096 + 4 = **4109 bytes**. COBS adds at most one byte
  per 254, plus the terminating 0x00, so the largest encoded frame is **4127 bytes**. Size
  receive buffers for that.
- `seq`: the sender increments it for each request. A response echoes the request's `seq`.
  A repeated request (same `seq`) gets the same answer again and is not applied twice.
- A bad CRC or bad COBS frame is dropped silently; the sender retries on timeout.
- Stop-and-wait: one request in flight at a time.
- Response timeouts:
  - UPD_BEGIN: 30 s, because it erases the slot.
  - UPD_END: 10 s.
  - Every other request: 1000 ms.
  - After 5 retries the sender aborts.

### 3.1 Frame types

| type | name | dir | payload |
|---|---|---|---|
| 0x01 | HELLO_REQ | R3→dev | — |
| 0x02 | HELLO_RSP | dev→R3 | key=value string (§1.1) |
| 0x10 | UPD_BEGIN | R3→dev | `size u32, sha256[32], block u16, target u8, dev_type u8, hw str, version str` (each str NUL-terminated, ≤ 31 chars) |
| 0x11 | UPD_BEGIN_ACK | dev→R3 | `status u8, resume_offset u32` |
| 0x12 | UPD_DATA | R3→dev | `offset u32, data[]` |
| 0x13 | UPD_DATA_ACK | dev→R3 | `status u8, next_offset u32` |
| 0x14 | UPD_END | R3→dev | `sig_len u8, sig[sig_len]` (ECDSA P-256, DER, ≤ 72 bytes) |
| 0x15 | UPD_END_ACK | dev→R3 | `status u8` |
| 0x16 | UPD_ABORT | either | `status u8` |
| 0x17 | REBOOT | R3→dev | `boot u8` (0 = new app, 1 = recovery) |
| 0x18 | LOG | dev→R3 | text, optional, for diagnostics |

`target`:
- 0 = application (OTA slot).
- 1 = recovery app. Only with an explicit WebUI "service" action, never automatic.

At UPD_BEGIN the device checks `dev_type` and `hw` against its own values. A mismatch
answers `WRONG_DEVICE` before anything is erased. The signature (§5) covers both fields, so
they cannot be changed in transit.

### 3.2 Status codes
| code | meaning |
|---|---|
| 0 | OK |
| 1 | BUSY |
| 2 | BAD_SIZE (larger than the slot) |
| 3 | BAD_OFFSET (the device answers with the expected next_offset) |
| 4 | FLASH_ERROR |
| 5 | HASH_MISMATCH |
| 6 | SIG_INVALID |
| 7 | WRONG_DEVICE (dev_type / hw mismatch, or an ESP32 image whose `esp_app_desc_t.project_name` is not this product) |
| 8 | DOWNGRADE_REFUSED (unless allowed, §5) |
| 9 | NOT_IN_UPDATE_MODE |
| 10 | INTERNAL |

### 3.3 Resume
`UPD_BEGIN_ACK.resume_offset` is greater than 0 when the device already holds a partial image
with the **same sha256** (kept in RAM or NVS). The sender continues from there. Otherwise it
is 0.

---

## 4. Transfer sequence

```
R3                                   Device
 |-- [DPC:UPDATE?] ------------------->|
 |<-------------- [DPC:UPDATE OK] -----|
 |-- UPD_BEGIN(size,sha,type,hw,ver)---->|  device: check type/hw/size/version,   
 |                                     |  erase the OTA slot (esp_ota_begin with size)
 |<------- UPD_BEGIN_ACK(OK, 0) -------|
 |-- UPD_DATA(0, 4096 B) ------------->|  write, running SHA-256
 |<------- UPD_DATA_ACK(OK, 4096) -----|
 |   ... repeat ...                    |
 |-- UPD_END(signature) -------------->|  check sha256 == BEGIN.sha, verify the signature
 |                                     |  (§5), check the app description, set the boot partition
 |<------- UPD_END_ACK(OK) ------------|
 |-- REBOOT(0) ----------------------->|
 |   ... device boots the new app, runs its self-test, marks it valid ...
 |-- [DPC:HELLO?] -------------------->|
 |<-- [DPC:HELLO ... fw=NEW] ----------|  R3 reports success to the WebUI
```
The R3 reports success **only** after HELLO shows the new version. If the old version
answers, a rollback happened: it reports "update failed, old firmware restored".

Expected time at 1 Mbaud with 4 KB blocks: a 1 MB image takes about 20–40 s. Flash erase
takes most of that.

---

## 5. Signature

- Algorithm: **ECDSA P-256 over SHA-256**. Signatures are DER-encoded. This is the key pair
  the R3 already uses (`tools/fw_key.sh`, public half in `FwUpdateKey.h`, private half only
  in the GitHub secret `DPC_FW_SIGN_KEY` and an offline copy).
- Library: mbedTLS (`mbedtls_pk_verify`), already in every ESP-IDF / Arduino-ESP32 build.
  The STM32 IO16 can use micro-ecc (BSD) or the same mbedTLS.
- Signed message:
  ```
  msg = "DPC1"                       4 bytes, ASCII
     || dev_type                     1 byte
     || hw      || 0x00              ASCII, NUL-terminated: the image class the
                                     image was built for (R3-S3-8M, R3-S3-16M, TC1-A, ...)
     || sha256(image)                32 bytes
     || version || 0x00              ASCII as in the manifest, NUL-terminated
  signature = ECDSA_P256_sign(private_key, SHA-256(msg))
  ```
  Example: dev_type 2, hw `TC1-A`, version `1.5.0` gives a message of
  4 + 1 + 6 + 32 + 6 = 49 bytes.
- **Two key slots.** Each device has the public key(s) compiled in: slot 0 current, slot 1
  next. A signature valid under either is accepted, so the key can be rotated later.
- The device rejects:
  - a bad signature (SIG_INVALID);
  - a dev_type or hw mismatch (WRONG_DEVICE);
  - a version older than the one running (DOWNGRADE_REFUSED). The only exception is a
    downgrade allowed with the USB service command (`$DPC/Service/AllowDowngrade` on the R3,
    once, until the next reboot).
- **Legacy R3 images.** R3 firmware released before DPC-UP checks a signature over
  `sha256(file)` only (`firmware.bin.sig`). Until no such units are left, the manifest item
  for dev_type 1 also carries `sig_legacy` (§6), and the WebUI uses it when the R3 does not
  report `proto=1`.

---

## 6. Manifest (served by dpcreator.eu, also inside offline packages)

`https://dpcreator.eu/updates/<channel>/manifest.json`. Channels: `stable`, `beta`, `rnd`.

```json
{
  "format": 1,
  "channel": "stable",
  "published": "2026-12-05T18:00:00Z",
  "items": [
    {
      "dev_type": 1,
      "name": "R3 firmware",
      "hw": "R3-S3-16M",
      "boards": ["v4.0.3", "v4.0.4"],
      "version": "4.1.1-dpc.14",
      "file": "r3-4.1.1-dpc.14.bin",
      "size": 2456320,
      "sha256": "…hex…",
      "sig": "…hex DER, §5…",
      "sig_legacy": "…hex DER over sha256(file), for R3 firmware without proto=1…",
      "requires": {},
      "notes": "S-curve tuning, E-stop GPIO46"
    },
    {
      "dev_type": 2,
      "name": "SmartTabUI pendant",
      "hw": "TC1-A",
      "version": "1.5.0",
      "file": "pendant-1.5.0.bin",
      "size": 640000,
      "sha256": "…",
      "sig": "…",
      "requires": { "1": ">=4.1.1-dpc.14" },
      "notes": "Network screen, QR code"
    },
    {
      "dev_type": 0,
      "name": "WebUI",
      "hw": "webui-full",
      "version": "2.3.0",
      "file": "webui-2.3.0.tar",
      "size": 812000,
      "sha256": "…",
      "sig": "…",
      "requires": { "1": ">=4.1.1-dpc.14" }
    }
  ],
  "manifest_sig": "…hex DER ECDSA P-256 over SHA-256 of the canonical JSON of everything except manifest_sig…"
}
```
- `dev_type 0` = WebUI files, a signed `.tar` installed to the controller's file system. Two packages,
  each taken only by its own builds (the hw is signed): `hw` `webui-full` for ESP32-S3 builds (R3,
  Link), `webui-lite` for WROOM-32 builds. The controller reports which one it takes in its inventory
  (`webui_hw`).
- `hw` must match the device's HELLO `hw` exactly (the image class, the same string that is signed). `boards` is optional and for display only.
- `requires`: the keys are dev_types; the values are `>=<version>` (§9).
  - The WebUI refuses to offer an item whose requirements are not met **after** the earlier
    steps of the same update run.
- **Canonical JSON** for `manifest_sig`: the manifest without the `manifest_sig` key,
  serialised with keys sorted, no whitespace, UTF-8, numbers as written. The shop's package
  builder and every verifier use the same routine.

---

## 7. Preconditions (checked by the sender before `[DPC:UPDATE?]`)

- **Machine state:**
  - `Idle` (not Run, Hold, Jog, Homing, or an alarm during motion);
  - no job loaded or running;
  - no job-recovery record pending, or the user confirmed discarding it.
- **Outputs:** spindle and laser off. The IO16 outputs go to their safe state; the IO16 does
  this itself on entering update mode.
- **Pendant:** not while the pendant is jogging. The pendant refuses with BUSY.
- **Image:** stored completely on the sender (R3 LittleFS or SD), with its sha256 **and its
  signature** checked **before** starting.

## 8. Offline package `.dpcpkg`

A plain ZIP:
```
manifest.json        (same format, channel "offline")
<files listed in the manifest>
```
The signatures inside the manifest make the package self-verifying. The WebUI accepts it by
file drop, and the R3 can also find it at `/sd/update.dpcpkg`.

## 9. Versions

- **Format:** `MAJOR.MINOR.PATCH`, optionally followed by `-dpc.N` (the R3's
  `<FluidNC version>-dpc.<n>`, e.g. `4.1.1-dpc.14`).
- **Order:** compare MAJOR, MINOR, PATCH, then N numerically; a missing `-dpc.N` counts as
  N = 0. So:
  - `4.1.1` < `4.1.1-dpc.1` < `4.1.1-dpc.14` < `4.1.2`.
  - This is **not** semver precedence, where a `-` suffix would sort *before* `4.1.1`. Do not
    use a semver library for it.
- **Anything else** (any other suffix, missing parts) is not a valid version: the device and
  the WebUI refuse it.
- **`requires` values** only use `>=` with one version.
- **DPC-UP itself** is `proto=1`. A sender never uses a feature above the device's reported
  `proto`.
