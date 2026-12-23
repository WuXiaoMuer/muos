"""test_ata.py - two-boot ATA/MuFS persistence check.

Boot 1 writes a MuFS file (`run fsata`) and a raw sector (`run ata`).
Boot 2 (`run fsread`, `run ataread`) must still find both.
"""
import os
import sys
from make_mufs import write_volume
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")
DISK = os.path.join(BUILD, "ata_disk.img")


def boot(commands, port, tag):
    log = os.path.join(BUILD, f"ata_{tag}.log")
    args = [qemu_path(), "-kernel", KERNEL,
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
    os.makedirs(BUILD, exist_ok=True)
    # MuFS v3 uses the first 4MB; swap takes the second half of the rest.
    # Recreate the image so the two boots exercise a clean format.
    with open(DISK, "wb") as f:
        write_volume(f)

    t1 = boot(["run fsata", "run fsbig", "run ata", "swap", "swaptest",
               "swapstress"], 4466, "boot1")
    t2 = boot(["run fsread", "run fsbigread", "run ataread", "swaptest"], 4467,
              "boot2")

    checks = {
        "boot1 FS-PERSIST-OK": "FS-PERSIST-OK" in t1,
        "boot1 FS-BIG-OK": "FS-BIG-OK" in t1,
        "boot1 ATA-OK": "ATA-OK" in t1,
        "boot1 SWAP-OK": "SWAP-OK" in t1,
        "boot1 SWAP-STRESS-OK": "SWAP-STRESS-OK" in t1,
        "boot2 FS-PERSIST-OK": "FS-PERSIST-OK" in t2,
        "boot2 FS-BIG-OK": "FS-BIG-OK" in t2,
        "boot2 ATA-PERSIST-OK": "ATA-PERSIST-OK" in t2,
        "boot2 SWAP-OK": "SWAP-OK" in t2,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
