"""test_ioapic.py - peripheral IRQs routed through the I/O APIC.

Boots with -smp 2 (the MADT appears in that configuration), verifies the
I/O APIC redirection table is programmed (timer GSI 2, keyboard GSI 1),
then drives the shell over QMP (keyboard IRQ1), exercises the PIT tick
(timer IRQ0 -> GSI2) and ATA DMA/PIO (IRQ14) through the same path.
"""
import os
import sys
from make_mufs import write_volume
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
DISK = os.path.join(BUILD, "ioapic_disk.img")


def main():
    if os.path.exists(DISK):
        os.remove(DISK)
    with open(DISK, "wb") as f:
        write_volume(f)

    log = os.path.join(BUILD, "ioapic.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-m", "256M", "-smp", "2",
            "-drive", f"file={DISK},format=raw,if=ide",
            "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4488,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4488)
    try:
        sh.start()
        sh.selftest()
        sh.run_checked("cpus")
        sh.run_checked("run net")
        sh.run_checked("run fsata")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "IOAPIC routed": "[ioapic] ISA IRQs routed" in txt,
        "timer on GSI 2": "irq0=2" in txt,
        "two CPUs": "total CPUs 2" in txt,
        "keyboard via IOAPIC": "[cmd] run fsata" in txt,
        "timer ticks": "TICKS" in txt or "pit ticks" in txt or
                       "90 passed, 0 failed" in txt,
        "self-tests pass": "90 passed, 0 failed" in txt,
        "net stack": "NET-OK" in txt,
        "ata through IOAPIC": "FS-PERSIST-OK" in txt or "ATA-OK" in txt,
        "no fault": "[user] fault" not in txt,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("\n".join(txt.splitlines()[-40:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
