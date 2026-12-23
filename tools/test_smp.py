"""test_smp.py - boot MuOS with -smp 2 and verify AP bring-up via the APIC.

Checks the ACPI MADT walk, the INIT-SIPI-SIPI startup banner, and that the
parked AP's heartbeat keeps increasing between two `cpus` samples.
"""
import os
import re
import sys
import time
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
LOG = os.path.join(BUILD, "smp_test.log")

SPIN = re.compile(r"\[smp\] ap(\d+) id=(\d+) spin=(\d+)")
TICK = re.compile(r"\[smp\] ap(\d+) id=(\d+) spin=\d+ tick=(\d+)")


def main():
    args = [qemu_path(), "-kernel", os.path.join(BUILD, "kernel.elf"),
            "-m", "256M", "-smp", "2", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{LOG}",
            "-qmp", "tcp:127.0.0.1:4464,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, LOG, 4464)
    try:
        sh.start()
        sh.selftest()
        sh.run("cpus")
        time.sleep(0.6)
        sh.run("cpus")
    finally:
        sh.close()

    text = sh.text()
    spins = [int(m.group(3)) for m in SPIN.finditer(text)]
    ticks = [int(m.group(3)) for m in TICK.finditer(text)]
    checks = {
        "ACPI FADT": "[acpi] FADT found" in text,
        "SMP banner": "[smp] SMP-OK" in text,
        "1 AP online": "1 AP(s) online" in text,
        "2 CPUs": "total CPUs 2" in text,
        "cpus reports 2": "[cpus] 2 online" in text,
        "AP heartbeat advances": len(spins) >= 2 and spins[-1] > spins[0],
        "AP LAPIC timer advances": len(ticks) >= 2 and ticks[-1] > ticks[0],
        "self-tests pass": "90 passed, 0 failed" in text,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("spins:", spins)
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
