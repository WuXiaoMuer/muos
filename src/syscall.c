#include "syscall.h"
#include "user.h"
#include "fs.h"
#include "gdt.h"
#include "vga.h"
#include "serial.h"
#include "keyboard.h"
#include "string.h"
#include "mm.h"
#include "pit.h"
#include "task.h"
#include "rtc.h"
#include "proc.h"
#include "tss.h"
#include "elf.h"
#include "module.h"
#include "pipe.h"
#include "ata.h"
#include "net.h"
#include "fat.h"
#include "ext2.h"
#include "kheap.h"

/* Mounted block-volume ids (VFS_T_EXT id / user_fd ext_vol). */
#define VFS_VOL_FAT  1
#define VFS_VOL_EXT2 2

/* Mounted block-volume writes are read-modify-rewrite (FAT and ext2 take a
 * whole-file image), so a staging buffer the size of the file is needed.
 * It is heap-allocated per call: the old 256KB static buffer capped file
 * writes, and ext2 writes now follow the double-indirect levels. 8MB is a
 * practical ceiling for ATA-sized rewrites. */
#define VFS_EXT_MAX (8u * 1024u * 1024u)

static int vfs_vol_write(int vol, const char* path, const void* data,
                         uint32_t len) {
    int r = vol == VFS_VOL_FAT
            ? fat_write_file(path, data, len)
            : ext2_write_file(path, data, len);
    return r < 0 ? -1 : 0;
}

static int vfs_vol_delete(int vol, const char* path) {
    return vol == VFS_VOL_FAT ? fat_delete_file(path)
                              : ext2_delete_file(path);
}

static int vfs_vol_mkdir(int vol, const char* path) {
    return vol == VFS_VOL_FAT ? fat_mkdir(path) : ext2_mkdir(path);
}

static int vfs_vol_rename(int vol, const char* old_path, const char* new_path) {
    return vol == VFS_VOL_FAT ? fat_rename_file(old_path, new_path)
                              : ext2_rename_file(old_path, new_path);
}

static int vfs_vol_rmdir(int vol, const char* path) {
    return vol == VFS_VOL_FAT ? fat_rmdir(path) : ext2_rmdir(path);
}

static int vfs_vol_rename_dir(int vol, const char* old_path, const char* new_path) {
    return vol == VFS_VOL_FAT ? fat_rename_dir(old_path, new_path)
                              : ext2_rename_dir(old_path, new_path);
}

/* Defined with the virtual namespace below; do_read/do_write need them
 * before that point. */
static bool_t vfs_mount_prefix(const char* path, int* vol, const char** sub);
static bool_t vfs_mount_present(int vol);
static bool_t vfs_mount_stat(int vol, const char* sub, bool_t* is_dir,
                             uint32_t* size);

/* eventfd/timerfd helpers, implemented next to the epoll block below;
 * do_read/do_write (which appear earlier) use them. */
static bool_t eventfd_take(int id, uint64_t* out);
static bool_t eventfd_put(int id, uint64_t val);
static bool_t timerfd_take(int id, uint64_t* out);
static uint32_t signalfd_take(int id);
static void   sleep_ticks(uint32_t ticks);

/* Linux i386 syscall numbers (the ABI MuOS targets). This is the starter
 * set needed by freestanding user programs; anything else is rejected
 * with -ENOSYS and logged to serial so real binaries can drive the TODO
 * list (see ROADMAP stage 4). */
#define SYS_exit       1
#define SYS_fork       2
#define SYS_read       3
#define SYS_write      4
#define SYS_open       5
#define SYS_close      6
#define SYS_waitpid    7
#define SYS_unlink    10
#define SYS_execve    11
#define SYS_chdir     12
#define SYS_time      13
#define SYS_lseek     19
#define SYS_getpid    20
#define SYS_getuid    24
#define SYS_setuid    23
#define SYS_setgid    46
#define SYS_access    33
#define SYS_kill      37
#define SYS_mkdir     39
#define SYS_rmdir     40
#define SYS_rename    38
#define SYS_setpgid   57
#define SYS_getpgrp   65
#define SYS_setsid    66
#define SYS_getpgid  132
#define SYS_getsid   147
#define SYS_vfork    190
#define SYS_dup       41
#define SYS_brk       45
#define SYS_getgid    47
#define SYS_geteuid   49
#define SYS_getegid   50
#define SYS_ioctl     54
#define SYS_fcntl     55
#define SYS_umask     60
#define SYS_dup2      63
#define SYS_getppid   64
#define SYS_pipe      42
#define SYS_statfs    99
#define SYS_fstatfs  100
#define SYS_sysinfo  116
#define SYS_getgroups 80
#define SYS_gettimeofday 78
#define SYS_wait4    114
#define SYS_waitid   284
#define SIGCHLD       17
#define CLD_EXITED     1
#define WNOHANG        1
#define SYS_clone    120
#define SYS_sigaltstack 186
#define SYS_stat     106
#define SYS_lstat    107
#define SYS_fstat    108
#define SYS_llseek   140
#define SYS_getdents 141
#define SYS_readv    145
#define SYS_writev   146
#define SYS_old_mmap  90
#define SYS_munmap    91
#define SYS_uname    122
#define SYS_modify_ldt 123
#define SYS_mprotect 125
#define SYS_msync    144
#define SYS_rt_sigaction   174
#define SYS_rt_sigprocmask 175
#define SYS_getcwd   183
#define SYS_sendfile 187
#define SYS_clock_gettime 265
#define SYS_clock_getres  266
#define SYS_getrandom     355
#define SYS_utimes   271
#define SYS_futimesat 299
#define SYS_utimensat 320
#define SYS_mmap2    192
#define SYS_stat64   195
#define SYS_lstat64  196
#define SYS_fstat64  197
#define SYS_getuid32        199
#define SYS_getgid32        200
#define SYS_getgroups32     205
#define SYS_geteuid32       201
#define SYS_getegid32       202
#define SYS_getdents64      220
#define SYS_fcntl64         221
#define SYS_statfs64        268
#define SYS_fstatfs64       269
#define SYS_set_thread_area 243
#define SYS_get_thread_area 244
#define SYS_exit_group      252
#define SYS_set_tid_address 258
#define SYS_gettid          224
#define SYS_sched_yield     158
#define SYS_futex           240
#define SYS_set_robust_list 311
#define SYS_get_robust_list 312
#define SYS_mremap          163
#define SYS_mincore         218
#define SYS_clock_nanosleep 267
#define SYS_getcpu          318
#define SYS_prctl           172
#define SYS_madvise         219
#define SYS_tkill           238
#define SYS_sched_setaffinity 241
#define SYS_sched_getaffinity 242
#define SYS_fadvise64       250
#define SYS_tgkill          270

/* Signals (Linux i386 numbers and struct layouts). */
#define SYS_alarm           27
#define SYS_signal          48
#define SYS_sigaction       67
#define SYS_sigreturn      119
#define SYS_sigprocmask    126
#define SYS_sigsuspend     130
#define SYS_rt_sigreturn   173
#define SYS_rt_sigprocmask 175
#define SYS_rt_sigsuspend  179
#define SA_RESTORER        0x04000000
#define SIG_BLOCK    0
#define SIG_UNBLOCK  1
#define SIG_SETMASK  2
#define SIG_NUM_MAX  32

/* clone(2) flags (Linux i386 values). */
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_SETTID   0x01000000

#define TLS_DESC_LIMIT 0xFFFFFu     /* 4GB flat segment limit field */
/* 32-bit time64 ABI used by modern musl for clock_gettime. */
#define SYS_clock_gettime64 403
#define SYS_pipe2           331
#define SYS_epoll_create    254
#define SYS_epoll_ctl       255
#define SYS_epoll_wait      256
#define SYS_epoll_pwait     319
#define SYS_epoll_create1   329
#define SYS_eventfd         323
#define SYS_eventfd2        328
#define SYS_timerfd_create  322
#define SYS_timerfd_settime 325
#define SYS_timerfd_gettime 326
#define SYS_signalfd        321
#define SYS_signalfd4       327
#define SYS_sendfile64      239
#define SYS_statx           383

/* *at family (Linux i386 numbers) and their resolver flags. */
#define SYS_openat          295
#define SYS_mkdirat         296
#define SYS_fstatat64       300
#define SYS_unlinkat        301
#define SYS_renameat        302
#define SYS_readlinkat      305
#define SYS_fchmodat        306
#define SYS_faccessat       307
#define AT_FDCWD           (-100)
#define AT_EMPTY_PATH       0x1000
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_NO_AUTOMOUNT     0x800
#define AT_STATX_SYNC_TYPE  0x6000
#define STATX_ALL           0x0fffu

/* Metadata, truncation, sync and rlimit calls. */
#define SYS_chmod           15
#define SYS_sync            36
#define SYS_setrlimit       75
#define SYS_getrlimit       76
#define SYS_truncate        92
#define SYS_ftruncate       93
#define SYS_fchmod          94
#define SYS_fsync          118
#define SYS_fdatasync      148      /* i386 fdatasync (144 is msync) */
#define SYS_ugetrlimit     191
#define SYS_truncate64     193
#define SYS_ftruncate64    194
#define SYS_prlimit64      340

#define RLIMIT_CPU      0
#define RLIMIT_FSIZE    1
#define RLIMIT_DATA     2
#define RLIMIT_STACK    3
#define RLIMIT_CORE     4
#define RLIMIT_RSS      5
#define RLIMIT_NPROC    6
#define RLIMIT_NOFILE   7
#define RLIMIT_MEMLOCK  8
#define RLIMIT_AS       9
#define RLIM_INFINITY   0xFFFFFFFFu
#define RLIMIT64_SIZE   16

/* poll/select readiness. There is no scheduler yet, so these calls report
 * the current readiness state instead of sleeping: a timeout is treated as
 * already elapsed. */
#define SYS_select      82
#define SYS_newselect  142
#define SYS_poll       168
#define SYS_pselect6   308
#define SYS_ppoll      309
#define POLLIN    0x001
#define POLLOUT   0x004
#define POLLERR   0x008
#define POLLHUP   0x010
#define POLLNVAL  0x020
#define SELECT_MAX_FDS 1024

/* Small remaining POSIX surface: sleep, resource/times, readlink and chown. */
#define SYS_chown       16
#define SYS_times       43
#define SYS_getrusage   77
#define SYS_readlink    85
#define SYS_fchown      95
#define SYS_nanosleep  162
#define SYS_lchown     182
#define SYS_lchown32   198
#define SYS_fchown32   207
#define SYS_chown32    212
#define SYS_fchownat   298
#define RUSAGE_SIZE     72

#define ERR_EPERM      1
#define ERR_EINTR      4
#define ERR_EIO        5
#define ERR_ENOENT     2
#define ERR_ESRCH      3
#define ERR_ENOEXEC    8
#define ERR_EBADF      9
#define ERR_ECHILD    10
#define ERR_EAGAIN    11
#define ERR_EACCES    13
#define ERR_EBUSY     16
#define ERR_EEXIST    17
#define ERR_EXDEV     18
#define ERR_ENOMEM    12
#define ERR_EFAULT    14
#define ERR_ENODEV    19
#define ERR_ENOTDIR   20
#define ERR_EISDIR    21
#define ERR_EINVAL    22
#define ERR_EMFILE    24
#define ERR_ENOSPC    28
#define ERR_EROFS     30
#define ERR_EFBIG     27
#define ERR_ENOTTY    25
#define ERR_ERANGE    34
#define ERR_ENAMETOOLONG 36
#define ERR_ENOSYS    38
#define ERR_ENOTEMPTY 39
#define ERR_ENOTSOCK 88
#define ERR_EMSGSIZE 90
#define ERR_ENOPROTOOPT 92
#define ERR_EAFNOSUPPORT 97
#define ERR_ENOTCONN 107
#define ERR_ETIMEDOUT 110
#define ERR_EPIPE 32
#define ERR_EINPROGRESS 115

/* ---- socket ABI ---- */
#define SYS_socketcall  102
#define SYS_socket      359
#define SYS_socketpair  360
#define SYS_bind        361
#define SYS_connect     362
#define SYS_listen      363
#define SYS_accept4     364
#define SYS_getsockopt  365
#define SYS_setsockopt  366
#define SYS_getsockname 367
#define SYS_getpeername 368
#define SYS_sendto      369
#define SYS_sendmsg     370
#define SYS_recvfrom    371
#define SYS_recvmsg     372
#define SYS_shutdown    373
#define AF_INET          2
#define AF_UNIX          1
#define SHUT_RD          0
#define SHUT_WR          1
#define SHUT_RDWR        2

/* i386 iovec / msghdr layouts shared by readv/writev and sendmsg/recvmsg. */
typedef struct {
    uint32_t base;
    uint32_t len;
} iovec32_t;

typedef struct {
    uint32_t name, namelen;
    uint32_t iov, iovlen;
    uint32_t control, controllen;
    uint32_t flags;
} msghdr32_t;   /* 28 bytes */

/* open(2) flags and mmap(2) constants (Linux i386 values) */
#define O_WRONLY    0x01
#define O_RDWR      0x02
#define O_ACCMODE   0x03
#define O_CREAT     0x40
#define O_TRUNC     0x200
#define O_APPEND    0x400
#define O_NONBLOCK  0x800
#define O_DIRECTORY 0x10000

/* i386 struct stat64 (96 bytes) and legacy struct stat (64 bytes). */
#define STAT64_SIZE 96
#define STAT_OLD_SIZE 64
#define STATX_SIZE 256
#define STATX_BASIC_STATS 0x7ffu
#define STATFS_OLD_SIZE 64
#define STATFS64_SIZE 84
#define SYSINFO_SIZE 64
#define S_IFREG 0100000u
#define S_IFDIR 0040000u
#define S_IFCHR 0020000u
#define S_IFBLK 0060000u
#define S_IFIFO 0010000u
#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define PROT_EXEC     0x4

#define UTS_FIELD 65          /* sizeof each utsname field */
#define UTS_SIZE  390         /* 6 fields */

static uint32_t err(uint32_t code) {
    return (uint32_t)(-(int32_t)code);
}

/* Kernel entropy source for getrandom(2) and /dev/urandom. xorshift32 is
 * seeded once from the RTC epoch mixed with PIT ticks; the state then
 * evolves on every 32-bit word handed out. */
static uint32_t rng_state = 0;
static uint32_t rng_word = 0;

static uint32_t rng_next(void) {
    if (!rng_state) {
        rng_state = rtc_now() ^ (pit_get_ticks() * 2654435761u);
        if (!rng_state) rng_state = 0x9E3779B9u;
    }
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static void rng_fill(uint8_t* dst, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        if ((i & 3) == 0) rng_word = rng_next();
        dst[i] = (uint8_t)(rng_word >> ((i & 3) * 8));
    }
}

static uint32_t read_keyboard_char(uint32_t buf) {
    /* keyboard_getchar spins with interrupts enabled internally, which
     * is required here: int 0x80 also runs with IF=0. */
    char c = keyboard_getchar();
    *(char*)buf = c;
    vga_putchar(c);
    serial_putchar(c);
    return 1;
}

static uint32_t do_write(uint32_t fd, uint32_t buf, uint32_t count) {
    if (count == 0) return 0;
    if (!user_ptr_ok(buf, count)) return err(ERR_EFAULT);

    int kind = user_fd_kind((int)fd);
    if (kind < 0) return err(ERR_EBADF);
    switch (kind) {
        case USER_FD_FILE: {
            int slot = user_fd_slot((int)fd);
            if (slot < 0) return err(ERR_EBADF);
            uint32_t fflags = user_fd_flags((int)fd);
            if ((fflags & O_ACCMODE) == 0) return err(ERR_EBADF);
            uint32_t off = (fflags & O_APPEND) ? fs_fd_size(slot)
                                               : user_fd_offset((int)fd);
            int n = fs_write_at(slot, off, (const char*)buf, count);
            if (n < 0) return err(ERR_EBADF);
            user_fd_set_offset((int)fd, off + (uint32_t)n);
            return (uint32_t)n;
        }
        case USER_FD_DEV_NULL:
        case USER_FD_DEV_ZERO:
        case USER_FD_DEV_URANDOM:
            return count;              /* writes are discarded */
        case USER_FD_STDOUT:
        case USER_FD_STDERR:
        case USER_FD_DEV_CONSOLE:
            for (uint32_t i = 0; i < count; i++) {
                char c = ((const char*)buf)[i];
                vga_putchar(c);
                serial_putchar(c);
            }
            return count;
        case USER_FD_VFILE:
            return err(ERR_EACCES);
        case USER_FD_MODULE:
            return err(ERR_EACCES);
        case USER_FD_EXT: {
            int vol = 0;
            const char* ep = NULL;
            if (!user_fd_ext((int)fd, &vol, &ep)) return err(ERR_EBADF);
            uint32_t fflags = user_fd_flags((int)fd);
            if ((fflags & O_ACCMODE) == 0) return err(ERR_EBADF);
            bool_t is_dir = false;
            uint32_t old = 0;
            if (!vfs_mount_stat(vol, ep, &is_dir, &old) || is_dir)
                return err(ERR_EBADF);
            if (old > VFS_EXT_MAX) return err(ERR_EFBIG);
            uint32_t off = (fflags & O_APPEND) ? old : user_fd_offset((int)fd);
            if (off >= VFS_EXT_MAX || count > VFS_EXT_MAX - off)
                return err(ERR_EFBIG);
            uint32_t nlen = off + count;
            if (nlen < old) nlen = old;     /* overwrite keeps the tail */

            uint8_t* stage = kmalloc(nlen);
            if (!stage) return err(ERR_ENOMEM);
            memset(stage, 0, nlen);
            if (old) {
                int n = vol == VFS_VOL_FAT
                        ? fat_read_at(ep, 0, stage, old)
                        : ext2_read_at(ep, 0, stage, old);
                if (n < 0) {
                    kfree(stage);
                    return err(ERR_EIO);
                }
            }
            memcpy(stage + off, (const void*)buf, count);
            bool_t werr = vfs_vol_write(vol, ep, stage, nlen);
            kfree(stage);
            if (werr) return err(ERR_EIO);
            user_fd_set_offset((int)fd, off + count);
            return count;
        }
        case USER_FD_PIPE_WRITE: {
            int id = user_fd_pipe_id((int)fd);
            if (id < 0) return err(ERR_EBADF);
            int n = pipe_write(id, (const char*)buf, count);
            return n < 0 ? err(ERR_EAGAIN) : (uint32_t)n;
        }
        case USER_FD_EVENTFD: {
            if (count < 8) return err(ERR_EINVAL);
            int id = user_fd_eventfd((int)fd);
            if (id < 0) return err(ERR_EBADF);
            uint64_t v = 0;
            memcpy(&v, (const void*)buf, 8);
            if (v == 0xFFFFFFFFFFFFFFFFull) return err(ERR_EINVAL);
            for (;;) {
                if (eventfd_put(id, v)) return 8;
                if (user_fd_flags((int)fd) & O_NONBLOCK) return err(ERR_EAGAIN);
                if (proc_signal_pending()) return err(ERR_EINTR);
                sleep_ticks(1);
            }
        }
        case USER_FD_TIMERFD:
            return err(ERR_EINVAL);   /* timerfds only report expirations */
        case USER_FD_SIGNALFD:
            return err(ERR_EINVAL);   /* signalfds are read-only */
        case USER_FD_DEV_ATA: {
            uint32_t off = user_fd_offset((int)fd);
            int n = ata_write_bytes(off, (const void*)buf, count);
            if (n < 0) return err((uint32_t)-n);
            user_fd_set_offset((int)fd, off + (uint32_t)n);
            return (uint32_t)n;
        }
        case USER_FD_DIR:
            return err(ERR_EISDIR);
        default:
            return err(ERR_EBADF);     /* e.g. writing to stdin */
    }
}

static uint32_t do_read(registers_t* regs, uint32_t fd, uint32_t buf,
                        uint32_t count) {
    if (count == 0) return 0;
    if (!user_ptr_ok(buf, count)) return err(ERR_EFAULT);

    int kind = user_fd_kind((int)fd);
    if (kind < 0) return err(ERR_EBADF);
    switch (kind) {
        case USER_FD_FILE: {
            int slot = user_fd_slot((int)fd);
            if (slot < 0) return err(ERR_EBADF);
            if ((user_fd_flags((int)fd) & O_ACCMODE) == O_WRONLY)
                return err(ERR_EBADF);
            uint32_t off = user_fd_offset((int)fd);
            int n = fs_read_at(slot, off, (char*)buf, count);
            if (n < 0) return err(ERR_EBADF);
            user_fd_set_offset((int)fd, off + (uint32_t)n);
            return (uint32_t)n;
        }
        case USER_FD_VFILE: {
            const char* data = NULL;
            uint32_t len = user_fd_vfile((int)fd, &data);
            uint32_t off = user_fd_offset((int)fd);
            if (off >= len) return 0;
            uint32_t n = len - off;
            if (n > count) n = count;
            memcpy((void*)buf, data + off, n);
            user_fd_set_offset((int)fd, off + n);
            return n;
        }
        case USER_FD_DEV_NULL:
            return 0;
        case USER_FD_DEV_ZERO:
            memset((void*)buf, 0, count);
            return count;
        case USER_FD_DEV_URANDOM:
            rng_fill((uint8_t*)buf, count);
            return count;
        case USER_FD_STDIN:
        case USER_FD_DEV_CONSOLE:
            if (!keyboard_haschar()) {
                if (user_fd_flags(fd) & O_NONBLOCK) return err(ERR_EAGAIN);
                proc_t* p = proc_current();
                if (p && p->pid != 1 &&
                    proc_block_current_ext(regs, PROC_WAIT_READ, buf,
                                           (int32_t)count, 0, false,
                                           (int32_t)fd))
                    return 0;     /* the console IRQ completes the read */
            }
            return read_keyboard_char(buf);
        case USER_FD_PIPE_READ: {
            int id = user_fd_pipe_id((int)fd);
            if (id < 0) return err(ERR_EBADF);
            int n = pipe_read(id, (char*)buf, count);
            if (n == 0 && pipe_writers(id) > 0) {
                if (user_fd_flags(fd) & O_NONBLOCK) return err(ERR_EAGAIN);
                proc_t* p = proc_current();
                if (p && p->pid != 1 &&
                    proc_block_current_ext(regs, PROC_WAIT_READ, buf,
                                           (int32_t)count, 0, false,
                                           (int32_t)fd))
                    return 0;     /* a writer fills the buffer and eax */
            }
            return n < 0 ? err(ERR_EBADF) : (uint32_t)n;
        }
        case USER_FD_EVENTFD: {
            if (count < 8) return err(ERR_EINVAL);
            int id = user_fd_eventfd((int)fd);
            if (id < 0) return err(ERR_EBADF);
            for (;;) {
                uint64_t v = 0;
                if (eventfd_take(id, &v)) {
                    memcpy((void*)buf, &v, 8);
                    return 8;
                }
                if (user_fd_flags((int)fd) & O_NONBLOCK) return err(ERR_EAGAIN);
                if (proc_signal_pending()) return err(ERR_EINTR);
                sleep_ticks(1);
            }
        }
        case USER_FD_TIMERFD: {
            if (count < 8) return err(ERR_EINVAL);
            int id = user_fd_timerfd((int)fd);
            if (id < 0) return err(ERR_EBADF);
            for (;;) {
                uint64_t v = 0;
                if (timerfd_take(id, &v)) {
                    memcpy((void*)buf, &v, 8);
                    return 8;
                }
                if (user_fd_flags((int)fd) & O_NONBLOCK) return err(ERR_EAGAIN);
                if (proc_signal_pending()) return err(ERR_EINTR);
                sleep_ticks(1);
            }
        }
        case USER_FD_SIGNALFD: {
            if (count < 128) return err(ERR_EINVAL);
            int id = user_fd_signalfd((int)fd);
            if (id < 0) return err(ERR_EBADF);
            for (;;) {
                uint32_t signo = signalfd_take(id);
                if (signo) {
                    /* 128-byte signalfd_siginfo; only ssi_signo is filled,
                     * the rest of the MuOS signal model has no queue. */
                    memset((void*)buf, 0, 128);
                    *(uint32_t*)buf = signo;
                    return 128;
                }
                if (user_fd_flags((int)fd) & O_NONBLOCK) return err(ERR_EAGAIN);
                /* Park like the console/pipe reads: the scheduler only
                 * preempts at the ring3 boundary, so a kernel spin loop
                 * would starve the process that is about to send.  A
                 * directed signal completes the read with eax=128 (or
                 * wakes it with -EINTR when the signal does not match). */
                proc_t* p = proc_current();
                if (p && p->pid != 1 &&
                    proc_block_current_ext(regs, PROC_WAIT_READ, buf,
                                           (int32_t)count, 0, false,
                                           (int32_t)fd))
                    return 0;
                return err(ERR_EAGAIN);
            }
        }
        case USER_FD_DEV_ATA: {
            uint32_t off = user_fd_offset((int)fd);
            int n = ata_read_bytes(off, (void*)buf, count);
            if (n < 0) return err((uint32_t)-n);
            user_fd_set_offset((int)fd, off + (uint32_t)n);
            return (uint32_t)n;
        }
        case USER_FD_MODULE: {
            int mi = -1;
            if (!user_fd_module((int)fd, &mi)) return err(ERR_EBADF);
            uint32_t start = 0, end = 0;
            if (!modules_get((uint32_t)mi, &start, &end)) return err(ERR_EBADF);
            uint32_t len = end - start;
            uint32_t off = user_fd_offset((int)fd);
            if (off >= len) return 0;
            uint32_t n = len - off;
            if (n > count) n = count;
            memcpy((void*)buf, (const void*)(start + off), n);
            user_fd_set_offset((int)fd, off + n);
            return n;
        }
        case USER_FD_EXT: {
            int vol = 0;
            const char* ep = NULL;
            if (!user_fd_ext((int)fd, &vol, &ep)) return err(ERR_EBADF);
            if ((user_fd_flags((int)fd) & O_ACCMODE) == O_WRONLY)
                return err(ERR_EBADF);
            uint32_t off = user_fd_offset((int)fd);
            int n = vol == VFS_VOL_FAT
                    ? fat_read_at(ep, off, (void*)buf, count)
                    : ext2_read_at(ep, off, (void*)buf, count);
            if (n < 0) return err(ERR_EIO);
            user_fd_set_offset((int)fd, off + (uint32_t)n);
            return (uint32_t)n;
        }
        case USER_FD_DIR:
            return err(ERR_EISDIR);
        default:
            return err(ERR_EBADF);     /* reading from stdout/stderr */
    }
}

/* Copy a user-space NUL-terminated string into a kernel buffer. */
static bool_t copy_user_string(uint32_t ptr, char* dst, uint32_t max) {
    if (max == 0 || !user_ptr_ok(ptr, 1)) return false;
    for (uint32_t i = 0; i < max; i++) {
        if (!user_ptr_ok(ptr + i, 1)) return false;
        char c = ((const char*)ptr)[i];
        dst[i] = c;
        if (c == '\0') return true;
    }
    dst[max - 1] = '\0';   /* silently truncate over-long paths */
    return true;
}

/* ---- virtual namespace: flat RAM FS at "/" plus /dev, /proc, /etc ---- */

#define VFS_T_NONE  0
#define VFS_T_FILE  1
#define VFS_T_DIR    2
#define VFS_T_DEV    3
#define VFS_T_VFILE  4
#define VFS_T_MODULE 5
#define VFS_T_EXT    6
#define VFS_T_BLOB   7     /* raw Multiboot module exposed as a read-only file */

#define VFS_DIR_ROOT 1
#define VFS_DIR_DEV  2
#define VFS_DIR_PROC 3
#define VFS_DIR_ETC  4
#define VFS_DIR_PID  5
#define VFS_DIR_BIN  6
#define VFS_DIR_USRBIN 7
#define VFS_DIR_SBIN 8
#define VFS_DIR_REAL 9
#define VFS_DIR_FAT  10
#define VFS_DIR_EXT2 11

#define VFS_DEV_NULL    1
#define VFS_DEV_ZERO    2
#define VFS_DEV_CONSOLE 3
#define VFS_DEV_URANDOM 4
#define VFS_DEV_ATA     5

#define VFS_VF_MEMINFO 1
#define VFS_VF_UPTIME  2
#define VFS_VF_VERSION 3
#define VFS_VF_CPUINFO 4
#define VFS_VF_MOUNTS  5
#define VFS_VF_MTAB    6
#define VFS_VF_PID_STAT    7
#define VFS_VF_PID_STATUS  8
#define VFS_VF_PID_CMDLINE 9
#define VFS_VF_PID_COMM    10
#define VFS_VF_LOADAVG     11
#define VFS_VF_STAT        12
#define VFS_VF_MAPS        13
#define VFS_VF_PID_MAPS    14

