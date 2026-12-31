#ifndef _SOCKET_H
#define _SOCKET_H

#include <nucleus/fs/vfs.h>

#define AF_UNSPEC 0
#define AF_UNIX   1
#define AF_INET   2
#define AF_INET6  10
#define AF_NETLINK 16
#define AF_PACKET  17

#define SOCK_STREAM   1
#define SOCK_DGRAM    2
#define SOCK_RAW      3
#define SOCK_SEQPACKET 5
#define SOCK_PACKET   10
#define SOCK_NONBLOCK O_NONBLOCK
#define SOCK_CLOEXEC  O_CLOEXEC

#define SHUT_RD   0
#define SHUT_WR   1
#define SHUT_RDWR 2

#define MSG_OOB          0x01
#define MSG_PEEK         0x02
#define MSG_DONTROUTE    0x04
#define MSG_CTRUNC       0x08
#define MSG_TRUNC        0x20
#define MSG_DONTWAIT     0x40
#define MSG_EOR          0x80
#define MSG_WAITALL      0x100
#define MSG_CONFIRM      0x800
#define MSG_ERRQUEUE     0x2000
#define MSG_NOSIGNAL     0x4000
#define MSG_MORE         0x8000
#define MSG_WAITFORONE   0x10000
#define MSG_CMSG_CLOEXEC 0x40000000

#define SOL_SOCKET  1
#define SOL_NETLINK 270

#define SO_DEBUG       1
#define SO_REUSEADDR   2
#define SO_TYPE        3
#define SO_ERROR       4
#define SO_DONTROUTE   5
#define SO_BROADCAST   6
#define SO_SNDBUF      7
#define SO_RCVBUF      8
#define SO_KEEPALIVE   9
#define SO_OOBINLINE   10
#define SO_NO_CHECK    11
#define SO_PRIORITY    12
#define SO_LINGER      13
#define SO_REUSEPORT   15
#define SO_PASSCRED    16
#define SO_PEERCRED    17
#define SO_RCVLOWAT    18
#define SO_SNDLOWAT    19
#define SO_RCVTIMEO    20
#define SO_SNDTIMEO    21
#define SO_BINDTODEVICE 25
#define SO_ATTACH_FILTER 26
#define SO_DETACH_FILTER 27
#define SO_TIMESTAMP   29
#define SO_ACCEPTCONN  30
#define SO_SNDBUFFORCE 32
#define SO_RCVBUFFORCE 33
#define SO_TIMESTAMPNS 35
#define SO_MARK        36
#define SO_PROTOCOL    38
#define SO_DOMAIN      39
#define SO_LOCK_FILTER 44
#define SO_INCOMING_CPU 49
#define SO_COOKIE      57
#define SO_PEERGROUPS  59
#define SO_BINDTOIFINDEX 62

#define SCM_RIGHTS      1
#define SCM_CREDENTIALS 2
#define SCM_MAX_FD      253

#define SOCKADDR_MAX  128
#define SOCK_BUF_SIZE 212992
#define SOMAXCONN     4096
#define UNIX_MAX_DGRAM_QLEN 10

typedef u32 socklen_t;
typedef u16 sa_family_t;

struct sockaddr {
    sa_family_t sa_family;
    char sa_data[14];
};

struct ucred {
    pid_t pid;
    uid_t uid;
    gid_t gid;
};

// What travels with a message besides its data
struct scm_cookie {
    struct ucred creds;
    bool has_creds;
    int nr_files;
    struct file** files;            // from kmalloc(), with references
    i32 group;                      // NETLINK_PKTINFO, or -1
};

#define SOCKET_CMSG_MAX 256

// A message to send, or room for one to receive. All pointers are to the kernel.
struct socket_msg {
    struct sockaddr* name;          // NULL: none given, or not wanted
    socklen_t name_len;
    void* data;
    usize len;
    int flags;                      // MSG_*
    int out_flags;                  // MSG_TRUNC and the like, for the receiver
    struct scm_cookie scm;
    const void* control;            // all control messages of the sender, for the family
    usize control_len;
    // And those for the receiver, from put_cmsg()
    usize cmsg_len;
    u8 cmsg[SOCKET_CMSG_MAX] __attribute__((aligned(8)));
};

