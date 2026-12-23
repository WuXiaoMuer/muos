#!/bin/sh
set -eu
cd "$(dirname "$0")"
if command -v qemu-system-i386 >/dev/null 2>&1; then
    qemu=qemu-system-i386
elif command -v qemu-system-x86_64 >/dev/null 2>&1; then
    qemu=qemu-system-x86_64
else
    echo "Install QEMU with x86 system emulation first." >&2
    exit 1
fi
if [ ! -f muos.img ]; then
    (set -C; cat <muos-template.img >muos.img)
fi
exec "$qemu" -name MuOS -machine pc -m 256M -rtc base=localtime -boot c \
    -drive file=muos.img,if=ide,index=0,format=raw -nic user,model=rtl8139 \
    -usb -device AC97
