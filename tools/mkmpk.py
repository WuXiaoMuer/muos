"""mkmpk.py - build a MuOS .mpk package (MPK1 format).

usage: python tools/mkmpk.py <srcdir> <out.mpk> [package-name]

The source tree is packed verbatim: entries are relative paths (e.g.
bin/hello, share/readme.txt). `mpkg install` places them under
<root>/usr/, so keep the payload layout in the source tree.
"""
import os
import struct
import sys


def fnv1a(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def main():
    if len(sys.argv) < 3:
        print("usage: mkmpk.py <srcdir> <out.mpk> [name]")
        return 2
    src, out = sys.argv[1], sys.argv[2]
    name = sys.argv[3] if len(sys.argv) > 3 else os.path.basename(
        os.path.normpath(src))
    name_bytes = name.encode()[:19]

    entries = []
    for root, dirs, files in os.walk(src):
        dirs.sort()
        rel_root = os.path.relpath(root, src)
        if rel_root != ".":
            entries.append(("dir", rel_root.replace(os.sep, "/"), b"", 0o755))
        for f in sorted(files):
            if f.endswith(".mpk"):
                continue
            full = os.path.join(root, f)
            rel = os.path.relpath(full, src).replace(os.sep, "/")
            with open(full, "rb") as fh:
                data = fh.read()
            mode = os.stat(full).st_mode & 0o777
            entries.append(("file", rel, data, mode or 0o644))

    for _, rel, _, _ in entries:
        if len(rel.encode()) > 47:
            print("ERROR: path too long for MPK1:", rel)
            return 1

    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "wb") as fh:
        fh.write(b"MPK1")
        fh.write(struct.pack("<II", 1, len(entries)))
        fh.write(name_bytes + b"\0" * (20 - len(name_bytes)))
        for kind, rel, data, mode in entries:
            path = rel.encode()[:47]
            is_dir = 1 if kind == "dir" else 0
            fh.write(path + b"\0" * (48 - len(path)))
            fh.write(struct.pack("<III", len(data) if not is_dir else 0,
                                 mode, fnv1a(data) if not is_dir else 0))
            fh.write(bytes([is_dir, 0, 0, 0]))
            if not is_dir:
                fh.write(data)

    print(f"OK -> {out} ({len(entries)} entries, {os.path.getsize(out)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
