// Checks sockets, event files, terminals, /proc and ptrace. The same binary has
// to pass on Linux and on Nucleus: see run.sh.

#include "check.h"
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/epoll.h>
#include <linux/filter.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>

static struct sockaddr_un un(const char* path) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strcpy(addr.sun_path, path);
    return addr;
}

#define ADDR(a) (struct sockaddr*)&(a), sizeof(a)

static short poll1(int fd, short events) {
    struct pollfd p = { fd, events, 0 };
    return poll(&p, 1, 0) < 0 ? -1 : p.revents;
}

static void test_unix_stream(void) {
    struct sockaddr_un addr = un("sock"), got_addr;
    struct sockaddr_un none = un("none");
    socklen_t len;
    char buf[64];
    struct stat st;
    int value;

    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(l >= 0);
    CHECK(poll1(l, POLLIN | POLLOUT) == (POLLOUT | POLLHUP));
    FAILS(listen(l, 1), EINVAL);
    CHECK(!bind(l, ADDR(addr)));
    FAILS(bind(l, ADDR(none)), EINVAL);
    CHECK(!stat("sock", &st) && S_ISSOCK(st.st_mode));
    FAILS(open("sock", O_RDWR), ENXIO);

    int c = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    FAILS(bind(c, ADDR(addr)), EADDRINUSE);
    FAILS(connect(c, ADDR(addr)), ECONNREFUSED);
    FAILS(connect(c, ADDR(none)), ENOENT);
    FAILS(accept(l, NULL, NULL), EINVAL);
    FAILS(read(c, buf, 1), EINVAL);
    FAILS(send(c, "x", 1, MSG_NOSIGNAL), ENOTCONN);
    CHECK(!listen(l, 1));
    len = sizeof(value);
    CHECK(!getsockopt(l, SOL_SOCKET, SO_ACCEPTCONN, &value, &len) && value == 1);
    CHECK(poll1(l, POLLIN | POLLOUT) == 0);
    CHECK(!connect(c, ADDR(addr)));
    FAILS(connect(c, ADDR(addr)), EISCONN);
    CHECK(poll1(l, POLLIN | POLLOUT) == POLLIN);
    CHECK(write(c, "early", 5) == 5);

    // The backlog holds one more than its number
    int c2 = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0), c3 = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(!connect(c2, ADDR(addr)));
    FAILS(connect(c3, ADDR(addr)), EAGAIN);
    close(c3);
    int dg = socket(AF_UNIX, SOCK_DGRAM, 0);
    FAILS(connect(dg, ADDR(addr)), EPROTOTYPE);
    close(dg);

    len = sizeof(got_addr);
    int s = accept4(l, (struct sockaddr*)&got_addr, &len, SOCK_CLOEXEC);
    CHECK(s >= 0 && len == 2 && got_addr.sun_family == AF_UNIX && fcntl(s, F_GETFD) == FD_CLOEXEC);
    len = sizeof(got_addr);
    CHECK(!getsockname(s, (struct sockaddr*)&got_addr, &len) && len == 2 + 5 && !strcmp(got_addr.sun_path, "sock"));
    len = sizeof(got_addr);
    CHECK(!getpeername(c, (struct sockaddr*)&got_addr, &len) && len == 7);
    CHECK(!ioctl(s, FIONREAD, &value) && value == 5);
    CHECK(!ioctl(c, SIOCOUTQ, &value) && value > 5);
    CHECK(recv(s, buf, 2, MSG_PEEK) == 2 && !memcmp(buf, "ea", 2));
    CHECK(read(s, buf, 3) == 3 && !memcmp(buf, "ear", 3));
    CHECK(write(c, "more", 4) == 4);
    CHECK(read(s, buf, sizeof(buf)) == 6 && !memcmp(buf, "lymore", 6)); // streams join
    FAILS(recv(s, buf, 1, MSG_DONTWAIT), EAGAIN);
    CHECK(!ioctl(c, SIOCOUTQ, &value) && value == 0);

    struct ucred cred;
    len = sizeof(cred);
    CHECK(!getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cred, &len) && cred.pid == getpid() && cred.uid == getuid());

    // Blocking, a timeout, and MSG_WAITALL
    struct timeval tv = { 0, 30000 };
    CHECK(!setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    long start = now_ms();
    FAILS(read(s, buf, 1), EAGAIN);
    CHECK(now_ms() - start >= 25);
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    CHECK(EXITED(CHILD(
        pid_t pid = fork();
        if (!pid) { sleep_ms(20); write(c, "12", 2); sleep_ms(20); write(c, "34", 2); _exit(0); }
        CHECK(recv(s, buf, 4, MSG_WAITALL) == 4 && !memcmp(buf, "1234", 4));
        waitpid(pid, NULL, 0);
    ), 0));

    // More than the buffers hold, so the writer has to wait
    CHECK(EXITED(CHILD(
        pid_t pid = fork();
        fcntl(c, F_SETFL, 0);
        if (!pid) {
            static char big[1 << 20];
            for (int i = 0; i < (int)sizeof(big); i++) big[i] = i * 7;
            _exit(write(c, big, sizeof(big)) != sizeof(big));
        }
        long total = 0; int bad = 0; static unsigned char in[70000];
        while (total < 1 << 20) {
            long n = read(s, in, sizeof(in));
            if (n <= 0) break;
            for (long i = 0; i < n; i++) bad += in[i] != (unsigned char)((total + i) * 7);
            total += n;
        }
        CHECK(total == 1 << 20 && !bad);
        int status; waitpid(pid, &status, 0); CHECK(!status);
    ), 0));

    // Closing and shutdown
    CHECK(!shutdown(c, SHUT_WR));
    CHECK(read(s, buf, 1) == 0);
    CHECK(poll1(s, POLLIN | POLLOUT | POLLRDHUP) == (POLLIN | POLLOUT | POLLRDHUP));
    signal(SIGPIPE, SIG_IGN);
    FAILS(write(c, "x", 1), EPIPE);
    CHECK(write(s, "x", 1) == 1);
    close(c); // with unread data
    FAILS(read(s, buf, 1), ECONNRESET);
    CHECK(read(s, buf, 1) == 0);
    FAILS(write(s, "x", 1), EPIPE);
    CHECK(poll1(s, POLLIN) == (POLLIN | POLLHUP));
    signal(SIGPIPE, SIG_DFL);
    CHECK(KILLED(CHILD(write(s, "x", 1)), SIGPIPE));
    CHECK(EXITED(CHILD(FAILS(send(s, "x", 1, MSG_NOSIGNAL), EPIPE)), 0));
    close(s);

    // Connections nobody accepted are reset
    close(l);
    FAILS(read(c2, buf, 1), ECONNRESET);
    close(c2);
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(connect(c, ADDR(addr)), ECONNREFUSED);
    close(c);
    CHECK(!unlink("sock"));
}

