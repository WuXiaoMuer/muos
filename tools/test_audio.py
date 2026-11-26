"""test_audio.py - boot MuOS with an AC'97 codec and verify real playback.

`sound` starts the looping 440Hz tone. Progress is proven by the bus-master
registers: two `sound info` samples must show the DMA position (CIV/PICB)
moving while the controller stays in the run state (CR bit0 set, DCH clear).
"""
import os
import re
import sys
import time
from qmp_shell import Shell, qemu_path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
LOG = os.path.join(BUILD, "audio_test.log")

LINE = re.compile(r"\[audio\] cr=(\d+) sr=(\d+) civ=(\d+) picb=(\d+) sta=(\d+)")


def samples(text):
    out = []
    for m in LINE.finditer(text):
        out.append(tuple(int(x) for x in m.groups()))
    return out


def main():
    args = [qemu_path(), "-kernel", os.path.join(BUILD, "kernel.elf"),
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-device", "AC97",
            "-display", "none", "-serial", f"file:{LOG}",
            "-qmp", "tcp:127.0.0.1:4458,server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, LOG, 4458)
    try:
        sh.start()
        sh.run("sound")
        time.sleep(0.3)
        sh.run("sound info")
        time.sleep(0.5)
        sh.run("sound info")
        sh.run("sound off")
    finally:
        sh.close()

    text = sh.text()
    s = samples(text)
    running = len(s) >= 2 and all(cr & 1 for cr, _, _, _, _ in s[:2])
    dch_clear = len(s) >= 2 and all(not (sr & 1) for _, sr, _, _, _ in s[:2])
    moving = len(s) >= 2 and (s[0][2], s[0][3]) != (s[1][2], s[1][3])
    checks = {
        "AC97 ready": "[audio] AC97 ready" in text,
        "tone command": "[audio] tone playing" in text,
        "bus master running": running,
        "no halt/underrun flag": dch_clear,
        "DMA position advances": moving,
        "tone stopped": "[audio] tone stopped" in text,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("samples:", s[:2])
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
