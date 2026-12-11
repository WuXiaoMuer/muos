#ifndef MUOS_SYSCALL_H
#define MUOS_SYSCALL_H
#include "isr.h"

/* int 0x80 entry stub (isr_stubs.s), DPL=3 in the IDT. */
extern void syscall_entry(void);

/* Assembly stub calls this with the full interrupt frame; return values
 * are written back into regs->eax by the handler itself. */
void syscall_handler(registers_t* regs);

/* Release an epoll instance when its descriptor is closed (called from
 * user_fd_close).  Ids that are not in use are ignored. */
void epoll_release(int id);

/* eventfd/timerfd instances use the same fd-table integration as epoll
 * (ext_vol carries the instance id).  The readiness predicates are shared
 * by poll/epoll, so they are exported for user.c's snapshot poll path. */
void    eventfd_release(int id);
void    timerfd_release(int id);
bool_t  eventfd_readable(int id);
bool_t  eventfd_writable(int id);
bool_t  timerfd_readable(int id);
void    signalfd_release(int id);
bool_t  signalfd_readable(int id);
/* Consume the lowest pending signal matching a signalfd instance for its
 * owner; proc.c uses this to complete blocked signalfd reads. */
bool_t  signalfd_consume(uint32_t owner_pid, int id, uint32_t* signo);

#endif
