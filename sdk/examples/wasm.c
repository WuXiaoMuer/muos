/* wasm.c - WebAssembly MVP interpreter (SDK sample).
 *
 * Sections: type/import/function/table/memory/export/elem/code/data.
 * Instructions: i32 arithmetic/comparison/shifts, f32/f64 arithmetic,
 * comparison and conversions, memory load/store (i32/f32/f64), locals,
 * call, call_indirect through the MVP table, structured control flow
 * (block/loop/if/else/br/br_if/br_table/return/select) and drop.
 * One imported WASI function: wasi_snapshot_preview1.fd_write.
 * Memory is one 64KB page.  Block result types are not tracked (branches
 * reset the value stack to the frame height, like a void block).
 */

#include "muos.h"

#define W_MEM       65536u
#define W_MAX_FUNCS 32
#define W_MAX_TYPES 16
#define W_MAX_LOCAL 64
#define W_STACK     256
#define W_TABLE     32
#define W_CTRL      32

typedef union {
    uint64_t u;
    int64_t l;
    double d;
    float f;
    int32_t i;
    uint32_t ui;
    struct { uint32_t lo, hi; } h;
} wval_t;

typedef struct {
    uint32_t nparams;
    uint32_t nresults;
} wtype_t;

typedef struct {
    uint32_t type;
    const unsigned char* code;
    uint32_t codelen;
    uint32_t nparams;
    uint32_t nresults;
    uint32_t nlocals;
    unsigned char ltype[W_MAX_LOCAL];
} wfunc_t;

typedef struct {
    const unsigned char* body;   /* first instruction inside the frame */
    uint32_t sp;                 /* value-stack height at entry */
    int is_loop;
} wctrl_t;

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
static uint32_t wtable[W_TABLE];
static uint32_t wtable_size;
static int wfailed;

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

static void rd_skip64(const unsigned char** p) {
    unsigned char b;
    do { b = *(*p)++; } while (b & 0x80);
}

static int64_t rd_s64(const unsigned char** p) {
    uint64_t r = 0;
    int shift = 0;
    unsigned char b;
    do {
        b = *(*p)++;
        if (shift < 64) r |= (uint64_t)(b & 0x7F) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 64 && (b & 0x40)) r |= (~(uint64_t)0) << shift;
    return (int64_t)r;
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

static void fail(const char* why, uint32_t op) {
    char hex[8];
    static const char* digits = "0123456789abcdef";
    if (wfailed) return;
    wfailed = 1;
    hex[0] = '0';
    hex[1] = 'x';
    hex[2] = digits[(op >> 4) & 0xF];
    hex[3] = digits[op & 0xF];
    hex[4] = '\0';
    muos_puts("WASM-BAD: ");
    muos_puts(why);
    muos_puts(" ");
    muos_puts(hex);
    muos_puts("\n");
}

/* ---- 64-bit helpers (avoid libgcc __divdi3/__fixdfdi in a -nostdlib build) ---- */
static uint64_t u64_div(uint64_t a, uint64_t b) {
    if (!b) return 0;
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1);
        if (r >= b) { r -= b; q |= (uint64_t)1 << i; }
    }
    return q;
}

static uint64_t u64_mod(uint64_t a, uint64_t b) {
    if (!b) return 0;
    uint64_t r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1);
        if (r >= b) r -= b;
    }
    return r;
}

static int64_t s64_div(int64_t a, int64_t b) {
    if (!b) return 0;
    int neg = (a < 0) != (b < 0);
    uint64_t ua = a < 0 ? (uint64_t)(-(a + 1)) + 1 : (uint64_t)a;
    uint64_t ub = b < 0 ? (uint64_t)(-(b + 1)) + 1 : (uint64_t)b;
    int64_t q = (int64_t)u64_div(ua, ub);
    return neg ? -q : q;
}

static int64_t s64_mod(int64_t a, int64_t b) {
    if (!b) return 0;
    uint64_t ua = a < 0 ? (uint64_t)(-(a + 1)) + 1 : (uint64_t)a;
    uint64_t ub = b < 0 ? (uint64_t)(-(b + 1)) + 1 : (uint64_t)b;
    int64_t r = (int64_t)u64_mod(ua, ub);
    return a < 0 ? -r : r;
}

