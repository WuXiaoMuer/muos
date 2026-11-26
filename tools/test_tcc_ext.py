"""test_tcc_ext.py - tcc and its toolchain installed on an ext2 volume.

The ext2 image from tools/make_fs_images.py is used as the toolchain volume:
`mpkg install ... /ext2` writes the compiler, its headers/libtcc1.a and a
sample source there, then `exec` runs tcc straight off /ext2 (the kernel
stages FAT32/ext2 executables in kernel memory) and the produced ELF is
also run from /ext2. MuFS only holds the glibc runtime.
"""
import os
import shutil
import sys
from qmp_shell import Shell, qemu_path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_tcc as tt          # reuse package preparation
import make_fs_images

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
EXT2 = os.path.join(BUILD, "ext2.img")
PORT = 4452

TCC = "/ext2/t/bin/tcc"
COMPILE = TCC + " -B/ext2/t/lib/tcc -nostdlib -o /ext2/h /ext2/t/h.c"


def main():
    if tt.build_sdk("mpkg") != 0:
        print("SKIP: SDK toolchain unavailable")
        return 0
    if not os.path.isdir(tt.TCCROOT):
        print("SKIP: build\\tcc\\root missing")
        return 0
    if tt.prepare() is None:
        print("FAIL: packaging")
        return 1
    # Keep the on-device source path short (QMP typing is the bottleneck).
    shutil.copyfile(os.path.join(tt.SRC, "share", "hello.c"),
                    os.path.join(tt.SRC, "h.c"))
    short = os.path.join(BUILD, "tcc", "mpk", "tcc-short.mpk")
    if tt.pack(tt.SRC, short, "tcc", "/t") != 0:
        print("FAIL: short packaging")
        return 1
    make_fs_images.build_ext2(EXT2)

    log = os.path.join(BUILD, "tcc_ext.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-initrd", ",".join([
                os.path.join(tt.SDK, "mpkg.elf"),
                os.path.join(BUILD, "tcc", "mpk", "glibc-runtime.mpk"),
                short,
            ]),
            "-drive", f"file={EXT2},format=raw,if=ide",
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", f"tcp:127.0.0.1:{PORT},server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, PORT)
    try:
        sh.start()
        sh.run_checked("execmod 0 install /lib/glibc-runtime.mpk")
        sh.run_checked("execmod 0 install /lib/tcc-short.mpk /ext2")
        sh.run_checked("exec " + COMPILE)
        sh.run_checked("exec /ext2/h")
        sh.run_checked("exec echo EXT-DONE")
    finally:
        sh.close()

    txt = sh.text()
    compiled = txt.split("exec " + COMPILE, 1)[-1]
    checks = {
        "runtime installed": "MPKG-OK glibc-runtime" in txt,
        "tcc installed on ext2": "MPKG-OK tcc" in txt,
        "compiled on ext2": "[user] exit code=0" in compiled,
        "ext2 program runs": "TCC-ON-DEVICE-OK" in txt,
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
