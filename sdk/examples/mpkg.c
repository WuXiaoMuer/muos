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
 */

#include "muos.h"

#define MPK_HDR 56
#define MPK_ENT 64
#define PATHMAX 160

static unsigned char iobuf[8192];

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
        muos_puts("usage: mpkg install <arc> [root] | list [root] | "
                  "remove <name> [root] | info <name> [root]\n");
        return 1;
    }
    const char* cmd = argv[1];
    if (str_eq(cmd, "install")) {
        if (argc < 3) return 1;
        return install_pkg(argv[2], argc > 3 ? argv[3] : "");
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
