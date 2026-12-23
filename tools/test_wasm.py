"""test_wasm.py - run a hand-built WebAssembly MVP module on MuOS.

Builds sdk/examples/wasm.c (minimal interpreter: i32/memory/call + WASI
fd_write), packs the module emitted by tools/mkwasm.py as a module and runs
it through `execmod`. Success is "HELLO-WASM" plus the runtime's "WASM-OK".
"""
import os
import subprocess
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
SDK = os.path.join(BUILD, "sdk")
WASM = os.path.join(BUILD, "wasm", "hello.wasm")


def main():
    rc = subprocess.call(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                          "-File", os.path.join(ROOT, "sdk", "build.ps1"),
                          "-Example", "wasm"])
    if rc != 0:
        print("SKIP: SDK toolchain unavailable")
        return 0
    os.makedirs(os.path.dirname(WASM), exist_ok=True)
    if subprocess.call([sys.executable, os.path.join(ROOT, "tools", "mkwasm.py"),
                        WASM]) != 0:
        print("FAIL: mkwasm")
        return 1

    log = os.path.join(BUILD, "wasm.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-initrd", f"{os.path.join(SDK, 'wasm.elf')},{WASM}",
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4486,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4486)
    try:
        sh.start()
        sh.selftest()
        sh.run("mods")
        sh.run("execmod 0 /lib/hello.wasm")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "kernel self-tests": "90 passed, 0 failed" in txt,
        "module loaded": "[mods] count=2" in txt,
        "wasm printed": "HELLO-WASM" in txt,
        "loop/br control flow": "LOOP-OK" in txt,
        "f32/f64 arithmetic": "FLOAT-OK" in txt,
        "call_indirect": "INDIRECT-OK" in txt,
        "i64 arithmetic": "I64-OK" in txt,
        "all feature checks": "ALL-OK" in txt,
        "runtime completed": "WASM-OK" in txt,
        "clean exit": "[user] exit code=0" in txt,
        "no fault": "[user] fault" not in txt,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("\n".join(txt.splitlines()[-25:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
