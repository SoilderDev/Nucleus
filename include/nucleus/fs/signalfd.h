#ifndef _SIGNALFD_H
#define _SIGNALFD_H

#include <nucleus/proc/signal.h>

#define SFD_CLOEXEC  02000000
#define SFD_NONBLOCK 04000

struct signalfd_siginfo {
    u32 ssi_signo;
    i32 ssi_errno;
    i32 ssi_code;
    u32 ssi_pid;
    u32 ssi_uid;
    i32 ssi_fd;
    u32 ssi_tid;
    u32 ssi_band;
    u32 ssi_overrun;
    u32 ssi_trapno;
    i32 ssi_status;
    i32 ssi_int;
    u64 ssi_ptr;
    u64 ssi_utime;
    u64 ssi_stime;
    u64 ssi_addr;
    u16 ssi_addr_lsb;
    u16 pad_;
    i32 ssi_syscall;
    u64 ssi_call_addr;
    u32 ssi_arch;
    u8 fill_[28];
};

_Static_assert(sizeof(struct signalfd_siginfo) == 128, "bad signalfd_siginfo layout");

// With -1, it creates a new descriptor. Otherwise the set of an old one is changed.
int do_signalfd(int fd, sigset_t set, int flags);

// Called after a signal was sent
void signalfd_notify(void);

#endif // _SIGNALFD_H
