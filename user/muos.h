#ifndef MUOS_APP_H
#define MUOS_APP_H

/* Minimal runtime API available to Ring3 C programs. This is NOT libc:
 * programs built with these headers run under MuOS's Linux i386 syscall
 * ABI (int 0x80) with a freestanding startup. */

/* open(2) flags (Linux i386 values) */
#define MUOS_O_WRONLY 0x1
#define MUOS_O_RDWR   0x2
#define MUOS_O_CREAT  0x40
#define MUOS_O_TRUNC  0x200
#define MUOS_O_APPEND 0x400
#define MUOS_O_NONBLOCK 0x800
#define MUOS_O_DIRECTORY 0x10000
#define MUOS_F_GETFD  1
#define MUOS_F_SETFD  2
#define MUOS_F_GETFL  3
#define MUOS_F_SETFL  4
#define MUOS_FD_CLOEXEC 1

/* mmap(2) prot/flags and rlimit resources */
#define MUOS_PROT_NONE  0x0
#define MUOS_PROT_READ  0x1
#define MUOS_PROT_WRITE 0x2
#define MUOS_PROT_EXEC  0x4
#define MUOS_MAP_SHARED 0x1
#define MUOS_MAP_PRIVATE 0x2
#define MUOS_MAP_FIXED  0x10
#define MUOS_MAP_ANONYMOUS 0x20
#define MUOS_RLIMIT_NOFILE 7

/* AF_UNIX socketpair / socket options / msghdr I/O */
#define MUOS_AF_UNIX     1
#define MUOS_SOCK_STREAM 1
#define MUOS_SOL_SOCKET  1
#define MUOS_SO_TYPE     3
#define MUOS_SHUT_RD     0
#define MUOS_SHUT_WR     1
#define MUOS_SHUT_RDWR   2

typedef struct {
    unsigned base;
    unsigned len;
} muos_iovec_t;

typedef struct {
    unsigned name, namelen;
    unsigned iov, iovlen;
    unsigned control, controllen;
    unsigned flags;
} muos_msghdr_t;

/* *at resolver flags (Linux i386 values) */
#define MUOS_AT_FDCWD     (-100)
#define MUOS_AT_REMOVEDIR 0x200
#define MUOS_AT_EMPTY_PATH 0x1000
#define MUOS_STAT64_SIZE 96

int  muos_write(int fd, const void* buf, unsigned len);
int  muos_read(int fd, void* buf, unsigned len);
int  muos_open(const char* path, int flags);
int  muos_close(int fd);
int  muos_lseek(int fd, int offset, int whence);
int  muos_fcntl(int fd, int cmd, int arg);
int  muos_openat(int dirfd, const char* path, int flags);
int  muos_mkdirat(int dirfd, const char* path, int mode);
int  muos_fstatat64(int dirfd, const char* path, char* st, int flags);
int  muos_unlinkat(int dirfd, const char* path, int flags);
int  muos_renameat(int olddirfd, const char* oldpath,
                   int newdirfd, const char* newpath);
int  muos_faccessat(int dirfd, const char* path, int mode);
int  muos_fchmodat(int dirfd, const char* path, int mode);
int  muos_readlinkat(int dirfd, const char* path, char* buf, int size);
int  muos_getdents64(int fd, void* buf, unsigned count);
int  muos_fork(void);
int  muos_waitpid(int pid, int* status, int options);
int  muos_execve(const char* path, char* const argv[], char* const envp[]);
int  muos_pipe(int fds[2]);
void muos_exit(int code) __attribute__((noreturn));
unsigned muos_brk(unsigned addr);
int  muos_getpid(void);
int  muos_uname(char* out /* 390 bytes */);
int  muos_getrandom(void* buf, unsigned len, int flags);
unsigned muos_mmap(unsigned len);
/* Fixed-address anonymous mapping (used to prove the null page is unmappable). */
unsigned muos_mmap_at(unsigned addr, unsigned len, int prot, int flags);
int  muos_munmap(unsigned addr, unsigned len);
int  muos_mprotect(unsigned addr, unsigned len, int prot);
int  muos_msync(unsigned addr, unsigned len, int flags);
int  muos_socketpair(int type, int sv[2]);
int  muos_shutdown(int fd, int how);
int  muos_getsockopt(int fd, int level, int opt, unsigned* val, unsigned* len);
int  muos_sendmsg(int fd, muos_msghdr_t* msg, int flags);
int  muos_recvmsg(int fd, muos_msghdr_t* msg, int flags);
unsigned muos_mmap_file(int fd, unsigned len, int prot, int flags, unsigned offset);
int  muos_chmod(const char* path, int mode);
int  muos_setuid(int uid);
int  muos_setgid(int gid);
int  muos_truncate(const char* path, unsigned len);
int  muos_ftruncate(int fd, unsigned len);
int  muos_fsync(int fd);
int  muos_getrlimit(int resource, unsigned* out /* 2 words */);
int  muos_prlimit64(int resource, unsigned* out /* 4 words: cur/max u64 */);