static int64_t f64_to_i64(double x) {
    int neg = x < 0;
    if (neg) x = -x;
    double hi_d = x / 4294967296.0;
    int32_t hi = (int32_t)hi_d;
    double rem = x - (double)hi * 4294967296.0;
    uint32_t lh = (uint32_t)(int32_t)(rem / 65536.0);
    uint32_t ll = (uint32_t)(int32_t)(rem - (double)lh * 65536.0);
    uint64_t v = ((uint64_t)(uint32_t)hi << 32) | ((uint64_t)lh << 16) | ll;
    return neg ? -(int64_t)v : (int64_t)v;
}

static double i64_to_f64(int64_t v) {
    int neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    double r = (double)(uint32_t)(u >> 32) * 4294967296.0 +
               (double)(uint32_t)u;
    return neg ? -r : r;
}

/* ---- little float helpers (no libm in the SDK) ---- */
static double w_sqrt(double x) {
    if (x <= 0.0) return 0.0;
    double r = x > 1.0 ? x * 0.5 : 1.0;
    for (int i = 0; i < 40; i++) r = 0.5 * (r + x / r);
    return r;
}

static double w_floor(double x) {
    int i = (int)x;
    double t = (double)i;
    return (x < 0.0 && x != t) ? t - 1.0 : t;
}

static double w_ceil(double x) {
    int i = (int)x;
    double t = (double)i;
    return (x > 0.0 && x != t) ? t + 1.0 : t;
}

static double w_nearest(double x) {
    double f = w_floor(x);
    return (x - f >= 0.5) ? f + 1.0 : f;
}

static void advance_op(const unsigned char** pp) {
    unsigned char op = *(*pp)++;
    switch (op) {
        case 0x02: case 0x03: case 0x04:
            (*pp)++;                       /* blocktype */
            break;
        case 0x0C: case 0x0D: case 0x10: case 0x11:
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
        case 0x25: case 0x26:
            (void)rd_u32(pp);
            if (op == 0x11) (void)rd_u32(pp);
            break;
        case 0x0E: {
            uint32_t n = rd_u32(pp);
            for (uint32_t i = 0; i <= n; i++) (void)rd_u32(pp);
            break;
        }
        case 0x41: (void)rd_s32(pp); break;
        case 0x42: rd_skip64(pp); break;
        case 0x43: *pp += 4; break;
        case 0x44: *pp += 8; break;
        case 0x28: case 0x29: case 0x2A: case 0x2B:
        case 0x2C: case 0x2D: case 0x2E: case 0x2F:
        case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35:
        case 0x36: case 0x37: case 0x38: case 0x39:
        case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E:
            (*pp)++;                       /* alignment */
            (void)rd_u32(pp);              /* offset */
            break;
        default:
            break;
    }
}

/* Scan forward for the matching `else` (want_else) or `end` at depth 0.
 * Returns 1 for end, 2 for else, 0 when the function body ends first. */
