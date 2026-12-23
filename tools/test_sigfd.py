"""test_sigfd.py - signalfd on MuOS.

`run sigfd` blocks SIGUSR1, creates a signalfd and verifies that the
blocked self-send becomes readable through poll and epoll, that reads
return 128-byte signalfd_siginfo records with ssi_signo = SIGUSR1, that a
drained non-blocking fd returns EAGAIN, that a child's kill wakes the
parent's blocking read, and that instances recycle after close.
"""
import os
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")


def main():
    log = os.path.join(BUILD, "sigfd.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4492,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4492)
    try:
        sh.start()
        sh.selftest()
        sh.run_checked("run sigfd")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "kernel self-tests": "90 passed, 0 failed" in txt,
        "signalfd flow": "SIGFD-OK" in txt,
        "clean exit": "[user] exit code=0" in txt,
        "no fault": "[user] fault" not in txt,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("\n".join(txt.splitlines()[-30:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