/* poll/select readiness (non-blocking: a timeout is treated as elapsed) */
typedef struct {
    int   fd;
    short events;
    short revents;
} muos_pollfd_t;

#define MUOS_POLLIN   0x001
#define MUOS_POLLOUT  0x004
#define MUOS_POLLHUP  0x010
#define MUOS_POLLNVAL 0x020

int muos_poll(muos_pollfd_t* fds, int nfds, int timeout);
int muos_select(int nfds, unsigned* r, unsigned* w, unsigned* e, unsigned* tv);
int muos_pselect6(int nfds, unsigned* r, unsigned* w, unsigned* e,
                  unsigned* ts, unsigned* sig);
int muos_ppoll(muos_pollfd_t* fds, int nfds, unsigned* ts);

/* epoll subset: EPOLL_CTL_ADD/DEL/MOD, event record is 12 bytes packed. */
#define MUOS_EPOLL_CTL_ADD 1
#define MUOS_EPOLL_CTL_DEL 2
#define MUOS_EPOLL_CTL_MOD 3
#define MUOS_EPOLLIN  0x001
#define MUOS_EPOLLOUT 0x004
#define MUOS_EPOLLERR 0x008
#define MUOS_EPOLLHUP 0x010
typedef struct {
    unsigned events;
    unsigned long long data;
} __attribute__((packed)) muos_epoll_event_t;
int muos_epoll_create1(int flags);
int muos_epoll_ctl(int epfd, int op, int fd, muos_epoll_event_t* ev);
int muos_epoll_wait(int epfd, muos_epoll_event_t* evs, int maxev, int timeout);

/* eventfd / timerfd: both are 8-byte-counter fds backed by kernel instances
 * (the fd table stores the instance id).  Readiness feeds poll/epoll. */
#define MUOS_EFD_SEMAPHORE 1
#define MUOS_TFD_TIMER_ABSTIME 1
#define MUOS_CLOCK_REALTIME  0
#define MUOS_CLOCK_MONOTONIC 1
int muos_eventfd(unsigned initval, int flags);
int muos_timerfd_create(int clockid, int flags);
/* new_val/old_val point at {it_interval{sec,nsec}, it_value{sec,nsec}}. */
int muos_timerfd_settime(int fd, int flags, void* new_val, void* old_val);
int muos_timerfd_gettime(int fd, void* cur_val);
/* signalfd: signals blocked by the reader are consumed as 128-byte
 * signalfd_siginfo records (only ssi_signo is filled). fd -1 creates one. */
#define MUOS_SFD_NONBLOCK MUOS_O_NONBLOCK
int muos_signalfd(int fd, const void* mask, unsigned size, int flags);

int  muos_nanosleep(unsigned* req /* {sec,nsec} */, unsigned* rem);
int  muos_readlink(const char* path, char* buf, unsigned size);
int  muos_chown(const char* path, int uid, int gid);
int  muos_fchown(int fd, int uid, int gid);
int  muos_fchownat(int dirfd, const char* path, int uid, int gid, int flags);
int  muos_getrusage(int who, void* out /* 72 bytes */);
unsigned muos_times(void* out /* 16 bytes or 0 */);
int  muos_waitid(int idtype, int id, void* infop /* 128 bytes */, int options);

