#!/usr/bin/env python3
"""Proof that a built firmware cannot start a radio (T-r3-029).

    no_radio_check.py firmware.elf firmware.map [firmware.bin]
    no_radio_check.py --radio-expected link.elf link.map     # control: must find them

Wi-Fi, Bluetooth and ESP-NOW on the ESP32-S3 only work after the radio's own
start and calibration code has run (esp_phy_enable, register_chipv7_phy).
Espressif delivers it as closed libraries. This looks into the linked program:

1. no function of the Wi-Fi driver, the Bluetooth controller, ESP-NOW or the
   radio calibration is in it;
2. none of the code of those libraries is in it (map file);
3. Arduino's own network update (UDP 3232, no password) is not in it;
4. with the .bin: it was made from exactly this .elf (the checksum the
   build stores in the app description).

What is not in the program cannot run: not after a reset to defaults, a crash
loop, or with settings saved by an older firmware.
"""
import hashlib
import re
import struct
import sys

# What any use of the radio needs
MUST_NOT = [
    "esp_wifi_init", "esp_wifi_init_internal", "esp_wifi_start", "esp_wifi_set_mode", "esp_wifi_connect", "esp_wifi_scan_start",
    "esp_phy_enable", "esp_phy_enable_wrapper", "esp_phy_load_cal_and_init", "register_chipv7_phy", "register_chipv7_phy_init_param",
    "esp_phy_common_clock_enable", "esp_wifi_bt_power_domain_on",
    "esp_bt_controller_init", "esp_bt_controller_enable", "esp_now_init", "esp_now_send", "nimble_port_init", "esp_bluedroid_init",
]
FAMILIES = re.compile(r"^(esp_wifi_|esp_phy_|esp_bt_|esp_ble_|esp_now_|esp_coex_|esp_supplicant_|esp_mesh_|esp_smartconfig_|ieee80211_|ieee802154_|register_chipv7|"
                      r"phy_|btdm_|r_ble|r_lld|r_llm|coex_|wDev_|lmac|ppTask|ppTx|pp_|wpa_|wifi_|hostap|nimble_)")
# Names that look like it and are not radio code
# (Ethernet chips have a "phy" too)
HARMLESS = re.compile(r"^phy_(ksz8851|w5500|dm9051|handle|configure_pin|802_3|spinlock$)")
LIBS = ["phy", "net80211", "pp", "core", "btdm_app", "ble_app", "bt", "btbb", "coexist", "esp_coex", "esp_phy", "esp_wifi", "espnow", "mesh",
        "smartconfig", "wapi", "wpa_supplicant", "ieee802154", "WiFi", "BLE", "BluetoothSerial", "ArduinoOTA"]
OTA = re.compile(r"ArduinoOTAClass")


# Looked at by hand (IDF 5.5.4): bytes that come along with every build and do nothing with a radio
LEFTOVER = {
    ("esp_wifi", "wifi_init.c.obj"): 110,  # sets the log level of the word "wifi", and an event's name
    ("esp_phy", "phy_override.c.obj"): 5,  # an empty function (-u include_esp_phy_override)
}
EMPTY = {"esp_coex_adapter_register", "coex_pre_init"}


def elf_symbols(data):
    """Defined functions and objects with a size, from the symbol table"""
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        sys.exit("not a 32-bit little-endian ELF")
    shoff, = struct.unpack_from("<I", data, 32)
    shentsize, shnum = struct.unpack_from("<HH", data, 46)
    sec = [struct.unpack_from("<10I", data, shoff + i * shentsize) for i in range(shnum)]
    out = {}
    for s in sec:
        if s[1] != 2:  # SHT_SYMTAB
            continue
        stroff = sec[s[6]][4]
        for off in range(s[4], s[4] + s[5], 16):
            name, value, size, info, _other, shndx = struct.unpack_from("<IIIBBH", data, off)
            if shndx == 0 or (info & 15) not in (1, 2) or not size:
                continue
            end = data.index(b"\0", stroff + name)
            out[data[stroff + name:end].decode("latin1")] = ("func" if (info & 15) == 2 else "data", value, size)
    if len(out) < 5000:
        sys.exit(f"only {len(out)} symbols: the ELF is stripped, it proves nothing")
    return out


