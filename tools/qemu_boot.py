#!/usr/bin/env python3
"""Start the built R3 firmware in Espressif's QEMU with configs that have no network section.

    qemu_boot.py qemu-system-xtensa r3-16m-merged-flash.bin dpcreator_r3_1_w5500.yaml

Shows that the start-up reaches the Ethernet chip's own pins and does not crash.
There is no W5500 in the emulator: no connection is tested here, that needs a board.
"""
import os
import re
import subprocess
import sys
import tempfile
import time

from littlefs import LittleFS

FS_AT, BLOCK = 0x610000, 4096
KEEP = re.compile(r"ethernet|network|wi-?fi|configuration|cs_pin|w5500|SPI |crash|guru|panic|backtrace|http started|abort|rst:|name:|assert|"
                  r"no usable|own pins", re.I)
CRASH = re.compile(r"Guru Meditation|abort\(\) was called|assert failed|Backtrace:|Stack canary", re.I)


def section_out(yaml, name):
    """the config without one top-level section"""
    out, skip = [], False
    for line in yaml.splitlines(True):
        if re.match(r"^\S", line):
            skip = line.startswith(name + ":")
        if not skip:
            out.append(line)
    return "".join(out)


def run(qemu, flash, title, config, seconds=40):
    data = bytearray(flash)
    data += b"\xff" * (16 * 1024 * 1024 - len(data))
    if config is not None:
        fs = LittleFS(block_size=BLOCK, block_count=0x1E0000 // BLOCK, prog_size=256, read_size=256, name_max=64)
        with fs.open("config.yaml", "w") as f:
            f.write(config)
        img = bytes(fs.context.buffer)
        data[FS_AT:FS_AT + len(img)] = img
    with tempfile.TemporaryDirectory() as d:
        open(d + "/flash.bin", "wb").write(data)
        log = open(d + "/log", "wb")
        p = subprocess.Popen([qemu, "-nographic", "-machine", "esp32s3", "-m", "8M", "-drive", f"file={d}/flash.bin,if=mtd,format=raw",
                              "-global", "driver=ssi_psram,property=is_octal,value=true", "-serial", f"file:{d}/uart0", "-serial", f"file:{d}/uart1", "-serial", f"file:{d}/uart2", "-monitor", "none", "-d", "guest_errors,unimp", "-D", f"{d}/qemu"],
                             stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        time.sleep(seconds)
        p.kill()
        p.wait()
        rd = lambda n: open(f"{d}/{n}", "rb").read().decode("latin1") if os.path.exists(f"{d}/{n}") else ""
        print("  sizes:", {n: len(rd(n)) for n in ("log", "uart0", "uart1", "uart2", "qemu")})
        print("\n".join("  qemu: " + x[:160] for x in rd("qemu").splitlines()[:15]))
        text = rd("log") + rd("uart0") + rd("uart1") + rd("uart2")
    print(f"== {title}")
    lines = [x.strip() for x in text.splitlines()]
    for x in [x for x in lines if KEEP.search(x)][:60]:
        print("   ", x[:200])
    print(f"RESULT {title}: {len(lines)} lines, crash: {'YES' if CRASH.search(text) else 'no'}, "
          f"rescue used: {'yes' if 'own pins' in text else 'no'}, chip looked for on CS 14: {'yes' if 'cs_pin:gpio.14' in text else 'no'}")
    if len(lines) < 30 or CRASH.search(text):
        print("\n".join("    | " + x[:200] for x in lines[-60:]))


def main():
    qemu, flash, cfg = sys.argv[1:4]
    flash = open(flash, "rb").read()
    good = open(cfg).read()
    no_eth = section_out(good, "ethernet")
    assert "ethernet:" not in re.sub("#.*", "", no_eth) and "spi:" in no_eth
    run(qemu, flash, "the board's config as it is", good)
    run(qemu, flash, "config without an ethernet section", no_eth)
    run(qemu, flash, "config without ethernet, spi and sdcard sections", section_out(section_out(no_eth, "spi"), "sdcard"))
    run(qemu, flash, "empty config", "")
    run(qemu, flash, "ethernet section with a typing error", re.sub(r"(?m)^  cs_pin: gpio.14", "  cs_pim: gpio.14", good))
    run(qemu, flash, "files as flashed on a new board", None)


if __name__ == "__main__":
    main()
