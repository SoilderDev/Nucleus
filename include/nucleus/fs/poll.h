#ifndef _POLL_H
#define _POLL_H

#include <nucleus/kernel.h>
#include <nucleus/util/wait.h>

#define POLLIN      0x0001
#define POLLPRI     0x0002
#define POLLOUT     0x0004
#define POLLERR     0x0008
#define POLLHUP     0x0010
#define POLLNVAL    0x0020
#define POLLRDNORM  0x0040
#define POLLWRNORM  0x0100
#define POLLRDHUP   0x2000

#define DEFAULT_POLLMASK (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM)

typedef struct pollfd {
    int fd;
    short events;
    short revents;
} pollfd_t;

struct poll_entry;
struct file;

typedef struct poll_table {
    // If set, called by poll_wait() instead of putting the caller to sleep on
    // the queue later
    void (*queue_proc)(struct file* file, wait_queue_head_t* wq, struct poll_table* table);
    struct poll_entry* entries;
    bool woken;
    int error;
} poll_table_t;

// The queue has to live as long as the file is open
void poll_wait(struct file* file, wait_queue_head_t* wq, poll_table_t* table);
int vfs_poll(pollfd_t* fds, usize count, i64 timeout_ms);

#endif // _POLL_H
