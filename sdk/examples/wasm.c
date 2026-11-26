/* wasm.c - minimal WebAssembly MVP interpreter (SDK sample).
 *
 * Supported subset: type/import/function/memory/export/code/data sections,
 * i32 const/local/load/store/add/sub/mul/and/or/xor, call, drop, return,
 * end; one imported WASI function: wasi_snapshot_preview1.fd_write.
 * Memory is one 64KB page. Good enough to run hand-built hello modules and
 * as the seed for a full WASI runtime.
 */

#include "muos.h"

#define W_MEM       65536u
#define W_MAX_FUNCS 32
#define W_MAX_TYPES 8
#define W_MAX_LOCAL 32
#define W_STACK     64

typedef struct {
    uint32_t nparams;
    uint32_t nresults;
} wtype_t;

typedef struct {
    uint32_t type;
    const unsigned char* code;
    uint32_t codelen;
    uint32_t nlocals;
    unsigned char ltype[W_MAX_LOCAL];
} wfunc_t;

static unsigned char wmem[W_MEM];
static wtype_t wtypes[W_MAX_TYPES];
static uint32_t wntypes;
static wfunc_t wfuncs[W_MAX_FUNCS];
static uint32_t wnfuncs;          /* defined functions */
static uint32_t wndef_types[W_MAX_FUNCS];
static uint32_t wnimports;
static uint32_t wimport_type[16];
static int wimport_fdwrite = -1;
static uint32_t wstart = 0xFFFFFFFFu;
static const unsigned char* wend;

static uint32_t rd_u32(const unsigned char** p) {
    uint32_t r = 0, shift = 0;
    unsigned char b;
    do {
        b = *(*p)++;
        r |= (uint32_t)(b & 0x7F) << shift;
        shift += 7;
    } while (b & 0x80);
    return r;
}

static int32_t rd_s32(const unsigned char** p) {
    int32_t r = 0;
    uint32_t shift = 0;
    unsigned char b;
    do {
        b = *(*p)++;
        r |= (int32_t)(b & 0x7F) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 32 && (b & 0x40)) r |= (int32_t)(~0u << shift);
    return r;
}

static uint32_t get32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(unsigned char* p, uint32_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static int name_eq(const char* a, uint32_t la, const char* b) {
    uint32_t i = 0;
    for (; i < la && b[i]; i++) if (a[i] != b[i]) return 0;
    return i == la && b[i] == '\0';
}

static int parse_module(const unsigned char* buf, uint32_t size) {
    if (size < 8 || buf[0] != 0 || buf[1] != 'a' || buf[2] != 's' ||
        buf[3] != 'm') return -1;
    const unsigned char* p = buf + 8;
    wend = buf + size;

    while (p < wend) {
        uint32_t id = *p++;
        uint32_t sz = rd_u32(&p);
        const unsigned char* s = p;
        const unsigned char* e = p + sz;
        if (e > wend) return -1;

        if (id == 1) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n && i < W_MAX_TYPES; i++) {
                if (*s++ != 0x60) return -1;
                uint32_t np = rd_u32(&s);
                s += np;                    /* params are all i32 in our subset */
                uint32_t nr = rd_u32(&s);
                s += nr;
                wtypes[i].nparams = np;
                wtypes[i].nresults = nr;
            }
            wntypes = n < W_MAX_TYPES ? n : W_MAX_TYPES;
        } else if (id == 2) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n; i++) {
                uint32_t ml = rd_u32(&s); s += ml;
                uint32_t fl = rd_u32(&s);
                const char* fn = (const char*)s; s += fl;
                uint32_t kind = *s++;
                if (kind != 0) return -1;
                uint32_t tidx = rd_u32(&s);
                if (wnimports < 16) wimport_type[wnimports] = tidx;
                if (name_eq(fn, fl, "fd_write")) wimport_fdwrite = (int)wnimports;
                wnimports++;
            }
        } else if (id == 3) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n && i < W_MAX_FUNCS; i++) {
                wndef_types[i] = rd_u32(&s);
                wnfuncs++;
            }
        } else if (id == 5) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n; i++) {
                uint32_t flags = *s++;
                uint32_t min = rd_u32(&s);
                if (flags & 1) rd_u32(&s);
                if (min > 1) return -1;     /* we provide a single page */
            }
        } else if (id == 7) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n; i++) {
                uint32_t nl = rd_u32(&s);
                const char* nm = (const char*)s; s += nl;
                uint32_t kind = *s++;
                uint32_t idx = rd_u32(&s);
                if (kind == 0 && name_eq(nm, nl, "_start")) wstart = idx;
            }
        } else if (id == 10) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n && i < W_MAX_FUNCS; i++) {
                uint32_t body = rd_u32(&s);
                const unsigned char* bend = s + body;
                wfunc_t* f = &wfuncs[i];
                f->type = wndef_types[i];
                uint32_t groups = rd_u32(&s);
                f->nlocals = 0;
                for (uint32_t g = 0; g < groups; g++) {
                    uint32_t cnt = rd_u32(&s);
                    unsigned char ty = *s++;
                    for (uint32_t k = 0; k < cnt && f->nlocals < W_MAX_LOCAL; k++)
                        f->ltype[f->nlocals++] = ty;
                }
                f->code = s;
                f->codelen = (uint32_t)(bend - s);
                s = bend;
            }
        } else if (id == 11) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n; i++) {
                (void)rd_u32(&s);           /* memory index */
                if (*s++ != 0x41) return -1;/* offset: i32.const */
                int32_t off = rd_s32(&s);
                if (*s++ != 0x0B) return -1;
                uint32_t len = rd_u32(&s);
                if (off >= 0 && (uint32_t)off + len <= W_MEM)
                    for (uint32_t k = 0; k < len; k++) wmem[off + k] = s[k];
                s += len;
            }
        }
        p = e;
    }
    return (wnimports + wnfuncs) && wstart != 0xFFFFFFFFu ? 0 : -1;
}

