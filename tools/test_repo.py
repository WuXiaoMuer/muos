"""test_repo.py - package repository: index, dependencies, checksums.

Builds three packages (dep-1.0, app-1.0 which depends on dep-1.0, and a
deliberately corrupted bad-1.0), writes an MREPO1 index with tools/mkrepo.py,
then on MuOS: loads the repo, searches it, installs app-1.0 by name (which
must pull in dep-1.0 first), runs the installed program, and rejects the
tampered archive on its whole-file checksum. Boot 2 proves persistence.
"""
import os
import shutil
import subprocess
import sys
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
SDK = os.path.join(BUILD, "sdk")
DISK = os.path.join(BUILD, "repo_disk.img")
PKGDIR = os.path.join(BUILD, "repo", "pkg")


def build_sdk(example):
    return subprocess.call(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                            "-File", os.path.join(ROOT, "sdk", "build.ps1"),
                            "-Example", example])


def make_pkg(payloads, name):
    root = os.path.join(BUILD, "repo", name)
    shutil.rmtree(root, ignore_errors=True)
    for rel, data in payloads.items():
        full = os.path.join(root, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb") as f:
            f.write(data)
    out = os.path.join(PKGDIR, name + ".mpk")
    subprocess.check_call([sys.executable, os.path.join(ROOT, "tools", "mkmpk.py"),
                           root, out, name])
    return out


def boot(commands, port, tag, with_modules=True):
    log = os.path.join(BUILD, f"repo_{tag}.log")
    args = [qemu_path(), "-kernel", KERNEL]
    if with_modules:
        args += ["-initrd", ",".join([
            os.path.join(SDK, "mpkg.elf"),
            os.path.join(PKGDIR, "dep-1.0.mpk"),
            os.path.join(PKGDIR, "app-1.0.mpk"),
            os.path.join(PKGDIR, "bad-1.0.mpk"),
            os.path.join(PKGDIR, "repo.idx"),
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
    if build_sdk("hello") != 0 or build_sdk("mpkg") != 0:
        print("SKIP: SDK toolchain unavailable")
        return 0
    shutil.rmtree(PKGDIR, ignore_errors=True)
    os.makedirs(PKGDIR, exist_ok=True)

    make_pkg({"share/dep.txt": b"DEP-PAYLOAD\n"}, "dep-1.0")
    make_pkg({"bin/hello": open(os.path.join(SDK, "hello.elf"), "rb").read(),
              "share/app.txt": b"APP-PAYLOAD\n"}, "app-1.0")
    bad = make_pkg({"bin/bad": b"not really a program\n"}, "bad-1.0")

    idx = os.path.join(PKGDIR, "repo.idx")
    subprocess.check_call([sys.executable, os.path.join(ROOT, "tools", "mkrepo.py"),
                           PKGDIR, idx, "app-1.0=dep-1.0"])
    # Tamper after indexing: the index still holds the good checksum.
    with open(bad, "r+b") as f:
        f.seek(80)
        b = f.read(1)
        f.seek(80)
        f.write(bytes([b[0] ^ 0xFF]))

    if os.path.exists(DISK):
        os.remove(DISK)
    with open(DISK, "wb") as f:
        f.truncate(16 * 1024 * 1024)

    t1 = boot([
        "mods",
        "execmod 0 repo /lib/repo.idx",
        "execmod 0 search",
        "execmod 0 install app-1.0",
        "exec /opt/app-1.0/bin/hello REPO-RUN",
        "execmod 0 info dep-1.0",
        "execmod 0 install bad-1.0",
        "execmod 0 list",
    ], 4470, "boot1")
    t2 = boot([
        "exec /opt/app-1.0/bin/hello BOOT2",
        "ls /opt",
    ], 4471, "boot2", with_modules=False)

    checks = {
        "repo loaded": "MPKG-REPO-OK 3" in t1,
        "search lists packages": "app-1.0 1.0" in t1 and
                                 "MPKG-SEARCH-OK 3" in t1,
        "dependency installed first": t1.find("MPKG-OK dep-1.0") >= 0 and
                                      t1.find("MPKG-OK dep-1.0") <
                                      t1.find("MPKG-OK app-1.0"),
        "app installed from repo": "MPKG-INSTALLED app-1.0" in t1,
        "installed program runs": "SDK-HELLO-OK" in t1 and
                                  "argv[1]=REPO-RUN" in t1,
        "dependency manifest": "/opt/dep-1.0/share/dep.txt" in t1,
        "tampered archive rejected": "MPKG-CHECKSUM bad-1.0" in t1,
        "boot2 persisted app": "SDK-HELLO-OK" in t2 and "argv[1]=BOOT2" in t2,
        "boot2 dependency persisted": "dep-1.0" in t2.split("[shell] ready", 1)[-1],
        "no fault": "[user] fault" not in (t1 + t2),
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("---- boot1 tail ----")
        print("\n".join(t1.splitlines()[-35:]))
        print("---- boot2 tail ----")
        print("\n".join(t2.splitlines()[-20:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