struct cmsghdr {
    usize cmsg_len;
    int cmsg_level;
    int cmsg_type;
};

#define CMSG_ALIGN(size) (((size) + 7) & ~7ULL)
// The next message in a buffer, or NULL. Start with NULL. Those with a wrong length end it.
const struct cmsghdr* cmsg_next(const void* control, usize size, const struct cmsghdr* last);
void put_cmsg(struct socket_msg* msg, int level, int type, const void* data, usize size);

struct socket;

struct proto_ops {
    void    (*release)(struct socket* sock);
    int     (*bind)(struct socket* sock, const struct sockaddr* addr, socklen_t len);
    int     (*listen)(struct socket* sock, int backlog);
    int     (*accept)(struct socket* sock, struct socket* child, int flags);
    int     (*connect)(struct socket* sock, const struct sockaddr* addr, socklen_t len, int flags);
    ssize_t (*sendmsg)(struct socket* sock, struct socket_msg* msg);
    ssize_t (*recvmsg)(struct socket* sock, struct socket_msg* msg);
    int     (*shutdown)(struct socket* sock, int how);
    int     (*getsockopt)(struct socket* sock, int level, int name, void* value, socklen_t* len);
    int     (*setsockopt)(struct socket* sock, int level, int name, const void* value, socklen_t len);
    int     (*getname)(struct socket* sock, struct sockaddr* addr, socklen_t* len, bool peer);
    short   (*poll)(struct socket* sock, struct file* file, poll_table_t* table);
    int     (*socketpair)(struct socket* a, struct socket* b);
    int     (*ioctl)(struct socket* sock, u64 cmd, void* arg);
    void    (*options_changed)(struct socket* sock, int name);  // one of those in struct socket
};

struct socket {
    struct net* net;                // with a reference
    int family;
    int type;
    int protocol;
    const struct proto_ops* ops;
    void* sk;
    struct file* file;              // not counted
    u64 ino;                        // of its inode

    // Options that all families share
    bool passcred;
    bool timestamp;
    u32 flags;                      // bit per SO_* number, for those without effect
    u32 sndbuf, rcvbuf;
    u32 rcvlowat;
    u32 priority;
    u64 rcvtimeo, sndtimeo;         // in ns, 0: forever
    int linger[2];
};

struct net_proto_family {
    int family;
    int (*create)(struct socket* sock, int protocol);
    struct list_head node;
};

int sock_register(struct net_proto_family* family);
void sock_unregister(struct net_proto_family* family);

int vfs_socket(int family, int type, int protocol);
int vfs_socketpair(int family, int type, int protocol, int fds[2]);
int vfs_bind(int fd, const struct sockaddr* addr, socklen_t len);
int vfs_listen(int fd, int backlog);
int vfs_accept(int fd, struct sockaddr* addr, socklen_t* len);
int vfs_accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags);
int vfs_connect(int fd, const struct sockaddr* addr, socklen_t len);
ssize_t vfs_sendmsg(int fd, struct socket_msg* msg);
ssize_t vfs_recvmsg(int fd, struct socket_msg* msg);

// Ticks at which a call gives up, for wait_event_interruptible_deadline()
u64 sock_deadline(u64 timeout_ns);

// Turns the result of a wait into the error a socket call returns
int sock_wait_error(int result, u64 timeout_ns);

struct ucred current_ucred(void);
void scm_destroy(struct scm_cookie* scm);
extern const struct file_operations socket_fops;

struct seq_file;
void unix_seq_show(struct seq_file* m);
void netlink_seq_show(struct seq_file* m);
void sockstat_show(struct seq_file* m);

// Whether messages to a socket can be of any size and are not kept apart
static inline bool sock_is_stream(struct socket* sock) {
    return sock->type == SOCK_STREAM;
}

int vfs_shutdown(int fd, int how);
int vfs_getsockopt(int fd, int level, int name, void* value, socklen_t* len);
int vfs_setsockopt(int fd, int level, int name, const void* value, socklen_t len);
int vfs_getsockname(int fd, struct sockaddr* addr, socklen_t* len);
int vfs_getpeername(int fd, struct sockaddr* addr, socklen_t* len);

#endif // _SOCKET_H
