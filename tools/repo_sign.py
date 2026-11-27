"""repo_sign.py - RSA-2048 PKCS#1 v1.5 (SHA-256) sign a MREPO2 index.

usage: python tools/repo_sign.py <in.idx> <out.idx> [keyfile]

Reads the MREPO2 index emitted by tools/mkrepo.py, signs its entry lines with
RSA-2048 + SHA-256 and writes an MREPO3 index:
    MREPO3 <count> <signature-hex>\n<entries...>
mpkg carries the matching public modulus (RSA_PUB_N_HEX) compiled in, so a
repository signature cannot be re-signed by whoever tampers with the index.

The default key file is tools/repo_demo_key.json (a DEMO key committed with
the tree: private key included on purpose so tests are reproducible — never
reuse it for anything real).  Pass a different key file to sign with your own
key, and rebuild mpkg with your modulus for deployment.
"""
import hashlib
import json
import os
import secrets
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_KEY = os.path.join(HERE, "repo_demo_key.json")
DIGESTINFO_SHA256 = bytes.fromhex("3031300d060960864801650304020105000420")
E = 65537


def is_probable_prime(n, rounds=40):
    if n < 2:
        return False
    for p in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37):
        if n % p == 0:
            return n == p
    d, s = n - 1, 0
    while d % 2 == 0:
        d //= 2
        s += 1
    for _ in range(rounds):
        a = secrets.randbelow(n - 3) + 2
        x = pow(a, d, n)
        if x in (1, n - 1):
            continue
        for _ in range(s - 1):
            x = x * x % n
            if x == n - 1:
                break
        else:
            return False
    return True


def gen_prime(bits):
    while True:
        cand = secrets.randbits(bits) | (1 << (bits - 1)) | 1
        if (cand - 1) % E == 0:
            continue
        if is_probable_prime(cand):
            return cand


def make_key(path):
    while True:
        p = gen_prime(1024)
        q = gen_prime(1024)
        if p == q:
            continue
        n = p * q
        if n.bit_length() != 2048:
            continue
        d = pow(E, -1, (p - 1) * (q - 1))
        key = {"n": format(n, "x"), "d": format(d, "x"), "e": E}
        with open(path, "w") as f:
            json.dump(key, f, indent=1)
        return key


def load_key(path):
    if not os.path.exists(path):
        return make_key(path)
    with open(path) as f:
        key = json.load(f)
    return key


def sign(entries, key):
    n = int(key["n"], 16)
    d = int(key["d"], 16)
    k = (n.bit_length() + 7) // 8
    h = hashlib.sha256(entries).digest()
    ps = b"\xff" * (k - 3 - len(DIGESTINFO_SHA256) - len(h))
    em = b"\x00\x01" + ps + b"\x00" + DIGESTINFO_SHA256 + h
    s = pow(int.from_bytes(em, "big"), d, n)
    return s.to_bytes(k, "big")


def main():
    if len(sys.argv) < 3:
        print("usage: repo_sign.py <in.idx> <out.idx> [keyfile]")
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    keypath = sys.argv[3] if len(sys.argv) > 3 else DEFAULT_KEY
    raw = open(src, "rb").read()
    nl = raw.index(b"\n") + 1
    hdr = raw[:nl].split()
    if not hdr or hdr[0] != b"MREPO2":
        print("ERROR: input is not an MREPO2 index")
        return 1
    entries = raw[nl:]
    key = load_key(keypath)
    sig = sign(entries, key)
    with open(dst, "wb") as f:
        f.write(b"MREPO3 " + hdr[1] + b" " + sig.hex().encode() + b"\n")
        f.write(entries)
    print(f"OK -> {dst} (RSA-2048 signed, {len(entries)} entry bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
