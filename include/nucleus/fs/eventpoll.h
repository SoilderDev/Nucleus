#ifndef _EVENTPOLL_H
#define _EVENTPOLL_H

#include <nucleus/fs/poll.h>

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define EPOLL_CLOEXEC O_CLOEXEC

#define EPOLLEXCLUSIVE (1U << 28)
#define EPOLLWAKEUP    (1U << 29)
#define EPOLLONESHOT   (1U << 30)
#define EPOLLET        (1U << 31)

struct epoll_event {
    u32 events;
    u64 data;
} __attribute__((packed));

int do_epoll_create(int flags);
int do_epoll_ctl(int epfd, int op, int fd, struct epoll_event* event);

// `deadline` is a time in ns, 0 to return at once or ~0 to wait forever. Writes
// to user memory.
int do_epoll_wait(int epfd, struct epoll_event* user, int max, u64 deadline);

#endif // _EVENTPOLL_H
