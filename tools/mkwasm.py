"""mkwasm.py - emit a WebAssembly MVP test module for sdk/examples/wasm.c.

The module prints "HELLO-WASM" and then exercises the interpreter's newer
features: a counted loop with br_if/br (prints LOOP-OK), f64/f32 arithmetic
plus conversions (FLOAT-OK) and call_indirect through the function table
(INDIRECT-OK), finishing with ALL-OK.
"""
import struct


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


def i32(v):
    return bytes([0x41]) + sleb(v)


def i64(v):
    return bytes([0x42]) + sleb(v)


def f32(v):
    return bytes([0x43]) + struct.pack("<f", v)


def f64(v):
    return bytes([0x44]) + struct.pack("<d", v)


def get(n):
    return bytes([0x20]) + uleb(n)


def set_(n):
    return bytes([0x21]) + uleb(n)


def call(n):
    return bytes([0x10]) + uleb(n)


def fbody(code, locals_=()):
    b = uleb(len(locals_))
    for cnt, ty in locals_:
        b += uleb(cnt) + bytes([ty])
    payload = b + code
    return uleb(len(payload)) + payload


HELLO, LOOP, FLT, IND, ALL, I64S = 16, 32, 48, 64, 80, 96
STRINGS = {
    HELLO: b"HELLO-WASM\n",
    LOOP: b"LOOP-OK\n",
    FLT: b"FLOAT-OK\n",
    IND: b"INDIRECT-OK\n",
    ALL: b"ALL-OK\n",
    I64S: b"I64-OK\n",
}


def print_str(ptr, length):
    return i32(ptr) + i32(length) + call(4)


def build():
    # type 0: ()->()   1: (i32,i32,i32,i32)->i32   2: ()->i32
    # type 3: (i32,i32)->()
    t0 = bytes([0x60]) + vec([]) + vec([])
    t1 = bytes([0x60]) + vec([bytes([0x7F])] * 4) + vec([bytes([0x7F])])
    t2 = bytes([0x60]) + vec([]) + vec([bytes([0x7F])])
    t3 = bytes([0x60]) + vec([bytes([0x7F]), bytes([0x7F])]) + vec([])
    types = section(1, vec([t0, t1, t2, t3]))

    imp = name("wasi_snapshot_preview1") + name("fd_write") + bytes([0x00]) + uleb(1)
    imports = section(2, vec([imp]))

    # funcs 1=_start(0) 2=tableA(2) 3=tableB(2) 4=print(3)
    funcs = section(3, vec([uleb(0), uleb(2), uleb(2), uleb(3)]))

    table = section(4, vec([bytes([0x70, 0x00]) + uleb(2)]))

    mem = section(5, vec([bytes([0x00]) + uleb(1)]))

    exports = section(7, vec([name("_start") + bytes([0x00]) + uleb(1)]))

    # elem: table 0, offset 0, funcs [2, 3]
    seg = uleb(0) + bytes([0x41]) + sleb(0) + bytes([0x0B]) + \
        vec([uleb(2), uleb(3)])
    elem = section(9, vec([seg]))

    # _start
    start = bytearray()
    start += print_str(HELLO, 11)
    start += i32(0) + set_(0)          # i = 0
    start += i32(0) + set_(1)          # sum = 0
    start += bytes([0x02, 0x40])       # block
    start += bytes([0x03, 0x40])       # loop
    start += get(0) + i32(5) + bytes([0x4E])    # i >= 5
    start += bytes([0x0D]) + uleb(1)            # br_if 1 (exit block)
    start += get(0) + i32(1) + bytes([0x6A]) + set_(0)
    start += get(1) + get(0) + bytes([0x6A]) + set_(1)
    start += bytes([0x0C]) + uleb(0)            # br 0 (loop)
    start += bytes([0x0B])                      # end loop
    start += bytes([0x0B])                      # end block
    start += get(1) + i32(15) + bytes([0x46])   # sum == 15?
    start += bytes([0x04, 0x40])                # if
    start += print_str(LOOP, 8)
    start += bytes([0x05]) + print_str(ALL, 7)  # else (wrong sum)
    start += bytes([0x0B])                      # end if

    # (2+3)*4 trunc f64 -> 20, and f32 1.5*2 == 3.0
    start += f64(2.0) + f64(3.0) + bytes([0xA0])
    start += f64(4.0) + bytes([0xA2])
    start += bytes([0xAA]) + i32(20) + bytes([0x46])
    start += f32(1.5) + f32(2.0) + bytes([0x94])
    start += f32(3.0) + bytes([0x5B])
    start += bytes([0x71])                      # i32.and
    start += bytes([0x04, 0x40])
    start += print_str(FLT, 9)
    start += bytes([0x0B])

    # call_indirect: table[1] -> 11
    start += i32(1) + bytes([0x11]) + uleb(2) + uleb(0)
    start += i32(11) + bytes([0x46])
    start += bytes([0x04, 0x40])
    start += print_str(IND, 12)
    start += bytes([0x0B])

    # i64: 1 << 42 == 4398046511104, and i32.wrap_i64(2^32 + 7) == 7
    start += i64(1) + i64(42) + bytes([0x86])
    start += i64(4398046511104) + bytes([0x51])
    start += i64(4294967303) + bytes([0xA7]) + i32(7) + bytes([0x46])
    start += bytes([0x71])
    start += bytes([0x04, 0x40])
    start += print_str(I64S, 7)
    start += bytes([0x0B])

    start += print_str(ALL, 7)
    start += bytes([0x0B])                      # end function

    table_a = i32(7) + bytes([0x0B])
    table_b = i32(11) + bytes([0x0B])

    printer = bytearray()
    printer += i32(0) + get(0) + bytes([0x36, 0x02, 0x00])   # iov.ptr
    printer += i32(4) + get(1) + bytes([0x36, 0x02, 0x00])   # iov.len
    printer += i32(1) + i32(0) + i32(1) + i32(200) + call(0)
    printer += bytes([0x1A])                    # drop nwritten
    printer += bytes([0x0B])

    code = section(10, vec([
        fbody(bytes(start), [(2, 0x7F)]),
        fbody(bytes(table_a)),
        fbody(bytes(table_b)),
        fbody(bytes(printer)),
    ]))

    data_bytes = bytearray(128)
    for off, s in STRINGS.items():
        data_bytes[off:off + len(s)] = s
    dseg = bytes([0x00]) + bytes([0x41]) + sleb(16) + bytes([0x0B]) + \
        vec([bytes([b]) for b in data_bytes[16:]])
    data = section(11, vec([dseg]))

    return b"\0asm" + bytes([1, 0, 0, 0]) + types + imports + funcs + table + \
        mem + exports + elem + code + data


if __name__ == "__main__":
    import sys
    out = sys.argv[1] if len(sys.argv) > 1 else "hello.wasm"
    blob = build()
    with open(out, "wb") as f:
        f.write(blob)
    print("OK ->", out, len(blob), "bytes")
