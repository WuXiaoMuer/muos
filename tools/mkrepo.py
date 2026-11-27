"""mkrepo.py - build a MuOS package repository index (MREPO2).

usage: python tools/mkrepo.py <pkgdir> <out.idx> [name=deps ...]

Every *.mpk in <pkgdir> becomes an entry.  The version is taken from the file
name (`dep-1.2.mpk` -> 1.2, default 1.0).  Extra positional arguments add
dependency lists, e.g. `app-1.0=dep>=1.0,libc=2.0`.  Archives are addressed
relative to the index file, so a repository can be copied anywhere (a
-initrd module shows up as /lib/<name>).

Index format:
    MREPO2 <count> <hmac-sha256 hex64>\n
    <name> <version> <size> <fnv8hex> <prefix> <deps|-> <archive>\n ...
The header MAC is HMAC-SHA256 over the entry lines with a compiled-in
repository key: it detects truncation or edits of the index.  It is a
symmetric integrity MAC (the key ships in the image), not a public-key
signature.  Each archive is additionally checked by mpkg as size + FNV-1a
over the whole file.
"""
import hashlib
import hmac
import os
import re
import struct
import sys

KEY = b"MUOS-REPO-KEY-V2"


def fnv1a(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def mac_of(entries):
    return hmac.new(KEY, entries.encode(), hashlib.sha256).hexdigest()


def version_of(filename):
    m = re.search(r"-(\d+(?:\.\d+)*)\.mpk$", filename)
    return m.group(1) if m else "1.0"


def read_header(path):
    with open(path, "rb") as f:
        h = f.read(56)
    if len(h) != 56 or h[0:4] != b"MPK1":
        raise SystemExit(f"not an MPK1 archive: {path}")
    name = h[12:32].split(b"\0")[0].decode()
    prefix = h[32:56].split(b"\0")[0].decode()
    return name, prefix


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
        name, prefix = read_header(path)
        data = open(path, "rb").read()
        lines.append("%s %s %d %08x %s %s %s\n" % (
            name, version_of(f), len(data), fnv1a(data), prefix or "-",
            deps.get(name, "-"), f))
    entries = "".join(lines)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "w", newline="\n", encoding="ascii") as fh:
        fh.write("MREPO2 %d %s\n" % (len(lines), mac_of(entries)))
        fh.write(entries)
    print(f"OK -> {out} ({len(lines)} packages, {len(entries)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
