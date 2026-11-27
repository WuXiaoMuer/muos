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
        iobuf[3] != 'P' || iobuf[4] != 'O' || iobuf[5] != '1' ||
        iobuf[6] != ' ')
        return -2;
    iobuf[n] = '\0';

    char* p = (char*)iobuf + 7;
    unsigned cnt = 0;
    while (*p >= '0' && *p <= '9') cnt = cnt * 10 + (unsigned)(*p++ - '0');
    while (*p == ' ') p++;
    unsigned want = parse_hex8(p);
    while (*p && *p != '\n') p++;
    if (*p == '\n') p++;

    /* keyed FNV-1a over the entry lines */
    unsigned h = 2166136261u;
    for (char* q = p; *q; q++) { h ^= (unsigned char)*q; h *= 16777619u; }
    for (const char* k = "MUOS-REPO-V1"; *k; k++) {
        h ^= (unsigned char)*k;
        h *= 16777619u;
    }
    if (h != want) return -3;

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

static int repo_find(const char* name) {
    for (unsigned i = 0; i < repo_n; i++)
        if (str_eq(repo[i].name, name)) return (int)i;
    return -1;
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

static int install_name(const char* name, const char* root, int depth) {
    int i = repo_find(name);
    if (i < 0) {
        muos_puts("MPKG-BAD: no package ");
        muos_puts(name);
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
                char one[32];
                unsigned len = k - start;
                if (len >= sizeof(one)) len = sizeof(one) - 1;
                for (unsigned j = 0; j < len; j++) one[j] = deps[start + j];
                one[len] = '\0';
                if (len && install_name(one, root, depth + 1)) return 1;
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
        return install_name(argv[2], argc > 3 ? argv[3] : "", 0);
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