static void test_unix_dgram(void) {
    struct sockaddr_un a = un("da"), b = un("db"), from;
    socklen_t len;
    char buf[64];
    int value;
    int x = socket(AF_UNIX, SOCK_DGRAM, 0), y = socket(AF_UNIX, SOCK_DGRAM, 0), z = socket(AF_UNIX, SOCK_DGRAM, 0);

    CHECK(!bind(x, ADDR(a)) && !bind(y, ADDR(b)));
    CHECK(poll1(x, POLLIN | POLLOUT) == POLLOUT);
    FAILS(send(x, "a", 1, 0), ENOTCONN);
    CHECK(sendto(x, "hello", 5, 0, ADDR(b)) == 5);
    CHECK(sendto(x, "", 0, 0, ADDR(b)) == 0);
    CHECK(sendto(z, "anon", 4, 0, ADDR(b)) == 4);
    CHECK(!ioctl(y, FIONREAD, &value) && value == 5);
    len = sizeof(from);
    CHECK(recvfrom(y, buf, 3, MSG_TRUNC, (struct sockaddr*)&from, &len) == 5 && !memcmp(buf, "hel", 3));
    CHECK(len == 5 && !strcmp(from.sun_path, "da"));
    CHECK(recv(y, buf, sizeof(buf), 0) == 0);
    len = sizeof(from);
    CHECK(recvfrom(y, buf, sizeof(buf), 0, (struct sockaddr*)&from, &len) == 4 && len == 0);

    CHECK(!connect(y, ADDR(a)));
    FAILS(sendto(z, "no", 2, 0, ADDR(b)), EPERM);
    FAILS(connect(z, ADDR(b)), EPERM);
    CHECK(send(y, "to a", 4, 0) == 4 && recv(x, buf, sizeof(buf), 0) == 4);

    // The queue of a receiver that is not connected back is short
    int n = 0;
    while (send(y, "q", 1, MSG_DONTWAIT) == 1 && n < 1000) n++;
    CHECK(errno == EAGAIN && n >= 10 && n < 1000);
    CHECK(poll1(y, POLLOUT) == 0);
    while (recv(x, buf, 1, MSG_DONTWAIT) == 1) { }
    CHECK(poll1(y, POLLOUT) == POLLOUT);
    static char huge[300000];
    FAILS(send(y, huge, sizeof(huge), 0), EMSGSIZE);

    // Without a name again
    struct sockaddr unspec = { .sa_family = AF_UNSPEC };
    CHECK(!connect(y, &unspec, sizeof(unspec)));
    FAILS(send(y, "x", 1, 0), ENOTCONN);
    close(x);
    FAILS(sendto(y, "x", 1, 0, ADDR(a)), ECONNREFUSED);
    close(y); close(z);
    unlink("da"); unlink("db");

    // Abstract names and automatic ones
    struct sockaddr_un abs = { .sun_family = AF_UNIX };
    int alen = 2 + 1 + sprintf(abs.sun_path + 1, "nucleus-%d", getpid());
    x = socket(AF_UNIX, SOCK_DGRAM, 0); y = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(!bind(x, (struct sockaddr*)&abs, alen));
    FAILS(bind(y, (struct sockaddr*)&abs, alen), EADDRINUSE);
    sa_family_t family = AF_UNIX;
    CHECK(!bind(y, (struct sockaddr*)&family, sizeof(family)));
    len = sizeof(from);
    CHECK(!getsockname(y, (struct sockaddr*)&from, &len) && len == 8 && !from.sun_path[0] && strspn(from.sun_path + 1, "0123456789abcdef") >= 5);
    CHECK(sendto(y, "z", 1, 0, (struct sockaddr*)&abs, alen) == 1);
    FAILS(sendto(y, "z", 1, 0, (struct sockaddr*)&abs, alen + 1), ECONNREFUSED);
    close(x); close(y);

    // Packets with a connection
    int sv[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv));
    CHECK(write(sv[0], "one", 3) == 3 && write(sv[0], "two!", 4) == 4);
    struct iovec iov = { buf, 2 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    CHECK(recvmsg(sv[1], &msg, 0) == 2 && msg.msg_flags == MSG_TRUNC);
    CHECK(read(sv[1], buf, sizeof(buf)) == 4);
    close(sv[0]);
    CHECK(read(sv[1], buf, 1) == 0);
    FAILS(send(sv[1], "x", 1, MSG_NOSIGNAL), EPIPE);
    close(sv[1]);

    struct mmsghdr mm[3];
    struct iovec iovs[3];
    char bufs[3][8];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
    memset(mm, 0, sizeof(mm));
    for (int i = 0; i < 3; i++) {
        iovs[i] = (struct iovec) { bufs[i], i + 1 };
        mm[i].msg_hdr.msg_iov = &iovs[i];
        mm[i].msg_hdr.msg_iovlen = 1;
    }
    CHECK(sendmmsg(sv[0], mm, 3, 0) == 3 && mm[2].msg_len == 3);
    CHECK(recvmmsg(sv[1], mm, 3, MSG_WAITFORONE, NULL) == 3 && mm[1].msg_len == 2);
    close(sv[0]); close(sv[1]);

    FAILS(socket(AF_UNIX, SOCK_STREAM, 5), EPROTONOSUPPORT);
    FAILS(socket(AF_UNIX, 4, 0), ESOCKTNOSUPPORT);
    FAILS(socket(99, SOCK_STREAM, 0), EAFNOSUPPORT);
    FAILS(bind(0, ADDR(a)), ENOTSOCK);
}

