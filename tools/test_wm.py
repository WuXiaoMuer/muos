"""Optional ISO desktop check. Open Display with the mouse and change the wallpaper."""
from pathlib import Path
import time
from qmp_shell import Shell, qemu_path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"


def snapshot(sh, name):
    time.sleep(0.5)
    path = BUILD / (name + ".ppm")
    sh._cmd({"execute": "screendump", "arguments": {"filename": str(path)}})
    magic, size, maximum, pixels = path.read_bytes().split(b"\n", 3)
    if (magic, size, maximum) != (b"P6", b"800 600", b"255"):
        raise ValueError(f"Unexpected image header {magic} {size} {maximum}")

    def pixel(x, y):
        start = (y * 800 + x) * 3
        return tuple(pixels[start:start+3])
    return pixel


def main():
    log = BUILD / "wmtest.log"
    args = [qemu_path(), "-cdrom", str(ROOT / "muos.iso"), "-m", "256M",
            "-nic", "user,model=rtl8139", "-display", "none", "-serial", f"file:{log}",
            "-qmp", "tcp:127.0.0.1:4499,server,nowait", "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, 4499)

    def send(event, **data):
        sh._cmd({"execute": "input-send-event", "arguments": {
            "events": [{"type": event, "data": data}]}})
        time.sleep(0.15)

    try:
        sh.start(ready="[desktop] ready")
        home = snapshot(sh, "wm_home")
        # Default pointer (400,528). Raw deltas are scaled by 2.5 and 3.
        send("rel", axis="x", value=-100)
        send("rel", axis="y", value=12)
        send("btn", button="left", down=True)
        send("btn", button="left", down=False)
        display = snapshot(sh, "wm_display")
        sh.key("right")
        dim = snapshot(sh, "wm_twilight")
        sh.key("esc")
        closed = snapshot(sh, "wm_closed")
    finally:
        sh.close()

    def selected(pixel):
        return all(abs(a-b) < 8 for a, b in zip(pixel, (32, 68, 84)))

    checks = {
        "display opens": selected(display(369, 141)) and not selected(home(369, 141)),
        "wallpaper row focused": selected(display(369, 223)),
        "scene changed": display(70, 214) != dim(70, 214),
        "window dismissed": not selected(closed(369, 141)),
    }
    for label, passed in checks.items():
        print(label, passed)
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
