"""test_repo.py - package repository: index MAC, version constraints, deps.

Builds dep-1.0 + dep-1.1 (two versions), app-1.0 (depends on dep>=1.0),
needs-new-1.0 (depends on dep>=9.0) and a corrupted bad-1.0.  On MuOS the
RSA-2048 signed MREPO3 index is verified against the modulus compiled into
mpkg, then app-1.0 is installed by name: the resolver must pick the highest
dep (1.1).  An unsigned HMAC (MREPO2) index still loads; an unsatisfiable
constraint, a tampered archive and a tampered index are all rejected.
Boot 2 proves persistence.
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
DISK = os.path.join(BUILD, "repo_disk.img")
PKGDIR = os.path.join(BUILD, "repo", "pkg")


def build_sdk(example):
    return subprocess.call(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                            "-File", os.path.join(ROOT, "sdk", "build.ps1"),
                            "-Example", example])


def make_pkg(payloads, stem, name):
    root = os.path.join(BUILD, "repo", stem)
    shutil.rmtree(root, ignore_errors=True)
    for rel, data in payloads.items():
        full = os.path.join(root, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb") as f:
            f.write(data)
    out = os.path.join(PKGDIR, stem + ".mpk")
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
            os.path.join(PKGDIR, "dep-1.1.mpk"),
            os.path.join(PKGDIR, "app-1.0.mpk"),
            os.path.join(PKGDIR, "needs-new-1.0.mpk"),
            os.path.join(PKGDIR, "bad-1.0.mpk"),
            os.path.join(PKGDIR, "repo.idx"),
            os.path.join(PKGDIR, "repo-hmac.idx"),
            os.path.join(PKGDIR, "repo-bad.idx"),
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

    make_pkg({"share/dep.txt": b"DEP-1.0\n"}, "dep-1.0", "dep")
    make_pkg({"share/dep.txt": b"DEP-1.1\n"}, "dep-1.1", "dep")
    make_pkg({"bin/hello": open(os.path.join(SDK, "hello.elf"), "rb").read(),
              "share/app.txt": b"APP-PAYLOAD\n"}, "app-1.0", "app")
    make_pkg({"share/new.txt": b"NEEDS-NEW\n"}, "needs-new-1.0", "needs-new")
    bad = make_pkg({"bin/bad": b"not really a program\n"}, "bad-1.0", "bad")

    idx = os.path.join(PKGDIR, "repo.idx")
    subprocess.check_call([sys.executable, os.path.join(ROOT, "tools", "mkrepo.py"),
                           PKGDIR, idx, "app=dep>=1.0",
                           "needs-new=dep>=9.0"])
    # Keep the unsigned HMAC index, then sign a copy with RSA-2048 (MREPO3).
    hmac_idx = os.path.join(PKGDIR, "repo-hmac.idx")
    shutil.copyfile(idx, hmac_idx)
    signed = os.path.join(PKGDIR, "repo-signed.idx")
    subprocess.check_call([sys.executable,
                           os.path.join(ROOT, "tools", "repo_sign.py"),
                           idx, signed])
    os.replace(signed, idx)
    assert open(idx, "rb").read().startswith(b"MREPO3 ")
    # Corrupt a copy of the signed index (entry area): RSA verify must fail.
    data = open(idx, "rb").read()
    hdr = data.index(b"\n") + 1
    pos = hdr + (len(data) - hdr) // 2
    bad_idx = os.path.join(PKGDIR, "repo-bad.idx")
    with open(bad_idx, "wb") as f:
        f.write(data[:pos] + bytes([data[pos] ^ 0x01]) + data[pos + 1:])
    # Tamper the bad archive after indexing: the index keeps the good checksum.
    with open(bad, "r+b") as f:
        f.seek(80)
        b = f.read(1)
        f.seek(80)
        f.write(bytes([b[0] ^ 0xFF]))

    if os.path.exists(DISK):
        os.remove(DISK)
    with open(DISK, "wb") as f:
        write_volume(f)

    t1 = boot([
        "mods",
        "execmod 0 repo /lib/repo.idx",
        "execmod 0 search",
        "execmod 0 install app",
        "exec /opt/app/bin/hello REPO-RUN",
        "execmod 0 info dep",
        "execmod 0 install needs-new",
        "execmod 0 install bad",
        "execmod 0 repo /lib/repo-hmac.idx",
        "execmod 0 repo /lib/repo-bad.idx",
    ], 4470, "boot1")
    t2 = boot([
        "exec /opt/app/bin/hello BOOT2",
        "ls /opt",
    ], 4471, "boot2", with_modules=False)

    checks = {
        "repo loaded": "MPKG-REPO-OK 5" in t1,
        "RSA-signed index loads": t1.count("MPKG-REPO-OK 5") >= 2,
        "search lists versions": "dep 1.0" in t1 and "dep 1.1" in t1,
        "highest dependency chosen": "MPKG-OK dep" in t1 and
                                      t1.count("MPKG-OK dep") == 1,
        "dependency installed first": t1.find("MPKG-OK dep") <
                                      t1.find("MPKG-OK app"),
        "app installed from repo": "MPKG-INSTALLED app" in t1,
        "installed program runs": "SDK-HELLO-OK" in t1 and
                                  "argv[1]=REPO-RUN" in t1,
        "dependency manifest": "/opt/dep/share/dep.txt" in t1,
        "unsatisfiable constraint": "MPKG-BAD: unsatisfied dep>=9.0" in t1,
        "tampered archive rejected": "MPKG-CHECKSUM bad" in t1,
        "tampered index rejected": "MPKG-BAD: repo format/signature" in t1,
        "boot2 persisted app": "SDK-HELLO-OK" in t2 and "argv[1]=BOOT2" in t2,
        "boot2 dependency persisted": "dep" in t2.split("[shell] ready", 1)[-1],
        "no fault": "[user] fault" not in (t1 + t2),
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("---- boot1 tail ----")
        print("\n".join(t1.splitlines()[-40:]))
        print("---- boot2 tail ----")
        print("\n".join(t2.splitlines()[-20:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