static int send_fds(int sock, const int* fds, int count, int flags) {
    union { char buf[CMSG_SPACE(300 * sizeof(int))]; struct cmsghdr align; } control;
    struct iovec iov = { "F", 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = CMSG_SPACE(count * sizeof(int)) };
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    memset(&control, 0, sizeof(control));
    *c = (struct cmsghdr) { .cmsg_len = CMSG_LEN(count * sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS };
    memcpy(CMSG_DATA(c), fds, count * sizeof(int));
    return sendmsg(sock, &msg, flags);
}

// Returns the number of descriptors
static int recv_fds(int sock, int* fds, int room, int* flags) {
    union { char buf[CMSG_SPACE(300 * sizeof(int))]; struct cmsghdr align; } control;
    char data[16];
    struct iovec iov = { data, sizeof(data) };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = room ? CMSG_SPACE(room * sizeof(int)) : 0 };
    if (recvmsg(sock, &msg, *flags) < 0) return -1;
    *flags = msg.msg_flags;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_type != SCM_RIGHTS) return 0;
    int count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    memcpy(fds, CMSG_DATA(c), count * sizeof(int));
    return count;
}

static void test_unix_rights(void) {
    int sv[2], p[2], fds[300], flags;
    char buf[8];

    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv) && !pipe(p));
    CHECK(send_fds(sv[0], (int[]) { p[0], p[1] }, 2, 0) == 1);
    CHECK(write(sv[0], "G", 1) == 1);
    close(p[0]);
    flags = MSG_CMSG_CLOEXEC;
    CHECK(recv_fds(sv[1], fds, 4, &flags) == 2); // stops behind the files
    CHECK((flags & MSG_CMSG_CLOEXEC) && fcntl(fds[0], F_GETFD) == FD_CLOEXEC);
    CHECK(write(p[1], "pipe", 4) == 4 && read(fds[0], buf, 8) == 4);
    CHECK(read(sv[1], buf, 8) == 1 && buf[0] == 'G');
    close(fds[0]); close(fds[1]);

    // Too little room: the rest is closed
    CHECK(send_fds(sv[0], (int[]) { p[1], p[1], p[1], p[1] }, 4, 0) == 1);
    flags = 0;
    CHECK(recv_fds(sv[1], fds, 0, &flags) == 0 && (flags & MSG_CTRUNC));
    CHECK(send_fds(sv[0], (int[]) { p[1], -1 }, 2, 0) == -1 && errno == EBADF);
    for (int i = 0; i < 300; i++) fds[i] = p[1];
    FAILS(send_fds(sv[0], fds, 254, 0), EINVAL);
    CHECK(send_fds(sv[0], fds, 253, 0) == 1);
    CHECK(read(sv[1], buf, 1) == 1);

    // Files in flight stay open, and a socket sent over itself is not leaked
    CHECK(!pipe(p));
    CHECK(send_fds(sv[0], &p[1], 1, 0) == 1);
    close(p[1]);
    CHECK(poll1(p[0], POLLIN) == 0);
    CHECK(send_fds(sv[0], sv, 2, 0) == 1);
    close(sv[0]); close(sv[1]);
    // Cycles are looked for when some other socket is closed
    for (int i = 0; i < 200 && poll1(p[0], POLLIN) != POLLHUP; i++) { close(socket(AF_UNIX, SOCK_STREAM, 0)); sleep_ms(10); }
    CHECK(poll1(p[0], POLLIN) == POLLHUP);
    close(p[0]);

    // Credentials
    int on = 1;
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
    CHECK(!setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)));
    int status;
    pid_t pid = fork();
    if (!pid) { write(sv[0], "c", 1); _exit(0); }
    waitpid(pid, &status, 0);
    union { char buf[256]; struct cmsghdr align; } control;
    struct iovec iov = { buf, sizeof(buf) };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control) };
    CHECK(recvmsg(sv[1], &msg, 0) == 1);
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    CHECK(c && c->cmsg_type == SCM_CREDENTIALS && ((struct ucred*)CMSG_DATA(c))->pid == pid);
    CHECK(msg.msg_controllen == CMSG_SPACE(sizeof(struct ucred)));
    close(sv[0]); close(sv[1]);
}