typedef struct {
    int  type;
    int  slot;       /* VFS_T_FILE */
    int  id;         /* directory / device / proc-file id */
    uint32_t pid;    /* VFS_DIR_PID / VFS_VF_PID_* */
    char path[USER_FD_PATH_MAX];
} vfs_ent_t;

static bool_t has_slash(const char* s) {
    for (; *s; s++) if (*s == '/') return true;
    return false;
}

/* Canonicalize a path against the process cwd ("." and ".." supported).
 * Returns 0 with an absolute path in out, or -ENAMETOOLONG. */
static uint32_t vfs_normalize(const char* in, char* out, uint32_t max) {
    char tmp[USER_FD_PATH_MAX];
    uint32_t n = 0;
    tmp[0] = '\0';

    if (in[0] != '/') {
        const char* cwd = user_cwd_get();
        if (cwd[0] == '/' && cwd[1] != '\0') {
            uint32_t cl = strlen(cwd);
            if (cl >= sizeof(tmp)) return err(ERR_ENAMETOOLONG);
            strncpy(tmp, cwd, sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = '\0';
            n = cl;
        }
    }

    const char* p = in;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') p++;
        uint32_t len = (uint32_t)(p - start);

        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (n == 0) continue;
            uint32_t i = n;
            while (i > 0 && tmp[i - 1] != '/') i--;
            n = i ? i - 1 : 0;        /* cut at the slash; root is empty */
            tmp[n] = '\0';
            continue;
        }
        if (n + len + 2 >= sizeof(tmp)) return err(ERR_ENAMETOOLONG);
        tmp[n++] = '/';
        memcpy(tmp + n, start, len);
        n += len;
        tmp[n] = '\0';
    }

    if (n == 0) {
        if (max < 2) return err(ERR_ENAMETOOLONG);
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }
    if (n + 1 > max) return err(ERR_ENAMETOOLONG);
    memcpy(out, tmp, n + 1);
    return 0;
}

static int vfs_proc_file_id(const char* name) {
    if (strcmp(name, "meminfo") == 0) return VFS_VF_MEMINFO;
    if (strcmp(name, "uptime") == 0) return VFS_VF_UPTIME;
    if (strcmp(name, "version") == 0) return VFS_VF_VERSION;
    if (strcmp(name, "cpuinfo") == 0) return VFS_VF_CPUINFO;
    if (strcmp(name, "mounts") == 0) return VFS_VF_MOUNTS;
    if (strcmp(name, "loadavg") == 0) return VFS_VF_LOADAVG;
    if (strcmp(name, "stat") == 0) return VFS_VF_STAT;
    if (strcmp(name, "maps") == 0) return VFS_VF_MAPS;
    return 0;
}

static int vfs_proc_pid_file_id(const char* name) {
    if (strcmp(name, "stat") == 0) return VFS_VF_PID_STAT;
    if (strcmp(name, "status") == 0) return VFS_VF_PID_STATUS;
    if (strcmp(name, "cmdline") == 0) return VFS_VF_PID_CMDLINE;
    if (strcmp(name, "comm") == 0) return VFS_VF_PID_COMM;
    if (strcmp(name, "maps") == 0) return VFS_VF_PID_MAPS;
    return 0;
}

/* "/proc/self" resolves to the running process; other names must be digits. */
static bool_t vfs_parse_pid_token(const char* s, uint32_t* out) {
    if (strcmp(s, "self") == 0) {
        proc_t* p = proc_current();
        if (!p) return false;
        *out = p->pid;
        return true;
    }
    if (!*s) return false;
    uint32_t v = 0;
    for (const char* p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10u + (uint32_t)(*p - '0');
    }
    if (v == 0) return false;
    *out = v;
    return true;
}

/* "/fat" and "/ext2" are the read-only mounts for the ATA volumes. The
 * prefix check is independent of presence so an absent mount never falls
 * through to the RAM FS namespace. */
static bool_t vfs_mount_prefix(const char* path, int* vol, const char** sub) {
    if (strncmp(path, "/fat", 4) == 0 && (path[4] == '/' || path[4] == '\0')) {
        *vol = VFS_VOL_FAT;
        *sub = path[4] == '/' ? path + 5 : path + 4;
        return true;
    }
    if (strncmp(path, "/ext2", 5) == 0 && (path[5] == '/' || path[5] == '\0')) {
        *vol = VFS_VOL_EXT2;
        *sub = path[5] == '/' ? path + 6 : path + 5;
        return true;
    }
    return false;
}

static bool_t vfs_mount_present(int vol) {
    return vol == VFS_VOL_FAT ? fat_present() : ext2_present();
}

static bool_t vfs_mount_stat(int vol, const char* sub, bool_t* is_dir,
                             uint32_t* size) {
    return vol == VFS_VOL_FAT ? fat_stat(sub, is_dir, size)
                              : ext2_stat(sub, is_dir, size);
}

static uint32_t vfs_lookup(const char* in, vfs_ent_t* e) {
    memset(e, 0, sizeof(*e));
    uint32_t rc = vfs_normalize(in, e->path, USER_FD_PATH_MAX);
    if ((int32_t)rc < 0) return rc;

    if (strcmp(e->path, "/") == 0) { e->type = VFS_T_DIR; e->id = VFS_DIR_ROOT; return 0; }
    if (strcmp(e->path, "/dev") == 0) { e->type = VFS_T_DIR; e->id = VFS_DIR_DEV; return 0; }
    if (strcmp(e->path, "/proc") == 0) { e->type = VFS_T_DIR; e->id = VFS_DIR_PROC; return 0; }
    if (strcmp(e->path, "/etc") == 0) { e->type = VFS_T_DIR; e->id = VFS_DIR_ETC; return 0; }
    if (strcmp(e->path, "/bin") == 0) { e->type = VFS_T_DIR; e->id = VFS_DIR_BIN; return 0; }
    if (strcmp(e->path, "/usr/bin") == 0) { e->type = VFS_T_DIR; e->id = VFS_DIR_USRBIN; return 0; }
    if (strcmp(e->path, "/sbin") == 0) { e->type = VFS_T_DIR; e->id = VFS_DIR_SBIN; return 0; }

    int mvol = 0;
    const char* msub = NULL;
    if (vfs_mount_prefix(e->path, &mvol, &msub)) {
        if (!vfs_mount_present(mvol)) return err(ERR_ENOENT);
        bool_t is_dir = false;
        uint32_t msize = 0;
        if (!vfs_mount_stat(mvol, msub, &is_dir, &msize)) return err(ERR_ENOENT);
        if (is_dir) {
            e->type = VFS_T_DIR;
            e->id = mvol == VFS_VOL_FAT ? VFS_DIR_FAT : VFS_DIR_EXT2;
        } else {
            e->type = VFS_T_EXT;
            e->id = (uint32_t)mvol;
        }
        return 0;
    }

    /* Module-backed files: /lib/<name> matches a -initrd module by base
     * name, /mod/<n> exposes module n directly. This lets a real loader
     * read larger shared libraries than the 64KB RAM FS slots allow. */
    if (strncmp(e->path, "/lib/", 5) == 0) {
        int mi = module_find_name(e->path + 5);
        if (mi >= 0) { e->type = VFS_T_BLOB; e->id = (uint32_t)mi; return 0; }
    }
    if (strncmp(e->path, "/mod/", 5) == 0) {
        const char* n = e->path + 5;
        uint32_t idx = 0;
        if (!*n) return err(ERR_ENOENT);
        for (const char* p = n; *p; p++) {
            if (*p < '0' || *p > '9') return err(ERR_ENOENT);
            idx = idx * 10u + (uint32_t)(*p - '0');
        }
        uint32_t s = 0, en = 0;
        if (!modules_get(idx, &s, &en)) return err(ERR_ENOENT);
        e->type = VFS_T_BLOB;
        e->id = idx;
        return 0;
    }

    if (strncmp(e->path, "/dev/", 5) == 0) {
        const char* n = e->path + 5;
        if (has_slash(n)) return err(ERR_ENOENT);
        if (strcmp(n, "null") == 0) { e->type = VFS_T_DEV; e->id = VFS_DEV_NULL; return 0; }
        if (strcmp(n, "zero") == 0) { e->type = VFS_T_DEV; e->id = VFS_DEV_ZERO; return 0; }
        if (strcmp(n, "console") == 0) { e->type = VFS_T_DEV; e->id = VFS_DEV_CONSOLE; return 0; }
        if (strcmp(n, "urandom") == 0) { e->type = VFS_T_DEV; e->id = VFS_DEV_URANDOM; return 0; }
        if (strcmp(n, "random") == 0) { e->type = VFS_T_DEV; e->id = VFS_DEV_URANDOM; return 0; }
        if (strcmp(n, "hda") == 0) {
            if (!ata_present()) return err(ERR_ENODEV);
            e->type = VFS_T_DEV;
            e->id = VFS_DEV_ATA;
            return 0;
        }
        return err(ERR_ENOENT);
    }
    if (strncmp(e->path, "/proc/", 6) == 0) {
        const char* n = e->path + 6;
        if (!has_slash(n)) {
            int id = vfs_proc_file_id(n);
            if (id) {
                e->type = VFS_T_VFILE;
                e->id = id;
                return 0;
            }
            uint32_t pid = 0;
            if (vfs_parse_pid_token(n, &pid) && proc_find(pid)) {
                e->type = VFS_T_DIR;
                e->id = VFS_DIR_PID;
                e->pid = pid;
                return 0;
            }
            return err(ERR_ENOENT);
        }

        const char* slash = n;
        while (*slash && *slash != '/') slash++;
        uint32_t tok_len = (uint32_t)(slash - n);
        if (tok_len == 0 || tok_len >= 16) return err(ERR_ENOENT);
        char token[16];
        memcpy(token, n, tok_len);
        token[tok_len] = '\0';

        uint32_t pid = 0;
        if (!vfs_parse_pid_token(token, &pid) || !proc_find(pid))
            return err(ERR_ENOENT);

        const char* fname = slash + 1;
        if (has_slash(fname)) return err(ERR_ENOENT);
        int fid = vfs_proc_pid_file_id(fname);
        if (!fid) return err(ERR_ENOENT);
        e->type = VFS_T_VFILE;
        e->id = fid;
        e->pid = pid;
        return 0;
    }
    if (strncmp(e->path, "/etc/", 5) == 0) {
        const char* n = e->path + 5;
        if (strcmp(n, "mtab") == 0) { e->type = VFS_T_VFILE; e->id = VFS_VF_MTAB; return 0; }
        return err(ERR_ENOENT);
    }

    /* Virtual executable namespace: any /bin/<name> maps to the first
     * Multiboot module (the BusyBox binary), so BusyBox's shell can exec
     * applets by PATH without a real /bin/busybox file. */
    const char* prog = NULL;
    if (strncmp(e->path, "/bin/", 5) == 0) prog = e->path + 5;
    else if (strncmp(e->path, "/usr/bin/", 9) == 0) prog = e->path + 9;
    else if (strncmp(e->path, "/sbin/", 6) == 0) prog = e->path + 6;
    if (prog) {
        if (!*prog || has_slash(prog) || modules_count() == 0)
            return err(ERR_ENOENT);
        e->type = VFS_T_MODULE;
        e->id = 0;
        return 0;
    }

    const char* name = e->path + 1;
    if (fs_is_dir(name)) {
        e->type = VFS_T_DIR;
        e->id = VFS_DIR_REAL;
        return 0;
    }
    int slot = fs_open(name);
    if (slot < 0) return err(ERR_ENOENT);
    e->type = VFS_T_FILE;
    e->slot = slot;
    return 0;
}

/* ---- generated /proc content ---- */

static uint32_t sb_add(char* b, uint32_t pos, uint32_t max, const char* s) {
    while (*s && pos + 1 < max) b[pos++] = *s++;
    b[pos] = '\0';
    return pos;
}

static uint32_t sb_dec(char* b, uint32_t pos, uint32_t max, uint32_t v) {
    char tmp[12];
    uint32_t n = u32_to_dec(tmp, v);
    if (n > max - 1 - pos) n = max - 1 - pos;
    memcpy(b + pos, tmp, n);
    pos += n;
    b[pos] = '\0';
    return pos;
}

static uint32_t sb_dec02(char* b, uint32_t pos, uint32_t max, uint32_t v) {
    if (v < 10) pos = sb_add(b, pos, max, "0");
    return sb_dec(b, pos, max, v);
}

/* Eight lowercase hex digits, Linux /proc style. */
static uint32_t sb_hex8(char* b, uint32_t pos, uint32_t max, uint32_t v) {
    for (int i = 7; i >= 0; i--) {
        uint32_t nib = (v >> (i * 4)) & 0xF;
        if (pos + 1 >= max) break;
        b[pos++] = (char)(nib < 10 ? '0' + nib : 'a' + (nib - 10));
    }
    b[pos] = '\0';
    return pos;
}

static uint32_t vfs_vfile_text(int id, uint32_t pid, char* out, uint32_t max) {
    uint32_t pos = 0;
    out[0] = '\0';

    switch (id) {
        case VFS_VF_MEMINFO: {
            uint32_t total_kb = mm_get_total_pages() * (PAGE_SIZE / 1024);
            uint32_t free_kb = mm_get_free_pages() * (PAGE_SIZE / 1024);
            pos = sb_add(out, pos, max, "MemTotal:       ");
            pos = sb_dec(out, pos, max, total_kb);
            pos = sb_add(out, pos, max, " kB\nMemFree:        ");
            pos = sb_dec(out, pos, max, free_kb);
            pos = sb_add(out, pos, max, " kB\nMemAvailable:   ");
            pos = sb_dec(out, pos, max, free_kb);
            pos = sb_add(out, pos, max, " kB\nBuffers:        0 kB\nCached:         0 kB\n");
            pos = sb_add(out, pos, max, "SwapTotal:      0 kB\nSwapFree:       0 kB\n");
            break;
        }
        case VFS_VF_UPTIME: {
            uint32_t t = pit_get_ticks();   /* 100 Hz */
            pos = sb_dec(out, pos, max, t / 100);
            pos = sb_add(out, pos, max, ".");
            pos = sb_dec02(out, pos, max, t % 100);
            pos = sb_add(out, pos, max, " ");
            pos = sb_dec(out, pos, max, t / 100);
            pos = sb_add(out, pos, max, ".");
            pos = sb_dec02(out, pos, max, t % 100);
            pos = sb_add(out, pos, max, "\n");
            break;
        }
        case VFS_VF_VERSION:
            pos = sb_add(out, pos, max, "Linux version 1.2.0 (muos@i386) #1\n");
            break;
        case VFS_VF_CPUINFO:
            pos = sb_add(out, pos, max,
                         "processor\t: 0\nmodel name\t: MuOS virtual i386\n\n");
            break;
        case VFS_VF_MOUNTS:
        case VFS_VF_MTAB:
            pos = sb_add(out, pos, max,
                         "/dev/root / ext2 rw 0 0\n"
                         "proc /proc proc rw 0 0\n"
                         "devtmpfs /dev devtmpfs rw 0 0\n");
            break;
        case VFS_VF_PID_STAT: {
            proc_t* p = proc_find(pid);
            if (!p) break;
            char st[2] = { proc_state_char(p), '\0' };
            pos = sb_dec(out, pos, max, p->pid);
            pos = sb_add(out, pos, max, " (");
            pos = sb_add(out, pos, max, p->name);
            pos = sb_add(out, pos, max, ") ");
            pos = sb_add(out, pos, max, st);
            pos = sb_add(out, pos, max, " ");
            pos = sb_dec(out, pos, max, p->ppid);
            pos = sb_add(out, pos, max,
                         " 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 ");
            pos = sb_dec(out, pos, max, p->start_ticks);
            pos = sb_add(out, pos, max, " ");
            pos = sb_dec(out, pos, max, USER_SIZE);
            /* Linux /proc/<pid>/stat has 52 fields; BusyBox walks to a fixed
             * field index and needs a space terminator after the last one. */
            for (int i = 0; i < 29; i++) pos = sb_add(out, pos, max, " 0");
            pos = sb_add(out, pos, max, " \n");
            break;
        }
        case VFS_VF_PID_STATUS: {
            proc_t* p = proc_find(pid);
            if (!p) break;
            pos = sb_add(out, pos, max, "Name:\t");
            pos = sb_add(out, pos, max, p->name);
            pos = sb_add(out, pos, max, "\nState:\t");
            if (p->state == PROC_RUNNING) pos = sb_add(out, pos, max, "R (running)");
            else if (p->state == PROC_ZOMBIE) pos = sb_add(out, pos, max, "Z (zombie)");
            else pos = sb_add(out, pos, max, "S (sleeping)");
            pos = sb_add(out, pos, max, "\nPid:\t");
            pos = sb_dec(out, pos, max, p->pid);
            pos = sb_add(out, pos, max, "\nPPid:\t");
            pos = sb_dec(out, pos, max, p->ppid);
            pos = sb_add(out, pos, max,
                         "\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nVmSize:\t");
            pos = sb_dec(out, pos, max, USER_SIZE / 1024);
            pos = sb_add(out, pos, max, " kB\nThreads:\t1\n");
            break;
        }
        case VFS_VF_PID_COMM: {
            proc_t* p = proc_find(pid);
            if (!p) break;
            pos = sb_add(out, pos, max, p->name);
            pos = sb_add(out, pos, max, "\n");
            break;
        }
        case VFS_VF_PID_CMDLINE: {
            proc_t* p = proc_find(pid);
            if (!p) break;
            pos = sb_add(out, pos, max, p->cmdline);
            pos = sb_add(out, pos, max, "\n");
            break;
        }
        case VFS_VF_LOADAVG: {
            proc_t* p = proc_current();
            pos = sb_add(out, pos, max, "0.00 0.00 0.00 1/");
            pos = sb_dec(out, pos, max, (uint32_t)proc_count());
            pos = sb_add(out, pos, max, " ");
            pos = sb_dec(out, pos, max, p ? p->pid : 1);
            pos = sb_add(out, pos, max, "\n");
            break;
        }
        case VFS_VF_STAT: {
            uint32_t ticks = pit_get_ticks();
            uint32_t user_t = ticks / 4;
            uint32_t sys_t = ticks / 4;
            uint32_t idle_t = ticks - user_t - sys_t;
            uint32_t running = 0;
            int n = proc_count();
            for (int i = 0; i < n; i++) {
                proc_t* p = proc_get_index(i);
                if (p && (p->state == PROC_RUNNING || p->state == PROC_READY))
                    running++;
            }
            for (int line = 0; line < 2; line++) {
                pos = sb_add(out, pos, max, line ? "cpu0 " : "cpu  ");
                pos = sb_dec(out, pos, max, user_t);
                pos = sb_add(out, pos, max, " 0 ");
                pos = sb_dec(out, pos, max, sys_t);
                pos = sb_add(out, pos, max, " ");
                pos = sb_dec(out, pos, max, idle_t);
                pos = sb_add(out, pos, max, " 0 0 0 0 0 0\n");
            }
            pos = sb_add(out, pos, max, "intr ");
            pos = sb_dec(out, pos, max, ticks);
            pos = sb_add(out, pos, max, "\nctxt 0\nbtime ");
            pos = sb_dec(out, pos, max, rtc_now() - ticks / 100);
            pos = sb_add(out, pos, max, "\nprocesses ");
            pos = sb_dec(out, pos, max, (uint32_t)proc_count());
            pos = sb_add(out, pos, max, "\nprocs_running ");
            pos = sb_dec(out, pos, max, running);
            pos = sb_add(out, pos, max, "\nprocs_blocked 0\n");
            break;
        }
        case VFS_VF_MAPS:
        case VFS_VF_PID_MAPS: {
            proc_t* tp = pid ? proc_find(pid) : proc_current();
            proc_space_t* sp = tp ? tp->space : NULL;
            if (sp) {
                for (uint32_t i = 0; i < sp->vma_count; i++) {
                    const proc_vma_t* v = &sp->vma[i];
                    char perms[5];
                    perms[0] = (v->prot & PROT_READ) ? 'r' : '-';
                    perms[1] = (v->prot & PROT_WRITE) ? 'w' : '-';
                    perms[2] = (v->prot & PROT_EXEC) ? 'x' : '-';
                    perms[3] = (v->flags & MAP_SHARED) ? 's' : 'p';
                    perms[4] = '\0';
                    pos = sb_hex8(out, pos, max, v->start);
                    pos = sb_add(out, pos, max, "-");
                    pos = sb_hex8(out, pos, max, v->end);
                    pos = sb_add(out, pos, max, " ");
                    pos = sb_add(out, pos, max, perms);
                    pos = sb_add(out, pos, max, " ");
                    pos = sb_hex8(out, pos, max, v->offset);
                    pos = sb_add(out, pos, max, " 00:00 0 ");
                    pos = sb_add(out, pos, max,
                                 (v->flags & PROC_VMA_ANON) ? "[anon]\n"
                                                            : "[file]\n");
                }
            }
            break;
        }
        default:
            break;
    }
    return pos;
}

static uint32_t vfs_vfile_size(int id, uint32_t pid) {
    char tmp[USER_FD_VBUF_MAX];
    return vfs_vfile_text(id, pid, tmp, sizeof(tmp));
}

static uint32_t vfs_module_size(int idx) {
    uint32_t start = 0, end = 0;
    if (!modules_get((uint32_t)idx, &start, &end)) return 0;
    return end - start;
}

/* ---- directory enumeration ---- */

static int vfs_dir_id(const char* path) {
    if (strcmp(path, "/") == 0) return VFS_DIR_ROOT;
    if (strcmp(path, "/dev") == 0) return VFS_DIR_DEV;
    if (strcmp(path, "/proc") == 0) return VFS_DIR_PROC;
    if (strcmp(path, "/etc") == 0) return VFS_DIR_ETC;
    if (strcmp(path, "/bin") == 0) return VFS_DIR_BIN;
    if (strcmp(path, "/usr/bin") == 0) return VFS_DIR_USRBIN;
    if (strcmp(path, "/sbin") == 0) return VFS_DIR_SBIN;
    if (strcmp(path, "/fat") == 0 && fat_present()) return VFS_DIR_FAT;
    if (strcmp(path, "/ext2") == 0 && ext2_present()) return VFS_DIR_EXT2;
    return 0;
}

static bool_t vfs_proc_pid_dir(const char* path, uint32_t* pid) {
    if (strncmp(path, "/proc/", 6) != 0) return false;
    const char* n = path + 6;
    if (*n == '\0' || has_slash(n)) return false;
    uint32_t v = 0;
    if (!vfs_parse_pid_token(n, &v) || !proc_find(v)) return false;
    *pid = v;
    return true;
}

static bool_t vfs_dir_meta(const char* path, int* id, uint32_t* pid) {
    int d = vfs_dir_id(path);
    if (d) { *id = d; *pid = 0; return true; }
    uint32_t v = 0;
    if (vfs_proc_pid_dir(path, &v)) {
        *id = VFS_DIR_PID;
        *pid = v;
        return true;
    }
    int mvol = 0;
    const char* msub = NULL;
    if (vfs_mount_prefix(path, &mvol, &msub) && vfs_mount_present(mvol)) {
        bool_t is_dir = false;
        uint32_t msize = 0;
        if (vfs_mount_stat(mvol, msub, &is_dir, &msize) && is_dir) {
            *id = mvol == VFS_VOL_FAT ? VFS_DIR_FAT : VFS_DIR_EXT2;
            *pid = 0;
            return true;
        }
        return false;       /* a mount path never falls back to MuFS */
    }
    if (path[0] == '/' && fs_is_dir(path + 1)) {
        *id = VFS_DIR_REAL;
        *pid = 0;
        return true;
    }
    return false;
}

static char vfs_ext_list[2048];

