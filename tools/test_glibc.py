"""test_glibc.py - real glibc shared-library end-to-end check.

Boots MuOS with three Multiboot modules taken from Debian i386 packages:
  build/glibc/files/bin/true            (glibc dynamic coreutils)
  build/glibc/files/lib/ld-linux.so.2   (real glibc loader, 2.36)
  build/glibc/files/lib/libc.so.6       (real glibc)

`execmod 0` maps the ELF, lets the kernel resolve PT_INTERP through the
module-backed /lib, and the glibc loader relocates and starts the program.
Success is an exit code 0 with no fault; `echo GLIBC-OK` proves argv/stdout.
"""
import os
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
BASE = os.path.join(BUILD, "glibc", "files")
FILES = [
    os.path.join(BASE, "bin", "true"),
    os.path.join(BASE, "bin", "echo"),
    os.path.join(BASE, "lib", "ld-linux.so.2"),
    os.path.join(BASE, "lib", "libc.so.6"),
]


def main():
    missing = [p for p in FILES if not os.path.exists(p)]
    if missing:
        print("SKIP: missing", ", ".join(missing))
        print("Run: python build\\glibc\\extract.py (after placing the .deb files)")
        return 0

    log = os.path.join(BUILD, "glibc.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-initrd", ",".join(FILES),
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4484,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4484)
    try:
        sh.start()
        sh.selftest()
        sh.run("mods")
        sh.run("execmod 0")
        sh.run("execmod 1 GLIBC-OK")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "kernel self-tests": "90 passed, 0 failed" in txt,
        "three modules": "[mods] count=4" in txt,
        "glibc loader entry": "entry=0x08" in txt and "size=212472" in txt,
        "true exits cleanly": "[user] exit code=0" in txt,
        "echo ran (argv/stdout)": "GLIBC-OK" in txt,
        "no fault": "[user] fault" not in txt,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    if not all(checks.values()):
        tail = txt[-2500:]
        print("---- serial tail ----")
        print(tail)
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