static int nl_talk(int fd, void* req, int len, char* buf, int size) {
    struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
    if (sendto(fd, req, len, 0, ADDR(kernel)) != len) return -1;
    return recv(fd, buf, size, 0);
}

static void test_netlink(void) {
    static char buf[65536];
    struct sockaddr_nl addr = { .nl_family = AF_NETLINK };
    socklen_t len = sizeof(addr);
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);

    CHECK(fd >= 0);
    CHECK(!bind(fd, ADDR(addr)));
    CHECK(!getsockname(fd, (struct sockaddr*)&addr, &len) && len == 12 && addr.nl_pid == (unsigned)getpid());
    int fd2 = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_ROUTE);
    FAILS(bind(fd2, ADDR(addr)), EADDRINUSE);
    addr.nl_pid = 0;
    CHECK(!bind(fd2, ADDR(addr)));
    len = sizeof(addr);
    CHECK(!getsockname(fd2, (struct sockaddr*)&addr, &len) && addr.nl_pid && addr.nl_pid != (unsigned)getpid());
    close(fd2);

    struct { struct nlmsghdr h; struct ifinfomsg i; } req = {
        .h = { sizeof(req), RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 77, 0 },
    };
    int found = 0, done = 0;
    int n = nl_talk(fd, &req, sizeof(req), buf, sizeof(buf));
    CHECK(n > 0);
    while (n > 0 && !done) {
        for (struct nlmsghdr* h = (void*)buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
            CHECK(h->nlmsg_seq == 77 && h->nlmsg_pid == (unsigned)getpid() && (h->nlmsg_flags & NLM_F_MULTI));
            if (h->nlmsg_type == NLMSG_DONE) { done = 1; break; }
            CHECK(h->nlmsg_type == RTM_NEWLINK);
            struct ifinfomsg* info = NLMSG_DATA(h);
            int left = IFLA_PAYLOAD(h);
            for (struct rtattr* a = IFLA_RTA(info); RTA_OK(a, left); a = RTA_NEXT(a, left))
                if (a->rta_type == IFLA_IFNAME && !strcmp(RTA_DATA(a), "lo")) found = info->ifi_index;
        }
        if (!done) n = recv(fd, buf, sizeof(buf), 0);
    }
    CHECK(found == 1 && done);

    // One interface, an unknown one, and an acknowledgement
    struct nlmsghdr* h = (void*)buf;
    req.h.nlmsg_flags = NLM_F_REQUEST;
    req.i.ifi_index = 1;
    CHECK(nl_talk(fd, &req, sizeof(req), buf, sizeof(buf)) > 0 && h->nlmsg_type == RTM_NEWLINK);
    req.i.ifi_index = 9999;
    CHECK(nl_talk(fd, &req, sizeof(req), buf, sizeof(buf)) > 0 && h->nlmsg_type == NLMSG_ERROR && ((struct nlmsgerr*)NLMSG_DATA(h))->error == -ENODEV);
    CHECK(((struct nlmsgerr*)NLMSG_DATA(h))->msg.nlmsg_seq == 77 && h->nlmsg_len == 16 + 4 + sizeof(req));
    struct nlmsghdr noop = { 16, NLMSG_NOOP, NLM_F_REQUEST | NLM_F_ACK, 5, 0 };
    CHECK(nl_talk(fd, &noop, 16, buf, sizeof(buf)) == 36 && ((struct nlmsgerr*)NLMSG_DATA(h))->error == 0);
    FAILS(recv(fd, buf, 1, MSG_DONTWAIT), EAGAIN);
    CHECK(poll1(fd, POLLIN | POLLOUT) == POLLOUT);
    close(fd);

    fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
    CHECK(fd >= 0);
    struct { struct nlmsghdr h; struct genlmsghdr g; struct nlattr a; char name[8]; } get = {
        { sizeof(get), GENL_ID_CTRL, NLM_F_REQUEST, 1, 0 }, { CTRL_CMD_GETFAMILY, 1, 0 }, { 4 + 7, CTRL_ATTR_FAMILY_NAME }, "nlctrl" };
    CHECK(nl_talk(fd, &get, sizeof(get), buf, sizeof(buf)) > 0 && h->nlmsg_type == GENL_ID_CTRL && ((struct genlmsghdr*)NLMSG_DATA(h))->cmd == CTRL_CMD_NEWFAMILY);
    close(fd);

    // Between processes
    fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_USERSOCK);
    fd2 = socket(AF_NETLINK, SOCK_RAW, NETLINK_USERSOCK);
    struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_pid = getpid() }, from;
    struct sockaddr_nl b = { .nl_family = AF_NETLINK, .nl_pid = getpid() + 1000000 };
    CHECK(!bind(fd, ADDR(a)) && !bind(fd2, ADDR(b)));

    // Only messages that start with an h, and only 4 bytes of them
    struct sock_filter program[] = {
        { BPF_LD | BPF_B | BPF_ABS, 0, 0, 0 }, { BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 'h' }, { BPF_RET | BPF_K, 0, 0, 4 }, { BPF_RET | BPF_K, 0, 0, 0 },
    };
    struct sock_fprog filter = { 4, program };
    CHECK(!setsockopt(fd2, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof(filter)));
    CHECK(sendto(fd, "no", 2, 0, ADDR(b)) == 2 && sendto(fd, "hello", 5, 0, ADDR(b)) > 0);
    CHECK(recv(fd2, buf, sizeof(buf), MSG_DONTWAIT) == 4 && !memcmp(buf, "hell", 4));
    FAILS(recv(fd2, buf, sizeof(buf), MSG_DONTWAIT), EAGAIN);
    filter.len = 1;
    FAILS(setsockopt(fd2, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof(filter)), EINVAL);
    CHECK(!setsockopt(fd2, SOL_SOCKET, SO_DETACH_FILTER, &filter, 4));
    FAILS(setsockopt(fd2, SOL_SOCKET, SO_DETACH_FILTER, &filter, 4), ENOENT);

    CHECK(sendto(fd, "hi there", 8, 0, ADDR(b)) == 8);
    len = sizeof(from);
    CHECK(recvfrom(fd2, buf, 3, MSG_TRUNC, (struct sockaddr*)&from, &len) == 8 && from.nl_pid == a.nl_pid);
    b.nl_pid++;
    FAILS(sendto(fd, "x", 1, 0, ADDR(b)), ECONNREFUSED);
    close(fd); close(fd2);
    FAILS(socket(AF_NETLINK, SOCK_STREAM, 0), ESOCKTNOSUPPORT);
    FAILS(socket(AF_NETLINK, SOCK_RAW, 31), EPROTONOSUPPORT);
}

