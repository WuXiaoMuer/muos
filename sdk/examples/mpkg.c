/* mpkg - MuOS package manager (SDK program).
 *
 * Archive format "MPK1" (little-endian):
 *   header 32B: magic[4] "MPK1" | u32 version | u32 entries | char name[20]
 *   entry  64B: char path[48]  | u32 size | u32 mode | u32 checksum
 *               | u8 type (0=file, 1=directory) | u8 pad[3]
 *   file data follows each file entry (checksum = FNV-1a over the bytes).
 *
 * Install layout: <root>/usr/<path>, manifest <root>/var/pkg/<name>.list.
 * `root` is "" (MuFS) or a mount point such as "/ext2".
 *
 * Repository support (`repo`/`search`/`install <name>`) uses a text index
 * (MREPO1) written by tools/mkrepo.py: one line per package with name,
 * version, size, whole-archive FNV-1a, prefix, dependencies and archive
 * file name.  The index header carries a keyed FNV-1a over the entry lines
 * (integrity only, not a cryptographic signature).  Installing by name
 * resolves dependencies recursively and verifies size+checksum first.
 */

#include "muos.h"

#define MPK_HDR 56
#define MPK_ENT 64
#define PATHMAX 160
#define REPO_MAX 16
#define REPO_BUF 8192

static unsigned char iobuf[8192];

typedef struct {
    char name[24];
    char ver[8];
    unsigned size;
    unsigned fnv;
    char prefix[24];
    char deps[48];
    char arc[40];
} rentry_t;

static rentry_t repo[REPO_MAX];
static unsigned repo_n;
static char repo_base[64];
static char repo_visited[REPO_MAX];

static int install_pkg(const char* arc, const char* root);