/* Parse one line of fat_list/ext2_list output ("D name" or "F size name"). */
static bool_t vfs_mount_dir_entry(int vol, const char* sub, int idx,
                                  fs_dirent_t* out) {
    int n = vol == VFS_VOL_FAT
            ? fat_list(sub, vfs_ext_list, sizeof(vfs_ext_list))
            : ext2_list(sub, vfs_ext_list, sizeof(vfs_ext_list));
    if (n < 0) return false;

    const char* p = vfs_ext_list;
    for (int i = 0; i < idx; i++) {
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    if (!*p) return false;

    out->is_dir = (*p == 'D');
    p++;
    if (*p == ' ') p++;
    uint32_t size = 0;
    if (!out->is_dir) {
        while (*p >= '0' && *p <= '9') size = size * 10 + (uint32_t)(*p++ - '0');
        while (*p == ' ') p++;
    }
    int i = 0;
    while (*p && *p != '\n' && i < FS_MAX_NAME - 1) out->name[i++] = *p++;
    out->name[i] = '\0';
    out->size = size;
    out->slot = -1;
    return i > 0;
}

static bool_t vfs_dir_entry(const char* path, uint32_t idx, char* name,
                            uint32_t* ino, uint8_t* type) {
    int dir = 0;
    uint32_t dir_pid = 0;
    if (!vfs_dir_meta(path, &dir, &dir_pid)) return false;

    if (idx == 0) { strncpy(name, ".", USER_FD_PATH_MAX); *ino = 1; *type = 4; return true; }
    if (idx == 1) { strncpy(name, "..", USER_FD_PATH_MAX); *ino = 1; *type = 4; return true; }
    idx -= 2;

    if (dir == VFS_DIR_ROOT) {
        int entries = fs_dir_count("");
        if ((int)idx < entries) {
            fs_dirent_t de;
            if (!fs_dir_get("", (int)idx, &de)) return false;
            strncpy(name, de.name, USER_FD_PATH_MAX - 1);
            name[USER_FD_PATH_MAX - 1] = '\0';
            *ino = de.is_dir ? 1000 + idx : (uint32_t)(de.slot + 3);
            *type = de.is_dir ? 4 : 8;
            return true;
        }
        idx -= (uint32_t)entries;
        const char* extra[6] = { "bin", "dev", "proc", "etc" };
        int ex = 4;
        if (fat_present()) extra[ex++] = "fat";
        if (ext2_present()) extra[ex++] = "ext2";
        if ((int)idx < ex) {
            strncpy(name, extra[idx], USER_FD_PATH_MAX);
            *ino = 100 + idx;
            *type = 4;                  /* DT_DIR */
            return true;
        }
        return false;
    }

    if (dir == VFS_DIR_DEV) {
        const char* devs[5] = { "null", "zero", "console", "urandom", "hda" };
        if (idx < 5) {
            if (idx == 4 && !ata_present()) return false;
            strncpy(name, devs[idx], USER_FD_PATH_MAX);
            *ino = 200 + idx;
            *type = (idx == 4) ? 6 : 2;     /* DT_BLK : DT_CHR */
            return true;
        }
        return false;
    }
    if (dir == VFS_DIR_PROC) {
        const char* files[8] = { "meminfo", "uptime", "version", "cpuinfo",
                                 "mounts", "loadavg", "stat", "maps" };
        if (idx < 8) {
            strncpy(name, files[idx], USER_FD_PATH_MAX);
            *ino = 300 + idx;
            *type = 8;
            return true;
        }
        idx -= 8;
        int n = proc_count();
        if ((int)idx < n) {
            proc_t* p = proc_get_index((int)idx);
            if (!p) return false;
            u32_to_dec(name, p->pid);
            *ino = 500 + p->pid * 8;
            *type = 4;
            return true;
        }
        return false;
    }
    if (dir == VFS_DIR_PID) {
        const char* files[5] = { "stat", "status", "comm", "cmdline", "maps" };
        if (idx < 5) {
            strncpy(name, files[idx], USER_FD_PATH_MAX);
            *ino = 600 + dir_pid * 8 + idx;
            *type = 8;
            return true;
        }
        return false;
    }
    if (dir == VFS_DIR_FAT || dir == VFS_DIR_EXT2) {
        int vol = dir == VFS_DIR_FAT ? VFS_VOL_FAT : VFS_VOL_EXT2;
        int dummy = 0;
        const char* sub = NULL;
        if (!vfs_mount_prefix(path, &dummy, &sub)) return false;
        fs_dirent_t de;
        if (!vfs_mount_dir_entry(vol, sub, (int)idx, &de)) return false;
        strncpy(name, de.name, USER_FD_PATH_MAX - 1);
        name[USER_FD_PATH_MAX - 1] = '\0';
        *ino = (uint32_t)(vol == VFS_VOL_FAT ? 1500 : 1600) + idx;
        *type = de.is_dir ? 4 : 8;
        return true;
    }
    if (dir == VFS_DIR_REAL) {
        fs_dirent_t de;
        const char* rel = path[0] == '/' ? path + 1 : path;
        if (!fs_dir_get(rel, (int)idx, &de)) return false;
        strncpy(name, de.name, USER_FD_PATH_MAX - 1);
        name[USER_FD_PATH_MAX - 1] = '\0';
        *ino = de.is_dir ? 1100 + idx : (uint32_t)(de.slot + 3);
        *type = de.is_dir ? 4 : 8;
        return true;
    }
    if (dir == VFS_DIR_BIN || dir == VFS_DIR_USRBIN || dir == VFS_DIR_SBIN) {
        const char* progs[5] = { "busybox", "sh", "ls", "cat", "ps" };
        if (idx < 5) {
            strncpy(name, progs[idx], USER_FD_PATH_MAX);
            *ino = 900 + (uint32_t)dir * 8 + idx;
            *type = 8;
            return true;
        }
        return false;
    }
    if (dir == VFS_DIR_ETC && idx < 1) {
        strncpy(name, "mtab", USER_FD_PATH_MAX);
        *ino = 400;
        *type = 8;
        return true;
    }
    return false;
}

/* Permission bit mapping: read = 4, write = 2, execute/search = 1. Root
 * bypasses read/write checks; execute still needs at least one x bit. */
static bool_t perm_ok(uint32_t fuid, uint32_t fgid, uint16_t mode,
                      uint32_t need) {
    proc_t* p = proc_current();
    if (!p) p = NULL;
    uint32_t uid = p ? p->uid : 0;
    uint32_t gid = p ? p->gid : 0;
    if (uid == 0) {
        if (need & 1) return (mode & 0111) != 0;
        return true;
    }
    uint16_t bits;
    if (uid == fuid)      bits = (uint16_t)((mode >> 6) & 7);
    else if (gid == fgid) bits = (uint16_t)((mode >> 3) & 7);
    else                  bits = (uint16_t)(mode & 7);
    return (bits & need) == need;
}

static bool_t path_perm_ok(const char* path, uint32_t need);

static bool_t parent_perm_ok(const char* rel, uint32_t need) {
    const char* slash = 0;
    for (const char* q = rel; *q; q++) if (*q == '/') slash = q;
    if (!slash) return path_perm_ok("", need);       /* root directory */
    char par[FS_MAX_NAME];
    uint32_t n = (uint32_t)(slash - rel);
    if (n >= FS_MAX_NAME) return false;
    memcpy(par, rel, n);
    par[n] = '\0';
    return path_perm_ok(par, need);
}

static bool_t path_perm_ok(const char* path, uint32_t need) {
    uint32_t uid = 0, gid = 0;
    uint16_t mode = 0644;
    bool_t is_dir = false;
    while (*path == '/') path++;             /* fs names have no leading '/' */
    if (!fs_perm_path(path, &uid, &gid, &mode, &is_dir)) return true;
    if (is_dir && (need & 3)) need |= 1;        /* traversal needs x */
    return perm_ok(uid, gid, mode, need);
}

/* Remember the access mode and append bit so read/write and fcntl(F_GETFL)
 * can honor them later. */
static int fd_open_flags(int fd, uint32_t flags) {
    if (fd >= 0)
        user_fd_set_flags(fd, flags & (O_ACCMODE | O_APPEND | O_NONBLOCK));
    return fd;
}

static uint32_t do_open_buf(const char* buf, uint32_t flags, uint32_t mode) {
    (void)mode;
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) {
        if ((uint32_t)(-(int32_t)rc) != ERR_ENOENT) return rc;
        if (!(flags & O_CREAT) || (flags & O_DIRECTORY)) return rc;

        int mvol = 0;
        const char* msub = NULL;
        if (vfs_mount_prefix(e.path, &mvol, &msub)) {
            if (!vfs_mount_present(mvol)) return err(ERR_ENOENT);
            if (flags & O_DIRECTORY) return err(ERR_ENOTDIR);
            uint8_t empty = 0;
            if (vfs_vol_write(mvol, msub, &empty, 0)) return err(ERR_EIO);
            int fd = fd_open_flags(user_fd_alloc_ext(mvol, msub), flags);
            if (fd < 0) return err(ERR_EMFILE);
            return (uint32_t)fd;
        }

        const char* name = e.path + 1;
        if (!*name) return err(ERR_ENOTDIR);
        if (strlen(name) >= FS_MAX_NAME) return err(ERR_ENAMETOOLONG);
        if (!fs_parent_is_dir(name)) return err(ERR_ENOTDIR);
        /* Creating requires write+search on the parent directory. */
        if (!parent_perm_ok(name, 3)) return err(ERR_EACCES);
        int slot = fs_create(name);
        if (slot < 0) return err(ERR_ENOSPC);
        int fd = fd_open_flags(user_fd_alloc(slot), flags);
        if (fd < 0) return err(ERR_EMFILE);
        return (uint32_t)fd;
    }

    switch (e.type) {
        case VFS_T_DIR: {
            if (flags & (O_CREAT | O_TRUNC)) return err(ERR_EISDIR);
            int fd = fd_open_flags(user_fd_alloc_dir(e.path), flags);
            if (fd < 0) return err(ERR_EMFILE);
            return (uint32_t)fd;
        }
        case VFS_T_DEV: {
            int kind = USER_FD_DEV_NULL;
            if (e.id == VFS_DEV_ZERO) kind = USER_FD_DEV_ZERO;
            else if (e.id == VFS_DEV_CONSOLE) kind = USER_FD_DEV_CONSOLE;
            else if (e.id == VFS_DEV_URANDOM) kind = USER_FD_DEV_URANDOM;
            else if (e.id == VFS_DEV_ATA) kind = USER_FD_DEV_ATA;
            int fd = fd_open_flags(user_fd_alloc_dev(kind), flags);
            if (fd < 0) return err(ERR_EMFILE);
            return (uint32_t)fd;
        }
        case VFS_T_VFILE: {
            if ((flags & O_ACCMODE) != 0) return err(ERR_EACCES);
            char tmp[USER_FD_VBUF_MAX];
            uint32_t len = vfs_vfile_text(e.id, e.pid, tmp, sizeof(tmp));
            int fd = fd_open_flags(user_fd_alloc_vfile(tmp, len), flags);
            if (fd < 0) return err(ERR_EMFILE);
            return (uint32_t)fd;
        }
        case VFS_T_BLOB: {
            if (flags & O_DIRECTORY) return err(ERR_ENOTDIR);
            if ((flags & O_ACCMODE) != 0) return err(ERR_EACCES);
            uint32_t s = 0, en = 0;
            if (!modules_get(e.id, &s, &en)) return err(ERR_ENOENT);
            int fd = fd_open_flags(user_fd_alloc_module((int)e.id), flags);
            if (fd < 0) return err(ERR_EMFILE);
            return (uint32_t)fd;
        }
        case VFS_T_EXT: {
            if (flags & O_DIRECTORY) return err(ERR_ENOTDIR);
            int vol = 0;
            const char* sub = NULL;
            if (!vfs_mount_prefix(e.path, &vol, &sub)) return err(ERR_ENOENT);
            if ((flags & O_TRUNC) && (flags & O_ACCMODE) != 0) {
                uint8_t empty = 0;
                if (vfs_vol_write(vol, sub, &empty, 0)) return err(ERR_EIO);
            }
            int fd = fd_open_flags(user_fd_alloc_ext(vol, sub), flags);
            if (fd < 0) return err(ERR_EMFILE);
            return (uint32_t)fd;
        }
        case VFS_T_FILE: {
            if (flags & O_DIRECTORY) return err(ERR_ENOTDIR);
            uint32_t need = ((flags & O_ACCMODE) == O_RDWR) ? 6 :
                            ((flags & O_ACCMODE) == O_WRONLY) ? 2 : 4;
            if (!path_perm_ok(buf, need)) return err(ERR_EACCES);
            if (flags & O_TRUNC) fs_fd_truncate(e.slot);
            int fd = fd_open_flags(user_fd_alloc(e.slot), flags);
            if (fd < 0) return err(ERR_EMFILE);
            return (uint32_t)fd;
        }
        default:
            return err(ERR_ENOENT);
    }
}

static uint32_t do_open(uint32_t path, uint32_t flags, uint32_t mode) {
    char buf[128];
    if (!copy_user_string(path, buf, sizeof(buf))) return err(ERR_EFAULT);
    return do_open_buf(buf, flags, mode);
}

static uint32_t do_close(uint32_t fd) {
    if ((int)fd >= NET_FD_BASE && (int)fd < NET_FD_MAX) {
        int id = (int)fd - NET_FD_BASE;
        if (!net_socket_ok(id)) return err(ERR_EBADF);
        net_close(id);
        return 0;
    }
    if (user_fd_kind((int)fd) < 0) return err(ERR_EBADF);
    user_fd_close((int)fd);
    return 0;
}

/* ---- socket syscalls (IPv4 only, see net.c) ---- */

static int sock_id(uint32_t fd) {
    int f = (int)fd;
    if (f < NET_FD_BASE || f >= NET_FD_MAX) return -1;
    int id = f - NET_FD_BASE;
    return net_socket_ok(id) ? id : -1;
}

/* Parse an i386 sockaddr_in. Our IP words store the four octets in memory
 * order, which matches the little-endian u32 copied straight out of the
 * user structure. Ports are big-endian on the wire. */
static bool_t read_sockaddr(uint32_t addr, uint32_t len,
                            uint32_t* ip, uint16_t* port) {
    if (!addr || len < 16 || !user_ptr_ok(addr, 16)) return false;
    uint16_t fam;
    memcpy(&fam, (const void*)addr, 2);
    if (fam != AF_INET) return false;
    uint16_t p;
    memcpy(&p, (const void*)(addr + 2), 2);
    *port = (uint16_t)((p >> 8) | (p << 8));
    memcpy(ip, (const void*)(addr + 4), 4);
    return true;
}

static void write_sockaddr(uint32_t addr, uint32_t addrlen_ptr,
                           uint32_t ip, uint16_t port) {
    if (!addr || !user_ptr_ok(addr, 16)) return;
    memset((void*)addr, 0, 16);
    uint16_t fam = AF_INET, p = (uint16_t)((port >> 8) | (port << 8));
    memcpy((void*)addr, &fam, 2);
    memcpy((void*)(addr + 2), &p, 2);
    memcpy((void*)(addr + 4), &ip, 4);
    if (addrlen_ptr && user_ptr_ok(addrlen_ptr, 4)) {
        uint32_t len = 16;
        memcpy((void*)addrlen_ptr, &len, 4);
    }
}

static uint32_t do_socket(int domain, int type, int proto) {
    if (domain != AF_INET) return err(ERR_EAFNOSUPPORT);
    int id = net_socket(type, proto);
    if (id < 0) return err(id == -1 ? ERR_EMFILE : ERR_ENOSYS);
    return (uint32_t)(id + NET_FD_BASE);
}

static uint32_t do_bind(uint32_t fd, uint32_t addr, uint32_t alen) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    uint32_t ip = 0;
    uint16_t port = 0;
    if (!read_sockaddr(addr, alen, &ip, &port)) return err(ERR_EINVAL);
    if (net_bind(id, ip, port) < 0) return err(ERR_EINVAL);
    return 0;
}

static uint32_t do_connect(uint32_t fd, uint32_t addr, uint32_t alen) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    uint32_t ip = 0;
    uint16_t port = 0;
    if (!read_sockaddr(addr, alen, &ip, &port)) return err(ERR_EINVAL);
    int rc = net_connect(id, ip, port);
    if (rc == NET_INPROGRESS) return err(ERR_EINPROGRESS);
    if (rc < 0) return err(ERR_ENOTCONN);
    return 0;
}

static uint32_t do_sendto(registers_t* regs, uint32_t fd, uint32_t buf,
                          uint32_t len, uint32_t flags, uint32_t addr,
                          uint32_t alen) {
    (void)flags;
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (len && !user_ptr_ok(buf, len)) return err(ERR_EFAULT);
    if (net_socket_is_unix(id)) {
        if (len > 8192u) len = 8192u;
    } else if (len > 1400) {
        len = 1400;
    }
    uint32_t ip = 0;
    uint16_t port = 0;
    if (addr) {
        if (!read_sockaddr(addr, alen, &ip, &port)) return err(ERR_EINVAL);
    }
    int n = net_sendto(id, (const void*)buf, len, ip, port);
    if (n < 0) {
        /* A full AF_UNIX stream blocks the sender; the kernel completes the
         * send from proc_unix_writers_try() once the peer drains. */
        if (regs && net_socket_is_unix(id) &&
            net_socket_kind(id) == NET_SOCK_STREAM &&
            !net_socket_nonblock(id)) {
            if (!net_unix_writable(id)) return err(ERR_EPIPE);
            proc_t* p = proc_current();
            if (p && p->pid != 1 &&
                proc_block_current_ext(regs, PROC_WAIT_UNIXWRITE, buf,
                                       (int32_t)len, 0, false, id))
                return 0;               /* frame switched; eax set on wake */
        }
        return err(ERR_EAGAIN);
    }
    return (uint32_t)n;
}

static uint32_t do_recvfrom(uint32_t fd, uint32_t buf, uint32_t len,
                            uint32_t flags, uint32_t addr, uint32_t alenp) {
    (void)flags;
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (len && !user_ptr_ok(buf, len)) return err(ERR_EFAULT);
    uint32_t ip = 0;
    uint16_t port = 0;
    int n = net_recvfrom(id, (void*)buf, len, &ip, &port);
    if (n > 0) proc_unix_writers_try();   /* room freed in the peer ring */
    if (n == NET_EAGAIN) return err(ERR_EAGAIN);
    if (n < 0) return err(ERR_EBADF);
    if (addr) write_sockaddr(addr, alenp, ip, port);
    return (uint32_t)n;
}

static uint32_t do_getsockname(uint32_t fd, uint32_t addr, uint32_t alenp) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (!addr || !user_ptr_ok(addr, 16)) return err(ERR_EFAULT);
    uint32_t ip = 0;
    uint16_t port = 0;
    if (net_getsockname(id, &ip, &port) < 0) return err(ERR_EBADF);
    write_sockaddr(addr, alenp, ip, port);
    return 0;
}

static uint32_t do_getpeername(uint32_t fd, uint32_t addr, uint32_t alenp) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (!addr || !user_ptr_ok(addr, 16)) return err(ERR_EFAULT);
    uint32_t ip = 0;
    uint16_t port = 0;
    if (net_getpeername(id, &ip, &port) < 0) return err(ERR_ENOTCONN);
    write_sockaddr(addr, alenp, ip, port);
    return 0;
}

/* ---- socket options, socketpair and msghdr I/O ---- */

#define SOL_SOCKET   1
#define SO_REUSEADDR 2
#define SO_TYPE      3
#define SO_ERROR     4
#define SO_SNDBUF    7
#define SO_RCVBUF    8
#define SO_KEEPALIVE 9
#define IPPROTO_TCP  6
#define TCP_NODELAY  1

static uint32_t do_setsockopt(uint32_t fd, uint32_t level, uint32_t opt,
                              uint32_t valp, uint32_t len) {
    if (sock_id(fd) < 0) return err(ERR_EBADF);
    if (len && !user_ptr_ok(valp, len)) return err(ERR_EFAULT);
    if (level == SOL_SOCKET && (opt == SO_REUSEADDR || opt == SO_KEEPALIVE ||
                                opt == SO_SNDBUF || opt == SO_RCVBUF))
        return 0;                       /* accepted, not enforced */
    if (level == IPPROTO_TCP && opt == TCP_NODELAY) return 0;
    return err(ERR_ENOPROTOOPT);
}

static uint32_t do_getsockopt(uint32_t fd, uint32_t level, uint32_t opt,
                              uint32_t valp, uint32_t lenp) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (!lenp || !user_ptr_ok(lenp, 4)) return err(ERR_EFAULT);
    if (!valp || !user_ptr_ok(valp, 4)) return err(ERR_EFAULT);
    uint32_t optlen = *(uint32_t*)lenp;
    if (optlen < 4) return err(ERR_EINVAL);

    uint32_t v;
    if (level == SOL_SOCKET && opt == SO_TYPE) {
        v = (uint32_t)net_socket_kind(id);
    } else if (level == SOL_SOCKET && opt == SO_ERROR) {
        v = 0;
    } else if (level == SOL_SOCKET && opt == SO_RCVBUF) {
        v = 2048;
    } else if (level == SOL_SOCKET && opt == SO_SNDBUF) {
        v = 2048;
    } else if (level == IPPROTO_TCP && opt == TCP_NODELAY) {
        v = 0;
    } else {
        return err(ERR_ENOPROTOOPT);
    }
    *(uint32_t*)valp = v;
    *(uint32_t*)lenp = 4;
    return 0;
}

/* socketpair(2): only AF_UNIX is supported; type flags below 0x10. */
static uint32_t do_socketpair(uint32_t domain, uint32_t type,
                              uint32_t proto, uint32_t svp) {
    if (domain != AF_UNIX) return err(ERR_EAFNOSUPPORT);
    if (proto != 0) return err(ERR_EINVAL);
    if (!svp || !user_ptr_ok(svp, 8)) return err(ERR_EFAULT);
    int a = 0, b = 0;
    int rc = net_socketpair((int)(type & 0x0F), &a, &b);
    if (rc == -2) return err(ERR_ENOSYS);
    if (rc < 0) return err(ERR_EMFILE);
    ((uint32_t*)svp)[0] = (uint32_t)(a + NET_FD_BASE);
    ((uint32_t*)svp)[1] = (uint32_t)(b + NET_FD_BASE);
    return 0;
}

/* shutdown(2): half-close a socket. AF_UNIX partners observe EOF once the
 * buffered bytes are drained; TCP SHUT_WR emits a FIN. */
static uint32_t do_shutdown(uint32_t fd, uint32_t how) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (how > SHUT_RDWR) return err(ERR_EINVAL);
    if (net_shutdown(id, (int)how) < 0) return err(ERR_EBADF);
    return 0;
}

#define MSG_TMP_MAX 1400
static uint8_t msg_tmp[MSG_TMP_MAX];   /* syscalls are not preempted */

static uint32_t do_sendmsg(uint32_t fd, uint32_t msgp, uint32_t flags) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (!msgp || !user_ptr_ok(msgp, sizeof(msghdr32_t))) return err(ERR_EFAULT);
    msghdr32_t m;
    memcpy(&m, (const void*)msgp, sizeof(m));
    (void)flags;
    if (m.iovlen > 16) return err(ERR_EINVAL);
    if (m.iovlen && !user_ptr_ok(m.iov, m.iovlen * 8)) return err(ERR_EFAULT);

    uint32_t total = 0;
    for (uint32_t i = 0; i < m.iovlen; i++) {
        iovec32_t v;
        memcpy(&v, (const void*)(m.iov + i * 8), sizeof(v));
        if (v.len > MSG_TMP_MAX - total) return err(ERR_EMSGSIZE);
        if (v.len && !user_ptr_ok(v.base, v.len)) return err(ERR_EFAULT);
        if (v.len) memcpy(msg_tmp + total, (const void*)v.base, v.len);
        total += v.len;
    }

    uint32_t ip = 0;
    uint16_t port = 0;
    if (m.name) {
        if (!read_sockaddr(m.name, m.namelen, &ip, &port))
            return err(ERR_EINVAL);
    }
    int n = net_sendto(id, msg_tmp, total, ip, port);
    if (n < 0) return err(ERR_EAGAIN);
    return (uint32_t)n;
}

static uint32_t do_recvmsg(uint32_t fd, uint32_t msgp, uint32_t flags) {
    int id = sock_id(fd);
    if (id < 0) return err(ERR_EBADF);
    if (!msgp || !user_ptr_ok(msgp, sizeof(msghdr32_t))) return err(ERR_EFAULT);
    msghdr32_t m;
    memcpy(&m, (const void*)msgp, sizeof(m));
    (void)flags;
    if (m.iovlen > 16) return err(ERR_EINVAL);
    if (m.iovlen && !user_ptr_ok(m.iov, m.iovlen * 8)) return err(ERR_EFAULT);

    uint32_t want = 0;
    for (uint32_t i = 0; i < m.iovlen; i++) {
        iovec32_t v;
        memcpy(&v, (const void*)(m.iov + i * 8), sizeof(v));
        if (v.len && !user_ptr_ok(v.base, v.len)) return err(ERR_EFAULT);
        if (v.len > MSG_TMP_MAX - want) return err(ERR_EMSGSIZE);
        want += v.len;
    }

    int n = net_recvfrom(id, msg_tmp, want, NULL, NULL);
    if (n < 0) return err(ERR_EAGAIN);

    uint32_t left = (uint32_t)n;
    for (uint32_t i = 0; i < m.iovlen && left; i++) {
        iovec32_t v;
        memcpy(&v, (const void*)(m.iov + i * 8), sizeof(v));
        uint32_t k = v.len < left ? v.len : left;
        if (k) memcpy((void*)v.base, msg_tmp + (uint32_t)n - left, k);
        left -= k;
    }
    m.namelen = 0;
    m.controllen = 0;
    m.flags = 0;
    memcpy((void*)msgp, &m, sizeof(m));
    return (uint32_t)n;
}

/* i386 socketcall(102): huge switch over the old multiplexed ABI. */
static uint32_t do_socketcall(uint32_t call, uint32_t args) {
    if (!args || !user_ptr_ok(args, 6 * 4)) return err(ERR_EFAULT);
    uint32_t a[6];
    memcpy(a, (const void*)args, 6 * 4);
    switch (call) {
        case 1:  return do_socket((int)a[0], (int)a[1], (int)a[2]);
        case 2:  return do_bind(a[0], a[1], a[2]);
        case 3:  return do_connect(a[0], a[1], a[2]);
        case 4:  return net_listen(sock_id(a[0])) < 0 ? err(ERR_EBADF) : 0;
        case 5: {
            int id = net_accept(sock_id(a[0]));
            if (id == NET_EAGAIN) return err(ERR_EAGAIN);
            if (id < 0) return err(ERR_EBADF);
            return (uint32_t)(id + NET_FD_BASE);
        }
        case 6:  return do_getsockname(a[0], a[1], a[2]);
        case 7:  return do_getpeername(a[0], a[1], a[2]);
        case 9:  return do_sendto(NULL, a[0], a[1], a[2], a[3], 0, 0);
        case 10: return do_recvfrom(a[0], a[1], a[2], a[3], 0, 0);
        case 11: return do_sendto(NULL, a[0], a[1], a[2], a[3], a[4], a[5]);
        case 12: return do_recvfrom(a[0], a[1], a[2], a[3], a[4], a[5]);
        case 8:  return do_socketpair(a[0], a[1], a[2], a[3]);
        case 13: return do_shutdown(a[0], a[1]);
        case 14: return do_setsockopt(a[0], a[1], a[2], a[3], a[4]);
        case 15: return do_getsockopt(a[0], a[1], a[2], a[3], a[4]);
        case 16: return do_sendmsg(a[0], a[1], a[2]);
        case 17: return do_recvmsg(a[0], a[1], a[2]);
        default: return err(ERR_ENOSYS);
    }
}

/* ---- stat / dirent support for the flat RAM FS ---- */

static void put_u16(char* b, uint32_t off, uint16_t v) { memcpy(b + off, &v, 2); }
static void put_u32(char* b, uint32_t off, uint32_t v) { memcpy(b + off, &v, 4); }
static void put_u64(char* b, uint32_t off, uint64_t v) { memcpy(b + off, &v, 8); }

/* Fill the i386 struct stat64 layout (96 bytes). */
static void fill_stat64(char* st, uint32_t ino, uint32_t mode,
                        uint32_t nlink, uint32_t size,
                        uint32_t atime, uint32_t mtime, uint32_t ctime) {
    memset(st, 0, STAT64_SIZE);
    put_u64(st, 0, 1);                 /* st_dev */
    put_u32(st, 12, ino);              /* legacy 32-bit inode */
    put_u32(st, 16, mode);
    put_u32(st, 20, nlink);
    put_u32(st, 24, 0);                /* st_uid */
    put_u32(st, 28, 0);                /* st_gid */
    put_u64(st, 32, 0);                /* st_rdev */
    put_u64(st, 44, (uint64_t)size);   /* st_size */
    put_u32(st, 52, 4096);             /* st_blksize */
    put_u64(st, 56, ((uint64_t)size + 511) / 512);
    put_u32(st, 64, atime);            /* atime */
    put_u32(st, 72, mtime);            /* mtime */
    put_u32(st, 80, ctime);            /* ctime */
    put_u64(st, 88, (uint64_t)ino);    /* st_ino */
}

/* Fill the legacy i386 struct stat layout (64 bytes). */
static void fill_stat_old(char* st, uint32_t ino, uint32_t mode,
                          uint32_t nlink, uint32_t size,
                          uint32_t atime, uint32_t mtime, uint32_t ctime) {
    memset(st, 0, STAT_OLD_SIZE);
    put_u16(st, 0, 1);                 /* st_dev */
    put_u32(st, 4, ino);
    put_u16(st, 8, (uint16_t)mode);
    put_u16(st, 10, (uint16_t)nlink);
    put_u16(st, 12, 0);                /* st_uid */
    put_u16(st, 14, 0);                /* st_gid */
    put_u32(st, 20, size);
    put_u32(st, 24, 4096);
    put_u32(st, 28, (size + 511) / 512);
    put_u32(st, 32, atime);
    put_u32(st, 40, mtime);
    put_u32(st, 48, ctime);
}

static bool_t vfs_ent_fields(const vfs_ent_t* e, uint32_t* ino,
                             uint32_t* mode, uint32_t* nlink, uint32_t* size,
                             uint32_t* atime, uint32_t* mtime, uint32_t* ctime) {
    uint32_t now = rtc_now();
    switch (e->type) {
        case VFS_T_FILE:
            *ino = (uint32_t)(e->slot + 3);
            *mode = S_IFREG | 0644;
            *nlink = 1;
            *size = fs_fd_size(e->slot);
            *atime = fs_fd_atime(e->slot);
            *mtime = fs_fd_mtime(e->slot);
            *ctime = fs_fd_ctime(e->slot);
            return true;
        case VFS_T_DIR: {
            uint32_t base = 1;
            if (e->id == VFS_DIR_DEV) base = 100;
            else if (e->id == VFS_DIR_PROC) base = 101;
            else if (e->id == VFS_DIR_ETC) base = 102;
            else if (e->id == VFS_DIR_PID) base = 500 + e->pid * 8;
            else if (e->id == VFS_DIR_REAL) base = 1000;
            else if (e->id == VFS_DIR_FAT) base = 1500;
            else if (e->id == VFS_DIR_EXT2) base = 1600;
            *ino = base;
            *mode = (e->id == VFS_DIR_FAT || e->id == VFS_DIR_EXT2)
                    ? (S_IFDIR | 0555) : (S_IFDIR | 0755);
            *nlink = 2;
            *size = 0;
            *atime = *mtime = *ctime = now;
            return true;
        }
        case VFS_T_BLOB: {
            uint32_t s = 0, en = 0;
            if (!modules_get(e->id, &s, &en)) return false;
            *ino = 1700u + e->id;
            *mode = S_IFREG | 0555;
            *nlink = 1;
            *size = en - s;
            *atime = *mtime = *ctime = now;
            return true;
        }
        case VFS_T_EXT: {
            int vol = (int)e->id;
            int dummy = 0;
            const char* sub = NULL;
            bool_t is_dir = false;
            uint32_t msize = 0;
            if (!vfs_mount_prefix(e->path, &dummy, &sub)) return false;
            if (!vfs_mount_stat(vol, sub, &is_dir, &msize)) return false;
            *ino = 1300u + (uint32_t)vol * 100u;
            *mode = S_IFREG | 0444;
            *nlink = 1;
            *size = msize;
            *atime = *mtime = *ctime = now;
            return true;
        }
        case VFS_T_DEV: {
            *ino = 200 + (uint32_t)e->id;
            *nlink = 1;
            *atime = *mtime = *ctime = now;
            if (e->id == VFS_DEV_ATA) {
                uint32_t sec = ata_sector_count();
                *mode = S_IFBLK | 0666;
                *size = sec > 8000000u ? 0xFFFFFFFFu : sec * 512u;
            } else {
                *mode = S_IFCHR | 0666;
                *size = 0;
            }
            return true;
        }
        case VFS_T_VFILE:
            *ino = (e->id >= VFS_VF_PID_STAT && e->id <= VFS_VF_PID_MAPS)
                   ? 600 + e->pid * 8 + (uint32_t)(e->id - VFS_VF_PID_STAT)
                   : 300 + (uint32_t)e->id;
            *mode = S_IFREG | 0444;
            *nlink = 1;
            *size = vfs_vfile_size(e->id, e->pid);
            *atime = *mtime = *ctime = now;
            return true;
        case VFS_T_MODULE:
            *ino = 900 + (uint32_t)e->id;
            *mode = S_IFREG | 0755;       /* executable */
            *nlink = 1;
            *size = vfs_module_size(e->id);
            *atime = *mtime = *ctime = now;
            return true;
        default:
            return false;
    }
}

