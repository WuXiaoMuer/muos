"""test_tcc.py - P5: run Debian i386 tcc inside MuOS and compile a program.

Installs the glibc runtime and a tcc package (binary + libtcc1.a + headers +
a freestanding sample source), compiles the sample on-device into MuFS, then
runs the produced ELF. Boot 2 repeats both steps without any -initrd module.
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
SRC = os.path.join(BUILD, "tcc", "pkg")
DISK = os.path.join(BUILD, "tcc_disk.img")
GLIBC = os.path.join(BUILD, "glibc", "extract")
TCCROOT = os.path.join(BUILD, "tcc", "root")

HELLO_C = r'''
static int sys_write(int fd, const char* b, int n) {
    int r;
    __asm__ volatile ("int $0x80" : "=a"(r)
                      : "a"(4), "b"(fd), "c"(b), "d"(n) : "memory");
    return r;
}
static void sys_exit(int c) {
    __asm__ volatile ("int $0x80" :: "a"(1), "b"(c));
}
void _start(void) {
    const char* s = "TCC-ON-DEVICE-OK\n";
    int n = 0; while (s[n]) n++;
    sys_write(1, s, n);
    sys_exit(0);
}
'''

# Two-file build against the SDK header bundled in the package:
# m1.c includes <muos.h> (found through -B<dir>/include) and calls helper()
# defined in m2.c; both objects are linked by a single tcc invocation.
MULTI_MAIN_C = r'''
#include "muos.h"

extern int helper(void);

void _start(void) {
    if (helper() == 42) muos_puts("TCC-MULTI-OK\n");
    else muos_puts("TCC-MULTI-BAD\n");
    muos_exit(0);
}
'''

MULTI_LIB_C = r'''
int helper(void) { return 42; }
'''


def build_sdk(example):
    return subprocess.call(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                            "-File", os.path.join(ROOT, "sdk", "build.ps1"),
                            "-Example", example])


def pack(src, out, name, prefix):
    return subprocess.call([sys.executable, os.path.join(ROOT, "tools", "mkmpk.py"),
                            src, out, name, prefix])


def prepare():
    shutil.rmtree(SRC, ignore_errors=True)
    os.makedirs(os.path.join(SRC, "bin"), exist_ok=True)
    os.makedirs(os.path.join(SRC, "lib", "tcc", "include"), exist_ok=True)
    os.makedirs(os.path.join(SRC, "share"), exist_ok=True)
    shutil.copyfile(os.path.join(TCCROOT, "usr", "bin", "tcc"),
                    os.path.join(SRC, "bin", "tcc"))
    shutil.copyfile(os.path.join(TCCROOT, "usr", "lib", "i386-linux-gnu", "tcc",
                                 "libtcc1.a"),
                    os.path.join(SRC, "lib", "tcc", "libtcc1.a"))
    inc = os.path.join(TCCROOT, "usr", "lib", "i386-linux-gnu", "tcc", "include")
    for f in os.listdir(inc):
        shutil.copyfile(os.path.join(inc, f),
                        os.path.join(SRC, "lib", "tcc", "include", f))
    with open(os.path.join(SRC, "share", "hello.c"), "w", newline="\n") as f:
        f.write(HELLO_C)
    # SDK header + a two-file sample for the multi-translation-unit build.
    shutil.copyfile(os.path.join(ROOT, "sdk", "include", "muos.h"),
                    os.path.join(SRC, "lib", "tcc", "include", "muos.h"))
    with open(os.path.join(SRC, "m1.c"), "w", newline="\n") as f:
        f.write(MULTI_MAIN_C)
    with open(os.path.join(SRC, "m2.c"), "w", newline="\n") as f:
        f.write(MULTI_LIB_C)
    # glibc runtime package (reuse the Debian files)
    rt = os.path.join(BUILD, "tcc", "rt")
    shutil.rmtree(rt, ignore_errors=True)
    os.makedirs(os.path.join(rt, "lib"), exist_ok=True)
    for f in ("ld-linux.so.2", "libc.so.6", "libm.so.6",
              "libpthread.so.0", "libdl.so.2"):
        shutil.copyfile(os.path.join(GLIBC, "libc6", "lib", "i386-linux-gnu", f),
                        os.path.join(rt, "lib", f))
    pkgs = os.path.join(BUILD, "tcc", "mpk")
    os.makedirs(pkgs, exist_ok=True)
    if pack(rt, os.path.join(pkgs, "glibc-runtime.mpk"), "glibc-runtime", "/") != 0:
        return None
    if pack(SRC, os.path.join(pkgs, "tcc.mpk"), "tcc", "/opt/tcc") != 0:
        return None
    return pkgs


def boot(commands, port, tag, with_modules=True):
    log = os.path.join(BUILD, f"tcc_{tag}.log")
    args = [qemu_path(), "-kernel", KERNEL]
    if with_modules:
        args += ["-initrd", ",".join([
            os.path.join(SDK, "mpkg.elf"),
            os.path.join(BUILD, "tcc", "mpk", "glibc-runtime.mpk"),
            os.path.join(BUILD, "tcc", "mpk", "tcc.mpk"),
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
            sh.run_checked(cmd)
    finally:
        sh.close()
    return sh.text()


def main():
    if build_sdk("mpkg") != 0:
        print("SKIP: SDK toolchain unavailable")
        return 0
    if not os.path.isdir(TCCROOT):
        print("SKIP: build\\tcc\\root missing (run the extractor)")
        return 0
    if prepare() is None:
        print("FAIL: packaging")
        return 1

    if os.path.exists(DISK):
        os.remove(DISK)
    with open(DISK, "wb") as f:
        write_volume(f)

    t1 = boot([
        "mods",
        "execmod 0 install /lib/glibc-runtime.mpk",
        "execmod 0 install /lib/tcc.mpk",
        "exec /opt/tcc/bin/tcc -B/opt/tcc/lib/tcc -nostdlib -o /tcc-hello /opt/tcc/share/hello.c",
        "exec /tcc-hello",
        "exec /opt/tcc/bin/tcc -B/opt/tcc/lib/tcc -nostdlib -o /tcc-multi /opt/tcc/m1.c /opt/tcc/m2.c",
        "exec /tcc-multi",
        "exec echo BOOT1-DONE",
    ], 4454, "boot1")
    t2 = boot([
        "exec /tcc-hello",
        "exec /opt/tcc/bin/tcc -B/opt/tcc/lib/tcc -nostdlib -o /tcc2 /opt/tcc/share/hello.c",
        "exec /tcc2",
    ], 4455, "boot2", with_modules=False)

    checks = {
        "runtime installed": "MPKG-OK glibc-runtime" in t1,
        "tcc installed": "MPKG-OK tcc" in t1,
        "on-device compile ok": "[user] exit code=0" in t1.split("exec /opt/tcc/bin/tcc", 1)[-1],
        "compiled program runs": "TCC-ON-DEVICE-OK" in t1,
        "multi-file compile ok": "[user] exit code=0" in t1.split(
            "-o /tcc-multi", 1)[-1],
        "multi-file program runs": "TCC-MULTI-OK" in t1,
        "boot2 compiled program persists": "TCC-ON-DEVICE-OK" in t2,
        "boot2 recompile runs": "TCC-ON-DEVICE-OK" in t2.split("exec /tcc2", 1)[-1],
        "no fault": "[user] fault" not in (t1 + t2),
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    if not all(checks.values()):
        print("---- boot1 tail ----")
        print("\n".join(t1.splitlines()[-35:]))
        print("---- boot2 tail ----")
        print("\n".join(t2.splitlines()[-25:]))
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