static unsigned le32(const unsigned char* p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static int str_eq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void copy_str(char* d, const char* s, unsigned max) {
    unsigned i = 0;
    for (; s[i] && i + 1 < max; i++) d[i] = s[i];
    d[i] = '\0';
}

static void append_str(char* d, const char* s, unsigned max) {
    unsigned n = 0;
    while (d[n]) n++;
    for (unsigned i = 0; s[i] && n + 1 < max; i++) d[n++] = s[i];
    d[n] = '\0';
}

static unsigned fnv_update(unsigned h, const unsigned char* p, unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static int read_full(int fd, void* dst, unsigned n) {
    unsigned got = 0;
    char* p = (char*)dst;
    while (got < n) {
        int r = muos_read(fd, p + got, n - got);
        if (r <= 0) break;
        got += (unsigned)r;
    }
    return (int)got;
}

static void ensure_dir(const char* path) {
    char t[PATHMAX];
    unsigned n = 0;
    for (unsigned i = 0; path[i] && n + 1 < PATHMAX; i++) {
        t[n++] = path[i];
        if (path[i] == '/' && n > 1) {
            t[n - 1] = '\0';
            muos_mkdir(t, 0755);
            t[n - 1] = '/';
        }
    }
    if (n) {
        t[n] = '\0';
        muos_mkdir(t, 0755);
    }
}

static void ensure_parent(const char* path) {
    char t[PATHMAX];
    copy_str(t, path, sizeof(t));
    for (int i = (int)muos_strlen(t) - 1; i > 0; i--) {
        if (t[i] == '/') {
            t[i] = '\0';
            ensure_dir(t);
            return;
        }
    }
}

static void root_path(char* out, const char* root, const char* suffix) {
    copy_str(out, root, PATHMAX);
    append_str(out, suffix, PATHMAX);
}

/* ---- repository index (MREPO1) ---- */

static unsigned parse_hex8(const char* s) {
    unsigned v = 0;
    for (int i = 0; i < 8; i++) {
        char c = s[i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return v;
        v = (v << 4) | d;
    }
    return v;
}

/* ---- SHA-256 + HMAC (index integrity MAC) ---- */

typedef struct {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    uint32_t n;
} sha256_ctx;

static uint32_t rotr32(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

static const uint32_t sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static void sha256_init(sha256_ctx* c) {
    c->h[0] = 0x6a09e667; c->h[1] = 0xbb67ae85;
    c->h[2] = 0x3c6ef372; c->h[3] = 0xa54ff53a;
    c->h[4] = 0x510e527f; c->h[5] = 0x9b05688c;
    c->h[6] = 0x1f83d9ab; c->h[7] = 0x5be0cd19;
    c->len = 0;
    c->n = 0;
}

static void sha256_block(sha256_ctx* c, const unsigned char* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + sha_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_update(sha256_ctx* c, const void* data, unsigned len) {
    const unsigned char* p = (const unsigned char*)data;
    c->len += len;
    while (len) {
        unsigned take = 64 - c->n;
        if (take > len) take = len;
        for (unsigned i = 0; i < take; i++) c->buf[c->n + i] = p[i];
        c->n += take;
        p += take;
        len -= take;
        if (c->n == 64) { sha256_block(c, c->buf); c->n = 0; }
    }
}

static void sha256_final(sha256_ctx* c, unsigned char out[32]) {
    uint64_t bits = c->len * 8;
    unsigned char pad[72];
    unsigned padn = 0;
    pad[padn++] = 0x80;
    while ((c->n + padn) % 64 != 56) pad[padn++] = 0;
    sha256_update(c, pad, padn);
    unsigned char lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(c->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)c->h[i];
    }
}

#define REPO_KEY "MUOS-REPO-KEY-V2"

/* HMAC-SHA256 over the index entry lines (symmetric integrity MAC). */
static void repo_mac(const void* msg, unsigned len, unsigned char out[32]) {
    unsigned char k[64], ip[64], op[64];
    unsigned kl = muos_strlen(REPO_KEY);
    for (unsigned i = 0; i < 64; i++) k[i] = (i < kl) ? (unsigned char)REPO_KEY[i] : 0;
    for (unsigned i = 0; i < 64; i++) {
        ip[i] = (unsigned char)(k[i] ^ 0x36);
        op[i] = (unsigned char)(k[i] ^ 0x5c);
    }
    sha256_ctx c;
    unsigned char inner[32];
    sha256_init(&c);
    sha256_update(&c, ip, 64);
    sha256_update(&c, msg, len);
    sha256_final(&c, inner);
    sha256_init(&c);
    sha256_update(&c, op, 64);
    sha256_update(&c, inner, 32);
    sha256_final(&c, out);
}

static void hex32(const unsigned char* b, char out[65]) {
    static const char* d = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = d[b[i] >> 4];
        out[i * 2 + 1] = d[b[i] & 15];
    }
    out[64] = '\0';
}

/* ---- version helpers (N.N.N comparison and constraints) ---- */

static void ver_parts(const char* s, unsigned* out, int* n) {
    int k = 0;
    while (*s && k < 4) {
        unsigned v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned)(*s - '0'); s++; }
        out[k++] = v;
        if (*s == '.') s++;
        else break;
    }
    for (int i = k; i < 4; i++) out[i] = 0;
    *n = k;
}

static int ver_cmp(const char* a, const char* b) {
    unsigned pa[4], pb[4];
    int na, nb;
    ver_parts(a, pa, &na);
    ver_parts(b, pb, &nb);
    for (int i = 0; i < 4; i++) {
        if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
    }
    return 0;
}

static int ver_ok(const char* ver, const char* op, const char* want) {
    if (!op[0]) return 1;
    int c = ver_cmp(ver, want);
    if (op[0] == '>' && op[1] == '=') return c >= 0;
    if (op[0] == '<' && op[1] == '=') return c <= 0;
    if (op[0] == '>') return c > 0;
    if (op[0] == '<') return c < 0;
    if (op[0] == '=') return c == 0;
    return 1;
}

static void split_dep(const char* tok, char* name, char* op, char* want) {
    unsigned i = 0;
    while (tok[i] && tok[i] != '<' && tok[i] != '>' && tok[i] != '=') i++;
    unsigned ni = i < 23 ? i : 23;
    for (unsigned j = 0; j < ni; j++) name[j] = tok[j];
    name[ni] = '\0';
    unsigned j = i;
    unsigned oi = 0;
    if (tok[j] && (tok[j] == '<' || tok[j] == '>') && tok[j + 1] == '=') {
        op[oi++] = tok[j++];
        op[oi++] = '=';
        j++;
    } else if (tok[j]) {
        op[oi++] = tok[j++];
    }
    op[oi] = '\0';
    unsigned wi = 0;
    while (tok[j] && wi < 15) want[wi++] = tok[j++];
    want[wi] = '\0';
}

/* ---- RSA-2048 signature verification (PKCS#1 v1.5, SHA-256) ----
 * The repository public modulus is compiled in, so tampering with the index
 * cannot be re-signed with an attacker key.  Moderately-sized bignum with
 * Montgomery reduction; e is fixed at 65537, so verification is 16 squarings
 * plus one multiply.  tools/repo_sign.py produces MREPO3 indexes. */

#define RSA_LIMBS 64
#define RSA_BYTES 256

typedef struct { uint32_t v[RSA_LIMBS]; } bn_t;

static bn_t rsa_n;
static uint32_t rsa_n0inv;

/* DEMO/TEST key: tools/repo_demo_key.json holds the matching private key. */
static const char RSA_PUB_N_HEX[] =
    "d72bdf58f69082330613aa575147836998406156c25adfb7f85ec6b2d3daaa9a9335465306f145b03895b87b00dd303d70854bcc26213368b62d43ce80fd0e7d6b8084b81d334f42fdf095f0edde73dff7b8d54f71c8e02b4e65abb42afa051e224a9368b439f46b7495b325a06408828d8be6eb1105d709f41f7ae85de2e70a8083c82c8d142bdf8a55aee4957001f3132bcbd8c7243b4f5919748c37c70138a0a90a78b14ccef560c5c7494fdfd21a00243589c8b9d05c16dac54ad8c0fa2748997ab8ce0bdbf11c20ed622d985f0b77782949e4e8c0eeb6ddbe5e02a14117104c88c6529fa321a2718909e978d607310439c5beda8855e4cb184712ff0d79";

static int hexval_c(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex_to_bytes(const char* s, unsigned nchars, unsigned char* out) {
    if (nchars % 2) return -1;
    for (unsigned i = 0; i < nchars / 2; i++) {
        int hi = hexval_c(s[i * 2]);
        int lo = hexval_c(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return (int)(nchars / 2);
}

static void bn_zero(bn_t* r) {
    for (int i = 0; i < RSA_LIMBS; i++) r->v[i] = 0;
}

static void bn_from_be(bn_t* r, const unsigned char* b, unsigned nbytes) {
    bn_zero(r);
    for (unsigned i = 0; i < nbytes; i++) {
        unsigned bit = (nbytes - 1 - i) * 8;
        r->v[bit / 32] |= (uint32_t)b[i] << (bit % 32);
    }
}

static void bn_to_be(const bn_t* a, unsigned char* out, unsigned nbytes) {
    for (unsigned i = 0; i < nbytes; i++) {
        unsigned bit = (nbytes - 1 - i) * 8;
        out[i] = (unsigned char)(a->v[bit / 32] >> (bit % 32));
    }
}

static int bn_cmp(const bn_t* a, const bn_t* b) {
    for (int i = RSA_LIMBS - 1; i >= 0; i--)
        if (a->v[i] != b->v[i]) return a->v[i] < b->v[i] ? -1 : 1;
    return 0;
}

static void bn_sub_in(bn_t* a, const bn_t* b) {
    uint32_t borrow = 0;
    for (int i = 0; i < RSA_LIMBS; i++) {
        uint64_t d = (uint64_t)a->v[i] - b->v[i] - borrow;
        a->v[i] = (uint32_t)d;
        borrow = (uint32_t)(d >> 32) & 1;
    }
}

static void bn_double_mod(bn_t* r) {
    uint32_t h = 0;
    for (int i = 0; i < RSA_LIMBS; i++) {
        uint32_t nv = (r->v[i] << 1) | h;
        h = r->v[i] >> 31;
        r->v[i] = nv;
    }
    if (h) {
        uint32_t borrow = 0;
        for (int i = 0; i < RSA_LIMBS; i++) {
            uint64_t d = (uint64_t)r->v[i] - rsa_n.v[i] - borrow;
            r->v[i] = (uint32_t)d;
            borrow = (uint32_t)(d >> 32) & 1;
        }
    } else if (bn_cmp(r, &rsa_n) >= 0) {
        bn_sub_in(r, &rsa_n);
    }
}

static uint32_t inv32(uint32_t a) {
    uint32_t x = 1;
    for (int i = 0; i < 5; i++) x *= 2u - a * x;
    return x;
}

/* CIOS Montgomery multiplication: r = a*b*R^-1 mod n. */
static void mont_mul(const bn_t* a, const bn_t* b, bn_t* r) {
    uint32_t t[RSA_LIMBS + 2];
    for (int i = 0; i <= RSA_LIMBS + 1; i++) t[i] = 0;
    for (int i = 0; i < RSA_LIMBS; i++) {
        uint64_t c = 0;
        for (int j = 0; j < RSA_LIMBS; j++) {
            c += (uint64_t)a->v[j] * b->v[i] + t[j];
            t[j] = (uint32_t)c;
            c >>= 32;
        }
        c += t[RSA_LIMBS];
        t[RSA_LIMBS] = (uint32_t)c;
        t[RSA_LIMBS + 1] = (uint32_t)(c >> 32);
        uint32_t m = (uint32_t)(t[0] * rsa_n0inv);
        c = ((uint64_t)m * rsa_n.v[0] + t[0]) >> 32;
        for (int j = 1; j < RSA_LIMBS; j++) {
            c += (uint64_t)m * rsa_n.v[j] + t[j];
            t[j - 1] = (uint32_t)c;
            c >>= 32;
        }
        c += t[RSA_LIMBS];
        t[RSA_LIMBS - 1] = (uint32_t)c;
        t[RSA_LIMBS] = t[RSA_LIMBS + 1] + (uint32_t)(c >> 32);
    }
    for (int i = 0; i < RSA_LIMBS; i++) r->v[i] = t[i];
    if (t[RSA_LIMBS] || bn_cmp(r, &rsa_n) >= 0) bn_sub_in(r, &rsa_n);
}

static int rsa_verify(const unsigned char* msg, unsigned mlen,
                      const unsigned char* sig) {
    unsigned char nbuf[RSA_BYTES];
    if (hex_to_bytes(RSA_PUB_N_HEX, 512, nbuf) != RSA_BYTES) return -1;
    bn_from_be(&rsa_n, nbuf, RSA_BYTES);
    if (!(rsa_n.v[0] & 1)) return -1;
    rsa_n0inv = 0u - inv32(rsa_n.v[0]);

    bn_t s;
    bn_from_be(&s, sig, RSA_BYTES);
    if (bn_cmp(&s, &rsa_n) >= 0) return -1;

    bn_t r2;
    bn_zero(&r2);
    r2.v[0] = 1;
    for (int i = 0; i < 2 * RSA_LIMBS * 32; i++) bn_double_mod(&r2);

    bn_t sm, z, one;
    mont_mul(&s, &r2, &sm);
    z = sm;
    for (int i = 0; i < 16; i++) mont_mul(&z, &z, &z);
    mont_mul(&z, &sm, &z);          /* s^65537 in Montgomery form */
    bn_zero(&one);
    one.v[0] = 1;
    mont_mul(&z, &one, &z);         /* leave Montgomery domain */

    unsigned char got[RSA_BYTES];
    bn_to_be(&z, got, RSA_BYTES);

    unsigned char h[32];
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, msg, mlen);
    sha256_final(&c, h);

    static const unsigned char di[19] = {
        0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20
    };
    unsigned char em[RSA_BYTES];
    unsigned ps = RSA_BYTES - 3 - 19 - 32;
    em[0] = 0x00;
    em[1] = 0x01;
    for (unsigned i = 0; i < ps; i++) em[2 + i] = 0xFF;
    em[2 + ps] = 0x00;
    for (unsigned i = 0; i < 19; i++) em[3 + ps + i] = di[i];
    for (unsigned i = 0; i < 32; i++) em[22 + ps + i] = h[i];
    for (unsigned i = 0; i < RSA_BYTES; i++)
        if (got[i] != em[i]) return -2;
    return 0;
}

static int repo_field(char** pp, char* out, unsigned max) {
    char* p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n') return 0;
    unsigned i = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n') {
        if (i + 1 < max) out[i++] = *p;
        p++;
    }
    out[i] = '\0';
    *pp = p;
    return 1;
}

static int repo_load(const char* path) {
    int fd = muos_open(path, MUOS_O_RDONLY, 0);
    if (fd < 0) return -1;
    int n = read_full(fd, iobuf, REPO_BUF - 1);
    muos_close(fd);
    if (n <= 8 || iobuf[0] != 'M' || iobuf[1] != 'R' || iobuf[2] != 'E' ||
        iobuf[3] != 'P' || iobuf[4] != 'O' ||
        (iobuf[5] != '2' && iobuf[5] != '3') || iobuf[6] != ' ')
        return -2;
    iobuf[n] = '\0';

    char* p = (char*)iobuf + 7;
    unsigned cnt = 0;
    while (*p >= '0' && *p <= '9') cnt = cnt * 10 + (unsigned)(*p++ - '0');
    while (*p == ' ') p++;
    char tok[513];
    unsigned ti = 0;
    while (*p && *p != ' ' && *p != '\n' && ti < 512) tok[ti++] = *p++;
    tok[ti] = '\0';
    while (*p && *p != '\n') p++;
    if (*p == '\n') p++;

    if (iobuf[5] == '2') {
        /* HMAC-SHA256 over the entry lines */
        unsigned char mac[32];
        char mac_hex[65];
        repo_mac(p, muos_strlen(p), mac);
        hex32(mac, mac_hex);
        if (ti != 64 || !str_eq(mac_hex, tok)) return -3;
    } else {
        /* RSA-2048 PKCS#1 v1.5 signature over the entry lines */
        unsigned char sig[RSA_BYTES];
        if (hex_to_bytes(tok, ti, sig) != RSA_BYTES) return -3;
        if (rsa_verify((const unsigned char*)p, muos_strlen(p), sig) != 0)
            return -3;
    }

    /* index directory: every archive is resolved relative to it */
    unsigned dn = muos_strlen(path);
    unsigned cut = 0;
    for (unsigned i = 0; i < dn; i++) if (path[i] == '/') cut = i;
    if (cut && cut + 1 < sizeof(repo_base)) {
        for (unsigned i = 0; i < cut; i++) repo_base[i] = path[i];
        repo_base[cut] = '\0';
    } else {
        repo_base[0] = '\0';
    }

    repo_n = 0;
    while (*p && repo_n < REPO_MAX && repo_n < cnt) {
        rentry_t* r = &repo[repo_n];
        char sz[16], sum[16];
        if (!repo_field(&p, r->name, sizeof(r->name)) ||
            !repo_field(&p, r->ver, sizeof(r->ver)) ||
            !repo_field(&p, sz, sizeof(sz)) ||
            !repo_field(&p, sum, sizeof(sum)) ||
            !repo_field(&p, r->prefix, sizeof(r->prefix)) ||
            !repo_field(&p, r->deps, sizeof(r->deps)) ||
            !repo_field(&p, r->arc, sizeof(r->arc)))
            break;
        r->size = 0;
        for (int i = 0; sz[i] >= '0' && sz[i] <= '9'; i++)
            r->size = r->size * 10 + (unsigned)(sz[i] - '0');
        r->fnv = parse_hex8(sum);
        repo_n++;
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return (int)repo_n;
}

/* Pick the highest installed-index version of `name` satisfying op/want. */
static int repo_best(const char* name, const char* op, const char* want) {
    int best = -1;
    for (unsigned i = 0; i < repo_n; i++) {
        if (!str_eq(repo[i].name, name)) continue;
        if (!ver_ok(repo[i].ver, op, want)) continue;
        if (best < 0 || ver_cmp(repo[i].ver, repo[best].ver) > 0)
            best = (int)i;
    }
    return best;
}

static int check_archive(const char* path, unsigned size, unsigned fnv) {
    int fd = muos_open(path, MUOS_O_RDONLY, 0);
    if (fd < 0) return -1;
    unsigned total = 0, h = 2166136261u;
    int r;
    while ((r = muos_read(fd, iobuf, sizeof(iobuf))) > 0) {
        for (int i = 0; i < r; i++) { h ^= iobuf[i]; h *= 16777619u; }
        total += (unsigned)r;
    }
    muos_close(fd);
    return (total == size && h == fnv) ? 0 : -2;
}

static int install_name(const char* name, const char* op, const char* want,
                        const char* root, int depth) {
    int i = repo_best(name, op, want);
    if (i < 0) {
        muos_puts("MPKG-BAD: unsatisfied ");
        muos_puts(name);
        muos_puts(op);
        muos_puts(want);
        muos_puts("\n");
        return 1;
    }
    if (repo_visited[i]) return 0;
    repo_visited[i] = 1;
    if (depth > 8) {
        muos_puts("MPKG-BAD: dependency depth\n");
        return 1;
    }
    rentry_t* r = &repo[i];

    if (!str_eq(r->deps, "-") && r->deps[0]) {
        char deps[48];
        copy_str(deps, r->deps, sizeof(deps));
        unsigned start = 0;
        for (unsigned k = 0; ; k++) {
            if (deps[k] == ',' || deps[k] == '\0') {
                char one[32], dname[24], dop[3], dwant[16];
                unsigned len = k - start;
                if (len >= sizeof(one)) len = sizeof(one) - 1;
                for (unsigned j = 0; j < len; j++) one[j] = deps[start + j];
                one[len] = '\0';
                if (len) {
                    split_dep(one, dname, dop, dwant);
                    if (install_name(dname, dop, dwant, root, depth + 1))
                        return 1;
                }
                if (!deps[k]) break;
                start = k + 1;
            }
        }
    }

    char path[PATHMAX];
    root_path(path, repo_base, "/");
    append_str(path, r->arc, PATHMAX);
    int c = check_archive(path, r->size, r->fnv);
    if (c != 0) {
        muos_puts("MPKG-CHECKSUM ");
        muos_puts(name);
        muos_puts("\n");
        return 1;
    }
    if (install_pkg(path, root)) return 1;
    if (depth == 0) {
        muos_puts("MPKG-INSTALLED ");
        muos_puts(name);
        muos_puts("\n");
    }
    return 0;
}

static void repo_search(void) {
    for (unsigned i = 0; i < repo_n; i++) {
        muos_puts(repo[i].name);
        muos_puts(" ");
        muos_puts(repo[i].ver);
        muos_puts("\n");
    }
    muos_puts("MPKG-SEARCH-OK ");
    muos_putdec((int)repo_n);
    muos_puts("\n");
}

static int ends_with(const char* s, const char* suf) {
    unsigned ls = muos_strlen(s), lf = muos_strlen(suf);
    if (lf > ls) return 0;
    return str_eq(s + ls - lf, suf);
}

static int install_pkg(const char* arc, const char* root) {
    int fd = muos_open(arc, MUOS_O_RDONLY, 0);
    if (fd < 0) {
        muos_puts("MPKG-BAD: cannot open archive\n");
        return 1;
    }
    unsigned char h[MPK_HDR];
    if (read_full(fd, h, MPK_HDR) != MPK_HDR ||
        h[0] != 'M' || h[1] != 'P' || h[2] != 'K' || h[3] != '1') {
        muos_puts("MPKG-BAD: not an MPK1 archive\n");
        muos_close(fd);
        return 1;
    }
    unsigned count = le32(h + 8);
    char name[21];
    copy_str(name, (const char*)(h + 12), sizeof(name));
    char prefix[25];
    copy_str(prefix, (const char*)(h + 32), sizeof(prefix));
    if (prefix[0] != '/') {
        copy_str(prefix, "/opt/", sizeof(prefix));
        append_str(prefix, name, sizeof(prefix));
    }
    unsigned plen = muos_strlen(prefix);
    while (plen > 1 && prefix[plen - 1] == '/') prefix[--plen] = '\0';

    char listpath[PATHMAX];
    char dir[PATHMAX];
    root_path(dir, root, "/pkg");
    ensure_dir(dir);
    root_path(listpath, root, "/pkg/");
    append_str(listpath, name, PATHMAX);
    append_str(listpath, ".list", PATHMAX);
    int lf = muos_open(listpath, MUOS_O_CREAT | MUOS_O_TRUNC | MUOS_O_WRONLY, 0644);
    if (lf < 0) {
        muos_puts("MPKG-BAD: cannot write manifest\n");
        muos_close(fd);
        return 1;
    }

    unsigned ok = 0, bad = 0;
    static char mlines[4096];
    unsigned mlen = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned char e[MPK_ENT];
        if (read_full(fd, e, MPK_ENT) != MPK_ENT) { bad++; break; }
        char rel[49];
        copy_str(rel, (const char*)(e), sizeof(rel));
        unsigned size = le32(e + 48);
        unsigned mode = le32(e + 52);
        unsigned sum = le32(e + 56);
        unsigned type = e[60];

        char dest[PATHMAX];
        root_path(dest, root, prefix);
        if (plen > 1) append_str(dest, "/", PATHMAX);
        append_str(dest, rel, PATHMAX);

        if (type == 1) {
            ensure_dir(dest);
            ok++;
            continue;
        }

        ensure_parent(dest);
        int ofd = muos_open(dest, MUOS_O_CREAT | MUOS_O_TRUNC | MUOS_O_WRONLY,
                            (int)(mode ? mode : 0644));
        unsigned left = size;
        unsigned hsum = 2166136261u;
        int file_ok = (ofd >= 0);
        while (left && file_ok) {
            unsigned n = left > sizeof(iobuf) ? sizeof(iobuf) : left;
            if (read_full(fd, iobuf, n) != (int)n) { file_ok = 0; break; }
            hsum = fnv_update(hsum, iobuf, n);
            if (muos_write(ofd, iobuf, n) != (int)n) file_ok = 0;
            left -= n;
        }
        if (ofd >= 0) muos_close(ofd);
        if (!file_ok || hsum != sum) {
            bad++;
            /* Consume the rest of a partially-read file to stay in sync. */
            while (left) {
                unsigned n = left > sizeof(iobuf) ? sizeof(iobuf) : left;
                if (read_full(fd, iobuf, n) != (int)n) break;
                left -= n;
            }
            continue;
        }
        unsigned dl = muos_strlen(dest);
        if (mlen + dl + 1 < sizeof(mlines)) {
            for (unsigned k = 0; k < dl; k++) mlines[mlen++] = dest[k];
            mlines[mlen++] = '\n';
        }
        ok++;
    }
    if (mlen) muos_write(lf, mlines, mlen);
    muos_close(lf);
    muos_close(fd);

    if (bad) {
        muos_puts("MPKG-BAD: entries ok=");
        muos_putdec((int)ok);
        muos_puts(" bad=");
        muos_putdec((int)bad);
        muos_puts("\n");
        return 1;
    }
    muos_puts("MPKG-OK ");
    muos_puts(name);
    muos_puts(" files=");
    muos_putdec((int)ok);
    muos_puts("\n");
    return 0;
}

static int list_pkgs(const char* root) {
    char dir[PATHMAX];
    root_path(dir, root, "/pkg");
    int dfd = muos_open(dir, MUOS_O_DIRECTORY, 0);
    if (dfd < 0) {
        muos_puts("MPKG-LIST-OK 0\n");
        return 0;
    }
    int total = 0;
    for (;;) {
        int n = muos_getdents64(dfd, iobuf, sizeof(iobuf));
        if (n <= 0) break;
        int off = 0;
        while (off + 19 <= n) {
            unsigned short rl = (unsigned short)(iobuf[off + 16] |
                                                (iobuf[off + 17] << 8));
            if (rl < 19 || off + (int)rl > n) break;
            char nm[64];
            copy_str(nm, (const char*)(iobuf + off + 19), sizeof(nm));
            if (nm[0] != '.') {
                unsigned len = muos_strlen(nm);
                if (len > 5 && str_eq(nm + len - 5, ".list")) nm[len - 5] = '\0';
                muos_puts(nm);
                muos_puts("\n");
                total++;
            }
            off += rl;
        }
    }
    muos_close(dfd);
    muos_puts("MPKG-LIST-OK ");
    muos_putdec(total);
    muos_puts("\n");
    return 0;
}

static int remove_pkg(const char* name, const char* root) {
    char listpath[PATHMAX];
    root_path(listpath, root, "/pkg/");
    append_str(listpath, name, PATHMAX);
    append_str(listpath, ".list", PATHMAX);

    int fd = muos_open(listpath, MUOS_O_RDONLY, 0);
    if (fd < 0) {
        muos_puts("MPKG-BAD: package not installed\n");
        return 1;
    }
    unsigned removed = 0;
    char line[PATHMAX];
    unsigned n = 0;
    for (;;) {
        char c;
        int r = muos_read(fd, &c, 1);
        if (r <= 0 || c == '\n') {
            if (n) {
                line[n] = '\0';
                if (muos_unlink(line) == 0) removed++;
                n = 0;
            }
            if (r <= 0) break;
            continue;
        }
        if (n + 1 < sizeof(line)) line[n++] = c;
    }
    muos_close(fd);
    muos_unlink(listpath);
    muos_puts("MPKG-REMOVED ");
    muos_puts(name);
    muos_puts(" files=");
    muos_putdec((int)removed);
    muos_puts("\n");
    return 0;
}

static int info_pkg(const char* name, const char* root) {
    char listpath[PATHMAX];
    root_path(listpath, root, "/pkg/");
    append_str(listpath, name, PATHMAX);
    append_str(listpath, ".list", PATHMAX);
    int fd = muos_open(listpath, MUOS_O_RDONLY, 0);
    if (fd < 0) {
        muos_puts("MPKG-BAD: package not installed\n");
        return 1;
    }
    for (;;) {
        int n = muos_read(fd, iobuf, sizeof(iobuf));
        if (n <= 0) break;
        muos_write(1, iobuf, (unsigned)n);
    }
    muos_close(fd);
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        muos_puts("usage: mpkg install <arc|name> [root] | list [root] | "
                  "remove <name> [root] | info <name> [root] | "
                  "repo <index> | search\n");
        return 1;
    }
    const char* cmd = argv[1];
    /* A default repository index, when present as a -initrd module, lets
     * `install <name>` / `search` work without an explicit `repo` call. */
    (void)repo_load("/lib/repo.idx");
    if (str_eq(cmd, "repo")) {
        if (argc < 3) return 1;
        int r = repo_load(argv[2]);
        if (r < 0) {
            muos_puts(r == -1 ? "MPKG-BAD: cannot open repo\n"
                              : "MPKG-BAD: repo format/signature\n");
            return 1;
        }
        muos_puts("MPKG-REPO-OK ");
        muos_putdec(r);
        muos_puts("\n");
        return 0;
    }
    if (str_eq(cmd, "search")) {
        if (!repo_n) {
            muos_puts("MPKG-BAD: no repo loaded\n");
            return 1;
        }
        repo_search();
        return 0;
    }
    if (str_eq(cmd, "install")) {
        if (argc < 3) return 1;
        if (ends_with(argv[2], ".mpk"))
            return install_pkg(argv[2], argc > 3 ? argv[3] : "");
        /* repository install: resolve dependencies, then verify + install */
        if (!repo_n) {
            muos_puts("MPKG-BAD: no repo loaded\n");
            return 1;
        }
        for (unsigned i = 0; i < REPO_MAX; i++) repo_visited[i] = 0;
        return install_name(argv[2], "", "", argc > 3 ? argv[3] : "", 0);
    }
    if (str_eq(cmd, "list")) {
        return list_pkgs(argc > 2 ? argv[2] : "");
    }
    if (str_eq(cmd, "remove")) {
        if (argc < 3) return 1;
        return remove_pkg(argv[2], argc > 3 ? argv[3] : "");
    }
    if (str_eq(cmd, "info")) {
        if (argc < 3) return 1;
        return info_pkg(argv[2], argc > 3 ? argv[3] : "");
    }
    muos_puts("mpkg: unknown command\n");
    return 1;
}
