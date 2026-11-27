#ifndef MUOS_SDK_H
#define MUOS_SDK_H

typedef unsigned int   uint32_t;
typedef int            int32_t;
typedef unsigned char  uint8_t;
typedef unsigned short uint16_t;
typedef unsigned long long uint64_t;
typedef long long      int64_t;

/* Minimal MuOS SDK: Linux i386 syscall ABI (eax=nr, ebx/ecx/edx args). */

static inline int muos_syscall0(int nr) {
    int r;
    __asm__ volatile ("int $0x80" : "=a"(r) : "a"(nr) : "memory");
    return r;
}

static inline int muos_syscall1(int nr, int a) {
    int r;
    __asm__ volatile ("int $0x80" : "=a"(r) : "a"(nr), "b"(a) : "memory");
    return r;
}

static inline int muos_syscall2(int nr, int a, int b) {
    int r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r) : "a"(nr), "b"(a), "c"(b) : "memory");
    return r;
}

static inline int muos_syscall3(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

#define MUOS_SYS_exit   1
#define MUOS_SYS_read   3
#define MUOS_SYS_write  4
#define MUOS_SYS_open   5
#define MUOS_SYS_close  6
#define MUOS_SYS_unlink 10
#define MUOS_SYS_chmod  15
#define MUOS_SYS_lseek 19
#define MUOS_SYS_mkdir 39
#define MUOS_SYS_getdents64 220

#define MUOS_O_RDONLY 0
#define MUOS_O_WRONLY 1
#define MUOS_O_CREAT  0100
#define MUOS_O_TRUNC  01000
#define MUOS_O_DIRECTORY 0x10000
#define MUOS_SEEK_SET 0

static inline int muos_exit(int code)  { return muos_syscall1(MUOS_SYS_exit, code); }
static inline int muos_write(int fd, const void* buf, unsigned len) {
    return muos_syscall3(MUOS_SYS_write, fd, (int)buf, (int)len);
}
static inline int muos_read(int fd, void* buf, unsigned len) {
    return muos_syscall3(MUOS_SYS_read, fd, (int)buf, (int)len);
}
static inline int muos_open(const char* path, int flags, int mode) {
    return muos_syscall3(MUOS_SYS_open, (int)path, flags, mode);
}
static inline int muos_close(int fd) { return muos_syscall1(MUOS_SYS_close, fd); }
static inline int muos_lseek(int fd, int off, int whence) {
    return muos_syscall3(MUOS_SYS_lseek, fd, off, whence);
}
static inline int muos_mkdir(const char* path, int mode) {
    return muos_syscall2(MUOS_SYS_mkdir, (int)path, mode);
}
static inline int muos_unlink(const char* path) {
    return muos_syscall1(MUOS_SYS_unlink, (int)path);
}
static inline int muos_chmod(const char* path, int mode) {
    return muos_syscall2(MUOS_SYS_chmod, (int)path, mode);
}
static inline int muos_getdents64(int fd, void* buf, unsigned len) {
    return muos_syscall3(MUOS_SYS_getdents64, fd, (int)buf, (int)len);
}

static inline unsigned muos_strlen(const char* s) {
    unsigned n = 0;
    while (s[n]) n++;
    return n;
}

static inline void muos_puts(const char* s) {
    muos_write(1, s, muos_strlen(s));
}

static inline void muos_putdec(int v) {
    char b[12];
    int i = 0;
    unsigned u = (v < 0) ? (unsigned)(-v) : (unsigned)v;
    if (v < 0) muos_write(1, "-", 1);
    do { b[i++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (i > 0) { i--; muos_write(1, &b[i], 1); }
}

#endif
