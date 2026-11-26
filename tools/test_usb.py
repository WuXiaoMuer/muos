"""test_usb.py - boot MuOS with a USB keyboard and verify the UHCI/HID path."""
import os
import re
import sys
import time
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
LOG = os.path.join(BUILD, "usb_test.log")
TRACE = os.path.join(BUILD, "usb_trace.log")

RPT = re.compile(r"\[usb\] devices=(\d+) reports=(\d+) vendor=([^\r\n]*)")


def main():
    args = [qemu_path(), "-kernel", os.path.join(BUILD, "kernel.elf"),
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-usb", "-device", "usb-kbd",
            "-display", "none", "-serial", f"file:{LOG}",
            "-qmp", "tcp:127.0.0.1:4467,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, LOG, 4467)
    try:
        sh.start()
        sh.run("usb")
        for _ in range(6):
            sh.type("a")
            time.sleep(0.15)
        sh.type("\n")            # flush the junk command line
        time.sleep(0.4)
        sh.run("usb")
    finally:
        sh.close()

    text = sh.text()
    hits = list(RPT.finditer(text))
    first = int(hits[0].group(2)) if hits else 0
    last = int(hits[-1].group(2)) if hits else 0
    checks = {
        "UHCI initialized": "[usb] UHCI initialized" in text,
        "device enumerated": "[usb] id " in text,
        "HID boot keyboard": "[usb] HID boot keyboard ready" in text,
        "usb command reports": len(hits) >= 2,
        "HID reports parsed": last > first,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print(f"reports: {first} -> {last}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