static int32_t call_func(uint32_t idx, const int32_t* args, uint32_t nargs);

static int32_t call_import(uint32_t idx, const int32_t* args) {
    if ((int)idx == wimport_fdwrite) {
        uint32_t fd = (uint32_t)args[0];
        uint32_t iov = (uint32_t)args[1];
        uint32_t cnt = (uint32_t)args[2];
        uint32_t out = (uint32_t)args[3];
        uint32_t total = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t p = get32(wmem + iov + i * 8);
            uint32_t l = get32(wmem + iov + i * 8 + 4);
            if (p + l > W_MEM) return -1;
            if (muos_write((int)fd, wmem + p, l) != (int)l) return -1;
            total += l;
        }
        if (out + 4 <= W_MEM) put32(wmem + out, total);
        return 0;
    }
    return 0;
}

static int32_t call_func(uint32_t idx, const int32_t* args, uint32_t nargs) {
    if (idx < wnimports) return call_import(idx, args);

    const wfunc_t* f = &wfuncs[idx - wnimports];
    int32_t locals[W_MAX_LOCAL];
    uint32_t nl = f->nlocals;
    for (uint32_t i = 0; i < nl; i++) locals[i] = 0;
    for (uint32_t i = 0; i < nargs && i < W_MAX_LOCAL; i++) locals[i] = args[i];

    int32_t st[W_STACK];
    uint32_t sp = 0;
    const unsigned char* p = f->code;
    const unsigned char* e = f->code + f->codelen;

    while (p < e) {
        unsigned char op = *p++;
        switch (op) {
            case 0x0B:                  /* end */
                return 0;
            case 0x0F:                  /* return */
                return sp ? st[sp - 1] : 0;
            case 0x1A:                  /* drop */
                if (sp) sp--;
                break;
            case 0x41:                  /* i32.const */
                if (sp < W_STACK) st[sp++] = rd_s32(&p);
                break;
            case 0x20: {                /* local.get */
                uint32_t i = rd_u32(&p);
                if (sp < W_STACK) st[sp++] = i < nl ? locals[i] : 0;
                break;
            }
            case 0x21: {                /* local.set */
                uint32_t i = rd_u32(&p);
                if (sp && i < nl) locals[i] = st[--sp];
                break;
            }
            case 0x22: {                /* local.tee */
                uint32_t i = rd_u32(&p);
                if (sp && i < nl) locals[i] = st[sp - 1];
                break;
            }
            case 0x28: {                /* i32.load */
                p++;                    /* align */
                uint32_t off = rd_u32(&p);
                if (!sp) return 0;
                uint32_t addr = (uint32_t)st[sp - 1] + off;
                st[sp - 1] = (addr + 4 <= W_MEM) ? (int32_t)get32(wmem + addr) : 0;
                break;
            }
            case 0x36: {                /* i32.store */
                p++;
                uint32_t off = rd_u32(&p);
                if (sp < 2) return 0;
                uint32_t val = (uint32_t)st[--sp];
                uint32_t addr = (uint32_t)st[--sp] + off;
                if (addr + 4 <= W_MEM) put32(wmem + addr, val);
                break;
            }
            case 0x6A: case 0x6B: case 0x6C: case 0x71: case 0x72: case 0x73: {
                if (sp < 2) return 0;
                int32_t b = st[--sp], a = st[--sp];
                int32_t r = 0;
                if (op == 0x6A) r = a + b;
                else if (op == 0x6B) r = a - b;
                else if (op == 0x6C) r = a * b;
                else if (op == 0x71) r = a & b;
                else if (op == 0x72) r = a | b;
                else r = a ^ b;
                st[sp++] = r;
                break;
            }
            case 0x10: {                /* call */
                uint32_t fi = rd_u32(&p);
                uint32_t tidx = fi < wnimports ? wimport_type[fi]
                                               : wfuncs[fi - wnimports].type;
                uint32_t np = tidx < wntypes ? wtypes[tidx].nparams : 0;
                uint32_t nr = tidx < wntypes ? wtypes[tidx].nresults : 0;
                if (sp < np) return 0;
                int32_t a[16];
                for (uint32_t i = 0; i < np && i < 16; i++) a[i] = st[sp - np + i];
                sp -= np;
                int32_t r = call_func(fi, a, np);
                if (nr && sp < W_STACK) st[sp++] = r;
                break;
            }
            default:
                muos_puts("WASM-BAD: opcode\n");
                return 0;
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    const char* path = (argc > 1 && argv[1][0]) ? argv[1] : "/lib/hello.wasm";
    int fd = muos_open(path, MUOS_O_RDONLY, 0);
    if (fd < 0) {
        muos_puts("WASM-BAD: open\n");
        return 1;
    }
    static unsigned char filebuf[65536];
    uint32_t n = 0;
    for (;;) {
        int r = muos_read(fd, filebuf + n, sizeof(filebuf) - n);
        if (r <= 0 || n + (uint32_t)r >= sizeof(filebuf)) break;
        n += (uint32_t)r;
    }
    muos_close(fd);
    if (!n) {
        muos_puts("WASM-BAD: empty\n");
        return 1;
    }
    if (parse_module(filebuf, n) != 0) {
        muos_puts("WASM-BAD: module\n");
        return 1;
    }
    call_func(wstart, 0, 0);
    muos_puts("WASM-OK\n");
    return 0;
}
