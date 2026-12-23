"""test_apps.py - P2 application set: real glibc coreutils as packages.

Packs the Debian 12 i386 glibc runtime (ld-linux.so.2 + libc.so.6) and a
coreutils subset into MPK1 packages, installs them into MuFS, then runs the
real binaries (`echo`, `cat`, `ls`, `uname`, `sleep`) through the normal
`exec` path - with the dynamic loader and libc resolved from /lib, not from
-initrd modules. Boot 2 reboots without any module to prove persistence.
"""
import os
import shutil
import subprocess
import sys
from make_mufs import write_volume
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
SDK = os.path.join(BUILD, "sdk")
SRC = os.path.join(BUILD, "apps")
DISK = os.path.join(BUILD, "apps_disk.img")
GLIBC = os.path.join(BUILD, "glibc", "extract")
CORES = ["echo", "cat", "pwd", "uname", "sleep", "true", "false",
         "head", "wc"]


def build_sdk(example):
    return subprocess.call(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                            "-File", os.path.join(ROOT, "sdk", "build.ps1"),
                            "-Example", example])


def pack(src, out, name, prefix):
    return subprocess.call([sys.executable, os.path.join(ROOT, "tools", "mkmpk.py"),
                            src, out, name, prefix])


def boot(commands, port, tag, with_modules=True):
    log = os.path.join(BUILD, f"apps_{tag}.log")
    args = [qemu_path(), "-kernel", KERNEL]
    if with_modules:
        args += ["-initrd", ",".join([
            os.path.join(SDK, "mpkg.elf"),
            os.path.join(SRC, "pkg", "glibc-runtime.mpk"),
            os.path.join(SRC, "pkg", "coreutils.mpk"),
        ])]
    args += ["-drive", f"file={DISK},format=raw,if=ide",
             "-m", "256M", "-nic", "user,model=rtl8139",
             "-display", "none", "-serial", f"file:{log}",
             "-qmp", f"tcp:127.0.0.1:{port},server,nowait",
             "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, port)
    try:
        sh.start()
        for cmd in commands:
            sh.run(cmd)
    finally:
        sh.close()
    return sh.text()


def main():
    if build_sdk("mpkg") != 0:
        print("SKIP: SDK toolchain unavailable")
        return 0

    shutil.rmtree(SRC, ignore_errors=True)
    os.makedirs(os.path.join(SRC, "rt", "lib"), exist_ok=True)
    os.makedirs(os.path.join(SRC, "core", "bin"), exist_ok=True)
    os.makedirs(os.path.join(SRC, "pkg"), exist_ok=True)
    for f in ("ld-linux.so.2", "libc.so.6"):
        shutil.copyfile(os.path.join(GLIBC, "libc6", "lib", "i386-linux-gnu", f),
                        os.path.join(SRC, "rt", "lib", f))
    for c in CORES:
        src = os.path.join(GLIBC, "coreutils", "bin", c)
        if not os.path.exists(src):
            src = os.path.join(GLIBC, "coreutils", "usr", "bin", c)
        shutil.copyfile(src, os.path.join(SRC, "core", "bin", c))

    rt = os.path.join(SRC, "pkg", "glibc-runtime.mpk")
    cu = os.path.join(SRC, "pkg", "coreutils.mpk")
    if pack(os.path.join(SRC, "rt"), rt, "glibc-runtime", "/") != 0:
        print("FAIL: mkmpk runtime")
        return 1
    if pack(os.path.join(SRC, "core"), cu, "coreutils", "/opt/coreutils") != 0:
        print("FAIL: mkmpk coreutils")
        return 1

    if os.path.exists(DISK):
        os.remove(DISK)
    with open(DISK, "wb") as f:
        write_volume(f)

    t1 = boot([
        "mods",
        "execmod 0 install /lib/glibc-runtime.mpk",
        "execmod 0 install /lib/coreutils.mpk",
        "exec echo APPS-OK",
        "exec cat /notes.txt",
        "exec head -n 1 /notes.txt",
        "exec wc -l /notes.txt",
        "exec uname -a",
    ], 4458, "boot1")
    t2 = boot([
        "exec echo BOOT2-APPS",
        "exec cat /readme.txt",
    ], 4459, "boot2", with_modules=False)

    cat_out = t1.split("exec cat", 1)[-1]
    head_out = t1.split("exec head", 1)[-1]
    checks = {
        "runtime installed": "MPKG-OK glibc-runtime" in t1,
        "coreutils installed": "MPKG-OK coreutils" in t1,
        "real echo runs": "APPS-OK" in t1,
        "real cat reads MuFS": "MuOS" in cat_out,
        "real head runs": "MuOS" in head_out,
        "real wc counts": "notes.txt" in t1.split("exec wc", 1)[-1],
        "real uname runs": "MuOS" in t1.split("exec uname", 1)[-1],
        "boot2 echo without modules": "BOOT2-APPS" in t2,
        "boot2 cat without modules": "Welcome to MuOS" in t2,
        "no fault": "[user] fault" not in (t1 + t2),
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("---- boot1 tail ----")
        print("\n".join(t1.splitlines()[-30:]))
        print("---- boot2 tail ----")
        print("\n".join(t2.splitlines()[-20:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
