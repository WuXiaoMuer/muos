"""mkwasm.py - emit a tiny WebAssembly module used by test_wasm.py.

The module imports wasi_snapshot_preview1.fd_write, stores an iovec in
linear memory, writes "HELLO-WASM\\n" to stdout and returns from _start.
It exercises the MVP interpreter subset implemented by sdk/examples/wasm.c
(i32 const/load/store, add, call, drop, return).
"""


def uleb(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def sleb(v):
    out = bytearray()
    more = True
    while more:
        b = v & 0x7F
        v >>= 7
        if (v == 0 and not (b & 0x40)) or (v == -1 and (b & 0x40)):
            more = False
        else:
            b |= 0x80
        out.append(b)
    return bytes(out)


def vec(items):
    return uleb(len(items)) + b"".join(items)


def section(sid, payload):
    return bytes([sid]) + uleb(len(payload)) + payload


def name(s):
    b = s.encode()
    return uleb(len(b)) + b


def build():
    # type 0: () -> (); type 1: (i32,i32,i32,i32) -> (i32)
    t0 = bytes([0x60]) + vec([]) + vec([])
    t1 = bytes([0x60]) + vec([bytes([0x7F])] * 4) + vec([bytes([0x7F])])
    types = section(1, vec([t0, t1]))

    # import wasi fd_write (func 0, type 1)
    imp = name("wasi_snapshot_preview1") + name("fd_write") + bytes([0x00]) + uleb(1)
    imports = section(2, vec([imp]))

    funcs = section(3, vec([uleb(0)]))           # defined func 1 -> type 0

    mem = section(5, vec([bytes([0x00]) + uleb(1)]))  # min 1 page

    exports = section(7, vec([name("_start") + bytes([0x00]) + uleb(1)]))

    body = bytearray()
    body += uleb(0)                              # no locals
    body += bytes([0x41]) + sleb(0)               # i32.const 0  (iovec)
    body += bytes([0x41]) + sleb(16)              # i32.const 16 (buf)
    body += bytes([0x36, 0x02, 0x00])             # i32.store align=2 off=0
    body += bytes([0x41]) + sleb(4)               # i32.const 4
    body += bytes([0x41]) + sleb(11)              # i32.const 11 (len)
    body += bytes([0x36, 0x02, 0x00])             # i32.store
    body += bytes([0x41]) + sleb(1)               # fd 1
    body += bytes([0x41]) + sleb(0)               # iovs
    body += bytes([0x41]) + sleb(1)               # iovs_len
    body += bytes([0x41]) + sleb(20)              # nwritten ptr
    body += bytes([0x10]) + uleb(0)               # call fd_write
    body += bytes([0x1A])                         # drop
    body += bytes([0x0B])                         # end
    code = section(10, vec([uleb(len(body)) + bytes(body)]))

    payload = b"HELLO-WASM\n"
    seg = bytes([0x00]) + bytes([0x41]) + sleb(16) + bytes([0x0B]) + \
        uleb(len(payload)) + payload
    data = section(11, vec([seg]))

    return b"\0asm" + bytes([1, 0, 0, 0]) + types + imports + funcs + mem + \
        exports + code + data


if __name__ == "__main__":
    import sys
    out = sys.argv[1] if len(sys.argv) > 1 else "hello.wasm"
    with open(out, "wb") as f:
        f.write(build())
    print("OK ->", out, len(build()), "bytes")
