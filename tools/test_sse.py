"""test_sse.py - per-process FPU/SIMD state across context switches.

`run sse` forks two children that repeatedly evaluate x = x*2+3 (10 steps,
seed 1 -> 4093) in XMM registers and call sched_yield between runs.  If the
scheduler did not fxsave/fxrstor each process, interleaving would corrupt
the XMM values and the children would exit non-zero.  Success is SSE-OK.
"""
import os
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")


def main():
    log = os.path.join(BUILD, "sse.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-accel", "tcg,tb-size=256",
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4487,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4487)
    try:
        sh.start()
        sh.selftest()
        sh.run_checked("run sse")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "kernel self-tests": "90 passed, 0 failed" in txt,
        "sse state preserved": "SSE-OK" in txt,
        "children exited cleanly": txt.count("[user] exit code=0") >= 1,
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