static void test_eventfd(void) {
    uint64_t value;
    int fd = eventfd(3, EFD_NONBLOCK);

    CHECK(fd >= 0 && poll1(fd, POLLIN | POLLOUT) == (POLLIN | POLLOUT));
    CHECK(read(fd, &value, 8) == 8 && value == 3);
    FAILS(read(fd, &value, 8), EAGAIN);
    FAILS(read(fd, &value, 4), EINVAL);
    value = 5;
    CHECK(write(fd, &value, 8) == 8 && write(fd, &value, 8) == 8);
    CHECK(read(fd, &value, 8) == 8 && value == 10);
    value = -1;
    FAILS(write(fd, &value, 8), EINVAL);
    value = -2;
    CHECK(write(fd, &value, 8) == 8 && poll1(fd, POLLIN | POLLOUT) == POLLIN);
    value = 1;
    FAILS(write(fd, &value, 8), EAGAIN);
    close(fd);

    fd = eventfd(2, EFD_SEMAPHORE);
    CHECK(read(fd, &value, 8) == 8 && value == 1);
    CHECK(read(fd, &value, 8) == 8 && value == 1);
    CHECK(EXITED(CHILD(
        pid_t pid = fork();
        if (!pid) { sleep_ms(20); value = 1; write(fd, &value, 8); _exit(0); }
        CHECK(read(fd, &value, 8) == 8 && value == 1);
        waitpid(pid, NULL, 0);
    ), 0));
    close(fd);
    FAILS(eventfd(0, 0x40000000), EINVAL);
}

