"""test_epoll.py - epoll_create1/ctl/wait subset on MuOS.

`run epoll` registers a pipe read-end (EPOLLIN), checks a timeout-0 wait,
writes a byte and waits with a 1s timeout, adds the write-end (EPOLLOUT),
deletes the read-end, then closes the writer and expects EPOLLHUP.  It also
verifies the epoll fd can be created again after close.
"""
import os
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")


def main():
    log = os.path.join(BUILD, "epoll.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4490,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4490)
    try:
        sh.start()
        sh.selftest()
        sh.run_checked("run epoll")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "kernel self-tests": "90 passed, 0 failed" in txt,
        "epoll flow": "EPOLL-OK" in txt,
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
