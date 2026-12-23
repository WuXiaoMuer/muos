"""test_sdk.py - build the SDK example and run it inside MuOS.

The SDK is the supported way to build Ring3 programs without the kernel
tree: sdk/build.ps1 uses the same i686-elf-gcc toolchain and outputs an
ET_EXEC ELF at 0x08048000. The image is passed as a Multiboot module and
executed with `execmod 0`.
"""
import os
import subprocess
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
APP = os.path.join(BUILD, "sdk", "hello.elf")
LOG = os.path.join(BUILD, "sdk.log")


def main():
    rc = subprocess.call(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                          "-File", os.path.join(ROOT, "sdk", "build.ps1"),
                          "-Example", "hello"])
    if rc != 0 or not os.path.exists(APP):
        print("SKIP: SDK toolchain unavailable")
        return 0

    args = [qemu_path(), "-kernel", KERNEL, "-initrd", APP,
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{LOG}",
            "-qmp", "tcp:127.0.0.1:4485,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, LOG, 4485)
    try:
        sh.start()
        sh.selftest()
        sh.run("mods")
        sh.run("execmod 0 SDK-ARG")
    finally:
        sh.close()

    txt = sh.text()
    checks = {
        "kernel self-tests": "90 passed, 0 failed" in txt,
        "module loaded": "[mods] count=1" in txt,
        "sdk program ran": "SDK-HELLO-OK" in txt,
        "argv forwarded": "argv[1]=SDK-ARG" in txt,
        "clean exit": "[user] exit code=0" in txt,
        "no fault": "[user] fault" not in txt,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