static void test_signalfd(void) {
    struct signalfd_siginfo info[4];
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGRTMIN + 3);
    CHECK(!sigprocmask(SIG_BLOCK, &set, NULL));
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    FAILS(read(fd, info, sizeof(info)), EAGAIN);
    FAILS(read(fd, info, 127), EINVAL);
    CHECK(poll1(fd, POLLIN) == 0);

    // Several at once, with what the sender has given
    int ep = epoll_create1(0);
    struct epoll_event event = { EPOLLIN, { .u32 = 5 } };
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event));
    CHECK(epoll_wait(ep, &event, 1, 0) == 0);
    CHECK(!kill(getpid(), SIGUSR1) && !sigqueue(getpid(), SIGRTMIN + 3, (union sigval) { .sival_int = 7 }));
    CHECK(!sigqueue(getpid(), SIGRTMIN + 3, (union sigval) { .sival_int = 8 }));
    CHECK(epoll_wait(ep, &event, 1, 1000) == 1 && poll1(fd, POLLIN) == POLLIN);
    CHECK(read(fd, info, sizeof(info)) == 3 * sizeof(info[0]));
    CHECK(info[0].ssi_signo == SIGUSR1 && info[0].ssi_pid == getpid() && info[0].ssi_code == SI_USER);
    CHECK(info[1].ssi_signo == SIGRTMIN + 3 && info[1].ssi_int == 7 && info[1].ssi_code == SI_QUEUE && info[2].ssi_int == 8);
    CHECK(poll1(fd, POLLIN) == 0 && epoll_wait(ep, &event, 1, 0) == 0);

    pid_t pid = fork();
    if (!pid) { sleep_ms(20); _exit(3); }
    CHECK(epoll_wait(ep, &event, 1, 5000) == 1);
    CHECK(read(fd, info, sizeof(info)) == sizeof(info[0]));
    CHECK(info[0].ssi_signo == SIGCHLD && info[0].ssi_pid == pid && info[0].ssi_status == 3 && info[0].ssi_code == CLD_EXITED);
    waitpid(pid, NULL, 0);
    close(ep);

    // Another set, and waiting in read()
    sigdelset(&set, SIGUSR1);
    CHECK(signalfd(fd, &set, 0) == fd);
    kill(getpid(), SIGUSR1);
    CHECK(poll1(fd, POLLIN) == 0);
    sigaddset(&set, SIGUSR1);
    CHECK(signalfd(fd, &set, 0) == fd && poll1(fd, POLLIN) == POLLIN);
    CHECK(read(fd, info, sizeof(info)) == sizeof(info[0]));
    fcntl(fd, F_SETFL, 0);
    pid_t parent = getpid();
    pid = fork();
    if (!pid) { sleep_ms(20); kill(parent, SIGUSR1); _exit(0); }
    CHECK(read(fd, info, sizeof(info[0])) == sizeof(info[0]) && info[0].ssi_signo == SIGUSR1 && info[0].ssi_pid == pid);
    waitpid(pid, NULL, 0);
    FAILS(signalfd(0, &set, 0), EINVAL);
    FAILS(signalfd(999, &set, 0), EBADF);
    FAILS(signalfd(-1, &set, 1), EINVAL);
    close(fd);
    struct timespec none = { 0 };
    while (sigtimedwait(&set, NULL, &none) > 0) { }
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