/* Signals and threads */
int  muos_kill(int pid, int sig);
int  muos_signal(int sig, void (*handler)(int));
int  muos_sigprocmask(int how, const unsigned* set, unsigned* old);
int  muos_alarm(unsigned seconds);
int  muos_gettid(void);
/* clone a thread: fn(arg) runs on stack_top (16-byte aligned by the
 * helper); returns the thread id to the caller and 0 inside the thread. */
int  muos_thread_start(void (*fn)(void*), void* arg, void* stack_top);
#define MUOS_FUTEX_WAIT        0
#define MUOS_FUTEX_WAKE        1
#define MUOS_FUTEX_WAIT_BITSET 9
#define MUOS_FUTEX_WAKE_BITSET 10
int  muos_futex(void* uaddr, int op, int val, void* timeout);
int  muos_futex_full(void* uaddr, int op, int val, int val2,
                     void* uaddr2, int val3);
int  muos_set_robust_list(void* head, int len);
int  muos_prctl(int opt, unsigned a2, unsigned a3, unsigned a4, unsigned a5);
int  muos_madvise(unsigned addr, unsigned len, int advice);
int  muos_fadvise64(int fd, unsigned off_lo, unsigned off_hi,
                    unsigned len, int advice);
int  muos_sched_setaffinity(int pid, unsigned len, unsigned* mask);
int  muos_sched_getaffinity(int pid, unsigned len, unsigned* mask);
int  muos_tkill(int tid, int sig);
int  muos_tgkill(int tgid, int tid, int sig);
int  muos_sched_yield(void);
int  muos_clock_nanosleep(int clockid, int flags, void* req, void* rem);
int  muos_clock_getres(int clockid, unsigned* ts /* 2 words */);
int  muos_mincore(unsigned addr, unsigned len, unsigned char* vec);
int  muos_getcpu(unsigned* cpu, unsigned* node);
unsigned muos_mremap(unsigned old_addr, unsigned old_size, unsigned new_size,
                     int flags, unsigned new_addr);
#define MUOS_AT_SYMLINK_NOFOLLOW 0x100
#define MUOS_AT_NO_AUTOMOUNT     0x800
#define MUOS_AT_STATX_SYNC_TYPE  0x6000
#define MUOS_STATX_ALL           0x0fff
#define MUOS_STATX_SIZE          256
int  muos_statx(int dirfd, const char* path, unsigned flags,
                unsigned mask, void* buf);
int  muos_sendfile(int out_fd, int in_fd, int* offset, unsigned count);

/* ---- sockets (IPv4 only; values mirror Linux i386) ---- */
#define MUOS_AF_INET      2
#define MUOS_SOCK_STREAM  1
#define MUOS_SOCK_DGRAM   2
#define MUOS_SOCK_RAW     3
#define MUOS_IPPROTO_ICMP 1

typedef struct {
    unsigned short sin_family;
    unsigned short sin_port;    /* network byte order */
    unsigned       sin_addr;    /* network byte order */
    unsigned       pad[2];
} muos_sockaddr_in_t;

int muos_socket(int domain, int type, int proto);
int muos_bind(int fd, const void* addr, int len);
int muos_listen(int fd, int backlog);
int muos_accept(int fd);
int muos_connect(int fd, const void* addr, int len);
int muos_getsockname(int fd, void* addr, int* len);
int muos_getpeername(int fd, void* addr, int* len);
int muos_send(int fd, const void* buf, unsigned len, int flags);
int muos_recv(int fd, void* buf, unsigned len, int flags);
int muos_sendto(int fd, const void* buf, unsigned len, int flags,
                const void* addr, int alen);
int muos_recvfrom(int fd, void* buf, unsigned len, int flags,
                  void* addr, int* alen);

void muos_puts(const char* s);
void muos_putdec(int value);
void muos_puthex(unsigned value);

#endif