static bool_t vfs_fd_fields(int fd, uint32_t* ino, uint32_t* mode,
                            uint32_t* nlink, uint32_t* size,
                            uint32_t* atime, uint32_t* mtime, uint32_t* ctime) {
    int kind = user_fd_kind(fd);
    uint32_t now = rtc_now();
    switch (kind) {
        case USER_FD_STDIN:
        case USER_FD_STDOUT:
        case USER_FD_STDERR:
            *ino = (uint32_t)fd + 1;
            *mode = S_IFCHR | 0666;
            *nlink = 1;
            *size = 0;
            *atime = *mtime = *ctime = now;
            return true;
        case USER_FD_FILE: {
            int slot = user_fd_slot(fd);
            if (slot < 0) return false;
            *ino = (uint32_t)(slot + 3);
            *mode = S_IFREG | 0644;
            *nlink = 1;
            *size = fs_fd_size(slot);
            *atime = fs_fd_atime(slot);
            *mtime = fs_fd_mtime(slot);
            *ctime = fs_fd_ctime(slot);
            return true;
        }
        case USER_FD_MODULE: {
            int mi = -1;
            if (!user_fd_module(fd, &mi)) return false;
            uint32_t s = 0, en = 0;
            if (!modules_get((uint32_t)mi, &s, &en)) return false;
            *ino = 1700u + (uint32_t)mi;
            *mode = S_IFREG | 0555;
            *nlink = 1;
            *size = en - s;
            *atime = *mtime = *ctime = now;
            return true;
        }
        case USER_FD_EXT: {
            int vol = 0;
            const char* ep = NULL;
            bool_t is_dir = false;
            uint32_t msize = 0;
            if (!user_fd_ext(fd, &vol, &ep)) return false;
            if (!vfs_mount_stat(vol, ep, &is_dir, &msize)) return false;
            *ino = 1300u + (uint32_t)vol * 100u;
            *mode = S_IFREG | 0444;
            *nlink = 1;
            *size = msize;
            *atime = *mtime = *ctime = now;
            return true;
        }
        case USER_FD_DIR: {
            vfs_ent_t e;
            memset(&e, 0, sizeof(e));
            e.type = VFS_T_DIR;
            if (!vfs_dir_meta(user_fd_dir_path(fd), &e.id, &e.pid)) return false;
            return vfs_ent_fields(&e, ino, mode, nlink, size, atime, mtime, ctime);
        }
        case USER_FD_DEV_NULL:
        case USER_FD_DEV_ZERO:
        case USER_FD_DEV_CONSOLE:
        case USER_FD_DEV_URANDOM:
            *ino = 200 + (uint32_t)(kind - USER_FD_DEV_NULL);
            *mode = S_IFCHR | 0666;
            *nlink = 1;
            *size = 0;
            *atime = *mtime = *ctime = now;
            return true;
        case USER_FD_DEV_ATA: {
            uint32_t sec = ata_sector_count();
            *ino = 204;
            *mode = S_IFBLK | 0666;
            *nlink = 1;
            *size = sec > 8000000u ? 0xFFFFFFFFu : sec * 512u;
            *atime = *mtime = *ctime = now;
            return true;
        }
        case USER_FD_VFILE:
            *ino = 300;
            *mode = S_IFREG | 0444;
            *nlink = 1;
            *size = user_fd_vfile(fd, NULL);
            *atime = *mtime = *ctime = now;
            return true;
        case USER_FD_PIPE_READ:
        case USER_FD_PIPE_WRITE: {
            int id = user_fd_pipe_id(fd);
            if (id < 0) return false;
            *ino = 950 + (uint32_t)id;
            *mode = S_IFIFO | 0600;
            *nlink = 1;
            *size = pipe_fill(id);
            *atime = *mtime = *ctime = now;
            return true;
        }
        default:
            return false;
    }
}

static uint32_t do_stat_buf(const char* buf, uint32_t st_ptr, bool_t is64) {
    if (!user_ptr_ok(st_ptr, is64 ? STAT64_SIZE : STAT_OLD_SIZE))
        return err(ERR_EFAULT);

    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;

    uint32_t ino, mode, nlink, size, at, mt, ct;
    if (!vfs_ent_fields(&e, &ino, &mode, &nlink, &size, &at, &mt, &ct))
        return err(ERR_ENOENT);

    char st[STAT64_SIZE];
    if (is64) fill_stat64(st, ino, mode, nlink, size, at, mt, ct);
    else      fill_stat_old(st, ino, mode, nlink, size, at, mt, ct);
    memcpy((void*)st_ptr, st, is64 ? STAT64_SIZE : STAT_OLD_SIZE);
    return 0;
}

static uint32_t do_stat(uint32_t path_ptr, uint32_t st_ptr, bool_t is64) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    return do_stat_buf(buf, st_ptr, is64);
}

static uint32_t do_fstat(uint32_t fd, uint32_t st_ptr, bool_t is64) {
    if (!user_ptr_ok(st_ptr, is64 ? STAT64_SIZE : STAT_OLD_SIZE))
        return err(ERR_EFAULT);

    uint32_t ino, mode, nlink, size, at, mt, ct;
    if (!vfs_fd_fields((int)fd, &ino, &mode, &nlink, &size, &at, &mt, &ct))
        return err(ERR_EBADF);

    char st[STAT64_SIZE];
    if (is64) fill_stat64(st, ino, mode, nlink, size, at, mt, ct);
    else      fill_stat_old(st, ino, mode, nlink, size, at, mt, ct);
    memcpy((void*)st_ptr, st, is64 ? STAT64_SIZE : STAT_OLD_SIZE);
    return 0;
}

/* Fill the i386 struct statx (256 bytes) with basic stats. */
static void fill_statx(char* st, uint32_t ino, uint32_t mode,
                       uint32_t nlink, uint32_t size,
                       uint32_t atime, uint32_t mtime, uint32_t ctime) {
    memset(st, 0, STATX_SIZE);
    put_u32(st, 0, STATX_BASIC_STATS);   /* stx_mask */
    put_u32(st, 4, 4096);                /* stx_blksize */
    put_u32(st, 16, nlink);
    put_u32(st, 20, 0);                  /* stx_uid */
    put_u32(st, 24, 0);                  /* stx_gid */
    put_u16(st, 28, (uint16_t)mode);
    put_u64(st, 32, (uint64_t)ino);
    put_u64(st, 40, (uint64_t)size);
    put_u64(st, 48, ((uint64_t)size + 511) / 512);
    put_u64(st, 64, (uint64_t)atime);    /* stx_atime.sec */
    put_u64(st, 96, (uint64_t)ctime);    /* stx_ctime.sec */
    put_u64(st, 112, (uint64_t)mtime);   /* stx_mtime.sec */
}

/* statx(383): modern musl tries this before the stat64 family. Linux rejects
 * unknown flag/mask bits up front, and an empty path is only valid with
 * AT_EMPTY_PATH, in which case the dirfd itself is described. */
static uint32_t do_statx(uint32_t dirfd, uint32_t path_ptr, uint32_t flags,
                         uint32_t mask, uint32_t buf) {
    if (!user_ptr_ok(buf, STATX_SIZE)) return err(ERR_EFAULT);
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_EMPTY_PATH |
                  AT_STATX_SYNC_TYPE))
        return err(ERR_EINVAL);
    if (mask & ~STATX_ALL) return err(ERR_EINVAL);

    char path[128];
    if (!copy_user_string(path_ptr, path, sizeof(path))) return err(ERR_EFAULT);

    uint32_t ino, mode, nlink, size, at, mt, ct;
    if (path[0] == '\0') {
        if (!(flags & AT_EMPTY_PATH)) return err(ERR_ENOENT);
        int fd = (int32_t)dirfd;
        if (fd < 0) return err(ERR_EBADF);
        if (!vfs_fd_fields(fd, &ino, &mode, &nlink, &size, &at, &mt, &ct))
            return err(ERR_EBADF);
    } else {
        vfs_ent_t e;
        uint32_t rc = vfs_lookup(path, &e);
        if ((int32_t)rc < 0) return rc;
        if (!vfs_ent_fields(&e, &ino, &mode, &nlink, &size, &at, &mt, &ct))
            return err(ERR_ENOENT);
    }

    char st[STATX_SIZE];
    fill_statx(st, ino, mode, nlink, size, at, mt, ct);
    memcpy((void*)buf, st, STATX_SIZE);
    return 0;
}

/* ---- statfs / sysinfo (enough for df and free) ---- */

static uint32_t fs_free_slots(void) {
    int used = fs_used_slots();   /* unlinked-but-open slots are not free */
    return used >= 0 && used < FS_MAX_FILES ? (uint32_t)(FS_MAX_FILES - used) : 0;
}

static void fill_statfs64(char* st) {
    uint32_t free_slots = fs_free_slots();
    memset(st, 0, STATFS64_SIZE);
    put_u32(st, 0, 0x4D554F53);            /* f_type "MUOS" */
    put_u32(st, 4, FS_MAX_SIZE);           /* f_bsize */
    put_u64(st, 8, (uint64_t)FS_MAX_FILES);
    put_u64(st, 16, (uint64_t)free_slots);
    put_u64(st, 24, (uint64_t)free_slots);
    put_u64(st, 32, (uint64_t)FS_MAX_FILES);
    put_u64(st, 40, (uint64_t)free_slots);
    put_u32(st, 56, FS_MAX_NAME);          /* f_namelen */
    put_u32(st, 60, FS_MAX_SIZE);          /* f_frsize */
}

static void fill_statfs_old(char* st) {
    uint32_t free_slots = fs_free_slots();
    memset(st, 0, STATFS_OLD_SIZE);
    put_u32(st, 0, 0x4D554F53);
    put_u32(st, 4, FS_MAX_SIZE);
    put_u32(st, 8, FS_MAX_FILES);
    put_u32(st, 12, free_slots);
    put_u32(st, 16, free_slots);
    put_u32(st, 20, FS_MAX_FILES);
    put_u32(st, 24, free_slots);
    put_u32(st, 36, FS_MAX_NAME);
    put_u32(st, 40, FS_MAX_SIZE);
}

static uint32_t do_statfs_path(uint32_t path_ptr, uint32_t buf, bool_t is64) {
    char path[128];
    if (!copy_user_string(path_ptr, path, sizeof(path))) return err(ERR_EFAULT);
    if (!user_ptr_ok(buf, is64 ? STATFS64_SIZE : STATFS_OLD_SIZE))
        return err(ERR_EFAULT);

    vfs_ent_t e;
    uint32_t rc = vfs_lookup(path, &e);
    if ((int32_t)rc < 0) return rc;

    char st[STATFS64_SIZE];
    if (is64) fill_statfs64(st);
    else      fill_statfs_old(st);
    memcpy((void*)buf, st, is64 ? STATFS64_SIZE : STATFS_OLD_SIZE);
    return 0;
}

static uint32_t do_fstatfs(uint32_t fd, uint32_t buf, bool_t is64) {
    if (user_fd_kind((int)fd) < 0) return err(ERR_EBADF);
    if (!user_ptr_ok(buf, is64 ? STATFS64_SIZE : STATFS_OLD_SIZE))
        return err(ERR_EFAULT);

    char st[STATFS64_SIZE];
    if (is64) fill_statfs64(st);
    else      fill_statfs_old(st);
    memcpy((void*)buf, st, is64 ? STATFS64_SIZE : STATFS_OLD_SIZE);
    return 0;
}

static uint32_t do_sysinfo(uint32_t ptr) {
    if (!user_ptr_ok(ptr, SYSINFO_SIZE)) return err(ERR_EFAULT);

    char si[SYSINFO_SIZE];
    memset(si, 0, sizeof(si));
    put_u32(si, 0, pit_get_ticks() / 100);            /* uptime, seconds */
    put_u32(si, 16, mm_get_total_pages() * PAGE_SIZE);
    put_u32(si, 20, mm_get_free_pages() * PAGE_SIZE);
    put_u16(si, 40, (uint16_t)task_get_count());      /* procs */
    put_u32(si, 52, 1);                               /* mem_unit = 1 byte */
    memcpy((void*)ptr, si, SYSINFO_SIZE);
    return 0;
}

/* Write a kernel buffer (sendfile path cannot use user_ptr_ok checks). */
static int kbuf_write(uint32_t fd, const char* data, uint32_t count) {
    int kind = user_fd_kind((int)fd);
    switch (kind) {
        case USER_FD_FILE: {
            int slot = user_fd_slot((int)fd);
            if (slot < 0) return -ERR_EBADF;
            uint32_t fflags = user_fd_flags((int)fd);
            if ((fflags & O_ACCMODE) == 0) return -ERR_EBADF;
            uint32_t off = (fflags & O_APPEND) ? fs_fd_size(slot)
                                               : user_fd_offset((int)fd);
            int n = fs_write_at(slot, off, data, count);
            if (n < 0) return -ERR_EBADF;
            user_fd_set_offset((int)fd, off + (uint32_t)n);
            return n;
        }
        case USER_FD_DEV_NULL:
        case USER_FD_DEV_ZERO:
        case USER_FD_DEV_URANDOM:
            return (int)count;
        case USER_FD_STDOUT:
        case USER_FD_STDERR:
        case USER_FD_DEV_CONSOLE:
            for (uint32_t i = 0; i < count; i++) {
                vga_putchar(data[i]);
                serial_putchar(data[i]);
            }
            return (int)count;
        case USER_FD_VFILE:
            return -ERR_EACCES;
        case USER_FD_PIPE_WRITE: {
            int id = user_fd_pipe_id((int)fd);
            if (id < 0) return -ERR_EBADF;
            int n = pipe_write(id, data, count);
            return n < 0 ? -ERR_EBADF : n;
        }
        case USER_FD_DIR:
            return -ERR_EISDIR;
        default:
            return -ERR_EBADF;
    }
}

/* sendfile(187)/sendfile64(239): used by BusyBox's fd-copy path. */
static uint32_t do_sendfile(uint32_t out_fd, uint32_t in_fd,
                            uint32_t off_ptr, uint32_t count) {
    if (count > 0x7ffff000u) count = 0x7ffff000u;   /* Linux clamps, no error */
    if ((int32_t)in_fd == (int32_t)out_fd) return err(ERR_EINVAL);
    int kind = user_fd_kind((int)in_fd);
    if (kind < 0) return err(ERR_EBADF);
    if (kind != USER_FD_FILE) return err(ERR_EINVAL);
    int slot = user_fd_slot((int)in_fd);
    if (slot < 0) return err(ERR_EBADF);

    uint32_t off;
    if (off_ptr) {
        if (!user_ptr_ok(off_ptr, 4)) return err(ERR_EFAULT);
        memcpy(&off, (const void*)off_ptr, 4);
        if ((int32_t)off < 0) return err(ERR_EINVAL);
    } else {
        off = user_fd_offset((int)in_fd);
    }

    uint32_t total = 0;
    char buf[4096];
    while (total < count) {
        uint32_t chunk = count - total;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        int n = fs_read_at(slot, off, buf, chunk);
        if (n <= 0) break;
        int w = kbuf_write(out_fd, buf, (uint32_t)n);
        if (w < 0) {
            if (total == 0) return err((uint32_t)(-w));
            break;
        }
        total += (uint32_t)w;
        off += (uint32_t)w;
        if ((uint32_t)w < (uint32_t)n) break;
    }

    if (off_ptr) memcpy((void*)off_ptr, &off, 4);
    else user_fd_set_offset((int)in_fd, off);
    return total;
}

/* getdents(141) and getdents64(220): walk the open directory fd. */
static uint32_t do_getdents(uint32_t fd, uint32_t buf, uint32_t count,
                            bool_t is64) {
    if (!user_fd_is_dir((int)fd)) {
        return err(user_fd_kind((int)fd) >= 0 ? ERR_ENOTDIR : ERR_EBADF);
    }
    if (count < 8) return err(ERR_EINVAL);

    const char* dirpath = user_fd_dir_path((int)fd);
    uint32_t idx = user_fd_offset((int)fd);
    uint32_t total = 0;
    char name[USER_FD_PATH_MAX];
    uint32_t ino;
    uint8_t type;

    while (vfs_dir_entry(dirpath, idx, name, &ino, &type)) {
        uint32_t namelen = strlen(name);
        uint32_t reclen = is64
            ? ((19 + namelen + 1 + 7) & ~7u)
            : ((10 + namelen + 1 + 3) & ~3u);
        if (total + reclen > count) {
            if (total == 0) return err(ERR_EINVAL);
            break;
        }
        if (!user_ptr_ok(buf + total, reclen)) return err(ERR_EFAULT);

        char rec[96];
        memset(rec, 0, sizeof(rec));
        if (is64) {
            put_u64(rec, 0, (uint64_t)ino);
            put_u64(rec, 8, (uint64_t)(idx + 1));   /* d_off: next index */
            put_u16(rec, 16, (uint16_t)reclen);
            rec[18] = (char)type;
            rec[19] = '\0';
            strncpy(rec + 19, name, namelen);
        } else {
            put_u32(rec, 0, ino);
            put_u32(rec, 4, idx + 1);
            put_u16(rec, 8, (uint16_t)reclen);
            rec[10] = '\0';
            strncpy(rec + 10, name, namelen);
            rec[reclen - 1] = (char)type;   /* kernel hides d_type here */
        }
        memcpy((void*)(buf + total), rec, reclen);
        idx++;
        total += reclen;
    }
    user_fd_set_offset((int)fd, idx);
    return total;
}

/* Size for the regular-file-like fds (RAM FS files and /proc snapshots). */
static bool_t fd_regular_size(int fd, uint32_t* size) {
    int kind = user_fd_kind(fd);
    if (kind == USER_FD_FILE) {
        int slot = user_fd_slot(fd);
        if (slot < 0) return false;
        *size = fs_fd_size(slot);
        return true;
    }
    if (kind == USER_FD_VFILE) {
        *size = user_fd_vfile(fd, NULL);
        return true;
    }
    if (kind == USER_FD_DEV_ATA) {
        uint32_t sec = ata_sector_count();
        *size = sec > 8000000u ? 0xFFFFFFFFu : sec * 512u;
        return true;
    }
    if (kind == USER_FD_EXT) {
        int vol = 0;
        const char* ep = NULL;
        bool_t is_dir = false;
        uint32_t msize = 0;
        if (!user_fd_ext(fd, &vol, &ep)) return false;
        if (!vfs_mount_stat(vol, ep, &is_dir, &msize)) return false;
        *size = msize;
        return true;
    }
    return false;
}

static uint32_t do_lseek(uint32_t fd, uint32_t offset, uint32_t whence) {
    uint32_t fsize;
    if (!fd_regular_size((int)fd, &fsize)) return err(ERR_EBADF);

    int32_t base;
    switch (whence) {
        case 0: base = 0; break;
        case 1: base = (int32_t)user_fd_offset((int)fd); break;
        case 2: base = (int32_t)fsize; break;
        default: return err(ERR_EINVAL);
    }

    int64_t pos = (int64_t)base + (int32_t)offset;
    if (pos < 0 || pos > 0x7FFFFFFF) return err(ERR_EINVAL);
    user_fd_set_offset((int)fd, (uint32_t)pos);
    return (uint32_t)pos;
}

/* lseek_ll(140): musl uses llseek on 32-bit i386. Returns 0 and stores
 * the 64-bit result in *result (user pointer). */
static uint32_t do_llseek(uint32_t fd, uint32_t off_lo, uint32_t off_hi,
                          uint32_t result, uint32_t whence) {
    uint32_t fsize;
    if (!fd_regular_size((int)fd, &fsize)) return err(ERR_EBADF);
    if (!user_ptr_ok(result, 8)) return err(ERR_EFAULT);

    int64_t base;
    switch (whence) {
        case 0: base = 0; break;
        case 1: base = (int64_t)user_fd_offset((int)fd); break;
        case 2: base = (int64_t)fsize; break;
        default: return err(ERR_EINVAL);
    }
    int64_t pos = base + (int64_t)(((uint64_t)off_hi << 32) | off_lo);
    if (pos < 0 || pos > 0x7FFFFFFF) return err(ERR_EINVAL);
    user_fd_set_offset((int)fd, (uint32_t)pos);
    uint64_t out = (uint64_t)pos;
    memcpy((void*)result, &out, 8);
    return 0;
}

static uint32_t do_access_buf(const char* buf, uint32_t mode) {
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    if (mode == 0) return 0;                     /* F_OK */
    uint32_t need = mode & 7;                    /* X_OK=1,W_OK=2,R_OK=4 */
    if (!path_perm_ok(buf, need)) return err(ERR_EACCES);
    return 0;
}

static uint32_t do_access(uint32_t path_ptr, uint32_t mode) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    return do_access_buf(buf, mode);
}

static uint32_t do_chmod_buf(const char* buf, uint32_t mode) {
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    if (e.type == VFS_T_FILE || (e.type == VFS_T_DIR && e.id == VFS_DIR_REAL)) {
        proc_t* p = proc_current();
        uint32_t fuid = 0, fgid = 0;
        uint16_t fmode = 0;
        bool_t is_dir = false;
        const char* rel = buf;
        while (*rel == '/') rel++;
        if (fs_perm_path(rel, &fuid, &fgid, &fmode, &is_dir) &&
            p && p->uid != 0 && p->uid != fuid)
            return err(ERR_EPERM);
        return fs_chmod_path(rel, (uint16_t)(mode & 07777)) < 0
               ? err(ERR_EPERM) : 0;
    }
    return err(ERR_EPERM);
}

static uint32_t do_chmod(uint32_t path_ptr, uint32_t mode) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    return do_chmod_buf(buf, mode);
}

static uint32_t do_fchmod(uint32_t fd, uint32_t mode) {
    int kind = user_fd_kind((int)fd);
    if (kind < 0) return err(ERR_EBADF);
    if (kind == USER_FD_FILE) {
        int slot = user_fd_slot((int)fd);
        proc_t* p = proc_current();
        uint32_t fuid = 0, fgid = 0;
        uint16_t fmode = 0;
        if (fs_perm_slot(slot, &fuid, &fgid, &fmode) &&
            p && p->uid != 0 && p->uid != fuid)
            return err(ERR_EPERM);
        return fs_chmod_slot(slot, (uint16_t)(mode & 07777)) < 0
               ? err(ERR_EPERM) : 0;
    }
    if (kind == USER_FD_DIR) return 0;
    return err(ERR_EPERM);
}

static uint32_t do_ftruncate(uint32_t fd, uint32_t len) {
    int kind = user_fd_kind((int)fd);
    if (kind < 0) return err(ERR_EBADF);
    if (kind != USER_FD_FILE) return err(ERR_EINVAL);
    int slot = user_fd_slot((int)fd);
    if (slot < 0) return err(ERR_EBADF);
    return fs_truncate(slot, len) == 0 ? 0 : err(ERR_EINVAL);
}

static uint32_t do_truncate(uint32_t path_ptr, uint32_t len) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);

    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    if (e.type == VFS_T_DIR) return err(ERR_EISDIR);
    if (e.type != VFS_T_FILE) return err(ERR_EINVAL);
    return fs_truncate(e.slot, len) == 0 ? 0 : err(ERR_EINVAL);
}

static uint32_t do_truncate64(uint32_t path_ptr, uint32_t lo, uint32_t hi) {
    if (hi) return err(ERR_EFBIG);          /* RAM FS files are <= 64KB */
    return do_truncate(path_ptr, lo);
}

static uint32_t do_ftruncate64(uint32_t fd, uint32_t lo, uint32_t hi) {
    if (hi) return err(ERR_EFBIG);
    return do_ftruncate(fd, lo);
}

/* File data lives in RAM and is written through to MuFS as it changes;
 * fsync also flushes the whole namespace to the disk when one is present. */
static uint32_t do_fsync(uint32_t fd) {
    int kind = user_fd_kind((int)fd);
    if (kind < 0) return err(ERR_EBADF);
    if (kind == USER_FD_FILE) fs_sync();
    return 0;
}

/* ---- rlimits ---- */

static bool_t rlimit_values(uint32_t resource, uint32_t* cur, uint32_t* max) {
    if (resource > 15) return false;
    switch (resource) {
        case RLIMIT_NOFILE: *cur = *max = USER_FD_MAX; break;
        case RLIMIT_STACK:
        case RLIMIT_DATA:
        case RLIMIT_AS:     *cur = *max = USER_SIZE; break;
        case RLIMIT_CORE:   *cur = *max = 0; break;
        default:            *cur = *max = RLIM_INFINITY; break;
    }
    return true;
}

static uint32_t do_getrlimit(uint32_t resource, uint32_t ptr) {
    if (!user_ptr_ok(ptr, 8)) return err(ERR_EFAULT);
    uint32_t cur, max;
    if (!rlimit_values(resource, &cur, &max)) return err(ERR_EINVAL);
    put_u32((char*)ptr, 0, cur);
    put_u32((char*)ptr, 4, max);
    return 0;
}

static uint32_t do_setrlimit(uint32_t resource, uint32_t ptr) {
    if (!user_ptr_ok(ptr, 8)) return err(ERR_EFAULT);
    if (resource > 15) return err(ERR_EINVAL);
    return 0;   /* limits are advisory in this single-user kernel */
}

/* prlimit64(340): modern musl asks for limits through this call. */
static uint32_t do_prlimit64(uint32_t pid, uint32_t resource,
                             uint32_t new_ptr, uint32_t old_ptr) {
    if (new_ptr && !user_ptr_ok(new_ptr, RLIMIT64_SIZE)) return err(ERR_EFAULT);
    if (old_ptr && !user_ptr_ok(old_ptr, RLIMIT64_SIZE)) return err(ERR_EFAULT);

    uint32_t cur, max;
    if (!rlimit_values(resource, &cur, &max)) return err(ERR_EINVAL);

    proc_t* self = proc_current();
    uint32_t self_pid = self ? self->pid : 1;
    if (pid != 0 && pid != self_pid) {
        if (!proc_find(pid)) return err(ERR_ESRCH);
        return err(ERR_EPERM);
    }

    if (old_ptr) {
        put_u64((char*)old_ptr, 0, (uint64_t)cur);
        put_u64((char*)old_ptr, 8, (uint64_t)max);
    }
    return 0;
}

static uint32_t do_chdir(uint32_t path_ptr) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    if (e.type != VFS_T_DIR) return err(ERR_ENOTDIR);
    return user_cwd_set(e.path) ? 0 : err(ERR_ENAMETOOLONG);
}

static uint32_t do_mkdir_buf(const char* buf) {
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc == 0) return err(ERR_EEXIST);
    if ((uint32_t)(-(int32_t)rc) != ERR_ENOENT) return rc;

    int mvol = 0;
    const char* msub = NULL;
    if (vfs_mount_prefix(e.path, &mvol, &msub)) {
        if (!vfs_mount_present(mvol)) return err(ERR_ENOENT);
        if (!*msub) return err(ERR_EEXIST);

        /* The parent component must exist and be a directory. */
        char parent[USER_FD_PATH_MAX];
        uint32_t n = (uint32_t)strlen(msub);
        if (n + 1 > sizeof(parent)) return err(ERR_ENAMETOOLONG);
        memcpy(parent, msub, n + 1);
        uint32_t cut = n;
        while (cut > 0 && parent[cut - 1] != '/') cut--;
        if (cut > 0) cut--;
        parent[cut] = '\0';
        bool_t pdir = false;
        uint32_t psz = 0;
        if (!vfs_mount_stat(mvol, parent, &pdir, &psz)) return err(ERR_ENOENT);
        if (!pdir) return err(ERR_ENOTDIR);
        return vfs_vol_mkdir(mvol, msub) == 0 ? 0 : err(ERR_EIO);
    }

    const char* name = e.path + 1;
    if (!*name) return err(ERR_EEXIST);
    if (strlen(name) >= FS_MAX_NAME) return err(ERR_ENAMETOOLONG);
    if (!fs_parent_is_dir(name)) return err(ERR_ENOTDIR);
    return fs_mkdir(name) == 0 ? 0 : err(ERR_ENOSPC);
}

static uint32_t do_mkdir(uint32_t path_ptr) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    return do_mkdir_buf(buf);
}

