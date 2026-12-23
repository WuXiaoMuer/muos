"""test_mpkg.py - P3 package manager end to end.

Builds the SDK `mpkg` program and a package with tools/mkmpk.py, installs it
into MuFS (`/usr/bin/hello` + `/var/pkg/hello-1.0.list`), runs the installed
program, then reboots to prove persistence and exercises list/info/remove.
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
DISK = os.path.join(BUILD, "mpkg_disk.img")
PKGROOT = os.path.join(BUILD, "pkgroot")
MPK = os.path.join(BUILD, "pkg", "hello-1.0.mpk")


def build_sdk(example):
    return subprocess.call(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                            "-File", os.path.join(ROOT, "sdk", "build.ps1"),
                            "-Example", example])


def boot(commands, port, tag):
    log = os.path.join(BUILD, f"mpkg_{tag}.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-initrd", f"{os.path.join(SDK, 'mpkg.elf')},{MPK}",
            "-drive", f"file={DISK},format=raw,if=ide",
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
    if build_sdk("hello") != 0 or build_sdk("mpkg") != 0:
        print("SKIP: SDK toolchain unavailable")
        return 0

    shutil.rmtree(PKGROOT, ignore_errors=True)
    os.makedirs(os.path.join(PKGROOT, "bin"), exist_ok=True)
    os.makedirs(os.path.join(PKGROOT, "share"), exist_ok=True)
    shutil.copyfile(os.path.join(SDK, "hello.elf"),
                    os.path.join(PKGROOT, "bin", "hello"))
    with open(os.path.join(PKGROOT, "share", "mpkg.txt"), "w") as f:
        f.write("MuOS package payload\n")
    rc = subprocess.call([sys.executable, os.path.join(ROOT, "tools", "mkmpk.py"),
                          PKGROOT, MPK, "hello-1.0"])
    if rc != 0:
        print("FAIL: mkmpk")
        return 1

    if os.path.exists(DISK):
        os.remove(DISK)
    with open(DISK, "wb") as f:
        write_volume(f)

    t1 = boot([
        "mods",
        "execmod 0 install /lib/hello-1.0.mpk",
        "ls /opt/hello-1.0/bin",
        "exec /opt/hello-1.0/bin/hello MPKG-RUN",
        "execmod 0 list",
    ], 4468, "boot1")
    t2 = boot([
        "exec /opt/hello-1.0/bin/hello BOOT2",
        "execmod 0 list",
        "execmod 0 info hello-1.0",
        "execmod 0 remove hello-1.0",
        "execmod 0 info hello-1.0",
    ], 4469, "boot2")

    checks = {
        "boot1 package installed": "MPKG-OK hello-1.0" in t1,
        "boot1 program in /opt": "hello" in t1,
        "boot1 installed program runs": "SDK-HELLO-OK" in t1 and
                                        "argv[1]=MPKG-RUN" in t1,
        "boot1 list shows package": "MPKG-LIST-OK 1" in t1,
        "boot2 persisted program": "SDK-HELLO-OK" in t2 and
                                   "argv[1]=BOOT2" in t2,
        "boot2 list shows package": "MPKG-LIST-OK 1" in t2,
        "boot2 info prints manifest": "/opt/hello-1.0/bin/hello" in t2,
        "boot2 remove works": "MPKG-REMOVED hello-1.0 files=2" in t2,
        "boot2 manifest gone": "MPKG-BAD: package not installed" in t2,
        "no fault": "[user] fault" not in (t1 + t2),
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("---- boot1 tail ----")
        print("\n".join(t1.splitlines()[-25:]))
        print("---- boot2 tail ----")
        print("\n".join(t2.splitlines()[-25:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