static void test_timerfd(void) {
    uint64_t value;
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec it = { { 0, 10000000 }, { 0, 20000000 } }, old;

    CHECK(fd >= 0);
    FAILS(read(fd, &value, 8), EAGAIN);
    CHECK(!timerfd_settime(fd, 0, &it, NULL));
    CHECK(!timerfd_gettime(fd, &old) && old.it_value.tv_nsec > 0 && old.it_value.tv_nsec <= 20000000 && old.it_interval.tv_nsec == 10000000);
    struct pollfd p = { fd, POLLIN, 0 };
    long start = now_ms();
    CHECK(poll(&p, 1, 1000) == 1 && p.revents == POLLIN && now_ms() - start >= 18);
    sleep_ms(35);
    CHECK(read(fd, &value, 8) == 8 && value >= 3);
    it.it_value.tv_nsec = 0;
    CHECK(!timerfd_settime(fd, 0, &it, &old) && old.it_interval.tv_nsec == 10000000);
    sleep_ms(15);
    FAILS(read(fd, &value, 8), EAGAIN);

    // Absolute, in the past
    it = (struct itimerspec) { { 0, 0 }, { 0, 1 } };
    CHECK(!timerfd_settime(fd, TFD_TIMER_ABSTIME, &it, NULL));
    fcntl(fd, F_SETFL, 0);
    CHECK(read(fd, &value, 8) == 8 && value == 1);
    it.it_value.tv_nsec = 1000000000;
    FAILS(timerfd_settime(fd, 0, &it, NULL), EINVAL);
    FAILS(timerfd_settime(0, 0, &old, NULL), EINVAL);
    FAILS(timerfd_create(99, 0), EINVAL);
    close(fd);
}

static void* epoll_writer(void* arg) { sleep_ms(30); write((int)(long)arg, "x", 1); return NULL; }