static uint32_t do_rmdir_buf(const char* buf) {
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;

    if (e.type != VFS_T_DIR) return err(ERR_ENOTDIR);
    if (e.id == VFS_DIR_FAT || e.id == VFS_DIR_EXT2) {
        int vol = 0;
        const char* sub = NULL;
        if (!vfs_mount_prefix(e.path, &vol, &sub)) return err(ERR_ENOENT);
        if (!*sub) return err(ERR_EPERM);
        int r = vfs_vol_rmdir(vol, sub);
        if (r == -2) return err(ERR_ENOTEMPTY);
        return r == 0 ? 0 : err(ERR_EIO);
    }
    if (e.id != VFS_DIR_REAL) return err(ERR_EPERM);
    const char* name = e.path + 1;
    if (!fs_dir_is_empty(name)) return err(ERR_ENOTEMPTY);
    return fs_rmdir(name) == 0 ? 0 : err(ERR_ENOENT);
}

static uint32_t do_rmdir(uint32_t path_ptr) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    return do_rmdir_buf(buf);
}

static uint32_t do_unlink_buf(const char* buf) {
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    switch (e.type) {
        case VFS_T_FILE:
            return fs_delete(e.path + 1) == 0 ? 0 : err(ERR_ENOENT);
        case VFS_T_EXT: {
            int vol = 0;
            const char* sub = NULL;
            if (!vfs_mount_prefix(e.path, &vol, &sub)) return err(ERR_ENOENT);
            return vfs_vol_delete(vol, sub) == 0 ? 0 : err(ERR_EIO);
        }
        case VFS_T_DIR:
            return err(ERR_EISDIR);
        default:
            return err(ERR_EPERM);
    }
}

static uint32_t do_unlink(uint32_t path_ptr) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    return do_unlink_buf(buf);
}

static uint32_t do_rename_bufs(const char* obuf, const char* nbuf) {
    vfs_ent_t oe, ne;
    uint32_t rc = vfs_lookup(obuf, &oe);
    if ((int32_t)rc < 0) return rc;

    uint32_t nrc = vfs_lookup(nbuf, &ne);
    if ((int32_t)nrc < 0 && (uint32_t)(-(int32_t)nrc) != ERR_ENOENT) return nrc;

    if (oe.type == VFS_T_EXT) {
        int vol = 0, nvol = 0;
        const char* osub = NULL;
        const char* nsub = NULL;
        if (!vfs_mount_prefix(oe.path, &vol, &osub)) return err(ERR_ENOENT);
        if (!vfs_mount_prefix(ne.path, &nvol, &nsub)) return err(ERR_EXDEV);
        if (nvol != vol) return err(ERR_EXDEV);
        if (!*nsub) return err(ERR_EBUSY);
        if ((int32_t)nrc == 0) return err(ERR_EEXIST);
        return vfs_vol_rename(vol, osub, nsub) == 0 ? 0 : err(ERR_EIO);
    }

    if (oe.type == VFS_T_DIR &&
        (oe.id == VFS_DIR_FAT || oe.id == VFS_DIR_EXT2)) {
        int vol = 0, nvol = 0;
        const char* osub = NULL;
        const char* nsub = NULL;
        if (!vfs_mount_prefix(oe.path, &vol, &osub)) return err(ERR_ENOENT);
        if (!vfs_mount_prefix(ne.path, &nvol, &nsub)) return err(ERR_EXDEV);
        if (nvol != vol) return err(ERR_EXDEV);
        if (!*osub || !*nsub) return err(ERR_EBUSY);
        if ((int32_t)nrc == 0) return err(ERR_EEXIST);
        return vfs_vol_rename_dir(vol, osub, nsub) == 0 ? 0 : err(ERR_EIO);
    }

    if (oe.type != VFS_T_FILE && oe.type != VFS_T_DIR) return err(ERR_EPERM);
    if (oe.type == VFS_T_DIR && oe.id != VFS_DIR_REAL) return err(ERR_EPERM);

    const char* oname = oe.path + 1;
    const char* nname = ne.path + 1;   /* normalized for ENOENT too */
    if (!*nname) return err(ERR_EBUSY);

    if (oe.type == VFS_T_DIR) {
        if ((int32_t)nrc == 0) {
            if (ne.type != VFS_T_DIR || ne.id != VFS_DIR_REAL)
                return err(ERR_ENOTDIR);
            if (!fs_dir_is_empty(ne.path + 1)) return err(ERR_ENOTEMPTY);
            if (fs_rmdir(ne.path + 1) != 0) return err(ERR_EINVAL);
        }
        return fs_rename_dir(oname, nname) == 0 ? 0 : err(ERR_EINVAL);
    }

    if ((int32_t)nrc == 0) {
        if (ne.type == VFS_T_DIR) return err(ERR_EISDIR);
        if (ne.type != VFS_T_FILE) return err(ERR_EPERM);
        if (ne.slot == oe.slot) return 0;    /* same file already */
        fs_delete(ne.path + 1);              /* rename replaces the target */
    }

    if (strlen(nname) >= FS_MAX_NAME) return err(ERR_ENAMETOOLONG);
    if (!fs_parent_is_dir(nname)) return err(ERR_ENOTDIR);
    if (fs_is_dir(nname)) return err(ERR_EISDIR);
    return fs_rename(oe.slot, nname) == 0 ? 0 : err(ERR_EINVAL);
}

static uint32_t do_rename(uint32_t old_ptr, uint32_t new_ptr) {
    char obuf[128], nbuf[128];
    if (!copy_user_string(old_ptr, obuf, sizeof(obuf))) return err(ERR_EFAULT);
    if (!copy_user_string(new_ptr, nbuf, sizeof(nbuf))) return err(ERR_EFAULT);
    return do_rename_bufs(obuf, nbuf);
}

/* ---- *at family ----
 * Path arguments are resolved against the dirfd: absolute paths ignore it,
 * AT_FDCWD means the process cwd, and a directory fd prefixes its absolute
 * path. The composed string is then handed to the same vfs_lookup path. */

static uint32_t at_resolve_raw(int32_t dirfd, const char* raw,
                               char* out, uint32_t max) {
    uint32_t n = strlen(raw);
    if (raw[0] == '/' || dirfd == AT_FDCWD) {
        if (n + 1 > max) return err(ERR_ENAMETOOLONG);
        memcpy(out, raw, n + 1);       /* relative: vfs_normalize uses cwd */
        return 0;
    }
    if (user_fd_kind(dirfd) < 0) return err(ERR_EBADF);
    if (!user_fd_is_dir(dirfd)) return err(ERR_ENOTDIR);

    const char* base = user_fd_dir_path(dirfd);
    uint32_t bl = strlen(base);
    uint32_t rl = n;
    if (bl + 1 + rl + 1 > max) return err(ERR_ENAMETOOLONG);
    memcpy(out, base, bl);
    out[bl] = '/';
    memcpy(out + bl + 1, raw, rl + 1);
    return 0;
}

/* Copy and resolve a non-empty *at path argument. */
static uint32_t at_path(int32_t dirfd, uint32_t path_ptr, char* out, uint32_t max) {
    char raw[USER_FD_PATH_MAX];
    if (!copy_user_string(path_ptr, raw, sizeof(raw))) return err(ERR_EFAULT);
    if (raw[0] == '\0') return err(ERR_ENOENT);
    return at_resolve_raw(dirfd, raw, out, max);
}