IN_CHIP = re.compile(r"^\.(iram0|dram0|flash|rtc|noinit|ext_ram)")
PIECE = re.compile(r"^ \S*\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+\S*?lib([\w+-]+)\.a\(([^)]*)\)")


def map_libs(path):
    """{archive: {member: bytes}}: what the linker put into the program. An archive it only
    looked into, and whose code it threw away again (--gc-sections), is not listed."""
    used, on, out, carry = {}, False, "", ""
    with open(path, errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("Linker script and memory map"):
                on = True
            if not on:
                continue
            m = re.match(r"^(\.\S+)", line)
            if m:
                out = m.group(1)
            if not IN_CHIP.match(out):
                continue
            if re.match(r"^ \S+$", line):  # a long section name: its numbers are on the next line
                carry = line
                continue
            m = PIECE.match(carry + line if carry else line)
            carry = ""
            if m and int(m.group(1), 16):
                d = used.setdefault(m.group(2), {})
                d[m.group(3)] = d.get(m.group(3), 0) + int(m.group(1), 16)
    if len(used) < 10:
        sys.exit("no list of the linked pieces in the map file: it proves nothing")
    return used


def main():
    args = sys.argv[1:]
    expected = "--radio-expected" in args
    args = [a for a in args if not a.startswith("--")]
    if len(args) < 2:
        sys.exit(__doc__)
    elf = open(args[0], "rb").read()
    sym = elf_symbols(elf)
    libs = map_libs(args[1])

    need = [n for n in MUST_NOT if n in sym]
    fam = sorted(n for n in sym if FAMILIES.match(n) and not HARMLESS.match(n))
    # The chip's own ROM holds helper functions for a radio driver, in every
    # ESP32-S3. The linker script gives them names; no code of them is in the file.
    rom = [n for n in fam if 0x40000000 <= sym[n][1] < 0x40060000]
    # esp32/esp32s3/no_wifi.cpp: empty, "return 0"
    ours = [n for n in fam if n in EMPTY and sym[n][2] <= 16]
    fam = [n for n in fam if n not in rom and n not in ours]
    ota = [n for n in sym if OTA.search(n)]
    left, lib = 0, {}
    for x in LIBS:
        for member, size in libs.get(x, {}).items():
            if size <= LEFTOVER.get((x, member), 0):
                left += size
            else:
                lib[x] = lib.get(x, 0) + size
    funcs = [n for n in fam if sym[n][0] == "func"]

    print(f"{args[0]}: {len(sym)} symbols")
    print(f"  radio start and calibration functions: {len(need)}" + (f"  ({', '.join(need[:6])} ...)" if need else ""))
    print(f"  functions and tables of the radio drivers: {len(fam)}, of these functions: {len(funcs)}")
    print(f"  bytes from the radio libraries: {sum(lib.values())}" + (f"  ({', '.join(f'{k} {v}' for k, v in lib.items())})" if lib else ""))
    print(f"  (left out of the count: {left} bytes known to do nothing with a radio, see LEFTOVER; names of ROM helpers of the chip: {len(rom)};"
          f" our empty stand-ins: {len(ours)})")
    print(f"  Arduino network update: {'IN THE PROGRAM' if ota else 'not in it'}")

    if expected:
        ok = len(need) >= 8 and len(funcs) > 300 and len(lib) >= 5
        print("Control: this check finds a radio when there is one" if ok else "FAIL: this build has a radio and the check did not find it")
        return 0 if ok else 1

    bad = bool(need or fam or ota or lib)
    if bad:
        for n in (need + fam)[:40]:
            print("    ", *([n] + list(map(str, sym[n]))))
        for k, v in lib.items():
            print("    ", k, v, "bytes", list(libs[k])[:8])
    if len(args) > 2:
        b = open(args[2], "rb").read()
        if struct.unpack_from("<I", b, 32)[0] != 0xABCD5432:
            print("  .bin: no app description"); bad = True
        elif b[32 + 144:32 + 176] != hashlib.sha256(elf).digest():
            print("  .bin: NOT made from this .elf"); bad = True
        else:
            print(f"  .bin made from this .elf; sha256 {hashlib.sha256(b).hexdigest()}")
    print("FAIL: radio code or an open update door in the firmware" if bad else "PASS: no radio code in this firmware")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