static void test_epoll(void) {
    struct epoll_event ev, evs[8];
    int p[2], q[2];
    char buf[16];
    int ep = epoll_create1(EPOLL_CLOEXEC);

    CHECK(ep >= 0 && !pipe(p) && !pipe(q));
    ev = (struct epoll_event) { EPOLLIN, { .u64 = 0x1122334455667788 } };
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev));
    FAILS(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev), EEXIST);
    FAILS(epoll_ctl(ep, EPOLL_CTL_MOD, q[0], &ev), ENOENT);
    FAILS(epoll_ctl(ep, EPOLL_CTL_DEL, q[0], NULL), ENOENT);
    FAILS(epoll_ctl(ep, EPOLL_CTL_ADD, ep, &ev), EINVAL);
    FAILS(epoll_ctl(ep, EPOLL_CTL_ADD, 500, &ev), EBADF);
    FAILS(epoll_wait(ep, evs, 0, 0), EINVAL);
    int file = open("ef", O_CREAT | O_RDWR, 0600);
    FAILS(epoll_ctl(ep, EPOLL_CTL_ADD, file, &ev), EPERM);
    close(file); unlink("ef");
    CHECK(epoll_wait(ep, evs, 8, 0) == 0);
    write(p[1], "abc", 3);
    CHECK(epoll_wait(ep, evs, 8, -1) == 1 && evs[0].events == EPOLLIN && evs[0].data.u64 == 0x1122334455667788);
    CHECK(epoll_wait(ep, evs, 8, 0) == 1); // level triggered

    // Edge triggered: once for each write
    ev.events = EPOLLIN | EPOLLET;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev));
    CHECK(epoll_wait(ep, evs, 8, 0) == 1);
    CHECK(epoll_wait(ep, evs, 8, 0) == 0);
    write(p[1], "d", 1);
    CHECK(epoll_wait(ep, evs, 8, 0) == 1);
    CHECK(epoll_wait(ep, evs, 8, 0) == 0);

    ev.events = EPOLLIN | EPOLLONESHOT;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev));
    CHECK(epoll_wait(ep, evs, 8, 0) == 1 && epoll_wait(ep, evs, 8, 0) == 0);
    write(p[1], "e", 1);
    CHECK(epoll_wait(ep, evs, 8, 0) == 0);
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) && epoll_wait(ep, evs, 8, 0) == 1);

    // Nesting, waking up, and closing
    int outer = epoll_create1(0);
    ev = (struct epoll_event) { EPOLLIN, { .fd = 7 } };
    CHECK(!epoll_ctl(outer, EPOLL_CTL_ADD, ep, &ev));
    FAILS(epoll_ctl(ep, EPOLL_CTL_ADD, outer, &ev), ELOOP);
    CHECK(epoll_wait(outer, evs, 8, 0) == 0);
    ev = (struct epoll_event) { EPOLLIN, { .fd = 9 } };
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &ev));
    pthread_t thread;
    pthread_create(&thread, NULL, epoll_writer, (void*)(long)q[1]);
    long start = now_ms();
    CHECK(epoll_wait(outer, evs, 8, 2000) == 1 && evs[0].data.fd == 7 && now_ms() - start >= 20);
    CHECK(epoll_wait(ep, evs, 8, 0) == 1 && evs[0].data.fd == 9);
    pthread_join(thread, NULL);
    CHECK(read(q[0], buf, 16) == 1);
    CHECK(poll1(ep, POLLIN) == 0);
    close(q[1]);
    CHECK(epoll_wait(ep, evs, 8, 0) == 1 && evs[0].events == EPOLLHUP);
    close(q[0]);
    CHECK(epoll_wait(ep, evs, 8, 0) == 0);
    start = now_ms();
    CHECK(epoll_wait(ep, evs, 8, 30) == 0 && now_ms() - start >= 28);
    close(outer);
    close(p[0]); close(p[1]);

    // Sockets: only the state asked for, with errors always
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    ev = (struct epoll_event) { EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, { .fd = 1 } };
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev));
    CHECK(epoll_wait(ep, evs, 8, 0) == 1 && evs[0].events == EPOLLOUT);
    write(sv[1], "x", 1);
    CHECK(epoll_wait(ep, evs, 8, 0) == 1 && evs[0].events == (EPOLLIN | EPOLLOUT));
    close(sv[1]);
    CHECK(epoll_wait(ep, evs, 8, 0) == 1 && evs[0].events == (EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLHUP));
    close(sv[0]);
    close(ep);
    FAILS(epoll_create1(1), EINVAL);
    FAILS(epoll_create(0), EINVAL);
    FAILS(epoll_wait(0, evs, 1, 0), EINVAL);
}

int main(int argc, char** argv) {
    static const struct test tests[] = {
        { "unix_stream", test_unix_stream }, { "unix_dgram", test_unix_dgram }, { "unix_rights", test_unix_rights },
        { "netlink", test_netlink }, { "eventfd", test_eventfd }, { "signalfd", test_signalfd }, { "timerfd", test_timerfd }, { "epoll", test_epoll },
    };

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]), argc, argv);
}