static uint32_t do_openat(uint32_t dirfd, uint32_t path_ptr, uint32_t flags,
                          uint32_t mode) {
    char buf[128];
    uint32_t rc = at_path((int32_t)dirfd, path_ptr, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    return do_open_buf(buf, flags, mode);
}

static uint32_t do_mkdirat(uint32_t dirfd, uint32_t path_ptr) {
    char buf[128];
    uint32_t rc = at_path((int32_t)dirfd, path_ptr, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    return do_mkdir_buf(buf);
}

static uint32_t do_unlinkat(uint32_t dirfd, uint32_t path_ptr, uint32_t flags) {
    char buf[128];
    uint32_t rc = at_path((int32_t)dirfd, path_ptr, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    if (flags & AT_REMOVEDIR) return do_rmdir_buf(buf);
    return do_unlink_buf(buf);
}

static uint32_t do_renameat(uint32_t olddirfd, uint32_t old_ptr,
                            uint32_t newdirfd, uint32_t new_ptr) {
    char obuf[128], nbuf[128];
    uint32_t rc = at_path((int32_t)olddirfd, old_ptr, obuf, sizeof(obuf));
    if ((int32_t)rc < 0) return rc;
    rc = at_path((int32_t)newdirfd, new_ptr, nbuf, sizeof(nbuf));
    if ((int32_t)rc < 0) return rc;
    return do_rename_bufs(obuf, nbuf);
}

/* fstatat64(300): an empty path with AT_EMPTY_PATH stats the dirfd itself. */
static uint32_t do_fstatat(uint32_t dirfd, uint32_t path_ptr, uint32_t st_ptr,
                           uint32_t flags, bool_t is64) {
    char raw[USER_FD_PATH_MAX];
    if (!copy_user_string(path_ptr, raw, sizeof(raw))) return err(ERR_EFAULT);
    if (raw[0] == '\0') {
        if (!(flags & AT_EMPTY_PATH)) return err(ERR_ENOENT);
        return do_fstat(dirfd, st_ptr, is64);
    }
    char buf[128];
    uint32_t rc = at_resolve_raw((int32_t)dirfd, raw, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    return do_stat_buf(buf, st_ptr, is64);
}

static uint32_t do_faccessat(uint32_t dirfd, uint32_t path_ptr, uint32_t mode) {
    char buf[128];
    uint32_t rc = at_path((int32_t)dirfd, path_ptr, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    return do_access_buf(buf, mode);
}

static uint32_t do_fchmodat(uint32_t dirfd, uint32_t path_ptr, uint32_t mode) {
    char buf[128];
    uint32_t rc = at_path((int32_t)dirfd, path_ptr, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    return do_chmod_buf(buf, mode);
}

/* readlinkat(305): the VFS has no symlinks, so an existing target is
 * reported as "not a symlink" like Linux does. */
static uint32_t do_readlinkat(uint32_t dirfd, uint32_t path_ptr,
                              uint32_t buf_ptr, uint32_t bufsiz) {
    (void)buf_ptr; (void)bufsiz;
    char buf[128];
    uint32_t rc = at_path((int32_t)dirfd, path_ptr, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    vfs_ent_t e;
    rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    return err(ERR_EINVAL);
}

/* utimes/futimesat/utimensat update the RAM FS timestamps. The time array
 * is either 2x timeval (usec) or 2x timespec (nsec, with UTIME_NOW/OMIT). */
#define UTIME_NOW  0x3FFFFFFFu
#define UTIME_OMIT 0x3FFFFFFEu

static uint32_t do_utime_path(uint32_t path_ptr, int fd, uint32_t times_ptr,
                              bool_t ns) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);

    int slot = -1;
    if (buf[0] == '\0') {
        if (fd < 0) return err(ERR_ENOENT);
        if (user_fd_kind(fd) < 0) return err(ERR_EBADF);
        slot = user_fd_slot(fd);            /* -1 for dirs/devices/vfiles */
    } else {
        vfs_ent_t e;
        uint32_t rc = vfs_lookup(buf, &e);
        if ((int32_t)rc < 0) return rc;
        if (e.type == VFS_T_FILE) slot = e.slot;
    }

    uint32_t now = rtc_now();
    if (!times_ptr) {
        if (slot >= 0) fs_set_times(slot, now, now);
        return 0;
    }
    if (!user_ptr_ok(times_ptr, 16)) return err(ERR_EFAULT);

    uint32_t asec, ans, msec, mns;
    memcpy(&asec, (const void*)times_ptr, 4);
    memcpy(&ans, (const void*)(times_ptr + 4), 4);
    memcpy(&msec, (const void*)(times_ptr + 8), 4);
    memcpy(&mns, (const void*)(times_ptr + 12), 4);

    if (slot < 0) return 0;                 /* timestamps ignored for non-files */

    uint32_t atime = asec, mtime = msec;
    if (ns) {
        if (ans == UTIME_NOW) atime = now;
        else if (ans == UTIME_OMIT) atime = fs_fd_atime(slot);
        if (mns == UTIME_NOW) mtime = now;
        else if (mns == UTIME_OMIT) mtime = fs_fd_mtime(slot);
    }
    fs_set_times(slot, atime, mtime);
    return 0;
}

static uint32_t do_getcwd(uint32_t buf, uint32_t size) {
    const char* cwd = user_cwd_get();
    uint32_t len = strlen(cwd);
    if (size <= len) return err(ERR_ERANGE);
    if (!user_ptr_ok(buf, len + 1)) return err(ERR_EFAULT);
    memcpy((void*)buf, cwd, len + 1);
    return len;
}

static uint32_t do_pipe(uint32_t fds_ptr, uint32_t flags) {
    (void)flags;
    if (!user_ptr_ok(fds_ptr, 8)) return err(ERR_EFAULT);

    int id = pipe_create();
    if (id < 0) return err(ERR_EMFILE);

    int rfd = user_fd_alloc_pipe(id, false);
    int wfd = user_fd_alloc_pipe(id, true);
    if (rfd < 0 || wfd < 0) {
        if (rfd >= 0) user_fd_close(rfd);
        if (wfd >= 0) user_fd_close(wfd);
        return err(ERR_EMFILE);
    }
    ((uint32_t*)fds_ptr)[0] = (uint32_t)rfd;
    ((uint32_t*)fds_ptr)[1] = (uint32_t)wfd;
    return 0;
}

static uint32_t do_dup(uint32_t fd) {
    if (user_fd_kind((int)fd) < 0) return err(ERR_EBADF);
    int nfd = user_fd_dup((int)fd);
    if (nfd < 0) return err(ERR_EMFILE);
    return (uint32_t)nfd;
}

/* ---- poll/select readiness ----
 * Regular files and devices are always ready like Linux; a pipe read end is
 * ready only when it holds bytes, its write end only when it has space;
 * stdin/console are ready only when the keyboard buffer already has a char
 * (waiting would block the whole single-address-space machine). */

static bool_t fd_read_ready(int fd) {
    if (fd >= NET_FD_BASE && fd < NET_FD_MAX) {
        int sid = fd - NET_FD_BASE;
        return net_socket_ok(sid) && net_poll_readable(sid);
    }
    switch (user_fd_kind(fd)) {
        case USER_FD_STDIN:
        case USER_FD_DEV_CONSOLE:
            return keyboard_haschar();
        case USER_FD_FILE:
        case USER_FD_VFILE:
        case USER_FD_DIR:
        case USER_FD_DEV_NULL:
        case USER_FD_DEV_ZERO:
        case USER_FD_DEV_URANDOM:
        case USER_FD_DEV_ATA:
            return true;
        case USER_FD_PIPE_READ: {
            int id = user_fd_pipe_id(fd);
            /* A pipe with no writers is at EOF, which is readable. */
            return (id >= 0 && (pipe_fill(id) > 0 || pipe_writers(id) == 0))
                   ? true : false;
        }
        case USER_FD_EVENTFD:
            return eventfd_readable(user_fd_eventfd(fd));
        case USER_FD_TIMERFD:
            return timerfd_readable(user_fd_timerfd(fd));
        case USER_FD_SIGNALFD:
            return signalfd_readable(user_fd_signalfd(fd));
        default:
            return false;
    }
}

static bool_t fd_write_ready(int fd) {
    if (fd >= NET_FD_BASE && fd < NET_FD_MAX) {
        int sid = fd - NET_FD_BASE;
        return net_socket_ok(sid) && net_poll_writable(sid);
    }
    switch (user_fd_kind(fd)) {
        case USER_FD_FILE:
        case USER_FD_STDOUT:
        case USER_FD_STDERR:
        case USER_FD_DEV_CONSOLE:
        case USER_FD_DEV_NULL:
        case USER_FD_DEV_ZERO:
        case USER_FD_DEV_URANDOM:
        case USER_FD_DEV_ATA:
            return true;
        case USER_FD_PIPE_WRITE: {
            int id = user_fd_pipe_id(fd);
            return (id >= 0 && pipe_fill(id) < PIPE_BUF_SIZE) ? true : false;
        }
        case USER_FD_EVENTFD:
            return eventfd_writable(user_fd_eventfd(fd));
        default:
            return false;     /* reading ends, VFILE and DIR are not writable */
    }
}

typedef struct {
    int32_t fd;
    int16_t events;
    int16_t revents;
} pollfd_t;

static uint32_t poll_scan(uint32_t fds_ptr, uint32_t nfds) {
    uint32_t ready = 0;
    for (uint32_t i = 0; i < nfds; i++) {
        pollfd_t p;
        memcpy(&p, (const void*)(fds_ptr + i * 8), sizeof(p));

        int16_t rev = 0;
        if (p.fd >= 0) {
            if (user_fd_kind(p.fd) < 0) {
                int sid = p.fd - NET_FD_BASE;
                if (p.fd >= NET_FD_BASE && p.fd < NET_FD_MAX &&
                    net_socket_ok(sid)) {
                    if ((p.events & POLLIN) && net_poll_readable(sid))
                        rev |= POLLIN;
                    if ((p.events & POLLOUT) && net_poll_writable(sid))
                        rev |= POLLOUT;
                    if (net_poll_hup(sid)) rev |= POLLHUP;
                } else {
                    rev = POLLNVAL;
                }
            } else {
                if ((p.events & POLLIN) && fd_read_ready(p.fd)) rev |= POLLIN;
                if ((p.events & POLLOUT) && fd_write_ready(p.fd)) rev |= POLLOUT;
                if (user_fd_kind(p.fd) == USER_FD_PIPE_READ) {
                    int id = user_fd_pipe_id(p.fd);
                    if (id >= 0 && pipe_writers(id) == 0) rev |= POLLHUP;
                }
            }
        }
        p.revents = rev;
        memcpy((void*)(fds_ptr + i * 8), &p, sizeof(p));
        if (rev) ready++;
    }
    return ready;
}

/* poll blocks the caller until an fd is ready or the timeout expires.
 * Wakers (pipe writes, console input, the PIT) re-evaluate the blocked
 * process's saved fd table, fill its revents array and resume it with
 * the ready count in eax. With no other runnable process (or from the
 * pid-1 shell) it degrades to the old `sti; hlt` polling loop. */
static uint32_t do_poll(registers_t* regs, uint32_t fds_ptr, uint32_t nfds,
                        uint32_t timeout) {
    if (nfds > SELECT_MAX_FDS) return err(ERR_EINVAL);
    if (nfds && !user_ptr_ok(fds_ptr, nfds * 8)) return err(ERR_EFAULT);

    uint32_t ready = poll_scan(fds_ptr, nfds);
    if (ready || timeout == 0) return ready;

    int32_t tmo = (int32_t)timeout;
    bool_t has_dl = tmo > 0;
    uint32_t ticks = 0;
    if (has_dl) {
        uint32_t ms = timeout > 0x7FFFFFFFu ? 0x7FFFFFFFu : timeout;
        ticks = (ms + 9u) / 10u;                /* ms -> 100Hz ticks */
        if (ticks == 0) ticks = 1;
    }
    uint32_t deadline = pit_get_ticks() + ticks;

    proc_t* cur = proc_current();
    if (cur && cur->pid != 1) {
        /* May switch away; the waker completes the call in our saved
         * context, so returning here must unwind immediately. */
        if (proc_block_current_ext(regs, PROC_WAIT_POLL, fds_ptr,
                                   (int32_t)nfds, deadline, has_dl, -1))
            return 0;
    }

    /* No scheduler and no other runnable process: poll in place. */
    while (!has_dl || (int32_t)(pit_get_ticks() - deadline) < 0) {
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
        ready = poll_scan(fds_ptr, nfds);
        if (ready) return ready;
        if (proc_signal_pending()) return err(ERR_EINTR);
    }
    for (uint32_t i = 0; i < nfds; i++) {
        pollfd_t p;
        memcpy(&p, (const void*)(fds_ptr + i * 8), sizeof(p));
        p.revents = 0;
        memcpy((void*)(fds_ptr + i * 8), &p, sizeof(p));
    }
    return 0;
}

static bool_t fdset_test(uint32_t set_ptr, uint32_t fd) {
    uint32_t v;
    memcpy(&v, (const void*)(set_ptr + (fd / 32) * 4), 4);
    return (v & (1u << (fd % 32))) ? true : false;
}

static void fdset_clear(uint32_t set_ptr, uint32_t fd) {
    uint32_t v;
    memcpy(&v, (const void*)(set_ptr + (fd / 32) * 4), 4);
    v &= ~(1u << (fd % 32));
    memcpy((void*)(set_ptr + (fd / 32) * 4), &v, 4);
}

/* select(82)/_newselect(142): the fd_set words are read and rewritten in
 * place; the timeout is accepted but never waited on. */
static uint32_t do_select(uint32_t nfds, uint32_t rp, uint32_t wp,
                          uint32_t ep, uint32_t tp) {
    if (nfds > SELECT_MAX_FDS) return err(ERR_EINVAL);
    uint32_t bytes = ((nfds + 31) / 32) * 4;
    if (rp && !user_ptr_ok(rp, bytes)) return err(ERR_EFAULT);
    if (wp && !user_ptr_ok(wp, bytes)) return err(ERR_EFAULT);
    if (ep && !user_ptr_ok(ep, bytes)) return err(ERR_EFAULT);
    if (tp && !user_ptr_ok(tp, 8)) return err(ERR_EFAULT);

    uint32_t ready = 0;
    for (uint32_t fd = 0; fd < nfds; fd++) {
        bool_t r = rp && fdset_test(rp, fd);
        bool_t w = wp && fdset_test(wp, fd);
        bool_t e = ep && fdset_test(ep, fd);
        if (!r && !w && !e) continue;

        bool_t valid = user_fd_kind((int)fd) >= 0;
        if (!valid && fd >= NET_FD_BASE && fd < NET_FD_MAX)
            valid = net_socket_ok((int)fd - NET_FD_BASE);
        bool_t rr = r && valid && fd_read_ready((int)fd);
        bool_t ww = w && valid && fd_write_ready((int)fd);

        if (r && !rr) fdset_clear(rp, fd);
        if (w && !ww) fdset_clear(wp, fd);
        if (e) fdset_clear(ep, fd);   /* no exceptional conditions tracked */
        if (rr || ww) ready++;
    }
    return ready;
}

/* Timespec -> milliseconds for ppoll/pselect6 (0xFFFFFFFF = infinite). */
static uint32_t ts_to_ms(uint32_t ts_ptr) {
    if (!ts_ptr) return 0xFFFFFFFFu;
    if (!user_ptr_ok(ts_ptr, 8)) return 0xFFFFFFFFu;
    uint32_t sec, nsec;
    memcpy(&sec, (const void*)ts_ptr, 4);
    memcpy(&nsec, (const void*)(ts_ptr + 4), 4);
    if (sec > 0x7FFFFFFFu / 1000u) return 0x7FFFFFFFu;
    uint32_t ms = sec * 1000u + (nsec + 999999u) / 1000000u;
    return ms > 0x7FFFFFFFu ? 0x7FFFFFFFu : ms;
}

static uint32_t do_pselect6(registers_t* regs, uint32_t nfds, uint32_t rp,
                            uint32_t wp, uint32_t ep, uint32_t ts, uint32_t sig) {
    (void)sig;
    uint32_t ready = do_select(nfds, rp, wp, ep, 0);
    if (ready || (ts && ts_to_ms(ts) == 0)) return ready;
    if (!ts) return ready;          /* no timeout: report current state */
    uint32_t ms = ts_to_ms(ts);
    if (ms > 0xFFFFFFFEu) return ready;
    /* Wait on the requested fd set through the poll machinery by
     * converting the sets into a temporary pollfd array in user space
     * is overkill; fall back to a bounded PIT loop for select-style
     * waits, which only the shell and tests use. */
    uint32_t start = pit_get_ticks();
    uint32_t ticks = (ms + 9u) / 10u;
    if (ticks == 0) ticks = 1;
    while ((uint32_t)(pit_get_ticks() - start) < ticks) {
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
        ready = do_select(nfds, rp, wp, ep, 0);
        if (ready) return ready;
        if (proc_signal_pending()) regs->eax = err(ERR_EINTR);
    }
    return 0;
}

static uint32_t do_ppoll(registers_t* regs, uint32_t fds_ptr, uint32_t nfds,
                         uint32_t ts, uint32_t sigmask, uint32_t sigsize) {
    (void)sigmask; (void)sigsize;
    return do_poll(regs, fds_ptr, nfds, ts_to_ms(ts));
}

/* ---- sleep, resource stats, readlink and ownership ---- */

/* Convert an i386 timespec into 100Hz PIT ticks (32-bit arithmetic only). */
static uint32_t timespec_ticks(uint32_t sec, uint32_t nsec) {
    if (sec > 0x7FFFFFFFu / 100u) return 0x7FFFFFFFu;
    uint32_t ticks = sec * 100u;
    uint32_t ns_ticks = (nsec + 9999999u) / 10000000u;
    if (ticks > 0x7FFFFFFFu - ns_ticks) return 0x7FFFFFFFu;
    return ticks + ns_ticks;
}

static void sleep_ticks(uint32_t ticks) {
    uint32_t start = pit_get_ticks();
    while ((uint32_t)(pit_get_ticks() - start) < ticks)
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
}

/* ---- epoll (subset backed by the same readiness predicates as poll) ---- */

#define EPOLL_MAX_INST 4
#define EPOLL_MAX_FDS  16
#define EPOLL_IN       0x001u
#define EPOLL_OUT      0x004u
#define EPOLL_ERR      0x008u
#define EPOLL_HUP      0x010u
#define EPOLL_CLOEXEC  0x80000u

typedef struct {
    int fd;
    uint32_t events;
    uint64_t data;
} epitem_t;

typedef struct {
    bool_t used;
    uint32_t owner;
    int n;
    epitem_t it[EPOLL_MAX_FDS];
} epinst_t;

static epinst_t epinst[EPOLL_MAX_INST];

void epoll_release(int id) {
    if (id >= 0 && id < EPOLL_MAX_INST) {
        epinst[id].used = false;
        epinst[id].n = 0;
    }
}

static bool_t epoll_owner_ok(int id) {
    if (id < 0 || id >= EPOLL_MAX_INST || !epinst[id].used) return false;
    proc_t* cur = proc_current();
    return cur && epinst[id].owner == cur->pid;
}

static bool_t fd_known(int fd) {
    if (user_fd_kind(fd) >= 0) return true;
    return fd >= NET_FD_BASE && fd < NET_FD_MAX;
}

static int epoll_alloc(uint32_t owner) {
    for (int i = 0; i < EPOLL_MAX_INST; i++) {
        if (epinst[i].used && proc_find(epinst[i].owner)) continue;
        memset(&epinst[i], 0, sizeof(epinst[i]));
        epinst[i].used = true;
        epinst[i].owner = owner;
        return i;
    }
    return -1;
}

static int do_epoll_create(int flags) {
    if (flags & ~(int)EPOLL_CLOEXEC) return err(ERR_EINVAL);
    proc_t* cur = proc_current();
    int id = epoll_alloc(cur ? cur->pid : 0);
    if (id < 0) return err(ERR_ENOMEM);
    int fd = user_fd_alloc_epoll(id);
    if (fd < 0) {
        epoll_release(id);
        return err(ERR_EMFILE);
    }
    if (flags & EPOLL_CLOEXEC) user_fd_set_fdflags(fd, USER_FD_CLOEXEC);
    return fd;
}

static int do_epoll_ctl(int epfd, int op, int fd, uint32_t evptr) {
    int id = user_fd_epoll(epfd);
    if (!epoll_owner_ok(id)) return err(ERR_EBADF);
    if (!fd_known(fd)) return err(ERR_EBADF);
    epinst_t* e = &epinst[id];
    int idx = -1;
    for (int i = 0; i < e->n; i++)
        if (e->it[i].fd == fd) { idx = i; break; }

    if (op == 1) {                        /* EPOLL_CTL_ADD */
        if (idx >= 0) return err(ERR_EEXIST);
        if (e->n >= EPOLL_MAX_FDS) return err(ERR_ENOMEM);
        unsigned char eb[12];
        if (!user_ptr_ok(evptr, 12)) return err(ERR_EFAULT);
        memcpy(eb, (const void*)evptr, 12);
        epitem_t* it = &e->it[e->n++];
        it->fd = fd;
        memcpy(&it->events, eb, 4);
        memcpy(&it->data, eb + 4, 8);
        return 0;
    }
    if (idx < 0) return err(ERR_ENOENT);
    if (op == 3) {                        /* EPOLL_CTL_MOD */
        unsigned char eb[12];
        if (!user_ptr_ok(evptr, 12)) return err(ERR_EFAULT);
        memcpy(eb, (const void*)evptr, 12);
        memcpy(&e->it[idx].events, eb, 4);
        memcpy(&e->it[idx].data, eb + 4, 8);
        return 0;
    }
    if (op == 2) {                        /* EPOLL_CTL_DEL */
        e->it[idx] = e->it[e->n - 1];
        e->n--;
        return 0;
    }
    return err(ERR_EINVAL);
}

static uint32_t epoll_revents(int fd, uint32_t want) {
    int kind = user_fd_kind(fd);
    uint32_t rev = 0;
    if (kind < 0) {
        if (fd < NET_FD_BASE || fd >= NET_FD_MAX) return EPOLL_ERR;
        int sid = fd - NET_FD_BASE;
        if (!net_socket_ok(sid)) return EPOLL_ERR;
        if ((want & EPOLL_IN) && net_poll_readable(sid)) rev |= EPOLL_IN;
        if ((want & EPOLL_OUT) && net_poll_writable(sid)) rev |= EPOLL_OUT;
        if (net_poll_hup(sid)) rev |= EPOLL_HUP;
        return rev;
    }
    if ((want & EPOLL_IN) && fd_read_ready(fd)) rev |= EPOLL_IN;
    if ((want & EPOLL_OUT) && fd_write_ready(fd)) rev |= EPOLL_OUT;
    if (kind == USER_FD_PIPE_READ) {
        int pid = user_fd_pipe_id(fd);
        if (pid >= 0 && pipe_writers(pid) == 0) rev |= EPOLL_HUP;
    }
    return rev;
}

static int do_epoll_wait(int epfd, uint32_t evptr, int maxev, int timeout) {
    int id = user_fd_epoll(epfd);
    if (!epoll_owner_ok(id)) return err(ERR_EBADF);
    if (maxev <= 0) return err(ERR_EINVAL);
    if (maxev > EPOLL_MAX_FDS) maxev = EPOLL_MAX_FDS;
    if (!user_ptr_ok(evptr, (uint32_t)maxev * 12)) return err(ERR_EFAULT);
    epinst_t* e = &epinst[id];
    bool_t timed = timeout >= 0;
    uint32_t deadline = 0;
    if (timed) {
        uint32_t ticks = ((uint32_t)timeout + 9u) / 10u;
        if (!ticks) ticks = 1;
        deadline = pit_get_ticks() + ticks;
    }
    for (;;) {
        int ready = 0;
        for (int i = 0; i < e->n && ready < maxev; i++) {
            uint32_t rev = epoll_revents(e->it[i].fd, e->it[i].events);
            if (!rev) continue;
            unsigned char eb[12];
            memcpy(eb, &rev, 4);
            memcpy(eb + 4, &e->it[i].data, 8);
            memcpy((void*)(evptr + (uint32_t)ready * 12), eb, 12);
            ready++;
        }
        if (ready) return ready;
        if (timed && (timeout == 0 ||
                      (int32_t)(pit_get_ticks() - deadline) >= 0))
            return 0;
        if (proc_signal_pending()) return err(ERR_EINTR);
        sleep_ticks(1);
    }
}

/* ---- eventfd / timerfd --------------------------------------------------
 * Same shape as the epoll subset above: a static instance table, the fd
 * carries the instance id in ext_vol, and poll/epoll readiness reuses the
 * predicates implemented here.  Blocking reads park on the PIT like
 * epoll_wait does (there is no per-object wait queue yet). */

#define EVENTFD_MAX_INST 8
#define TIMERFD_MAX_INST 8
#define EFD_SEMAPHORE    1u
#define TFD_TIMER_ABSTIME 1u

typedef struct {
    bool_t   used;
    uint32_t owner;
    uint64_t count;
    uint32_t sema;      /* EFD_SEMAPHORE: every read returns 1 */
} eventfd_inst_t;

typedef struct {
    bool_t   used;
    uint32_t owner;
    int      clockid;    /* 0 = CLOCK_REALTIME, 1 = CLOCK_MONOTONIC */
    uint32_t interval;   /* reload period in PIT ticks; 0 = one-shot */
    uint32_t next;       /* next expiry tick; 0 = disarmed */
    uint64_t expirations;
} timerfd_inst_t;

static eventfd_inst_t evfd_inst[EVENTFD_MAX_INST];
static timerfd_inst_t tfd_inst[TIMERFD_MAX_INST];

void eventfd_release(int id) {
    if (id >= 0 && id < EVENTFD_MAX_INST) {
        evfd_inst[id].used = false;
        evfd_inst[id].count = 0;
    }
}

void timerfd_release(int id) {
    if (id >= 0 && id < TIMERFD_MAX_INST) {
        tfd_inst[id].used = false;
        tfd_inst[id].next = 0;
    }
}

static int eventfd_alloc(uint32_t owner) {
    for (int i = 0; i < EVENTFD_MAX_INST; i++) {
        if (evfd_inst[i].used && proc_find(evfd_inst[i].owner)) continue;
        memset(&evfd_inst[i], 0, sizeof(evfd_inst[i]));
        evfd_inst[i].used = true;
        evfd_inst[i].owner = owner;
        return i;
    }
    return -1;
}

static int timerfd_alloc(uint32_t owner) {
    for (int i = 0; i < TIMERFD_MAX_INST; i++) {
        if (tfd_inst[i].used && proc_find(tfd_inst[i].owner)) continue;
        memset(&tfd_inst[i], 0, sizeof(tfd_inst[i]));
        tfd_inst[i].used = true;
        tfd_inst[i].owner = owner;
        return i;
    }
    return -1;
}

bool_t eventfd_readable(int id) {
    return (id >= 0 && id < EVENTFD_MAX_INST && evfd_inst[id].used &&
            evfd_inst[id].count > 0) ? true : false;
}

bool_t eventfd_writable(int id) {
    return (id >= 0 && id < EVENTFD_MAX_INST && evfd_inst[id].used &&
            evfd_inst[id].count <= 0xFFFFFFFFFFFFFFFEull) ? true : false;
}

static bool_t eventfd_take(int id, uint64_t* out) {
    if (!eventfd_readable(id)) return false;
    if (evfd_inst[id].sema) {
        evfd_inst[id].count--;
        *out = 1;
    } else {
        *out = evfd_inst[id].count;
        evfd_inst[id].count = 0;
    }
    return true;
}

static bool_t eventfd_put(int id, uint64_t v) {
    if (!eventfd_writable(id)) return false;
    evfd_inst[id].count += v;
    return true;
}

/* Fold elapsed periods into the expiration counter lazily: readiness checks
 * and reads drive the accounting, so no timer-IRQ hook is needed. */
static void timerfd_advance(int id) {
    if (id < 0 || id >= TIMERFD_MAX_INST || !tfd_inst[id].used) return;
    timerfd_inst_t* t = &tfd_inst[id];
    if (!t->next) return;
    uint32_t now = pit_get_ticks();
    if ((int32_t)(now - t->next) < 0) return;
    if (t->interval) {
        uint32_t missed = (now - t->next) / t->interval + 1;
        t->expirations += missed;
        t->next += missed * t->interval;
    } else {
        t->expirations++;
        t->next = 0;
    }
}

bool_t timerfd_readable(int id) {
    timerfd_advance(id);
    return (id >= 0 && id < TIMERFD_MAX_INST && tfd_inst[id].used &&
            tfd_inst[id].expirations > 0) ? true : false;
}

static bool_t timerfd_take(int id, uint64_t* out) {
    if (!timerfd_readable(id)) return false;
    *out = tfd_inst[id].expirations;
    tfd_inst[id].expirations = 0;
    return true;
}

static int do_eventfd(uint32_t initval, int flags) {
    if (flags & ~(int)(EFD_SEMAPHORE | O_NONBLOCK | EPOLL_CLOEXEC))
        return err(ERR_EINVAL);
    proc_t* cur = proc_current();
    int id = eventfd_alloc(cur ? cur->pid : 0);
    if (id < 0) return err(ERR_ENOMEM);
    int fd = user_fd_alloc_eventfd(id);
    if (fd < 0) {
        eventfd_release(id);
        return err(ERR_EMFILE);
    }
    evfd_inst[id].count = initval;
    evfd_inst[id].sema = (flags & EFD_SEMAPHORE) ? 1u : 0u;
    if (flags & O_NONBLOCK) user_fd_set_flags(fd, O_NONBLOCK);
    if (flags & EPOLL_CLOEXEC) user_fd_set_fdflags(fd, USER_FD_CLOEXEC);
    return fd;
}

static int do_timerfd_create(int clockid, int flags) {
    if (clockid != 0 && clockid != 1) return err(ERR_EINVAL);
    if (flags & ~(int)(O_NONBLOCK | EPOLL_CLOEXEC)) return err(ERR_EINVAL);
    proc_t* cur = proc_current();
    int id = timerfd_alloc(cur ? cur->pid : 0);
    if (id < 0) return err(ERR_ENOMEM);
    int fd = user_fd_alloc_timerfd(id);
    if (fd < 0) {
        timerfd_release(id);
        return err(ERR_EMFILE);
    }
    tfd_inst[id].clockid = clockid;
    if (flags & O_NONBLOCK) user_fd_set_flags(fd, O_NONBLOCK);
    if (flags & EPOLL_CLOEXEC) user_fd_set_fdflags(fd, USER_FD_CLOEXEC);
    return fd;
}

/* Absolute deadlines map 1:1 onto PIT ticks for CLOCK_MONOTONIC and onto the
 * RTC epoch for CLOCK_REALTIME (matching clock_gettime). */
static uint32_t timerfd_deadline(int clockid, uint32_t sec, uint32_t nsec) {
    if (clockid == 1) {                     /* CLOCK_MONOTONIC */
        uint32_t ticks = timespec_ticks(sec, nsec);
        return ticks ? ticks : 1;
    }
    uint32_t now = rtc_now();
    if (sec <= now) return pit_get_ticks() + 1;
    return pit_get_ticks() + timespec_ticks(sec - now, nsec);
}

static int do_timerfd_settime(int fd, int flags, uint32_t new_ptr,
                              uint32_t old_ptr) {
    int id = user_fd_timerfd(fd);
    if (id < 0) return err(ERR_EBADF);
    if (flags & ~(int)TFD_TIMER_ABSTIME) return err(ERR_EINVAL);
    if (!user_ptr_ok(new_ptr, 16)) return err(ERR_EFAULT);
    if (old_ptr && !user_ptr_ok(old_ptr, 16)) return err(ERR_EFAULT);

    timerfd_inst_t* t = &tfd_inst[id];
    if (old_ptr) {                          /* report the replaced timer */
        uint32_t rem = 0;
        if (t->next) {
            uint32_t now = pit_get_ticks();
            rem = (int32_t)(t->next - now) > 0 ? t->next - now : 0;
        }
        *(uint32_t*)(old_ptr + 0) = t->interval / 100u;
        *(uint32_t*)(old_ptr + 4) = (t->interval % 100u) * 10000000u;
        *(uint32_t*)(old_ptr + 8) = rem / 100u;
        *(uint32_t*)(old_ptr + 12) = (rem % 100u) * 10000000u;
    }

    uint32_t iv_sec = *(const uint32_t*)(new_ptr + 0);
    uint32_t iv_nsec = *(const uint32_t*)(new_ptr + 4);
    uint32_t val_sec = *(const uint32_t*)(new_ptr + 8);
    uint32_t val_nsec = *(const uint32_t*)(new_ptr + 12);
    if (iv_nsec >= 1000000000u || val_nsec >= 1000000000u)
        return err(ERR_EINVAL);

    t->interval = timespec_ticks(iv_sec, iv_nsec);
    if (t->interval == 0 && (iv_sec || iv_nsec)) t->interval = 1;
    t->expirations = 0;
    if (!val_sec && !val_nsec) {
        t->next = 0;                        /* disarm */
    } else if (flags & TFD_TIMER_ABSTIME) {
        t->next = timerfd_deadline(t->clockid, val_sec, val_nsec);
    } else {
        uint32_t delta = timespec_ticks(val_sec, val_nsec);
        t->next = pit_get_ticks() + (delta ? delta : 1);
    }
    return 0;
}

static int do_timerfd_gettime(int fd, uint32_t cur_ptr) {
    int id = user_fd_timerfd(fd);
    if (id < 0) return err(ERR_EBADF);
    if (!user_ptr_ok(cur_ptr, 16)) return err(ERR_EFAULT);
    timerfd_advance(id);
    timerfd_inst_t* t = &tfd_inst[id];
    uint32_t rem = 0;
    if (t->next) {
        uint32_t now = pit_get_ticks();
        rem = (int32_t)(t->next - now) > 0 ? t->next - now : 0;
    }
    *(uint32_t*)(cur_ptr + 0) = t->interval / 100u;
    *(uint32_t*)(cur_ptr + 4) = (t->interval % 100u) * 10000000u;
    *(uint32_t*)(cur_ptr + 8) = rem / 100u;
    *(uint32_t*)(cur_ptr + 12) = (rem % 100u) * 10000000u;
    return 0;
}

/* ---- signalfd ------------------------------------------------------------
 * A signalfd instance carries a 32-bit signal mask (MuOS supports signals
 * 1..31).  Only signals the reader has blocked stay pending long enough to
 * be consumed here; delivered ones never reach the fd, matching the Linux
 * "block the signals first" contract.  Readiness is evaluated against the
 * instance owner's pending mask, so poll/epoll snapshots work too. */

#define SIGNALFD_MAX_INST 8
#define SFD_NONBLOCK      0x800u   /* == O_NONBLOCK on i386 */

typedef struct {
    bool_t   used;
    uint32_t owner;
    uint32_t mask;
} signalfd_inst_t;

static signalfd_inst_t sigfd_inst[SIGNALFD_MAX_INST];

void signalfd_release(int id) {
    if (id >= 0 && id < SIGNALFD_MAX_INST)
        sigfd_inst[id].used = false;
}

static int signalfd_alloc(uint32_t owner) {
    for (int i = 0; i < SIGNALFD_MAX_INST; i++) {
        if (sigfd_inst[i].used && proc_find(sigfd_inst[i].owner)) continue;
        memset(&sigfd_inst[i], 0, sizeof(sigfd_inst[i]));
        sigfd_inst[i].used = true;
        sigfd_inst[i].owner = owner;
        return i;
    }
    return -1;
}

bool_t signalfd_readable(int id) {
    if (id < 0 || id >= SIGNALFD_MAX_INST || !sigfd_inst[id].used)
        return false;
    proc_t* p = proc_find(sigfd_inst[id].owner);
    if (!p) return false;
    /* signalfd consumes signals the reader has blocked; unblocked ones
     * are delivered normally (which clears the pending bit) instead. */
    return (p->sig_pending & sigfd_inst[id].mask) ? true : false;
}

/* Consume the lowest pending signal matching the instance mask from the
 * owning process's pending set.  Used both by the direct read path and by
 * proc.c when completing a blocked signalfd read. */
bool_t signalfd_consume(uint32_t owner_pid, int id, uint32_t* signo) {
    if (id < 0 || id >= SIGNALFD_MAX_INST || !sigfd_inst[id].used)
        return false;
    proc_t* p = proc_find(owner_pid);
    if (!p) return false;
    uint32_t hit = p->sig_pending & sigfd_inst[id].mask;
    if (!hit) return false;
    uint32_t b = 1;
    for (; b < SIG_NUM_MAX; b++)
        if (hit & (1u << b)) break;
    p->sig_pending &= ~(1u << b);
    if (signo) *signo = b;
    return true;
}

/* Consume the lowest-numbered matching pending signal; 0 if none. */
static uint32_t signalfd_take(int id) {
    if (id < 0 || id >= SIGNALFD_MAX_INST || !sigfd_inst[id].used) return 0;
    uint32_t signo = 0;
    if (!signalfd_consume(sigfd_inst[id].owner, id, &signo)) return 0;
    return signo;
}

static int do_signalfd(int fd, uint32_t mask_ptr, uint32_t setsize,
                       uint32_t flags) {
    if (setsize != 4 && setsize != 8) return err(ERR_EINVAL);
    if (flags & ~(uint32_t)(SFD_NONBLOCK | EPOLL_CLOEXEC))
        return err(ERR_EINVAL);
    uint32_t mask = 0;
    if (mask_ptr) {
        if (!user_ptr_ok(mask_ptr, 4)) return err(ERR_EFAULT);
        memcpy(&mask, (const void*)mask_ptr, 4);
    }
    mask &= ~((1u << 9) | (1u << 19));    /* SIGKILL/SIGSTOP cannot be read */
    if (fd >= 0) {                        /* existing signalfd: rebind mask */
        int id = user_fd_signalfd(fd);
        if (id < 0) return err(ERR_EINVAL);
        sigfd_inst[id].mask = mask;
        return fd;
    }
    proc_t* cur = proc_current();
    if (!cur) return err(ERR_EPERM);
    int id = signalfd_alloc(cur->pid);
    if (id < 0) return err(ERR_ENOMEM);
    int nfd = user_fd_alloc_signalfd(id);
    if (nfd < 0) {
        signalfd_release(id);
        return err(ERR_EMFILE);
    }
    sigfd_inst[id].mask = mask;
    if (flags & SFD_NONBLOCK) user_fd_set_flags(nfd, O_NONBLOCK);
    if (flags & EPOLL_CLOEXEC) user_fd_set_fdflags(nfd, USER_FD_CLOEXEC);
    return nfd;
}

/* There is no scheduler to put the process to sleep, so nanosleep parks the
 * CPU on `sti; hlt` until the PIT has ticked the requested 10ms units. */
static uint32_t do_nanosleep(uint32_t req_ptr, uint32_t rem_ptr) {
    if (!user_ptr_ok(req_ptr, 8)) return err(ERR_EFAULT);
    uint32_t sec, nsec;
    memcpy(&sec, (const void*)req_ptr, 4);
    memcpy(&nsec, (const void*)(req_ptr + 4), 4);
    if (nsec >= 1000000000u) return err(ERR_EINVAL);

    sleep_ticks(timespec_ticks(sec, nsec));

    if (rem_ptr) {
        if (!user_ptr_ok(rem_ptr, 8)) return err(ERR_EFAULT);
        memset((void*)rem_ptr, 0, 8);
    }
    return 0;
}

/* clock_getres(266): one PIT tick is the clock resolution. */
static uint32_t do_clock_getres(uint32_t clockid, uint32_t ts) {
    (void)clockid;
    if (!ts) return 0;
    if (!user_ptr_ok(ts, 8)) return err(ERR_EFAULT);
    *(uint32_t*)ts = 0;
    *(uint32_t*)(ts + 4) = 10000000u;    /* 10ms */
    return 0;
}

/* clock_nanosleep(267): TIMER_ABSTIME is honored for CLOCK_MONOTONIC
 * (boot ticks) and CLOCK_REALTIME (epoch delta); other clocks sleep
 * relative. Remaining time is not reported (rem_ptr ignored, as on success). */
static uint32_t do_clock_nanosleep(uint32_t clockid, uint32_t flags,
                                   uint32_t req_ptr, uint32_t rem_ptr) {
    (void)rem_ptr;
    if (!user_ptr_ok(req_ptr, 8)) return err(ERR_EFAULT);
    uint32_t sec, nsec;
    memcpy(&sec, (const void*)req_ptr, 4);
    memcpy(&nsec, (const void*)(req_ptr + 4), 4);
    if (nsec >= 1000000000u) return err(ERR_EINVAL);

    if (flags & 1u) {                       /* TIMER_ABSTIME */
        if (clockid == 1) {                 /* CLOCK_MONOTONIC */
            uint32_t target = timespec_ticks(sec, nsec);
            while ((int32_t)(pit_get_ticks() - target) < 0)
                __asm__ volatile ("sti; hlt; cli" ::: "memory");
            return 0;
        }
        uint32_t now = rtc_now();           /* CLOCK_REALTIME */
        if (sec <= now) return 0;
        sleep_ticks(timespec_ticks(sec - now, nsec));
        return 0;
    }

    sleep_ticks(timespec_ticks(sec, nsec));
    return 0;
}

/* times(43): PIT ticks since boot; the four tms fields stay zero. */
static uint32_t do_times(uint32_t ptr) {
    if (ptr) {
        if (!user_ptr_ok(ptr, 16)) return err(ERR_EFAULT);
        memset((void*)ptr, 0, 16);
    }
    return pit_get_ticks();
}

static uint32_t do_getrusage(uint32_t who, uint32_t ptr) {
    if (who != 0 && who != (uint32_t)-1 && who != (uint32_t)-2)
        return err(ERR_EINVAL);
    if (!user_ptr_ok(ptr, RUSAGE_SIZE)) return err(ERR_EFAULT);
    memset((void*)ptr, 0, RUSAGE_SIZE);
    return 0;
}

static uint32_t do_readlink(uint32_t path_ptr) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    return err(ERR_EINVAL);          /* no symlinks in the VFS yet */
}

/* Ownership: only root may chown (a non-root owner cannot change the id). */
static uint32_t do_chown(uint32_t path_ptr, uint32_t uid, uint32_t gid) {
    char buf[128];
    if (!copy_user_string(path_ptr, buf, sizeof(buf))) return err(ERR_EFAULT);
    proc_t* p = proc_current();
    if (p && p->uid != 0) return err(ERR_EPERM);
    vfs_ent_t e;
    uint32_t rc = vfs_lookup(buf, &e);
    if ((int32_t)rc < 0) return rc;
    if (e.type != VFS_T_FILE && !(e.type == VFS_T_DIR && e.id == VFS_DIR_REAL))
        return err(ERR_EPERM);
    const char* rel = buf;
    while (*rel == '/') rel++;
    return fs_chown_path(rel, uid, gid) < 0 ? err(ERR_EPERM) : 0;
}

static uint32_t do_fchown(uint32_t fd, uint32_t uid, uint32_t gid) {
    int kind = user_fd_kind((int)fd);
    if (kind < 0) return err(ERR_EBADF);
    proc_t* p = proc_current();
    if (p && p->uid != 0) return err(ERR_EPERM);
    if (kind == USER_FD_FILE) {
        int slot = user_fd_slot((int)fd);
        return fs_chown_slot(slot, uid, gid) < 0 ? err(ERR_EPERM) : 0;
    }
    if (kind == USER_FD_DIR) return 0;
    return err(ERR_EPERM);
}

static uint32_t do_fchownat(uint32_t dirfd, uint32_t path_ptr,
                            uint32_t uid, uint32_t gid, uint32_t flags) {
    char raw[USER_FD_PATH_MAX];
    if (!copy_user_string(path_ptr, raw, sizeof(raw))) return err(ERR_EFAULT);
    if (raw[0] == '\0') {
        if (!(flags & AT_EMPTY_PATH)) return err(ERR_ENOENT);
        return do_fchown(dirfd, uid, gid);
    }
    char buf[128];
    uint32_t rc = at_resolve_raw((int32_t)dirfd, raw, buf, sizeof(buf));
    if ((int32_t)rc < 0) return rc;
    proc_t* p = proc_current();
    if (p && p->uid != 0) return err(ERR_EPERM);
    const char* rel = buf;
    while (*rel == '/') rel++;
    return fs_chown_path(rel, uid, gid) < 0 ? err(ERR_EPERM) : 0;
}

/* ---- sequential fork/wait model ----
 * Only one address space is live. fork() copies the 8MB sandbox plus fd,
 * cwd and brk state into a child snapshot; when the parent calls waitpid,
 * the child is loaded into the sandbox and run to exit, then the parent
 * image is restored and waitpid returns. Each process owns a separate
 * kernel stack for its Ring3->Ring0 entries. */

static proc_t* find_child(int32_t want_pid) {
    proc_t* parent = proc_current();
    if (!parent) return NULL;
    int n = proc_count();
    for (int i = 0; i < n; i++) {
        proc_t* p = proc_get_index(i);
        if (!p->used || p->ppid != parent->pid) continue;
        if (want_pid > 0 && p->pid != (uint32_t)want_pid) continue;
        return p;
    }
    return NULL;
}

/* Waiters reap an exited child before blocking on a live one. */
static proc_t* find_zombie_child(int32_t want_pid) {
    proc_t* parent = proc_current();
    if (!parent) return NULL;
    int n = proc_count();
    for (int i = 0; i < n; i++) {
        proc_t* p = proc_get_index(i);
        if (!p->used || p->ppid != parent->pid) continue;
        if (p->state != PROC_ZOMBIE) continue;
        if (want_pid > 0 && p->pid != (uint32_t)want_pid) continue;
        return p;
    }
    return NULL;
}

static uint32_t do_kill(uint32_t pid, uint32_t sig) {
    int rc = proc_signal_send(pid, (int)sig);
    return rc < 0 ? err((uint32_t)(-rc)) : 0;
}

/* signal(48): install a handler (or SIG_DFL/SIG_IGN), return the old one. */
static uint32_t do_signal(uint32_t sig, uint32_t handler) {
    proc_t* p = proc_current();
    if (!p || p->pid == 1) return err(ERR_EPERM);
    if ((int32_t)sig <= 0 || sig >= SIG_NUM_MAX) return err(ERR_EINVAL);
    uint32_t old = proc_signal_set_action(p, (int)sig, handler, 0, 0);
    if (old == 22) return err(ERR_EINVAL);
    return old;
}

/* sigaction(67) uses {handler, mask, flags, restorer};
 * rt_sigaction(174) uses {handler, flags, restorer, mask}. */
static uint32_t do_sigaction(uint32_t sig, uint32_t act, uint32_t old,
                             bool_t rt, uint32_t setsize) {
    proc_t* p = proc_current();
    if (!p || p->pid == 1) return err(ERR_EPERM);
    if ((int32_t)sig <= 0 || sig >= SIG_NUM_MAX) return err(ERR_EINVAL);
    if (rt && (setsize != 4 && setsize != 8)) return err(ERR_EINVAL);

    int off_h = 0;
    int off_f = rt ? 4 : 8;
    int off_r = rt ? 8 : 12;
    int off_m = rt ? 12 : 4;

    if (old) {
        if (!user_ptr_ok(old, 16)) return err(ERR_EFAULT);
        uint32_t f = 0, r = 0;
        uint32_t h = proc_signal_get_action(p, (int)sig, &f, &r);
        put_u32((char*)old, off_h, h);
        put_u32((char*)old, off_f, f);
        put_u32((char*)old, off_r, r);
        put_u32((char*)old, off_m, 0);
    }
    if (act) {
        if (!user_ptr_ok(act, 16)) return err(ERR_EFAULT);
        uint32_t h, f, r;
        memcpy(&h, (const void*)(act + off_h), 4);
        memcpy(&f, (const void*)(act + off_f), 4);
        memcpy(&r, (const void*)(act + off_r), 4);
        uint32_t rc = proc_signal_set_action(p, (int)sig, h, f, r);
        if (rc == 22) return err(ERR_EINVAL);
    }
    return 0;
}

static uint32_t do_sigprocmask(uint32_t how, uint32_t set, uint32_t old) {
    proc_t* p = proc_current();
    if (!p || p->pid == 1) return err(ERR_EPERM);
    uint32_t mask = p->sig_blocked;
    if (old) {
        if (!user_ptr_ok(old, 4)) return err(ERR_EFAULT);
        put_u32((char*)old, 0, mask);
    }
    if (set) {
        if (!user_ptr_ok(set, 4)) return err(ERR_EFAULT);
        uint32_t v;
        memcpy(&v, (const void*)set, 4);
        v &= ~((1u << 9) | (1u << 19));       /* SIGKILL/SIGSTOP */
        switch (how) {
            case SIG_BLOCK:   mask |= v;  break;
            case SIG_UNBLOCK: mask &= ~v; break;
            case SIG_SETMASK: mask = v;   break;
            default: return err(ERR_EINVAL);
        }
        p->sig_blocked = mask;
    }
    return 0;
}

/* sigsuspend: install a temporary mask and sleep until a signal arrives.
 * Returns -EINTR, and the handler is delivered on the way back to Ring3. */
static uint32_t do_sigsuspend(registers_t* regs, uint32_t mask_ptr) {
    proc_t* p = proc_current();
    if (!p || p->pid == 1) return err(ERR_EPERM);
    if (mask_ptr) {
        if (!user_ptr_ok(mask_ptr, 4)) return err(ERR_EFAULT);
        uint32_t v;
        memcpy(&v, (const void*)mask_ptr, 4);
        p->sig_blocked = v & ~((1u << 9) | (1u << 19));
    }
    if (proc_signal_pending()) return err(ERR_EINTR);
    if (proc_block_current_ext(regs, PROC_WAIT_SIGSUSP, 0, 0, 0, false, -1))
        return 0;               /* woken with -EINTR already in eax */
    while (!proc_signal_pending())
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    return err(ERR_EINTR);
}

/* sigreturn(119)/rt_sigreturn(173): restore the frame saved at delivery. */
static uint32_t do_sigreturn(registers_t* regs) {
    if (!proc_sigreturn(regs)) return err(ERR_EINVAL);
    return regs->eax;            /* syscall_handler rewrites eax with this */
}

static uint32_t do_alarm(uint32_t sec) {
    proc_t* p = proc_current();
    if (!p || p->pid == 1) return 0;
    uint32_t now = pit_get_ticks();
    uint32_t remain = 0;
    if (p->alarm_tick) {
        int32_t left = (int32_t)(p->alarm_tick - now);
        remain = left > 0 ? ((uint32_t)left + 99u) / 100u : 0;
    }
    p->alarm_tick = sec ? now + sec * 100u : 0;
    return remain;
}

static uint32_t do_fork(registers_t* regs) {
    proc_t* parent = proc_current();
    if (!parent || parent->pid == 1) return err(ERR_EPERM);

    proc_t* child = proc_alloc(parent->name, parent->pid);
    if (!child) return err(ERR_EAGAIN);

    /* Copy-on-write fork: the child shares the parent's user pages
     * read-only; each side copies a page on its first write. */
    if (!proc_space_cow(child, parent) || !proc_fdstate_alloc(child)) {
        proc_reap(child);
        return err(ERR_ENOMEM);
    }
    user_fd_state_save(child->fd_state);
    user_fd_state_retain(child->fd_state);  /* child snapshot holds its own refs */
    child->fds_retained = true;

    strncpy(child->cwd, user_cwd_get(), USER_FD_PATH_MAX - 1);
    child->cwd[USER_FD_PATH_MAX - 1] = '\0';
    user_get_brk_state(&child->brk_base, &child->brk_cur);
    gdt_get_user_tls(&child->tls_base, &child->tls_limit, &child->tls_flags);

    child->eip = regs->eip;
    child->esp = regs->useresp;
    child->eflags = regs->eflags;
    child->eax = 0;
    child->ebx = regs->ebx;
    child->ecx = regs->ecx;
    child->edx = regs->edx;
    child->esi = regs->esi;
    child->edi = regs->edi;
    child->ebp = regs->ebp;
    child->fs_sel = regs->fs ? regs->fs : 0x23;
    child->gs_sel = regs->gs ? regs->gs : 0x23;
    child->has_ctx = true;
    child->uid = parent->uid;
    child->gid = parent->gid;
    proc_signal_inherit(child, parent);

    return child->pid;
}

/* clone(120): threads (CLONE_VM) share the address space and optionally
 * the fd table, so no memory copy happens; a plain clone degrades to
 * fork (musl's fork() is clone(SIGCHLD, 0)). The child starts after the
 * parent's int 0x80 with eax=0, on `stack` when one was supplied. */
static uint32_t do_clone(registers_t* regs, uint32_t flags, uint32_t stack,
                         uint32_t ptid, uint32_t tls, uint32_t ctid) {
    proc_t* parent = proc_current();
    if (!parent || parent->pid == 1) return err(ERR_EPERM);

    proc_t* child = proc_alloc(parent->name, parent->pid);
    if (!child) return err(ERR_EAGAIN);

    bool_t share_vm = (flags & CLONE_VM) ? true : false;
    if (share_vm) {
        if (!proc_space_share(child, parent)) { proc_reap(child); return err(ERR_ENOMEM); }
    } else {
        if (!proc_space_cow(child, parent)) { proc_reap(child); return err(ERR_ENOMEM); }
    }

    if (flags & CLONE_FILES) {
        if (!proc_fdstate_share(child, parent)) { proc_reap(child); return err(ERR_ENOMEM); }
    } else {
        if (!proc_fdstate_alloc(child)) { proc_reap(child); return err(ERR_ENOMEM); }
        user_fd_state_save(child->fd_state);
        user_fd_state_retain(child->fd_state);
        child->fds_retained = true;
    }

    strncpy(child->cwd, user_cwd_get(), USER_FD_PATH_MAX - 1);
    child->cwd[USER_FD_PATH_MAX - 1] = '\0';
    user_get_brk_state(&child->brk_base, &child->brk_cur);
    gdt_get_user_tls(&child->tls_base, &child->tls_limit, &child->tls_flags);
    if (flags & CLONE_SETTLS) {
        child->tls_base = tls;
        child->tls_limit = TLS_DESC_LIMIT;
        child->tls_flags = 0x51;        /* data, writable, present, 32-bit */
    }

    child->eip = regs->eip;
    child->esp = stack ? stack : regs->useresp;
    child->eflags = regs->eflags;
    child->eax = 0;
    child->ebx = regs->ebx;
    child->ecx = regs->ecx;
    child->edx = regs->edx;
    child->esi = regs->esi;
    child->edi = regs->edi;
    child->ebp = regs->ebp;
    child->fs_sel = 0x23;
    child->gs_sel = (flags & CLONE_SETTLS) ? 0x33 : (regs->gs ? regs->gs : 0x23);
    child->has_ctx = true;
    child->is_thread = share_vm;
    child->uid = parent->uid;
    child->gid = parent->gid;
    proc_signal_inherit(child, parent);

    if (ptid && user_ptr_ok(ptid, 4))
        *(uint32_t*)ptid = child->pid;
    if (ctid && user_ptr_ok(ctid, 4)) {
        if (share_vm) {
            *(uint32_t*)ctid = child->pid;
        } else if (child->pd_phys && ctid >= USER_BASE && ctid < USER_END) {
            mm_user_make_writable(child->pd_phys, ctid);
            uint32_t phys = mm_user_translate(child->pd_phys, ctid);
            if (phys) *(uint32_t*)phys = child->pid;
        }
    }

    return child->pid;
}

static uint32_t do_wait4(registers_t* regs, uint32_t pid_arg,
                         uint32_t status_ptr, uint32_t options) {
    proc_t* parent = proc_current();
    if (!parent || parent->pid == 1) return err(ERR_ECHILD);
    if (status_ptr && !user_ptr_ok(status_ptr, 4)) return err(ERR_EFAULT);

    /* The wakeup path reports the child but cannot free its kernel stack
     * while it is still exiting; reap it here on the next wait call. */
    if (parent->last_wait_pid) {
        proc_t* done = proc_find(parent->last_wait_pid);
        if (done && done->state == PROC_ZOMBIE) proc_reap(done);
        parent->last_wait_pid = 0;
    }

    int32_t want = (int32_t)pid_arg;
    proc_t* child = find_zombie_child(want);
    if (child) {
        uint32_t cpid = child->pid;
        int code = child->exit_code;
        if (status_ptr) *(uint32_t*)status_ptr = (uint32_t)(code & 0xFF) << 8;
        proc_reap(child);
        return cpid;
    }
    if (!find_child(want)) return err(ERR_ECHILD);
    if (options & WNOHANG) return 0;

    if (!proc_block_current(regs, PROC_WAIT_WAIT4, want, status_ptr))
        return err(ERR_ECHILD);
    return 0;   /* rescheduled; the parent resumes with eax = child pid */
}

/* waitid(284): i386 siginfo_t is 128 bytes; SIGCHLD events start with
 * si_pid at offset 12. The kernel fills the exit case only. */
static uint32_t do_waitid(registers_t* regs, uint32_t idtype, uint32_t id,
                          uint32_t infop, uint32_t options, uint32_t rusage) {
    (void)rusage;
    if (!user_ptr_ok(infop, 128)) return err(ERR_EFAULT);
    memset((void*)infop, 0, 128);

    proc_t* parent = proc_current();
    if (!parent || parent->pid == 1) return err(ERR_ECHILD);

    if (parent->last_wait_pid) {
        proc_t* done = proc_find(parent->last_wait_pid);
        if (done && done->state == PROC_ZOMBIE) proc_reap(done);
        parent->last_wait_pid = 0;
    }

    /* idtype: 0 = P_ALL, 1 = P_PID, 2 = P_PGID (no pgid filtering). */
    int32_t want = (idtype == 1) ? (int32_t)id : -1;
    proc_t* child = find_zombie_child(want);
    if (child) {
        char* si = (char*)infop;
        put_u32(si, 0, SIGCHLD);
        put_u32(si, 4, 0);                      /* si_errno */
        put_u32(si, 8, CLD_EXITED);             /* si_code */
        put_u32(si, 12, child->pid);            /* si_pid */
        put_u32(si, 16, 0);                     /* si_uid */
        put_u32(si, 20, (uint32_t)(child->exit_code & 0xFF));
        proc_reap(child);
        return 0;
    }
    if (!find_child(want)) return err(ERR_ECHILD);
    if (options & WNOHANG) return 0;

    if (!proc_block_current(regs, PROC_WAIT_WAITID, want, infop))
        return err(ERR_ECHILD);
    return 0;   /* siginfo is filled by the exiting child */
}

static void shared_flush_pid(uint32_t pid);

static uint32_t do_execve(registers_t* regs, uint32_t path_ptr, uint32_t argv_ptr) {
    char path[128];
    if (!copy_user_string(path_ptr, path, sizeof(path))) return err(ERR_EFAULT);

    /* A replaced image no longer owns its shared mappings: flush them. */
    if (proc_current()) shared_flush_pid(proc_current()->pid);

    vfs_ent_t e;
    uint32_t rc = vfs_lookup(path, &e);
    if ((int32_t)rc < 0) return rc;

    const char* img = NULL;
    uint32_t img_size = 0;
    void* extbuf = NULL;
    if (e.type == VFS_T_FILE) {
        img = fs_fd_data(e.slot);
        img_size = fs_fd_size(e.slot);
    } else if (e.type == VFS_T_MODULE) {
        uint32_t start = 0, end = 0;
        if (modules_get((uint32_t)e.id, &start, &end)) {
            img = (const char*)start;
            img_size = end - start;
        }
    } else if (e.type == VFS_T_EXT) {
        /* Executable on a mounted FAT32/ext2 volume: stage it in kernel
         * memory (the user image is copied out before this returns). */
        const uint32_t cap = 4u * 1024u * 1024u;
        extbuf = kmalloc(cap);
        if (!extbuf) return err(ERR_ENOEXEC);
        const char* sub = e.path;
        if (strncmp(sub, "/ext2/", 6) == 0) sub += 6;
        else if (strncmp(sub, "/fat/", 5) == 0) sub += 5;
        int n = (e.id == 1) ? fat_read_file(sub, extbuf, cap)
                            : ext2_read_file(sub, extbuf, cap);
        if (n <= 0) { kfree(extbuf); return err(ERR_ENOEXEC); }
        img = (const char*)extbuf;
        img_size = (uint32_t)n;
    } else {
        return err(ERR_ENOEXEC);
    }
    if (!img || img_size == 0) { if (extbuf) kfree(extbuf); return err(ERR_ENOEXEC); }

    char args[16][64];
    int argc = 0;
    if (argv_ptr) {
        for (int i = 0; i < 16; i++) {
            uint32_t p = 0;
            if (!user_ptr_ok(argv_ptr + (uint32_t)i * 4, 4)) return err(ERR_EFAULT);
            memcpy(&p, (const void*)(argv_ptr + (uint32_t)i * 4), 4);
            if (!p) break;
            if (!copy_user_string(p, args[argc], sizeof(args[argc])))
                return err(ERR_EFAULT);
            argc++;
        }
    }
    if (argc == 0) {
        const char* base = path;
        for (const char* s = path; *s; s++) if (*s == '/') base = s + 1;
        strncpy(args[0], base, sizeof(args[0]) - 1);
        args[0][sizeof(args[0]) - 1] = '\0';
        argc = 1;
    }

    uint32_t entry = 0, end = 0;
    if (elf32_validate(img, img_size, USER_BASE, USER_END - USER_STACK_RESERVE,
                       &entry, &end) != 0) {
        if (extbuf) kfree(extbuf);
        return err(ERR_ENOEXEC);
    }

    const char* cargv[16];
    for (int i = 0; i < argc && i < 16; i++) cargv[i] = args[i];

    uint32_t sp = 0;
    rc = (uint32_t)user_exec_image(img, img_size, argc, cargv, &entry, &sp);
    if (extbuf) kfree(extbuf);
    if ((int32_t)rc < 0) return err(ERR_ENOEXEC);

    proc_t* p = proc_current();
    if (p) {
        strncpy(p->name, args[0], PROC_NAME_MAX - 1);
        p->name[PROC_NAME_MAX - 1] = '\0';
        p->cmdline[0] = '\0';
        uint32_t pos = 0;
        for (int i = 0; i < argc; i++) {
            if (i && pos + 1 < PROC_CMDLINE_MAX) p->cmdline[pos++] = ' ';
            for (const char* s = args[i]; *s && pos + 1 < PROC_CMDLINE_MAX; s++)
                p->cmdline[pos++] = *s;
        }
        p->cmdline[pos] = '\0';
    }

    regs->eip = entry;
    regs->useresp = sp;
    regs->ebx = regs->ecx = regs->edx = 0;
    regs->esi = regs->edi = regs->ebp = 0;

    /* Successful execve closes descriptors marked FD_CLOEXEC. */
    user_fd_close_cloexec();
    return 0;
}

/* musl flushes buffered stdio with writev, so a working writev is required
 * for BusyBox applets that print through stdio (ls, ps, ...). */
static uint32_t do_writev(uint32_t fd, uint32_t iov_ptr, uint32_t count) {
    if (count > 1024) return err(ERR_EINVAL);
    if (!user_ptr_ok(iov_ptr, count * 8)) return err(ERR_EFAULT);
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        iovec32_t v;
        memcpy(&v, (const void*)(iov_ptr + i * 8), sizeof(v));
        uint32_t n = do_write(fd, v.base, v.len);
        if ((int32_t)n < 0) return total ? total : n;
        total += n;
    }
    return total;
}

static uint32_t do_readv(registers_t* regs, uint32_t fd, uint32_t iov_ptr,
                         uint32_t count) {
    if (count > 1024) return err(ERR_EINVAL);
    if (!user_ptr_ok(iov_ptr, count * 8)) return err(ERR_EFAULT);
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        iovec32_t v;
        memcpy(&v, (const void*)(iov_ptr + i * 8), sizeof(v));
        uint32_t n = do_read(regs, fd, v.base, v.len);
        if ((int32_t)n < 0) return total ? total : n;
        total += n;
        if (n < v.len) break;   /* short read ends the vector */
    }
    return total;
}

/* Wall clock comes from CMOS; sub-second detail is derived from PIT ticks
 * (100Hz -> 10ms granularity). CLOCK_MONOTONIC* uses uptime instead. */
static uint32_t do_gettimeofday(uint32_t tv, uint32_t tz) {
    uint32_t ticks = pit_get_ticks();
    if (tv) {
        if (!user_ptr_ok(tv, 8)) return err(ERR_EFAULT);
        put_u32((char*)tv, 0, rtc_now());
        put_u32((char*)tv, 4, (ticks % 100) * 10000u);
    }
    if (tz) {
        if (!user_ptr_ok(tz, 8)) return err(ERR_EFAULT);
        memset((void*)tz, 0, 8);
    }
    return 0;
}

static uint32_t do_clock_gettime(uint32_t clockid, uint32_t ts,
                                 uint32_t struct_size) {
    if (!ts) return err(ERR_EFAULT);
    if (!user_ptr_ok(ts, struct_size)) return err(ERR_EFAULT);

    uint32_t ticks = pit_get_ticks();
    uint32_t sec, nsec = (ticks % 100) * 10000000u;
    if (clockid == 1 || clockid == 4) {          /* MONOTONIC / MONOTONIC_RAW */
        sec = ticks / 100;
    } else {
        sec = rtc_now();
    }

    if (struct_size == 16) {
        put_u64((char*)ts, 0, (uint64_t)sec);
        put_u64((char*)ts, 8, (uint64_t)nsec);
    } else {
        put_u32((char*)ts, 0, sec);
        put_u32((char*)ts, 4, nsec);
    }
    return 0;
}

static uint32_t do_fcntl(uint32_t fd, uint32_t cmd, uint32_t arg) {
    int sid = sock_id(fd);
    if (sid >= 0) {
        switch (cmd) {
            case 1: return 0;                     /* F_GETFD */
            case 2: return 0;                     /* F_SETFD */
            case 3:                               /* F_GETFL */
                return O_RDWR |
                       (net_socket_nonblock(sid) ? O_NONBLOCK : 0);
            case 4:                               /* F_SETFL */
                net_socket_set_nonblock(sid, (arg & O_NONBLOCK) != 0);
                return 0;
            default: return err(ERR_EINVAL);
        }
    }
    if (user_fd_kind((int)fd) < 0) return err(ERR_EBADF);
    switch (cmd) {
        case 0:              /* F_DUPFD */
            return do_dup(fd);
        case 1030: {         /* F_DUPFD_CLOEXEC */
            uint32_t nfd = do_dup(fd);
            if ((int32_t)nfd >= 0) user_fd_set_fdflags((int)nfd, USER_FD_CLOEXEC);
            return nfd;
        }
        case 1:              /* F_GETFD */
            return user_fd_fdflags((int)fd) & USER_FD_CLOEXEC;
        case 2:              /* F_SETFD */
            return user_fd_set_fdflags((int)fd,
                                       arg & USER_FD_CLOEXEC)
                   ? 0 : err(ERR_EBADF);
        case 3:              /* F_GETFL */
            return user_fd_flags((int)fd);
        case 4: {            /* F_SETFL: O_APPEND and O_NONBLOCK are tracked */
            uint32_t nf = (user_fd_flags((int)fd) & O_ACCMODE) |
                          (arg & (O_APPEND | O_NONBLOCK));
            return user_fd_set_flags((int)fd, nf) ? 0 : err(ERR_EBADF);
        }
        case 8: case 9: return 0;   /* F_SETOWN / F_GETOWN */
        default: return err(ERR_EINVAL);
    }
}

/* getrandom(2): fill up to one page of user memory from the kernel RNG.
 * GRND_NONBLOCK/RANDOM/INSECURE are accepted; unknown flags are EINVAL. */
static uint32_t do_getrandom(uint32_t buf, uint32_t len, uint32_t flags) {
    if (flags & ~(0x1u | 0x2u | 0x4u)) return err(ERR_EINVAL);
    if (len == 0) return 0;
    if (len > PAGE_SIZE) len = PAGE_SIZE;
    if (!user_ptr_ok(buf, len)) return err(ERR_EFAULT);
    rng_fill((uint8_t*)buf, len);
    return len;
}

/* futex(2) timeout is an i386 timespec. FUTEX_WAIT (relative) and
 * FUTEX_WAIT_BITSET (absolute in Linux) are both treated as a relative
 * duration here; the tick path then returns -ETIMEDOUT. */
static bool_t futex_timeout(uint32_t ptr, uint32_t* deadline, bool_t* has) {
    *has = false;
    if (!ptr) return true;
    if (!user_ptr_ok(ptr, 8)) return false;
    uint32_t sec, nsec;
    memcpy(&sec, (const void*)ptr, 4);
    memcpy(&nsec, (const void*)(ptr + 4), 4);
    if (nsec >= 1000000000u) return false;
    uint32_t ticks = (sec > 0x7FFFFFu)
                     ? 0x7FFFFFFFu : sec * 100u + nsec / 10000000u;
    *deadline = pit_get_ticks() + ticks;
    *has = true;
    return true;
}

/* futex(2): FUTEX_WAIT (0) / FUTEX_WAIT_BITSET (9) block on a user word;
 * FUTEX_WAKE (1) / FUTEX_WAKE_BITSET (10) wake waiters in the same address
 * space. The PRIVATE flag is accepted and ignored. Other ops are ENOSYS. */
static uint32_t do_futex(registers_t* regs, uint32_t uaddr, uint32_t op,
                         uint32_t val, uint32_t val2, uint32_t uaddr2,
                         uint32_t val3) {
    if (uaddr & 3u) return err(ERR_EINVAL);
    uint32_t cmd = op & 0x7Fu;          /* strip FUTEX_PRIVATE/CLOCK flags */

    if (cmd == 0 || cmd == 9) {         /* WAIT / WAIT_BITSET */
        if (!user_ptr_ok(uaddr, 4)) return err(ERR_EFAULT);
        uint32_t curval = *(volatile uint32_t*)uaddr;
        if (curval != val) return err(ERR_EAGAIN);

        uint32_t deadline = 0;
        bool_t has_deadline = false;
        if (!futex_timeout(val2, &deadline, &has_deadline))
            return err(ERR_EINVAL);

        proc_t* cur = proc_current();
        if (cur && cur->pid != 1 &&
            proc_block_current_ext(regs, PROC_WAIT_FUTEX, uaddr, (int32_t)val,
                                   deadline, has_deadline, -1))
            return 0;                   /* frame switched; waker sets eax */
        return err(ERR_EAGAIN);         /* nobody could ever wake us */
    }

    if (cmd == 1 || cmd == 10) {        /* WAKE / WAKE_BITSET */
        proc_t* cur = proc_current();
        if (!cur) return 0;
        return (uint32_t)proc_futex_wake(uaddr, (int32_t)val, cur->pd_phys);
    }

    if (cmd == 3 || cmd == 4) {         /* REQUEUE / CMP_REQUEUE */
        if (uaddr2 & 3u) return err(ERR_EINVAL);
        proc_t* cur = proc_current();
        if (!cur) return 0;
        if (cmd == 4) {
            if (!user_ptr_ok(uaddr, 4)) return err(ERR_EFAULT);
            if (*(volatile uint32_t*)uaddr != val3) return err(ERR_EAGAIN);
        }
        return (uint32_t)proc_futex_requeue(uaddr, uaddr2, (int32_t)val,
                                            (int32_t)val2, cur->pd_phys);
    }
    return err(ERR_ENOSYS);
}

static uint32_t do_set_robust_list(uint32_t head, uint32_t len) {
    /* i386 struct robust_list_head is 12 bytes; the head is walked when the
     * owning thread exits so robust mutexes are released. */
    if (!head || len != 12) return err(ERR_EINVAL);
    if (!user_ptr_ok(head, len)) return err(ERR_EFAULT);
    proc_t* cur = proc_current();
    if (cur) cur->robust_head = head;
    return 0;
}

static uint32_t do_get_robust_list(uint32_t pid, uint32_t head_ptr,
                                   uint32_t len_ptr) {
    if (!head_ptr || !len_ptr) return err(ERR_EFAULT);
    if (!user_ptr_ok(head_ptr, 4) || !user_ptr_ok(len_ptr, 4))
        return err(ERR_EFAULT);
    proc_t* cur = proc_current();
    bool_t self = (!pid || (cur && pid == (uint32_t)cur->pid));
    *(uint32_t*)head_ptr = (self && cur) ? cur->robust_head : 0;
    *(uint32_t*)len_ptr = 12;
    return 0;
}

/* prctl(2): the thread-name and dumpable options real libcs use. */
static uint32_t do_prctl(uint32_t opt, uint32_t a2, uint32_t a3,
                         uint32_t a4, uint32_t a5) {
    (void)a3; (void)a4; (void)a5;
    proc_t* p = proc_current();
    switch (opt) {
        case 15: {                      /* PR_SET_NAME */
            char n[16];
            if (!copy_user_string(a2, n, sizeof(n))) return err(ERR_EFAULT);
            if (p) {
                strncpy(p->name, n, PROC_NAME_MAX - 1);
                p->name[PROC_NAME_MAX - 1] = '\0';
            }
            return 0;
        }
        case 16:                        /* PR_GET_NAME */
            if (!a2 || !user_ptr_ok(a2, 16)) return err(ERR_EFAULT);
            memset((void*)a2, 0, 16);
            if (p) strncpy((char*)a2, p->name, 15);
            return 0;
        case 3:  return 1;              /* PR_GET_DUMPABLE */
        case 4:  return 0;              /* PR_SET_DUMPABLE */
        case 7:  return 0;              /* PR_GET_KEEPCAPS */
        case 8:  return 0;              /* PR_SET_KEEPCAPS */
        default: return 0;              /* tolerant of other options */
    }
}

/* madvise(2): advice is accepted; the sandbox has no VMA backing to split. */
static uint32_t do_madvise(uint32_t addr, uint32_t len, uint32_t advice) {
    (void)advice;
    if (len == 0) return 0;
    if (addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
    if (!user_ptr_ok(addr, len)) return err(ERR_EFAULT);
    return 0;
}

/* mincore(2): report residency one byte per page (1 = translated frame). */
static uint32_t do_mincore(uint32_t addr, uint32_t len, uint32_t vec) {
    if (len == 0) return 0;
    if (addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
    uint32_t pages = (len + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (pages > 4096) return err(ERR_EINVAL);
    if (!vec || !user_ptr_ok(vec, pages)) return err(ERR_EFAULT);
    proc_t* p = proc_current();
    uint32_t pd = p ? p->pd_phys : 0;
    uint8_t* out = (uint8_t*)vec;
    for (uint32_t i = 0; i < pages; i++)
        out[i] = mm_user_translate(pd, addr + i * PAGE_SIZE) ? 1 : 0;
    return 0;
}

/* getcpu(318): single CPU, node 0. Both output pointers are optional. */
static uint32_t do_getcpu(uint32_t cpu_ptr, uint32_t node_ptr) {
    if (cpu_ptr) {
        if (!user_ptr_ok(cpu_ptr, 4)) return err(ERR_EFAULT);
        *(uint32_t*)cpu_ptr = 0;
    }
    if (node_ptr) {
        if (!user_ptr_ok(node_ptr, 4)) return err(ERR_EFAULT);
        *(uint32_t*)node_ptr = 0;
    }
    return 0;
}

/* fadvise64(2): advisory only, so validate the fd and report success. */
static uint32_t do_fadvise64(uint32_t fd, uint32_t off_lo, uint32_t off_hi,
                             uint32_t len, uint32_t advice) {
    (void)off_lo; (void)off_hi; (void)len; (void)advice;
    if (user_fd_kind((int)fd) < 0) return err(ERR_EBADF);
    return 0;
}

/* Single-CPU affinities: always report CPU 0. */
static uint32_t do_sched_setaffinity(uint32_t pid, uint32_t len,
                                     uint32_t mask) {
    (void)pid;
    if (len < 4 || !mask || !user_ptr_ok(mask, 4)) return err(ERR_EINVAL);
    return 0;
}

static uint32_t do_sched_getaffinity(uint32_t pid, uint32_t len,
                                     uint32_t mask) {
    (void)pid;
    if (len < 4 || !mask || !user_ptr_ok(mask, 4)) return err(ERR_EINVAL);
    *(uint32_t*)mask = 1;               /* CPU0 */
    return 0;
}

/* tkill/tgkill: thread-directed signals; tgkill also checks the group id. */
static uint32_t do_tkill(uint32_t tid, uint32_t sig) {
    return do_kill(tid, sig);
}

static uint32_t do_tgkill(uint32_t tgid, uint32_t tid, uint32_t sig) {
    proc_t* p = proc_find(tid);
    if (!p || p->tgid != tgid) return err(ERR_ESRCH);
    return do_kill(tid, sig);
}

static uint32_t do_uname(uint32_t ptr) {
    if (!user_ptr_ok(ptr, UTS_SIZE)) return err(ERR_EFAULT);

    char buf[UTS_SIZE];
    memset(buf, 0, sizeof(buf));
    strncpy(buf + UTS_FIELD * 0, "MuOS",     UTS_FIELD - 1);
    strncpy(buf + UTS_FIELD * 1, "muos",     UTS_FIELD - 1);
    strncpy(buf + UTS_FIELD * 2, "1.2.0",    UTS_FIELD - 1);
    strncpy(buf + UTS_FIELD * 3, "MuOS v1.2", UTS_FIELD - 1);
    strncpy(buf + UTS_FIELD * 4, "i386",     UTS_FIELD - 1);
    memcpy((void*)ptr, buf, UTS_SIZE);
    return 0;
}

/* MAP_SHARED write-back bookkeeping. File-backed mappings are materialized
 * as private copies in the user window, so a shared mapping reaches the
 * file only through an explicit flush (msync/munmap/exit). Slots are
 * fs_ref'd while mapped so an unlinked file survives until we are done. */
#define MMAP_SHARED_MAX 4
typedef struct {
    bool_t   used;
    uint32_t pid;
    uint32_t addr;      /* user range start */
    uint32_t len;       /* rounded length */
    uint32_t offset;    /* file offset of addr */
    int      slot;      /* RAM FS slot (ref held) */
} mmap_shared_t;

static mmap_shared_t shared_maps[MMAP_SHARED_MAX];

static void shared_drop(mmap_shared_t* m) {
    if (!m->used) return;
    fs_unref(m->slot);
    m->used = false;
}

static void shared_writeback(mmap_shared_t* m) {
    uint32_t fsize = fs_fd_size(m->slot);
    if (m->offset >= fsize) return;
    uint32_t n = fsize - m->offset;
    if (n > m->len) n = m->len;
    if (n) fs_write_at(m->slot, m->offset, (const char*)m->addr, n);
}

/* Flush (and optionally drop) this process's shared mappings overlapping
 * [addr, addr+len); len == 0 means "all of them". */
static void shared_flush(uint32_t pid, uint32_t addr, uint32_t len, bool_t drop) {
    for (int i = 0; i < MMAP_SHARED_MAX; i++) {
        mmap_shared_t* m = &shared_maps[i];
        if (!m->used || m->pid != pid) continue;
        if (len && (addr >= m->addr + m->len || addr + len <= m->addr)) continue;
        shared_writeback(m);
        if (drop) shared_drop(m);
    }
}

static void shared_flush_pid(uint32_t pid) {
    shared_flush(pid, 0, 0, true);
}

/* Processes killed by a fault never reach the exit syscall: reclaim their
 * entries lazily when the table is next touched. */
static void shared_purge_dead(void) {
    for (int i = 0; i < MMAP_SHARED_MAX; i++) {
        mmap_shared_t* m = &shared_maps[i];
        if (m->used && !proc_find(m->pid)) shared_drop(m);
    }
}

/* The sandbox is pre-mapped, so mappings are simulated inside it: anonymous
 * ones come from the bump arena, file-backed ones copy the file contents in
 * and zero-fill the remainder. MAP_FIXED is allowed inside the sandbox; the
 * caller (e.g. a future dynamic loader) is responsible for what it covers. */
static uint32_t do_mmap(uint32_t addr, uint32_t len, uint32_t prot,
                        uint32_t flags, int fd, uint32_t offset) {
    if (len == 0) return err(ERR_EINVAL);

    uint32_t rounded = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1u);
    if (rounded < len || rounded > USER_SIZE) return err(ERR_ENOMEM);

    proc_t* p = proc_current();
    uint32_t pid = p ? p->pid : 0;
    proc_space_t* sp = p ? p->space : NULL;

    uint32_t at;
    if (flags & MAP_FIXED) {
        if (addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
        if (addr < USER_BASE || rounded > USER_END - USER_STACK_RESERVE - addr)
            return err(ERR_ENOMEM);
        at = addr;
        /* Replacing an existing mapping flushes its dirty content first. */
        shared_flush(pid, at, rounded, true);
        if (sp) proc_vma_remove(sp, at, at + rounded);
    } else {
        at = user_mmap_anon(len);
        if (!at) return err(ERR_ENOMEM);
    }

    if (flags & MAP_ANONYMOUS) {
        if (fd != -1) return err(ERR_EINVAL);
        if (flags & MAP_FIXED) memset((void*)at, 0, rounded);
        if (sp) (void)proc_vma_add(sp, at, at + rounded, prot, flags, 0);
        return at;                  /* the bump arena is already zeroed */
    }

    if (fd < 0) return err(ERR_EBADF);
    if (offset & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);

    const char* data = NULL;
    uint32_t fsize = 0;
    int slot = -1;
    int kind = user_fd_kind(fd);
    if (kind == USER_FD_FILE) {
        slot = user_fd_slot(fd);
        if (slot < 0) return err(ERR_EBADF);
        data = fs_fd_data(slot);
        fsize = fs_fd_size(slot);
    } else if (kind == USER_FD_VFILE) {
        fsize = user_fd_vfile(fd, &data);   /* read-only kernel snapshot */
    } else if (kind == USER_FD_MODULE) {
        /* -initrd module: the blob is already in memory, so map it by
         * copying. Real glibc ld.so mmaps libc.so.6 this way. */
        int mi = -1;
        uint32_t ms = 0, me = 0;
        if (!user_fd_module(fd, &mi) || !modules_get((uint32_t)mi, &ms, &me))
            return err(ERR_EBADF);
        data = (const char*)ms;
        fsize = me - ms;
    } else {
        return err(ERR_ENODEV);
    }

    memset((void*)at, 0, rounded);
    if (data && offset < fsize) {
        uint32_t avail = fsize - offset;
        uint32_t n = avail < rounded ? avail : rounded;
        memcpy((void*)at, data + offset, n);
    }

    if ((flags & MAP_SHARED) && slot >= 0) {
        shared_purge_dead();
        int idx = -1;
        for (int i = 0; i < MMAP_SHARED_MAX; i++) {
            if (!shared_maps[i].used) { idx = i; break; }
        }
        if (idx >= 0 && fs_ref(slot) == 0) {
            shared_maps[idx].used = true;
            shared_maps[idx].pid = pid;
            shared_maps[idx].addr = at;
            shared_maps[idx].len = rounded;
            shared_maps[idx].offset = offset;
            shared_maps[idx].slot = slot;
        }
    }
    if (sp) (void)proc_vma_add(sp, at, at + rounded, prot, flags, offset);
    return at;
}

/* mmap2 takes the offset in 4096-byte pages (i386 Linux ABI). */
static uint32_t do_mmap2(uint32_t addr, uint32_t len, uint32_t prot,
                         uint32_t flags, int fd, uint32_t pgoff) {
    if (pgoff > 0xFFFFFFFFu / PAGE_SIZE) return err(ERR_EINVAL);
    return do_mmap(addr, len, prot, flags, fd, pgoff * PAGE_SIZE);
}

static uint32_t do_old_mmap(uint32_t args_ptr) {
    if (!user_ptr_ok(args_ptr, 6 * 4)) return err(ERR_EFAULT);
    uint32_t a[6];
    memcpy(a, (const void*)args_ptr, sizeof(a));
    return do_mmap(a[0], a[1], a[2], a[3], (int)a[4], a[5]);
}

/* mremap(163): shrink in place, or grow by moving to a fresh anonymous
 * mapping and copying the old pages (MREMAP_MAYMOVE required). */
static uint32_t do_mremap(uint32_t old_addr, uint32_t old_size,
                          uint32_t new_size, uint32_t flags,
                          uint32_t new_addr) {
    if (old_addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
    uint32_t old_r = (old_size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
    uint32_t new_r = (new_size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
    if (new_r < new_size || new_r > USER_SIZE) return err(ERR_ENOMEM);
    proc_t* p = proc_current();
    if (new_size <= old_size) {                     /* shrink keeps the range */
        if (p && p->space && new_r < old_r)
            proc_vma_remove(p->space, old_addr + new_r, old_addr + old_r);
        return old_addr;
    }
    if (!(flags & 1u)) return err(ERR_ENOMEM);      /* MREMAP_MAYMOVE */

    if (!p || !p->pd_phys) return err(ERR_EINVAL);

    uint32_t at;
    if ((flags & 2u) && new_addr) {                 /* MREMAP_FIXED */
        if (new_addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
        at = do_mmap(new_addr, new_r, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    } else {
        at = do_mmap(0, new_r, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if ((int32_t)at < 0) return at;

    if (old_r) memcpy((void*)at, (const void*)old_addr, old_r);
    mm_user_unmap(p->pd_phys, old_addr, old_r);
    if (p->space) proc_vma_remove(p->space, old_addr, old_addr + old_r);
    return at;
}

/* Unmap a user range: dirty MAP_SHARED pages are flushed to their file
 * first, then the frames (or swap slots) are released. */
static uint32_t do_munmap(uint32_t addr, uint32_t len) {
    if (len == 0) return err(ERR_EINVAL);
    if (addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
    if (addr < USER_BASE || addr >= USER_SIGTRAMP) return err(ERR_EINVAL);

    uint32_t end = addr + len;
    if (end < addr || end > USER_SIGTRAMP) end = USER_SIGTRAMP;

    proc_t* p = proc_current();
    if (!p || !p->pd_phys) return err(ERR_EINVAL);

    shared_purge_dead();
    shared_flush(p->pid, addr, end - addr, true);
    mm_user_unmap(p->pd_phys, addr, end - addr);
    if (p->space) proc_vma_remove(p->space, addr, end);
    return 0;
}

/* mprotect: PROT_NONE makes the range inaccessible (reads and writes),
 * PROT_READ (and PROT_EXEC, since i386 has no exec-only pages) strips
 * write access, PROT_WRITE restores it. Pages that are not mapped yet are
 * faulted in first so the protection binds to real memory. */
static uint32_t do_mprotect(uint32_t addr, uint32_t len, uint32_t prot) {
    if (!len) return 0;
    if (addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
    if (addr < USER_BASE || addr >= USER_SIGTRAMP) return err(ERR_EINVAL);
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return err(ERR_EINVAL);

    uint32_t end = addr + len;
    if (end < addr || end > USER_SIGTRAMP) end = USER_SIGTRAMP;

    proc_t* p = proc_current();
    if (!p || !p->pd_phys) return err(ERR_EINVAL);

    if (!mm_user_protect(p->pd_phys, addr, end - addr, prot))
        return err(ERR_ENOMEM);
    if (p->space) proc_vma_protect(p->space, addr, end, prot);
    return 0;
}

/* msync: write dirty MAP_SHARED pages back. MS_ASYNC/MS_SYNC/MS_INVALIDATE
 * all flush synchronously here. */
static uint32_t do_msync(uint32_t addr, uint32_t len, uint32_t flags) {
    (void)flags;
    if (!len) return 0;
    if (addr & (PAGE_SIZE - 1u)) return err(ERR_EINVAL);
    if (addr < USER_BASE || addr >= USER_END) return err(ERR_EINVAL);

    proc_t* p = proc_current();
    if (!p) return err(ERR_EINVAL);

    shared_purge_dead();
    shared_flush(p->pid, addr, len, false);
    return 0;
}

/* Linux i386 user_desc (16 bytes): entry_number, base, limit, flags.
 * Flags bits: 0 seg_32bit, 1-2 contents, 3 read_exec_only,
 * 4 limit_in_pages, 5 seg_not_present, 6 useable. */
typedef struct {
    uint32_t entry_number;
    uint32_t base_addr;
    uint32_t limit;
    uint32_t flags;
} __attribute__((packed)) user_desc_t;

static void proc_record_tls(void) {
    proc_t* p = proc_current();
    if (!p) return;
    gdt_get_user_tls(&p->tls_base, &p->tls_limit, &p->tls_flags);
}

static uint32_t do_set_thread_area(uint32_t ptr) {
    if (!user_ptr_ok(ptr, sizeof(user_desc_t))) return err(ERR_EFAULT);
    user_desc_t d;
    memcpy(&d, (const void*)ptr, sizeof(d));

    if (d.entry_number != 0xFFFFFFFFu && d.entry_number != 6) {
        return err(ERR_EINVAL);
    }

    gdt_set_user_tls(d.base_addr, d.limit, d.flags);
    proc_record_tls();

    /* Tell libc which selector to load: slot 6 -> 0x33 with RPL3. */
    d.entry_number = 6;
    memcpy((void*)ptr, &d, sizeof(d));
    return 0;
}

static uint32_t do_get_thread_area(uint32_t ptr) {
    if (!user_ptr_ok(ptr, sizeof(user_desc_t))) return err(ERR_EFAULT);
    user_desc_t d;
    uint32_t base = 0, limit = 0, flags = 0;
    gdt_get_user_tls(&base, &limit, &flags);
    d.entry_number = 6;
    d.base_addr = base;
    d.limit = limit;
    d.flags = flags;
    memcpy((void*)ptr, &d, sizeof(d));
    return 0;
}

static void report_unknown(uint32_t nr) {
    static uint32_t last_reported = 0xFFFFFFFFu;
    if (nr != last_reported) {
        last_reported = nr;
        serial_write("[syscall] unimplemented: ");
        { char b[12]; u32_to_dec(b, nr); serial_write(b); }
        serial_write("\n");
    }
}

void syscall_handler(registers_t* regs) {
    uint32_t ret;
    proc_clear_frame_switched();

    switch (regs->eax) {
        case SYS_exit:
        case SYS_exit_group:
            user_set_active(false);
            if (proc_current()) shared_flush_pid(proc_current()->pid);
            proc_exit_current(regs, (int)regs->ebx, false);
            ret = 0;   /* reached only when the scheduler switched frames */
            break;
        case SYS_fork:
        case SYS_vfork:
            ret = do_fork(regs);
            break;
        case SYS_clone:
            ret = do_clone(regs, regs->ebx, regs->ecx, regs->edx,
                           regs->esi, regs->edi);
            break;
        case SYS_kill:
            ret = do_kill(regs->ebx, regs->ecx);
            break;
        case SYS_mkdir:
            ret = do_mkdir(regs->ebx);
            break;
        case SYS_rmdir:
            ret = do_rmdir(regs->ebx);
            break;
        case SYS_waitpid:
        case SYS_wait4:
            ret = do_wait4(regs, regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_waitid:
            ret = do_waitid(regs, regs->ebx, regs->ecx, regs->edx,
                            regs->esi, regs->edi);
            break;
        case SYS_execve:
            ret = do_execve(regs, regs->ebx, regs->ecx);
            break;
        case SYS_read:
            ret = do_read(regs, regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_write:
            ret = do_write(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_open:
            ret = do_open(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_close:
            ret = do_close(regs->ebx);
            break;
        case SYS_socket:
            ret = do_socket((int)regs->ebx, (int)regs->ecx, (int)regs->edx);
            break;
        case SYS_bind:
            ret = do_bind(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_connect:
            ret = do_connect(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_sendto:
            ret = do_sendto(regs, regs->ebx, regs->ecx, regs->edx,
                            regs->esi, regs->edi, regs->ebp);
            break;
        case SYS_recvfrom:
            ret = do_recvfrom(regs->ebx, regs->ecx, regs->edx,
                              regs->esi, regs->edi, regs->ebp);
            break;
        case SYS_socketcall:
            ret = do_socketcall(regs->ebx, regs->ecx);
            break;
        case SYS_listen:
            ret = net_listen(sock_id(regs->ebx));
            if ((int32_t)ret < 0) ret = err(ERR_EBADF);
            else ret = 0;
            break;
        case SYS_accept4: {
            int id = net_accept(sock_id(regs->ebx));
            if (id == NET_EAGAIN) {
                proc_t* p = proc_current();
                if (!(regs->esi & 0x800u) &&
                    !net_socket_nonblock(sock_id(regs->ebx)) &&
                    p && p->pid != 1 &&
                    proc_block_current_ext(regs, PROC_WAIT_ACCEPT, 0, 0,
                                           0, false, sock_id(regs->ebx))) {
                    ret = 0;        /* frame switched; waker sets eax */
                    break;
                }
                ret = err(ERR_EAGAIN);
            } else if (id < 0) ret = err(ERR_EBADF);
            else ret = (uint32_t)(id + NET_FD_BASE);
            break;
        }
        case SYS_shutdown:
            ret = do_shutdown(regs->ebx, regs->ecx);
            break;
        case SYS_setsockopt:
            ret = do_setsockopt(regs->ebx, regs->ecx, regs->edx,
                                regs->esi, regs->edi);
            break;
        case SYS_getsockopt:
            ret = do_getsockopt(regs->ebx, regs->ecx, regs->edx,
                                regs->esi, regs->edi);
            break;
        case SYS_getsockname:
            ret = do_getsockname(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_getpeername:
            ret = do_getpeername(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_socketpair:
            ret = do_socketpair(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_sendmsg:
            ret = do_sendmsg(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_recvmsg:
            ret = do_recvmsg(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_unlink:
            ret = do_unlink(regs->ebx);
            break;
        case SYS_rename:
            ret = do_rename(regs->ebx, regs->ecx);
            break;
        case SYS_openat:
            ret = do_openat(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_mkdirat:
            ret = do_mkdirat(regs->ebx, regs->ecx);
            break;
        case SYS_fstatat64:
            ret = do_fstatat(regs->ebx, regs->ecx, regs->edx, regs->esi, true);
            break;
        case SYS_unlinkat:
            ret = do_unlinkat(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_renameat:
            ret = do_renameat(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_readlinkat:
            ret = do_readlinkat(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_fchmodat:
            ret = do_fchmodat(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_faccessat:
            ret = do_faccessat(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_utimes:
            ret = do_utime_path(regs->ebx, -1, regs->ecx, false);
            break;
        case SYS_futimesat:
            ret = do_utime_path(regs->ecx, (int)regs->ebx, regs->edx, false);
            break;
        case SYS_utimensat:
            ret = do_utime_path(regs->ecx, (int)regs->ebx, regs->edx, true);
            break;
        case SYS_lseek:
            ret = do_lseek(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_llseek:
            ret = do_llseek(regs->ebx, regs->ecx, regs->edx,
                            regs->esi, regs->edi);
            break;
        case SYS_chdir:
            ret = do_chdir(regs->ebx);
            break;
        case SYS_access:
            ret = do_access(regs->ebx, regs->ecx);
            break;
        case SYS_chmod:
            ret = do_chmod(regs->ebx, regs->ecx);
            break;
        case SYS_fchmod:
            ret = do_fchmod(regs->ebx, regs->ecx);
            break;
        case SYS_chown:
        case SYS_lchown:
        case SYS_chown32:
        case SYS_lchown32:
            ret = do_chown(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_fchown:
        case SYS_fchown32:
            ret = do_fchown(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_fchownat:
            ret = do_fchownat(regs->ebx, regs->ecx, regs->edx,
                              regs->esi, regs->edi);
            break;
        case SYS_readlink:
            ret = do_readlink(regs->ebx);
            break;
        case SYS_times:
            ret = do_times(regs->ebx);
            break;
        case SYS_getrusage:
            ret = do_getrusage(regs->ebx, regs->ecx);
            break;
        case SYS_nanosleep:
            ret = do_nanosleep(regs->ebx, regs->ecx);
            break;
        case SYS_clock_nanosleep:
            ret = do_clock_nanosleep(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_clock_getres:
            ret = do_clock_getres(regs->ebx, regs->ecx);
            break;
        case SYS_truncate:
            ret = do_truncate(regs->ebx, regs->ecx);
            break;
        case SYS_ftruncate:
            ret = do_ftruncate(regs->ebx, regs->ecx);
            break;
        case SYS_truncate64:
            ret = do_truncate64(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_ftruncate64:
            ret = do_ftruncate64(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_fsync:
        case SYS_fdatasync:
            ret = do_fsync(regs->ebx);
            break;
        case SYS_sync:
            fs_sync();      /* flush the persistent image when a disk exists */
            ret = 0;
            break;
        case SYS_getrlimit:
        case SYS_ugetrlimit:
            ret = do_getrlimit(regs->ebx, regs->ecx);
            break;
        case SYS_setrlimit:
            ret = do_setrlimit(regs->ebx, regs->ecx);
            break;
        case SYS_prlimit64:
            ret = do_prlimit64(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_getcwd:
            ret = do_getcwd(regs->ebx, regs->ecx);
            break;
        case SYS_getdents:
            ret = do_getdents(regs->ebx, regs->ecx, regs->edx, false);
            break;
        case SYS_getdents64:
            ret = do_getdents(regs->ebx, regs->ecx, regs->edx, true);
            break;
        case SYS_stat:
        case SYS_lstat:
            ret = do_stat(regs->ebx, regs->ecx, false);
            break;
        case SYS_stat64:
        case SYS_lstat64:
            ret = do_stat(regs->ebx, regs->ecx, true);
            break;
        case SYS_fstat:
            ret = do_fstat(regs->ebx, regs->ecx, false);
            break;
        case SYS_fstat64:
            ret = do_fstat(regs->ebx, regs->ecx, true);
            break;
        case SYS_fcntl:
        case SYS_fcntl64:
            ret = do_fcntl(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_statfs:
            ret = do_statfs_path(regs->ebx, regs->ecx, false);
            break;
        case SYS_statfs64:
            if (regs->ecx != STATFS64_SIZE) { ret = err(ERR_EINVAL); break; }
            ret = do_statfs_path(regs->ebx, regs->edx, true);
            break;
        case SYS_fstatfs:
            ret = do_fstatfs(regs->ebx, regs->ecx, false);
            break;
        case SYS_fstatfs64:
            if (regs->ecx != STATFS64_SIZE) { ret = err(ERR_EINVAL); break; }
            ret = do_fstatfs(regs->ebx, regs->edx, true);
            break;
        case SYS_sysinfo:
            ret = do_sysinfo(regs->ebx);
            break;
        case SYS_signal:
            ret = do_signal(regs->ebx, regs->ecx);
            break;
        case SYS_sigaction:
            ret = do_sigaction(regs->ebx, regs->ecx, regs->edx, false, 4);
            break;
        case SYS_rt_sigaction:
            ret = do_sigaction(regs->ebx, regs->ecx, regs->edx, true, regs->esi);
            break;
        case SYS_sigprocmask:
            ret = do_sigprocmask(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_rt_sigprocmask:
            if (regs->esi != 4 && regs->esi != 8) { ret = err(ERR_EINVAL); break; }
            ret = do_sigprocmask(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_sigsuspend:
            ret = do_sigsuspend(regs, regs->ebx);
            break;
        case SYS_rt_sigsuspend:
            ret = do_sigsuspend(regs, regs->ebx);
            break;
        case SYS_sigreturn:
        case SYS_rt_sigreturn:
            ret = do_sigreturn(regs);
            break;
        case SYS_alarm:
            ret = do_alarm(regs->ebx);
            break;
        case SYS_sigaltstack:
        case SYS_umask:
            ret = 0;   /* no alt stack / umask state: report success */
            break;
        case SYS_getgroups:
        case SYS_getgroups32:
            ret = 0;   /* root with no supplementary groups */
            break;
        case SYS_readv:
            ret = do_readv(regs, regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_writev:
            ret = do_writev(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_time:
            ret = rtc_now();
            break;
        case SYS_gettimeofday:
            ret = do_gettimeofday(regs->ebx, regs->ecx);
            break;
        case SYS_getrandom:
            ret = do_getrandom(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_clock_gettime:
            ret = do_clock_gettime(regs->ebx, regs->ecx, 8);
            break;
        case SYS_clock_gettime64:
            ret = do_clock_gettime(regs->ebx, regs->ecx, 16);
            break;
        case SYS_sendfile:
        case SYS_sendfile64:
            ret = do_sendfile(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_statx:
            ret = do_statx(regs->ebx, regs->ecx, regs->edx, regs->esi,
                           regs->edi);
            break;
        case SYS_dup:
            ret = do_dup(regs->ebx);
            break;
        case SYS_getpid:
        case SYS_getppid:
        case SYS_gettid: {
            proc_t* p = proc_current();
            if (regs->eax == SYS_getppid)
                ret = p ? p->ppid : 0;
            else
                ret = p ? p->pid : 1;
            break;
        }
        case SYS_getpgrp:
        case SYS_setsid:
        case SYS_getpgid:
        case SYS_getsid: {
            proc_t* p = proc_current();
            ret = p ? p->pid : 1;
            break;
        }
        case SYS_setpgid:
            ret = 0;
            break;
        case SYS_getuid:
        case SYS_geteuid:
        case SYS_getuid32:
        case SYS_geteuid32: {
            proc_t* cu = proc_current();
            ret = cu ? cu->uid : 0;
            break;
        }
        case SYS_getgid:
        case SYS_getegid:
        case SYS_getgid32:
        case SYS_getegid32: {
            proc_t* cg = proc_current();
            ret = cg ? cg->gid : 0;
            break;
        }
        case SYS_setuid: {
            proc_t* su = proc_current();
            if (!su) { ret = err(ERR_EPERM); break; }
            if (su->uid != 0 && regs->ebx != su->uid)
                ret = err(ERR_EPERM);
            else { su->uid = regs->ebx; ret = 0; }
            break;
        }
        case SYS_setgid: {
            proc_t* sg = proc_current();
            if (!sg) { ret = err(ERR_EPERM); break; }
            if (sg->uid != 0 && regs->ebx != sg->gid)
                ret = err(ERR_EPERM);
            else { sg->gid = regs->ebx; ret = 0; }
            break;
        }
        case SYS_ioctl:
            ret = err(ERR_ENOTTY);   /* not a real tty yet */
            break;
        case SYS_dup2:
            ret = user_fd_dup2((int)regs->ebx, (int)regs->ecx)
                  ? regs->ecx : err(ERR_EBADF);
            break;
        case SYS_pipe:
        case SYS_pipe2:
            ret = do_pipe(regs->ebx, regs->ecx);
            break;
        case SYS_epoll_create:
            ret = do_epoll_create(0);
            break;
        case SYS_epoll_create1:
            ret = do_epoll_create(regs->ebx);
            break;
        case SYS_epoll_ctl:
            ret = do_epoll_ctl(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_epoll_wait:
        case SYS_epoll_pwait:
            ret = do_epoll_wait(regs->ebx, regs->ecx, regs->edx, regs->esi);
            break;
        case SYS_eventfd:
            ret = do_eventfd(regs->ebx, 0);
            break;
        case SYS_eventfd2:
            ret = do_eventfd(regs->ebx, (int)regs->ecx);
            break;
        case SYS_timerfd_create:
            ret = do_timerfd_create((int)regs->ebx, (int)regs->ecx);
            break;
        case SYS_timerfd_settime:
            ret = do_timerfd_settime((int)regs->ebx, (int)regs->ecx,
                                     regs->edx, regs->esi);
            break;
        case SYS_timerfd_gettime:
            ret = do_timerfd_gettime((int)regs->ebx, regs->ecx);
            break;
        case SYS_signalfd:
            ret = do_signalfd((int)regs->ebx, regs->ecx, regs->edx, 0);
            break;
        case SYS_signalfd4:
            ret = do_signalfd((int)regs->ebx, regs->ecx, regs->edx,
                              regs->esi);
            break;
        case SYS_poll:
            ret = do_poll(regs, regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_select:
        case SYS_newselect:
            ret = do_select(regs->ebx, regs->ecx, regs->edx, regs->esi, regs->edi);
            break;
        case SYS_pselect6:
            ret = do_pselect6(regs, regs->ebx, regs->ecx, regs->edx, regs->esi,
                              regs->edi, regs->ebp);
            break;
        case SYS_ppoll:
            ret = do_ppoll(regs, regs->ebx, regs->ecx, regs->edx,
                           regs->esi, regs->edi);
            break;
        case SYS_brk:
            ret = (regs->ebx == 0 || !user_set_brk(regs->ebx))
                  ? user_get_brk() : regs->ebx;
            break;
        case SYS_old_mmap:
            ret = do_old_mmap(regs->ebx);
            break;
        case SYS_mmap2:
            /* ebp carries the file offset in 4096-byte pages */
            ret = do_mmap2(regs->ebx, regs->ecx, regs->edx, regs->esi,
                           (int)regs->edi, regs->ebp);
            break;
        case SYS_munmap:
            ret = do_munmap(regs->ebx, regs->ecx);
            break;
        case SYS_mremap:
            ret = do_mremap(regs->ebx, regs->ecx, regs->edx,
                            regs->esi, regs->edi);
            break;
        case SYS_mprotect:
            ret = do_mprotect(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_msync:
            ret = do_msync(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_uname:
            ret = do_uname(regs->ebx);
            break;
        case SYS_set_thread_area:
            ret = do_set_thread_area(regs->ebx);
            break;
        case SYS_get_thread_area:
            ret = do_get_thread_area(regs->ebx);
            break;
        case SYS_modify_ldt:
            /* set_thread_area is implemented, so musl/glibc should not
             * need the LDT fallback. Do not fake success here. */
            ret = err(ERR_ENOSYS);
            break;
        case SYS_set_tid_address:
            ret = 1;
            break;
        case SYS_sched_yield:
            ret = 0;            /* single CPU round-robin: no-op is valid */
            break;
        case SYS_futex:
            ret = do_futex(regs, regs->ebx, regs->ecx, regs->edx, regs->esi,
                           regs->edi, regs->ebp);
            break;
        case SYS_set_robust_list:
            ret = do_set_robust_list(regs->ebx, regs->ecx);
            break;
        case SYS_get_robust_list:
            ret = do_get_robust_list(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_prctl:
            ret = do_prctl(regs->ebx, regs->ecx, regs->edx,
                           regs->esi, regs->edi);
            break;
        case SYS_madvise:
            ret = do_madvise(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_mincore:
            ret = do_mincore(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_getcpu:
            ret = do_getcpu(regs->ebx, regs->ecx);
            break;
        case SYS_fadvise64:
            ret = do_fadvise64(regs->ebx, regs->ecx, regs->edx,
                               regs->esi, regs->edi);
            break;
        case SYS_sched_setaffinity:
            ret = do_sched_setaffinity(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_sched_getaffinity:
            ret = do_sched_getaffinity(regs->ebx, regs->ecx, regs->edx);
            break;
        case SYS_tkill:
            ret = do_tkill(regs->ebx, regs->ecx);
            break;
        case SYS_tgkill:
            ret = do_tgkill(regs->ebx, regs->ecx, regs->edx);
            break;
        default:
            report_unknown(regs->eax);
            ret = err(ERR_ENOSYS);
            break;
    }

    /* A blocking wait/exit may have rewritten the frame for another
     * process; in that case eax already belongs to the next context. */
    if (!proc_frame_switched()) regs->eax = ret;

    /* Deliver any pending signal just before returning to Ring3. A
     * handler rewrites the frame; a terminating default action exits. */
    proc_signal_deliver(regs);
}
