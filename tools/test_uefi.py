"""test_uefi.py - boot MuOS through UEFI (OVMF/edk2 IA32) instead of BIOS.

QEMU loads edk2-i386 firmware from pflash and a vvfat ESP holding
EFI/BOOT/BOOTIA32.EFI (built by build.ps1). The loader takes the GOP
framebuffer, RSDP and EFI memory map, exits boot services and jumps to the
kernel; the kernel must then boot normally (framebuffer, 90 self-tests,
shell, network).
"""
import os
import shutil
import sys
import time
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
LOG = os.path.join(BUILD, "uefi_test.log")
ESP = os.path.join(BUILD, "esp")
EFI_APP = os.path.join(ESP, "EFI", "BOOT", "BOOTIA32.EFI")
VARS_SRC = r"Z:\qemu\share\edk2-i386-vars.fd"
CODE = r"Z:\qemu\share\edk2-i386-code.fd"
VARS = os.path.join(BUILD, "edk2-vars.fd")


def main():
    if not os.path.exists(EFI_APP):
        print("SKIP: BOOTIA32.EFI missing (build first)")
        return 0
    if not os.path.exists(CODE):
        print("SKIP: edk2 firmware missing at", CODE)
        return 0
    shutil.copyfile(VARS_SRC, VARS)

    args = [qemu_path(), "-machine", "pc", "-m", "256M", "-smp", "2",
            "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={CODE}",
            "-drive", f"if=pflash,format=raw,unit=1,file={VARS}",
            "-drive", "file=fat:rw:build/esp,format=raw,if=ide,index=0,media=disk",
            "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{LOG}",
            "-qmp", "tcp:127.0.0.1:4465,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, LOG, 4465)
    try:
        sh.start(timeout=180)
        sh.selftest()
        sh.run("run net")
    finally:
        sh.close()

    text = sh.text()
    checks = {
        "EFI loader banner": "[uefi] MuOS EFI loader" in text,
        "GOP framebuffer": "[uefi] GOP framebuffer" in text,
        "boot services exited": "[uefi] boot services exited" in text,
        "jumped to kernel": "[uefi] jumping to kernel" in text,
        "kernel VBE framebuffer": "[OK] VBE framebuffer enabled" in text,
        "self-tests pass": "90 passed, 0 failed" in text,
        "shell ready": "[shell] ready" in text,
        "network works": "NET-OK" in text,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
