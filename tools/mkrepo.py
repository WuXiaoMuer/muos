"""mkrepo.py - build a MuOS package repository index (MREPO1).

usage: python tools/mkrepo.py <pkgdir> <out.idx> [name=deps ...]

Every *.mpk in <pkgdir> becomes an entry: name/version/size/checksum/prefix/
dependencies/archive.  Extra positional arguments add dependency lists, e.g.
`app-1.0=dep-1.0,libc-runtime`.  Archives are addressed relative to the index
file, so the repository can be copied anywhere (a -initrd module shows up as
/lib/<name>).

Index format:
    MREPO1 <count> <sig8hex>\n
    <name> <version> <size> <fnv8hex> <prefix> <deps|-> <archive>\n ...
The signature is a keyed FNV-1a over the entry lines: it detects truncation or
edits of the index itself (integrity, not a cryptographic signature).  Each
archive is checked separately by mpkg as size + FNV-1a over the whole file.
"""
import os
import struct
import sys

KEY = b"MUOS-REPO-V1"


def fnv1a(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def sig_of(entries):
    return fnv1a(entries.encode() + KEY)


def read_header(path):
    with open(path, "rb") as f:
        h = f.read(56)
    if len(h) != 56 or h[0:4] != b"MPK1":
        raise SystemExit(f"not an MPK1 archive: {path}")
    name = h[12:32].split(b"\0")[0].decode()
    prefix = h[32:56].split(b"\0")[0].decode()
    count = struct.unpack("<I", h[8:12])[0]
    return name, prefix, count


def main():
    if len(sys.argv) < 3:
        print("usage: mkrepo.py <pkgdir> <out.idx> [name=deps ...]")
        return 2
    pkgdir, out = sys.argv[1], sys.argv[2]
    deps = {}
    for arg in sys.argv[3:]:
        if "=" in arg:
            name, dep = arg.split("=", 1)
            deps[name] = dep
    files = sorted(f for f in os.listdir(pkgdir) if f.endswith(".mpk"))
    if not files:
        print("ERROR: no .mpk files in", pkgdir)
        return 1

    lines = []
    for f in files:
        path = os.path.join(pkgdir, f)
        name, prefix, _ = read_header(path)
        data = open(path, "rb").read()
        lines.append("%s 1.0 %d %08x %s %s %s\n" % (
            name, len(data), fnv1a(data), prefix or "-",
            deps.get(name, "-"), f))
    entries = "".join(lines)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "w", newline="\n", encoding="ascii") as fh:
        fh.write("MREPO1 %d %08x\n" % (len(lines), sig_of(entries)))
        fh.write(entries)
    print(f"OK -> {out} ({len(lines)} packages, {len(entries)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