static int scan_ctrl(const unsigned char* p, const unsigned char* e,
                     int want_else, const unsigned char** out) {
    int depth = 0;
    while (p < e) {
        const unsigned char* at = p;
        unsigned char op = *p;
        if (op == 0x02 || op == 0x03 || op == 0x04) {
            depth++;
            advance_op(&p);
            continue;
        }
        if (op == 0x0B) {
            if (depth == 0) { *out = at; return 1; }
            depth--;
            p++;
            continue;
        }
        if (op == 0x05 && depth == 0) {
            if (want_else) { *out = at; return 2; }
            p++;
            continue;
        }
        advance_op(&p);
    }
    return 0;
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
                s += np;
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
        } else if (id == 4) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n; i++) {
                if (*s++ != 0x70) return -1;      /* funcref */
                uint32_t flags = *s++;
                uint32_t min = rd_u32(&s);
                if (flags & 1) rd_u32(&s);
                wtable_size = min > W_TABLE ? W_TABLE : min;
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
        } else if (id == 9) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n; i++) {
                (void)rd_u32(&s);               /* table index */
                if (*s++ != 0x41) return -1;    /* offset: i32.const */
                int32_t off = rd_s32(&s);
                if (*s++ != 0x0B) return -1;
                uint32_t cnt = rd_u32(&s);
                for (uint32_t k = 0; k < cnt; k++) {
                    uint32_t fi = rd_u32(&s);
                    if (off >= 0 && (uint32_t)off + k < W_TABLE)
                        wtable[off + k] = fi;
                }
            }
        } else if (id == 10) {
            uint32_t n = rd_u32(&s);
            for (uint32_t i = 0; i < n && i < W_MAX_FUNCS; i++) {
                uint32_t body = rd_u32(&s);
                const unsigned char* bend = s + body;
                wfunc_t* f = &wfuncs[i];
                f->type = wndef_types[i];
                f->nparams = f->type < wntypes ? wtypes[f->type].nparams : 0;
                f->nresults = f->type < wntypes ? wtypes[f->type].nresults : 0;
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

static wval_t call_func(uint32_t idx, const wval_t* args, uint32_t nargs);

static wval_t call_import(uint32_t idx, const wval_t* args) {
    wval_t r;
    r.u = 0;
    if ((int)idx == wimport_fdwrite) {
        uint32_t fd = args[0].ui;
        uint32_t iov = args[1].ui;
        uint32_t cnt = args[2].ui;
        uint32_t out = args[3].ui;
        uint32_t total = 0;
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t p = get32(wmem + iov + i * 8);
            uint32_t l = get32(wmem + iov + i * 8 + 4);
            if (p + l > W_MEM) return r;
            if (muos_write((int)fd, wmem + p, l) != (int)l) return r;
            total += l;
        }
        if (out + 4 <= W_MEM) put32(wmem + out, total);
    }
    return r;
}

static wval_t call_func(uint32_t idx, const wval_t* args, uint32_t nargs) {
    wval_t rv;
    rv.u = 0;
    if (idx < wnimports) return call_import(idx, args);

    const wfunc_t* f = &wfuncs[idx - wnimports];
    wval_t locals[W_MAX_LOCAL];
    /* Parameters and declared locals share the index space. */
    uint32_t nl = f->nparams + f->nlocals;
    if (nl > W_MAX_LOCAL) nl = W_MAX_LOCAL;
    for (uint32_t i = 0; i < nl; i++) locals[i].u = 0;
    for (uint32_t i = 0; i < nargs && i < nl; i++) locals[i] = args[i];

    wval_t st[W_STACK];
    uint32_t sp = 0;
    wctrl_t cf[W_CTRL];
    uint32_t cn = 0;
    const unsigned char* p = f->code;
    const unsigned char* e = f->code + f->codelen;

#define PUSH(v) do { if (sp < W_STACK) st[sp++] = (v); } while (0)
#define POP(v)  do { if (!sp) { fail("stack", 0); return rv; } (v) = st[--sp]; } while (0)

    while (p < e) {
        unsigned char op = *p++;
        switch (op) {
            case 0x00:                  /* unreachable */
                fail("unreachable", op);
                return rv;
            case 0x02:                  /* block */
            case 0x03: {                /* loop */
                p++;                    /* blocktype */
                if (cn < W_CTRL) {
                    cf[cn].body = p;
                    cf[cn].sp = sp;
                    cf[cn].is_loop = (op == 0x03);
                    cn++;
                }
                break;
            }
            case 0x04: {                /* if */
                wval_t c;
                POP(c);
                p++;                    /* blocktype */
                if (cn >= W_CTRL) break;
                cf[cn].body = p;
                cf[cn].sp = sp;
                cf[cn].is_loop = 0;
                cn++;
                if (c.ui == 0) {
                    const unsigned char* q = 0;
                    int k = scan_ctrl(p, e, 1, &q);
                    if (k == 2) {           /* else: run the else body */
                        p = q + 1;
                    } else if (k == 1) {    /* no else: skip the block */
                        p = q + 1;
                        cn--;
                    } else {
                        p = e;
                        cn--;
                    }
                }
                break;
            }
            case 0x05: {                /* else: then-branch finished */
                const unsigned char* q = 0;
                if (scan_ctrl(p, e, 0, &q)) p = q + 1;
                else p = e;
                if (cn) cn--;
                break;
            }
            case 0x0B:                  /* end */
                if (cn) { cn--; break; }
                return sp ? st[sp - 1] : rv;
            case 0x0C: {                /* br */
                uint32_t d = rd_u32(&p);
                if (d >= cn) { fail("br", op); return rv; }
                uint32_t ti = cn - 1 - d;
                if (cf[ti].is_loop) {
                    p = cf[ti].body;
                    sp = cf[ti].sp;
                    cn = ti + 1;
                } else {
                    const unsigned char* q = 0;
                    if (scan_ctrl(cf[ti].body, e, 0, &q)) p = q + 1;
                    else p = e;
                    sp = cf[ti].sp;
                    cn = ti;
                }
                break;
            }
            case 0x0D: {                /* br_if */
                uint32_t d = rd_u32(&p);
                wval_t c;
                POP(c);
                if (!c.ui) break;
                if (d >= cn) { fail("br_if", op); return rv; }
                uint32_t ti = cn - 1 - d;
                if (cf[ti].is_loop) {
                    p = cf[ti].body;
                    sp = cf[ti].sp;
                    cn = ti + 1;
                } else {
                    const unsigned char* q = 0;
                    if (scan_ctrl(cf[ti].body, e, 0, &q)) p = q + 1;
                    else p = e;
                    sp = cf[ti].sp;
                    cn = ti;
                }
                break;
            }
            case 0x0E: {                /* br_table */
                uint32_t n = rd_u32(&p);
                uint32_t pick = 0;
                wval_t c;
                POP(c);
                for (uint32_t i = 0; i <= n; i++) {
                    uint32_t d = rd_u32(&p);
                    if (i == c.ui || (i == n && c.ui >= n)) pick = d;
                }
                if (pick >= cn) { fail("br_table", op); return rv; }
                uint32_t ti = cn - 1 - pick;
                if (cf[ti].is_loop) {
                    p = cf[ti].body;
                    sp = cf[ti].sp;
                    cn = ti + 1;
                } else {
                    const unsigned char* q = 0;
                    if (scan_ctrl(cf[ti].body, e, 0, &q)) p = q + 1;
                    else p = e;
                    sp = cf[ti].sp;
                    cn = ti;
                }
                break;
            }
            case 0x0F: {                /* return */
                if (sp) rv = st[sp - 1];
                return rv;
            }
            case 0x10: {                /* call */
                uint32_t fi = rd_u32(&p);
                uint32_t np = fi < wnimports ? (wimport_type[fi] < wntypes
                              ? wtypes[wimport_type[fi]].nparams : 0)
                              : wfuncs[fi - wnimports].nparams;
                uint32_t nr = fi < wnimports ? (wimport_type[fi] < wntypes
                              ? wtypes[wimport_type[fi]].nresults : 0)
                              : wfuncs[fi - wnimports].nresults;
                if (sp < np) { fail("call-args", op); return rv; }
                wval_t a[16];
                for (uint32_t i = 0; i < np && i < 16; i++) a[i] = st[sp - np + i];
                sp -= np;
                wval_t r = call_func(fi, a, np);
                if (nr) PUSH(r);
                break;
            }
            case 0x11: {                /* call_indirect */
                uint32_t tidx = rd_u32(&p);
                (void)rd_u32(&p);       /* table index */
                wval_t iv;
                POP(iv);
                if (iv.ui >= wtable_size) { fail("call_indirect", op); return rv; }
                uint32_t fi = wtable[iv.ui];
                uint32_t np = tidx < wntypes ? wtypes[tidx].nparams : 0;
                uint32_t nr = tidx < wntypes ? wtypes[tidx].nresults : 0;
                if (sp < np) { fail("indirect-args", op); return rv; }
                wval_t a[16];
                for (uint32_t i = 0; i < np && i < 16; i++) a[i] = st[sp - np + i];
                sp -= np;
                wval_t r = call_func(fi, a, np);
                if (nr) PUSH(r);
                break;
            }
            case 0x1A:                  /* drop */
                if (sp) sp--;
                break;
            case 0x1B: {                /* select */
                wval_t c, b, a;
                POP(c); POP(b); POP(a);
                PUSH(c.ui ? a : b);
                break;
            }
            case 0x20: {                /* local.get */
                uint32_t i = rd_u32(&p);
                wval_t v;
                v.u = i < nl ? locals[i].u : 0;
                PUSH(v);
                break;
            }
            case 0x21: {                /* local.set */
                uint32_t i = rd_u32(&p);
                wval_t v;
                POP(v);
                if (i < nl) locals[i] = v;
                break;
            }
            case 0x22: {                /* local.tee */
                uint32_t i = rd_u32(&p);
                if (sp && i < nl) locals[i] = st[sp - 1];
                break;
            }
            case 0x28: {                /* i32.load */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t a;
                POP(a);
                uint32_t addr = a.ui + off;
                a.i = (addr + 4 <= W_MEM) ? (int32_t)get32(wmem + addr) : 0;
                PUSH(a);
                break;
            }
            case 0x2A: {                /* f32.load */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t a;
                POP(a);
                uint32_t addr = a.ui + off;
                a.u = (addr + 4 <= W_MEM) ? get32(wmem + addr) : 0;
                PUSH(a);
                break;
            }
            case 0x2B: {                /* f64.load */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t a;
                POP(a);
                uint32_t addr = a.ui + off;
                a.u = 0;
                if (addr + 8 <= W_MEM) {
                    a.h.lo = get32(wmem + addr);
                    a.h.hi = get32(wmem + addr + 4);
                }
                PUSH(a);
                break;
            }
            case 0x36: {                /* i32.store */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t val, a;
                POP(val); POP(a);
                uint32_t addr = a.ui + off;
                if (addr + 4 <= W_MEM) put32(wmem + addr, val.ui);
                break;
            }
            case 0x38: {                /* f32.store */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t val, a;
                POP(val); POP(a);
                uint32_t addr = a.ui + off;
                if (addr + 4 <= W_MEM) put32(wmem + addr, (uint32_t)(val.u & 0xFFFFFFFFu));
                break;
            }
            case 0x39: {                /* f64.store */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t val, a;
                POP(val); POP(a);
                uint32_t addr = a.ui + off;
                if (addr + 8 <= W_MEM) {
                    put32(wmem + addr, val.h.lo);
                    put32(wmem + addr + 4, val.h.hi);
                }
                break;
            }
            case 0x41: {                /* i32.const */
                wval_t v;
                v.i = rd_s32(&p);
                PUSH(v);
                break;
            }
            case 0x42: {                /* i64.const */
                wval_t v;
                v.l = rd_s64(&p);
                PUSH(v);
                break;
            }
            case 0x29: {                /* i64.load */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t a;
                POP(a);
                uint32_t addr = a.ui + off;
                a.u = 0;
                if (addr + 8 <= W_MEM) {
                    a.h.lo = get32(wmem + addr);
                    a.h.hi = get32(wmem + addr + 4);
                }
                PUSH(a);
                break;
            }
            case 0x37: {                /* i64.store */
                p++;
                uint32_t off = rd_u32(&p);
                wval_t val, a;
                POP(val); POP(a);
                uint32_t addr = a.ui + off;
                if (addr + 8 <= W_MEM) {
                    put32(wmem + addr, val.h.lo);
                    put32(wmem + addr + 4, val.h.hi);
                }
                break;
            }
            case 0x43: {                /* f32.const */
                wval_t v;
                v.u = get32(p);
                p += 4;
                PUSH(v);
                break;
            }
            case 0x44: {                /* f64.const */
                wval_t v;
                v.h.lo = get32(p);
                v.h.hi = get32(p + 4);
                p += 8;
                PUSH(v);
                break;
            }
            case 0x45: {                /* i32.eqz */
                wval_t a;
                POP(a);
                a.i = (a.i == 0);
                PUSH(a);
                break;
            }
            case 0x46: case 0x47: case 0x48: case 0x49:
            case 0x4A: case 0x4B: case 0x4C: case 0x4D:
            case 0x4E: case 0x4F: {     /* i32 comparisons */
                wval_t b, a, r;
                POP(b); POP(a);
                int t = 0;
                switch (op) {
                    case 0x46: t = a.i == b.i; break;
                    case 0x47: t = a.i != b.i; break;
                    case 0x48: t = a.i <  b.i; break;
                    case 0x49: t = a.ui < b.ui; break;
                    case 0x4A: t = a.i >  b.i; break;
                    case 0x4B: t = a.ui > b.ui; break;
                    case 0x4C: t = a.i <= b.i; break;
                    case 0x4D: t = a.ui <= b.ui; break;
                    case 0x4E: t = a.i >= b.i; break;
                    default:   t = a.ui >= b.ui; break;
                }
                r.i = t;
                PUSH(r);
                break;
            }
            case 0x6A: case 0x6B: case 0x6C: case 0x6D:
            case 0x6E: case 0x6F: case 0x70:
            case 0x71: case 0x72: case 0x73:
            case 0x74: case 0x75: case 0x76: {   /* i32 arithmetic */
                wval_t b, a, r;
                POP(b); POP(a);
                switch (op) {
                    case 0x6A: r.i = a.i + b.i; break;
                    case 0x6B: r.i = a.i - b.i; break;
                    case 0x6C: r.i = a.i * b.i; break;
                    case 0x6D: r.i = b.i ? a.i / b.i : 0; break;
                    case 0x6E: r.ui = b.ui ? a.ui / b.ui : 0; break;
                    case 0x6F: r.i = b.i ? a.i % b.i : 0; break;
                    case 0x70: r.ui = b.ui ? a.ui % b.ui : 0; break;
                    case 0x71: r.i = a.i & b.i; break;
                    case 0x72: r.i = a.i | b.i; break;
                    case 0x73: r.i = a.i ^ b.i; break;
                    case 0x74: r.i = (int32_t)(a.ui << (b.ui & 31)); break;
                    case 0x75: r.i = a.i >> (b.ui & 31); break;
                    default:   r.ui = a.ui >> (b.ui & 31); break;
                }
                PUSH(r);
                break;
            }
            case 0x5B: case 0x5C: case 0x5D: case 0x5E:
            case 0x5F: case 0x60: {     /* f32 comparisons */
                wval_t b, a, r;
                POP(b); POP(a);
                int t = 0;
                switch (op) {
                    case 0x5B: t = a.f == b.f; break;
                    case 0x5C: t = a.f != b.f; break;
                    case 0x5D: t = a.f <  b.f; break;
                    case 0x5E: t = a.f >  b.f; break;
                    case 0x5F: t = a.f <= b.f; break;
                    default:   t = a.f >= b.f; break;
                }
                r.i = t;
                PUSH(r);
                break;
            }
            case 0x61: case 0x62: case 0x63: case 0x64:
            case 0x65: case 0x66: {     /* f64 comparisons */
                wval_t b, a, r;
                POP(b); POP(a);
                int t = 0;
                switch (op) {
                    case 0x61: t = a.d == b.d; break;
                    case 0x62: t = a.d != b.d; break;
                    case 0x63: t = a.d <  b.d; break;
                    case 0x64: t = a.d >  b.d; break;
                    case 0x65: t = a.d <= b.d; break;
                    default:   t = a.d >= b.d; break;
                }
                r.i = t;
                PUSH(r);
                break;
            }
            case 0x8B: case 0x8C: case 0x8D: case 0x8E:
            case 0x8F: case 0x90: case 0x91:
            case 0x92: case 0x93: case 0x94: case 0x95:
            case 0x96: case 0x97: case 0x98: {   /* f32 ops */
                if (op >= 0x8B && op <= 0x91) {
                    wval_t a;
                    POP(a);
                    switch (op) {
                        case 0x8B: a.f = a.f < 0 ? -a.f : a.f; break;
                        case 0x8C: a.f = -a.f; break;
                        case 0x8D: a.f = (float)w_ceil(a.f); break;
                        case 0x8E: a.f = (float)w_floor(a.f); break;
                        case 0x8F: a.f = (float)(int)a.f; break;
                        case 0x90: a.f = (float)w_nearest(a.f); break;
                        default:   a.f = (float)w_sqrt(a.f); break;
                    }
                    PUSH(a);
                } else {
                    wval_t b, a, r;
                    POP(b); POP(a);
                    switch (op) {
                        case 0x92: r.f = a.f + b.f; break;
                        case 0x93: r.f = a.f - b.f; break;
                        case 0x94: r.f = a.f * b.f; break;
                        case 0x95: r.f = a.f / b.f; break;
                        case 0x96: r.f = a.f < b.f ? a.f : b.f; break;
                        case 0x97: r.f = a.f > b.f ? a.f : b.f; break;
                        default:   r.f = (b.u & 0x80000000u) ?
                                          (a.f < 0 ? -a.f : a.f) :
                                          (a.f < 0 ? a.f : -a.f); break;
                    }
                    PUSH(r);
                }
                break;
            }
            case 0x99: case 0x9A: case 0x9B: case 0x9C:
            case 0x9D: case 0x9E: case 0x9F:
            case 0xA0: case 0xA1: case 0xA2: case 0xA3:
            case 0xA4: case 0xA5: case 0xA6: {   /* f64 ops */
                if (op >= 0x99 && op <= 0x9F) {
                    wval_t a;
                    POP(a);
                    switch (op) {
                        case 0x99: a.d = a.d < 0 ? -a.d : a.d; break;
                        case 0x9A: a.d = -a.d; break;
                        case 0x9B: a.d = w_ceil(a.d); break;
                        case 0x9C: a.d = w_floor(a.d); break;
                        case 0x9D: a.d = (double)(int)a.d; break;
                        case 0x9E: a.d = w_nearest(a.d); break;
                        default:   a.d = w_sqrt(a.d); break;
                    }
                    PUSH(a);
                } else {
                    wval_t b, a, r;
                    POP(b); POP(a);
                    switch (op) {
                        case 0xA0: r.d = a.d + b.d; break;
                        case 0xA1: r.d = a.d - b.d; break;
                        case 0xA2: r.d = a.d * b.d; break;
                        case 0xA3: r.d = a.d / b.d; break;
                        case 0xA4: r.d = a.d < b.d ? a.d : b.d; break;
                        case 0xA5: r.d = a.d > b.d ? a.d : b.d; break;
                        default:   r.d = (b.u >> 63) ?
                                         (a.d < 0 ? -a.d : a.d) :
                                         (a.d < 0 ? a.d : -a.d); break;
                    }
                    PUSH(r);
                }
                break;
            }
            case 0xA8: case 0xA9: {     /* i32.trunc_f32_s/u */
                wval_t a, r;
                POP(a);
                r.i = (int32_t)a.f;
                PUSH(r);
                break;
            }
            case 0xAA: case 0xAB: {     /* i32.trunc_f64_s/u */
                wval_t a, r;
                POP(a);
                r.i = (int32_t)a.d;
                PUSH(r);
                break;
            }
            case 0xB2: case 0xB3: {     /* f32.convert_i32_s/u */
                wval_t a, r;
                POP(a);
                r.f = (op == 0xB2) ? (float)a.i : (float)a.ui;
                PUSH(r);
                break;
            }
            case 0xB6: {                /* f32.demote_f64 */
                wval_t a, r;
                POP(a);
                r.f = (float)a.d;
                PUSH(r);
                break;
            }
            case 0xB7: case 0xB8: {     /* f64.convert_i32_s/u */
                wval_t a, r;
                POP(a);
                r.d = (op == 0xB7) ? (double)a.i : (double)a.ui;
                PUSH(r);
                break;
            }
            case 0xBB: {                /* f64.promote_f32 */
                wval_t a, r;
                POP(a);
                r.d = (double)a.f;
                PUSH(r);
                break;
            }
            case 0xBC: {                /* i32.reinterpret_f32 */
                wval_t a;
                POP(a);
                a.u &= 0xFFFFFFFFu;
                PUSH(a);
                break;
            }
            case 0xBE: {                /* f32.reinterpret_i32 */
                wval_t a;
                POP(a);
                a.u &= 0xFFFFFFFFu;
                PUSH(a);
                break;
            }
            case 0x50: {                /* i64.eqz */
                wval_t a;
                POP(a);
                a.i = (a.u == 0);
                PUSH(a);
                break;
            }
            case 0x51: case 0x52: case 0x53: case 0x54:
            case 0x55: case 0x56: case 0x57: case 0x58:
            case 0x59: case 0x5A: {     /* i64 comparisons */
                wval_t b, a, r;
                POP(b); POP(a);
                int t = 0;
                switch (op) {
                    case 0x51: t = a.l == b.l; break;
                    case 0x52: t = a.l != b.l; break;
                    case 0x53: t = a.l <  b.l; break;
                    case 0x54: t = a.u <  b.u; break;
                    case 0x55: t = a.l >  b.l; break;
                    case 0x56: t = a.u >  b.u; break;
                    case 0x57: t = a.l <= b.l; break;
                    case 0x58: t = a.u <= b.u; break;
                    case 0x59: t = a.l >= b.l; break;
                    default:   t = a.u >= b.u; break;
                }
                r.i = t;
                PUSH(r);
                break;
            }
            case 0x7C: case 0x7D: case 0x7E: case 0x7F:
            case 0x80: case 0x81: case 0x82: case 0x83:
            case 0x84: case 0x85: case 0x86: case 0x87:
            case 0x88: case 0x89: case 0x8A: {   /* i64 arithmetic */
                wval_t b, a, r;
                POP(b); POP(a);
                uint64_t s = b.u & 63;
                switch (op) {
                    case 0x7C: r.l = a.l + b.l; break;
                    case 0x7D: r.l = a.l - b.l; break;
                    case 0x7E: r.l = a.l * b.l; break;
                    case 0x7F: r.l = s64_div(a.l, b.l); break;
                    case 0x80: r.u = u64_div(a.u, b.u); break;
                    case 0x81: r.l = s64_mod(a.l, b.l); break;
                    case 0x82: r.u = u64_mod(a.u, b.u); break;
                    case 0x83: r.u = a.u & b.u; break;
                    case 0x84: r.u = a.u | b.u; break;
                    case 0x85: r.u = a.u ^ b.u; break;
                    case 0x86: r.u = a.u << s; break;
                    case 0x87: r.l = a.l >> s; break;
                    case 0x88: r.u = a.u >> s; break;
                    case 0x89: r.u = s ? ((a.u << s) | (a.u >> (64 - s)))
                                      : a.u; break;
                    default:   r.u = s ? ((a.u >> s) | (a.u << (64 - s)))
                                      : a.u; break;
                }
                PUSH(r);
                break;
            }
            case 0xA7: {                /* i32.wrap_i64 */
                wval_t a;
                POP(a);
                a.i = (int32_t)(a.u & 0xFFFFFFFFu);
                PUSH(a);
                break;
            }
            case 0xAC: case 0xAD: {     /* i64.extend_i32_s/u */
                wval_t a;
                POP(a);
                a.l = (op == 0xAC) ? (int64_t)a.i : (int64_t)(uint64_t)a.ui;
                PUSH(a);
                break;
            }
            case 0xAE: case 0xAF: {     /* i64.trunc_f32_s/u */
                wval_t a;
                POP(a);
                a.l = f64_to_i64((double)a.f);
                PUSH(a);
                break;
            }
            case 0xB0: case 0xB1: {     /* i64.trunc_f64_s/u */
                wval_t a;
                POP(a);
                a.l = f64_to_i64(a.d);
                PUSH(a);
                break;
            }
            case 0xB4: case 0xB5: {     /* f32.convert_i64_s/u */
                wval_t a, r;
                POP(a);
                r.f = (float)i64_to_f64(a.l);
                PUSH(r);
                break;
            }
            case 0xB9: case 0xBA: {     /* f64.convert_i64_s/u */
                wval_t a, r;
                POP(a);
                r.d = i64_to_f64(a.l);
                PUSH(r);
                break;
            }
            case 0xBD: case 0xBF: {     /* i64.reinterpret_f64 / f64.reinterpret_i64 */
                /* the value stack already holds the raw 64-bit pattern */
                break;
            }
            default:
                fail("opcode", op);
                return rv;
        }
    }
    return sp ? st[sp - 1] : rv;
#undef PUSH
#undef POP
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
    if (wfailed) return 1;
    muos_puts("WASM-OK\n");
    return 0;
}
