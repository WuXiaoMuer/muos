"""test_evfd.py - eventfd/timerfd subset on MuOS.

`run evfd` exercises eventfd counter read/write, EFD_SEMAPHORE, poll and
epoll readiness for both kinds, a one-shot timerfd (blocking read, EAGAIN
once drained), a periodic timerfd, and instance recycling after close.
"""
import os
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")


def main():
    log = os.path.join(BUILD, "evfd.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4491,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4491)
    try:
        sh.start()
        sh.selftest()
        sh.run_checked("run evfd")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "kernel self-tests": "90 passed, 0 failed" in txt,
        "eventfd/timerfd flow": "EVFD-OK" in txt,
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
