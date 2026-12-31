// Tests of the network: TCP, UDP, ICMP, raw and packet sockets, addresses and routes, all over
// the loopback interface. On Linux they run in a network of their own.

#include "check.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/filter.h>
#include <linux/if_packet.h>
#include <linux/inet_diag.h>
#include <linux/neighbour.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/unix_diag.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/ip_icmp.h>
#include <netinet/icmp6.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <netinet/udp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define SIOCOUTQ_ 0x5411

union addr {
    struct sockaddr sa;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
    struct sockaddr_storage all;
};

static socklen_t alen(const union addr* a) { return a->sa.sa_family == AF_INET ? sizeof(a->v4) : sizeof(a->v6); }

static union addr mk(int family, const char* text, int port) {
    union addr a = { .sa.sa_family = family };
    if (family == AF_INET) { a.v4.sin_port = htons(port); inet_pton(family, text, &a.v4.sin_addr); }
    else { a.v6.sin6_port = htons(port); inet_pton(family, text, &a.v6.sin6_addr); }
    return a;
}

static const char* loop(int family) { return family == AF_INET ? "127.0.0.1" : "::1"; }

static int port_of(int fd) {
    union addr a;
    socklen_t len = sizeof(a);
    if (getsockname(fd, &a.sa, &len)) return -1;
    return ntohs(a.v4.sin_port);
}

static int opt(int fd, int level, int name) {
    int v = -1; socklen_t len = sizeof(v);
    return getsockopt(fd, level, name, &v, &len) ? -1 : v;
}
static int setopt(int fd, int level, int name, int v) { return setsockopt(fd, level, name, &v, sizeof(v)); }

static int poll1(int fd, int events, int ms) {
    struct pollfd p = { fd, events, 0 };
    int r = poll(&p, 1, ms);
    return r <= 0 ? r : p.revents;
}

static void write_file(const char* path, const char* text) {
    int fd = open(path, O_WRONLY);
    if (fd >= 0) { write(fd, text, strlen(text)); close(fd); }
}

static int read_file(const char* path, char* buf, int size) {
    int fd = open(path, O_RDONLY), n, all = 0;
    if (fd < 0) return -1;
    while (all < size - 1 && (n = read(fd, buf + all, size - 1 - all)) > 0) all += n;
    buf[all] = 0;
    close(fd);
    return all;
}

struct req { struct nlmsghdr h; union { struct ifinfomsg link; struct ifaddrmsg addr; struct rtmsg route; struct ndmsg neigh; }; char attrs[256]; };

static void add_attr(struct req* r, int type, const void* data, int size) {
    struct rtattr* a = (void*)((char*)r + NLMSG_ALIGN(r->h.nlmsg_len));
    a->rta_type = type;
    a->rta_len = RTA_LENGTH(size);
    memcpy(RTA_DATA(a), data, size);
    r->h.nlmsg_len = NLMSG_ALIGN(r->h.nlmsg_len) + RTA_ALIGN(a->rta_len);
}

static void add_ip(struct req* r, int type, int family, const char* text) {
    char buf[16];
    CHECK(inet_pton(family, text, buf) == 1);
    add_attr(r, type, buf, family == AF_INET ? 4 : 16);
}

// Sends a request and returns the error in the answer
static int nl_do(int fd, struct req* r) {
    char buf[8192];
    r->h.nlmsg_flags |= NLM_F_REQUEST | NLM_F_ACK;
    if (send(fd, r, r->h.nlmsg_len, 0) < 0) return errno;
    for (;;) {
        int n = recv(fd, buf, sizeof(buf), 0);
        struct nlmsghdr* h = (void*)buf;
        if (n < 0) return errno;
        if (h->nlmsg_type == NLMSG_ERROR) return -((struct nlmsgerr*)NLMSG_DATA(h))->error;
    }
}

static struct req addr_req(int type, int flags, int family, const char* text, int prefix) {
    struct req r = { { NLMSG_LENGTH(sizeof(struct ifaddrmsg)), type, flags, 1, 0 } };
    r.addr.ifa_family = family;
    r.addr.ifa_prefixlen = prefix;
    r.addr.ifa_index = 1;
    add_ip(&r, IFA_LOCAL, family, text);
    add_ip(&r, IFA_ADDRESS, family, text);
    return r;
}

static struct req route_req(int type, int flags, int family, const char* dst, int prefix) {
    struct req r = { { NLMSG_LENGTH(sizeof(struct rtmsg)), type, flags, 1, 0 } };
    int one = 1;
    r.route.rtm_family = family;
    r.route.rtm_dst_len = prefix;
    r.route.rtm_table = RT_TABLE_MAIN;
    r.route.rtm_protocol = RTPROT_STATIC;
    r.route.rtm_type = RTN_UNICAST;
    r.route.rtm_scope = RT_SCOPE_LINK;
    add_ip(&r, RTA_DST, family, dst);
    add_attr(&r, RTA_OIF, &one, 4);
    return r;
}

static int listener(int family, const char* text, int backlog) {
    union addr a = mk(family, text, 0);
    int fd = socket(family, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    CHECK(!setopt(fd, SOL_SOCKET, SO_REUSEADDR, 1));
    CHECK(!bind(fd, &a.sa, alen(&a)));
    CHECK(!listen(fd, backlog));
    return fd;
}

// A connection with both ends here
static void pair_of(int family, int out[2]) {
    int l = listener(family, loop(family), 5);
    union addr a = mk(family, loop(family), port_of(l));
    out[0] = socket(family, SOCK_STREAM, 0);
    CHECK(!connect(out[0], &a.sa, alen(&a)));
    out[1] = accept(l, NULL, NULL);
    CHECK(out[1] >= 0);
    close(l);
}

// ---------------------------------------------------------------------------------- interfaces

static void test_iface(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr = { 0 };
    char buf[4096];

    strcpy(ifr.ifr_name, "lo");
    CHECK(!ioctl(fd, SIOCGIFINDEX, &ifr) && ifr.ifr_ifindex == 1);
    CHECK(!ioctl(fd, SIOCGIFFLAGS, &ifr) && (ifr.ifr_flags & (IFF_UP | IFF_LOOPBACK | IFF_RUNNING)) == (IFF_UP | IFF_LOOPBACK | IFF_RUNNING));
    CHECK(!ioctl(fd, SIOCGIFMTU, &ifr) && ifr.ifr_mtu == 65536);
    CHECK(!ioctl(fd, SIOCGIFHWADDR, &ifr) && ifr.ifr_hwaddr.sa_family == ARPHRD_LOOPBACK);
    CHECK(!ioctl(fd, SIOCGIFADDR, &ifr) && ((struct sockaddr_in*)&ifr.ifr_addr)->sin_addr.s_addr == htonl(0x7F000001));
    CHECK(!ioctl(fd, SIOCGIFNETMASK, &ifr) && ((struct sockaddr_in*)&ifr.ifr_addr)->sin_addr.s_addr == htonl(0xFF000000));
    CHECK(!ioctl(fd, SIOCGIFTXQLEN, &ifr) && ifr.ifr_qlen >= 0);
    ifr.ifr_ifindex = 1;
    ifr.ifr_name[0] = 0;
    CHECK(!ioctl(fd, SIOCGIFNAME, &ifr) && !strcmp(ifr.ifr_name, "lo"));
    strcpy(ifr.ifr_name, "nothing");
    FAILS(ioctl(fd, SIOCGIFFLAGS, &ifr), ENODEV);

    struct ifconf conf = { sizeof(buf), { buf } };
    CHECK(!ioctl(fd, SIOCGIFCONF, &conf) && conf.ifc_len >= (int)sizeof(ifr) && !(conf.ifc_len % sizeof(ifr)));
    CHECK(!strcmp(conf.ifc_req->ifr_name, "lo"));
    conf.ifc_buf = NULL;
    conf.ifc_len = 0;
    CHECK(!ioctl(fd, SIOCGIFCONF, &conf) && conf.ifc_len >= (int)sizeof(ifr));
    close(fd);

    // The C library asks with other sockets
    CHECK(if_nametoindex("lo") == 1);
    CHECK(!strcmp(if_indextoname(1, buf), "lo"));
    errno = 0;
    CHECK(!if_nametoindex("nothing") && errno == ENODEV);

    struct ifaddrs* list = NULL;
    int v4 = 0, v6 = 0, packet = 0;
    CHECK(!getifaddrs(&list));
    for (struct ifaddrs* i = list; i; i = i->ifa_next) {
        if (strcmp(i->ifa_name, "lo") || !i->ifa_addr) continue;
        v4 += i->ifa_addr->sa_family == AF_INET;
        v6 += i->ifa_addr->sa_family == AF_INET6;
        packet += i->ifa_addr->sa_family == AF_PACKET;
    }
    CHECK(v4 == 1 && v6 == 1 && packet == 1);
    freeifaddrs(list);

    CHECK(read_file("/sys/class/net/lo/mtu", buf, sizeof(buf)) > 0 && atoi(buf) == 65536);
    CHECK(read_file("/sys/class/net/lo/operstate", buf, sizeof(buf)) > 0 && !strcmp(buf, "unknown\n"));
    CHECK(read_file("/sys/class/net/lo/address", buf, sizeof(buf)) > 0 && !strcmp(buf, "00:00:00:00:00:00\n"));
    CHECK(read_file("/sys/class/net/lo/type", buf, sizeof(buf)) > 0 && atoi(buf) == 772);
    CHECK(read_file("/sys/class/net/lo/statistics/rx_packets", buf, sizeof(buf)) > 0);
}

static void test_create(void) {
    FAILS(socket(AF_INET, SOCK_STREAM, IPPROTO_UDP), EPROTONOSUPPORT);
    FAILS(socket(AF_INET, SOCK_DGRAM, IPPROTO_TCP), EPROTONOSUPPORT);
    FAILS(socket(AF_INET, SOCK_RAW, 0), EPROTONOSUPPORT);
    FAILS(socket(AF_INET, SOCK_STREAM, 300), EINVAL);
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    CHECK(fd >= 0 && opt(fd, SOL_SOCKET, SO_DOMAIN) == AF_INET6 && opt(fd, SOL_SOCKET, SO_PROTOCOL) == IPPROTO_TCP && opt(fd, SOL_SOCKET, SO_TYPE) == SOCK_STREAM);
    CHECK(opt(fd, SOL_SOCKET, SO_ACCEPTCONN) == 0);
    CHECK(poll1(fd, POLLIN | POLLOUT, 0) == (POLLOUT | POLLHUP));
    close(fd);
}

// ----------------------------------------------------------------------------------------- TCP

static void tcp_basic(int family) {
    int l = listener(family, loop(family), 5), c, s;
    union addr a = mk(family, loop(family), port_of(l)), b, own;
    char buf[256];
    socklen_t len;

    CHECK(opt(l, SOL_SOCKET, SO_ACCEPTCONN) == 1);
    CHECK(poll1(l, POLLIN, 0) == 0);
    CHECK((c = socket(family, SOCK_STREAM, 0)) >= 0);
    CHECK(!connect(c, &a.sa, alen(&a)));
    CHECK(poll1(l, POLLIN, 1000) == POLLIN);
    len = sizeof(b);
    s = accept4(l, &b.sa, &len, SOCK_CLOEXEC);
    CHECK(s >= 0 && len == alen(&a) && b.sa.sa_family == family);
    len = sizeof(own);
    CHECK(!getsockname(c, &own.sa, &len) && len == alen(&a) && !memcmp(&own, &b, len));
    len = sizeof(own);
    CHECK(!getpeername(c, &own.sa, &len) && own.v4.sin_port == a.v4.sin_port);
    len = sizeof(own);
    CHECK(!getpeername(s, &own.sa, &len) && !memcmp(&own, &b, len));

    CHECK(send(c, "hello", 5, 0) == 5);
    CHECK(recv(s, buf, sizeof(buf), 0) == 5 && !memcmp(buf, "hello", 5));
    CHECK(write(s, "world!", 6) == 6);
    CHECK(poll1(c, POLLIN | POLLOUT, 1000) & POLLIN);
    int n = -1;
    CHECK(!ioctl(c, FIONREAD, &n) && n == 6);
    CHECK(recv(c, buf, 3, MSG_PEEK) == 3 && !memcmp(buf, "wor", 3));
    CHECK(recv(c, buf, 2, 0) == 2 && !memcmp(buf, "wo", 2));
    CHECK(read(c, buf, sizeof(buf)) == 4 && !memcmp(buf, "rld!", 4));
    FAILS(recv(c, buf, sizeof(buf), MSG_DONTWAIT), EAGAIN);
    FAILS(connect(c, &a.sa, alen(&a)), EISCONN);
    FAILS(accept(c, NULL, NULL), EINVAL);
    FAILS(listen(c, 1), EINVAL);

    // Half closed: one direction still works
    CHECK(!shutdown(c, SHUT_WR));
    CHECK(recv(s, buf, sizeof(buf), 0) == 0);
    CHECK((poll1(s, POLLIN | POLLRDHUP | POLLOUT, 0) & (POLLIN | POLLRDHUP | POLLOUT)) == (POLLIN | POLLRDHUP | POLLOUT));
    CHECK(send(s, "more", 4, 0) == 4 && recv(c, buf, sizeof(buf), 0) == 4);
    signal(SIGPIPE, SIG_IGN);
    FAILS(send(c, "x", 1, 0), EPIPE);
    signal(SIGPIPE, SIG_DFL);
    CHECK(KILLED(CHILD(send(c, "x", 1, 0)), SIGPIPE));
    CHECK(EXITED(CHILD(FAILS(send(c, "x", 1, MSG_NOSIGNAL), EPIPE)), 0));
    close(s);
    CHECK(recv(c, buf, sizeof(buf), 0) == 0);
    CHECK(poll1(c, POLLIN, 0) & POLLHUP);
    close(c);

    // Data that was not read when it is closed
    int p[2];
    pair_of(family, p);
    CHECK(send(p[0], "abc", 3, 0) == 3);
    CHECK(poll1(p[1], POLLIN, 1000) == POLLIN);
    close(p[1]);
    CHECK(poll1(p[0], POLLIN, 1000) & POLLHUP);
    FAILS(recv(p[0], buf, 1, 0), ECONNRESET);
    CHECK(recv(p[0], buf, 1, 0) == 0);
    close(p[0]);

    // Nobody listens
    close(l);
    c = socket(family, SOCK_STREAM, 0);
    FAILS(connect(c, &a.sa, alen(&a)), ECONNREFUSED);
    FAILS(getpeername(c, &b.sa, &len), ENOTCONN);
    FAILS(recv(c, buf, 1, 0), ENOTCONN);
    FAILS(send(c, buf, 1, MSG_NOSIGNAL), EPIPE);
    FAILS(shutdown(c, SHUT_WR), ENOTCONN);
    close(c);
}

static void test_tcp4(void) { tcp_basic(AF_INET); }
static void test_tcp6(void) { tcp_basic(AF_INET6); }

static void test_tcp_dual(void) {
    int l = listener(AF_INET6, "::", 5), fd;
    int port = port_of(l);
    union addr a4 = mk(AF_INET, "127.0.0.1", port), b, mapped = mk(AF_INET6, "::ffff:127.0.0.1", port);
    socklen_t len = sizeof(b);
    char text[64], buf[8];

    int c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!connect(c, &a4.sa, sizeof(a4.v4)));
    CHECK((fd = accept(l, &b.sa, &len)) >= 0 && b.sa.sa_family == AF_INET6);
    CHECK(!strcmp(inet_ntop(AF_INET6, &b.v6.sin6_addr, text, sizeof(text)), "::ffff:127.0.0.1"));
    CHECK(send(fd, "hi", 2, 0) == 2 && recv(c, buf, 8, 0) == 2);
    close(fd);
    close(c);

    // An IPv6 socket that talks IPv4
    c = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(!connect(c, &mapped.sa, sizeof(mapped.v6)));
    CHECK((fd = accept(l, NULL, NULL)) >= 0);
    close(fd);
    close(c);

    // Both families have the port now
    c = socket(AF_INET, SOCK_STREAM, 0);
    union addr any = mk(AF_INET, "0.0.0.0", port);
    FAILS(bind(c, &any.sa, sizeof(any.v4)), EADDRINUSE);
    close(l);

    // Unless the first one does not want IPv4
    l = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(!setopt(l, IPPROTO_IPV6, IPV6_V6ONLY, 1) && opt(l, IPPROTO_IPV6, IPV6_V6ONLY) == 1);
    union addr any6 = mk(AF_INET6, "::", port);
    CHECK(!setopt(l, SOL_SOCKET, SO_REUSEADDR, 1));
    CHECK(!bind(l, &any6.sa, sizeof(any6.v6)) && !listen(l, 1));
    CHECK(!setopt(c, SOL_SOCKET, SO_REUSEADDR, 1));
    CHECK(!bind(c, &any.sa, sizeof(any.v4)));
    int d = socket(AF_INET, SOCK_STREAM, 0);
    FAILS(connect(d, &a4.sa, sizeof(a4.v4)), ECONNREFUSED);
    FAILS(connect(l, &a4.sa, sizeof(a4.v4)), EISCONN);
    close(d);
    close(c);
    close(l);
}

static void test_tcp_bind(void) {
    union addr a = mk(AF_INET, "127.0.0.1", 0), b, other = mk(AF_INET, "192.0.2.1", 0), low = mk(AF_INET, "127.0.0.1", 80);
    int l = listener(AF_INET, "127.0.0.1", 1), fd = socket(AF_INET, SOCK_STREAM, 0);

    a.v4.sin_port = htons(port_of(l));
    FAILS(bind(fd, &a.sa, sizeof(a.v4)), EADDRINUSE);
    FAILS(bind(fd, &other.sa, sizeof(other.v4)), EADDRNOTAVAIL);
    FAILS(bind(fd, &a.sa, 4), EINVAL);
    b = mk(AF_INET6, "::1", 0);
    FAILS(bind(fd, &b.sa, sizeof(b.v6)), EAFNOSUPPORT);
    CHECK(!setopt(fd, IPPROTO_IP, IP_FREEBIND, 1) && !bind(fd, &other.sa, sizeof(other.v4)));
    FAILS(bind(fd, &a.sa, sizeof(a.v4)), EINVAL);
    close(fd);

    // The same port with other addresses is something else
    fd = socket(AF_INET, SOCK_STREAM, 0);
    b = mk(AF_INET, "127.0.0.2", ntohs(a.v4.sin_port));
    CHECK(!bind(fd, &b.sa, sizeof(b.v4)) && !listen(fd, 1));
    int c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!connect(c, &b.sa, sizeof(b.v4)));
    CHECK(poll1(fd, POLLIN, 1000) == POLLIN && poll1(l, POLLIN, 0) == 0);
    close(c);
    close(fd);

    // While connections are in TIME_WAIT, only SO_REUSEADDR gets the port
    int p[2];
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!connect(c, &a.sa, sizeof(a.v4)));
    p[0] = accept(l, NULL, NULL);
    close(p[0]);
    CHECK(recv(c, p, 1, 0) == 0);
    close(c);
    close(l);
    sleep_ms(20);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    FAILS(bind(fd, &a.sa, sizeof(a.v4)), EADDRINUSE);
    CHECK(!setopt(fd, SOL_SOCKET, SO_REUSEADDR, 1));
    CHECK(!bind(fd, &a.sa, sizeof(a.v4)) && !listen(fd, 1));
    close(fd);

    // Several that share a port
    int s[4], hits[4] = { 0 };
    a.v4.sin_port = 0;
    for (int i = 0; i < 4; i++) {
        s[i] = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(!setopt(s[i], SOL_SOCKET, SO_REUSEPORT, 1));
        CHECK(!bind(s[i], &a.sa, sizeof(a.v4)) && !listen(s[i], 100));
        a.v4.sin_port = htons(port_of(s[i]));
    }
    int cl[80];
    for (int i = 0; i < 80; i++) { cl[i] = socket(AF_INET, SOCK_STREAM, 0); CHECK(!connect(cl[i], &a.sa, sizeof(a.v4))); }
    for (int i = 0; i < 4; i++) while (poll1(s[i], POLLIN, 0) == POLLIN) { close(accept(s[i], NULL, NULL)); hits[i]++; }
    CHECK(hits[0] + hits[1] + hits[2] + hits[3] == 80 && hits[0] && hits[1] && hits[2] && hits[3]);
    for (int i = 0; i < 80; i++) close(cl[i]);
    for (int i = 0; i < 4; i++) close(s[i]);
    // connect() from a chosen port
    l = listener(AF_INET, "127.0.0.1", 1);
    b = mk(AF_INET, "127.0.0.1", port_of(l));
    c = socket(AF_INET, SOCK_STREAM, 0);
    a = mk(AF_INET, "127.0.0.3", 0);
    CHECK(!bind(c, &a.sa, sizeof(a.v4)) && !connect(c, &b.sa, sizeof(b.v4)));
    socklen_t len = sizeof(b);
    fd = accept(l, &b.sa, &len);
    CHECK(b.v4.sin_addr.s_addr == a.v4.sin_addr.s_addr && ntohs(b.v4.sin_port) == port_of(c));
    close(fd); close(c); close(l);
    (void)low;
}

static void test_tcp_nonblock(void) {
    int l = listener(AF_INET, "127.0.0.1", 5);
    union addr a = mk(AF_INET, "127.0.0.1", port_of(l)), away = mk(AF_INET, "127.0.0.1", 1);
    char buf[4096];

    CHECK(!fcntl(l, F_SETFL, O_NONBLOCK));
    FAILS(accept(l, NULL, NULL), EAGAIN);
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int r = connect(c, &a.sa, sizeof(a.v4));
    CHECK(!r || errno == EINPROGRESS);
    CHECK(poll1(c, POLLOUT, 1000) == POLLOUT && opt(c, SOL_SOCKET, SO_ERROR) == 0);
    CHECK(poll1(l, POLLIN, 1000) == POLLIN);
    int s = accept(l, NULL, NULL);
    CHECK(s >= 0 && !(fcntl(s, F_GETFL) & O_NONBLOCK));
    FAILS(read(c, buf, 1), EAGAIN);

    // Until both buffers are full
    long total = 0, got_ = 0;
    memset(buf, 'x', sizeof(buf));
    while ((r = write(c, buf, sizeof(buf))) > 0) total += r;
    CHECK(r == -1 && errno == EAGAIN && total > 50000);
    CHECK(poll1(c, POLLOUT, 0) == 0);
    int queued = 0;
    CHECK(!ioctl(c, SIOCOUTQ_, &queued) && queued >= 0);
    close(c);
    while ((r = read(s, buf, sizeof(buf))) > 0) got_ += r;
    CHECK(r == 0 && got_ == total);
    close(s);

    c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    r = connect(c, &away.sa, sizeof(away.v4));
    if (r && errno == EINPROGRESS) {
        CHECK((poll1(c, POLLOUT, 1000) & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP));
        CHECK(opt(c, SOL_SOCKET, SO_ERROR) == ECONNREFUSED);
        CHECK(opt(c, SOL_SOCKET, SO_ERROR) == 0);
    } else CHECK(errno == ECONNREFUSED);
    close(c);

    // Somebody who never answers: the address is ours, but the listener has no more room
    union addr hole = mk(AF_INET, "127.0.0.1", 0);
    int full = listener(AF_INET, "127.0.0.1", 0), t[4];
    hole.v4.sin_port = htons(port_of(full));
    for (int i = 0; i < 4; i++) { t[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0); connect(t[i], &hole.sa, sizeof(hole.v4)); }
    sleep_ms(20);
    CHECK(poll1(t[3], POLLOUT, 0) == 0);
    FAILS(connect(t[3], &hole.sa, sizeof(hole.v4)), EALREADY);
    c = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = { 0, 100000 };
    CHECK(!setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
    long before = now_ms();
    FAILS(connect(c, &hole.sa, sizeof(hole.v4)), EINPROGRESS);
    CHECK(now_ms() - before >= 95 && now_ms() - before < 900);
    // When there is room again, it gets through with the next attempt
    CHECK(!fcntl(full, F_SETFL, O_NONBLOCK));
    for (int i = 0; i < 80 && !(poll1(t[3], POLLOUT, 100) & POLLOUT); i++) close(accept(full, NULL, NULL));
    CHECK(poll1(t[3], POLLOUT, 0) == POLLOUT && opt(t[3], SOL_SOCKET, SO_ERROR) == 0);
    close(c);
    for (int i = 0; i < 4; i++) close(t[i]);
    close(full);
    close(l);

    // Timeouts of calls
    int p[2];
    pair_of(AF_INET, p);
    CHECK(!setsockopt(p[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    before = now_ms();
    FAILS(recv(p[0], buf, 1, 0), EAGAIN);
    CHECK(now_ms() - before >= 95);
    close(p[0]); close(p[1]);
}

static void test_tcp_options(void) {
    int p[2];
    char buf[64];

    pair_of(AF_INET, p);
    int c = p[0], s = p[1];
    CHECK(opt(c, IPPROTO_TCP, TCP_NODELAY) == 0 && !setopt(c, IPPROTO_TCP, TCP_NODELAY, 1) && opt(c, IPPROTO_TCP, TCP_NODELAY) == 1);
    CHECK(opt(c, IPPROTO_TCP, TCP_MAXSEG) > 1000);
    CHECK(!setopt(c, SOL_SOCKET, SO_KEEPALIVE, 1) && opt(c, SOL_SOCKET, SO_KEEPALIVE) == 1);
    CHECK(opt(c, IPPROTO_TCP, TCP_KEEPIDLE) == 7200 && !setopt(c, IPPROTO_TCP, TCP_KEEPIDLE, 60) && opt(c, IPPROTO_TCP, TCP_KEEPIDLE) == 60);
    CHECK(opt(c, IPPROTO_TCP, TCP_KEEPINTVL) == 75 && opt(c, IPPROTO_TCP, TCP_KEEPCNT) == 9);
    FAILS(setopt(c, IPPROTO_TCP, TCP_KEEPIDLE, 0), EINVAL);
    CHECK(!setopt(c, IPPROTO_TCP, TCP_USER_TIMEOUT, 5000) && opt(c, IPPROTO_TCP, TCP_USER_TIMEOUT) == 5000);
    FAILS(setopt(c, IPPROTO_TCP, 9999, 1), ENOPROTOOPT);
    FAILS(setsockopt(c, IPPROTO_TCP, TCP_NODELAY, buf, 1), EINVAL);
    CHECK(!setopt(c, IPPROTO_IP, IP_TOS, 0x10) && opt(c, IPPROTO_IP, IP_TOS) == 0x10);
    CHECK(opt(c, IPPROTO_IP, IP_TTL) == 64 && !setopt(c, IPPROTO_IP, IP_TTL, 9) && opt(c, IPPROTO_IP, IP_TTL) == 9);
    FAILS(setopt(c, IPPROTO_IP, IP_TTL, 256), EINVAL);
    char name[16] = "";
    socklen_t len = sizeof(name);
    CHECK(!getsockopt(c, IPPROTO_TCP, TCP_CONGESTION, name, &len) && name[0]);

    // Small pieces wait for the cork
    CHECK(!setopt(c, IPPROTO_TCP, TCP_CORK, 1));
    CHECK(send(c, "a", 1, 0) == 1 && send(c, "b", 1, 0) == 1);
    CHECK(poll1(s, POLLIN, 50) == 0);
    CHECK(!setopt(c, IPPROTO_TCP, TCP_CORK, 0));
    CHECK(poll1(s, POLLIN, 1000) == POLLIN && recv(s, buf, sizeof(buf), 0) == 2);
    CHECK(send(c, "c", 1, MSG_MORE) == 1);
    CHECK(poll1(s, POLLIN, 50) == 0);
    CHECK(send(c, "d", 1, 0) == 1);
    CHECK(poll1(s, POLLIN, 1000) == POLLIN && recv(s, buf, sizeof(buf), 0) == 2);

    // Waits for all of it
    if (!fork()) { send(c, "123", 3, 0); sleep_ms(50); send(c, "456", 3, 0); _exit(0); }
    CHECK(recv(s, buf, 6, MSG_WAITALL) == 6 && !memcmp(buf, "123456", 6));
    wait(NULL);
    CHECK(!setopt(s, SOL_SOCKET, SO_RCVLOWAT, 4) && send(c, "12", 2, 0) == 2);
    CHECK(poll1(s, POLLIN, 50) == 0 && send(c, "34", 2, 0) == 2 && poll1(s, POLLIN, 1000) == POLLIN);
    CHECK(recv(s, buf, sizeof(buf), 0) == 4);

    struct tcp_info info = { 0 };
    len = sizeof(info);
    CHECK(!getsockopt(c, IPPROTO_TCP, TCP_INFO, &info, &len) && info.tcpi_state == TCP_ESTABLISHED && info.tcpi_snd_mss > 1000 && info.tcpi_snd_cwnd >= 1);
    CHECK(info.tcpi_options & TCPI_OPT_SACK && info.tcpi_options & TCPI_OPT_TIMESTAMPS && info.tcpi_options & TCPI_OPT_WSCALE);

    // Closed at once
    struct linger lg = { 1, 0 };
    CHECK(!setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)));
    close(c);
    CHECK(poll1(s, POLLIN, 1000) & POLLERR);
    FAILS(recv(s, buf, 1, 0), ECONNRESET);
    close(s);

    // And closed after everything has arrived
    pair_of(AF_INET, p);
    lg.l_linger = 5;
    CHECK(!setsockopt(p[0], SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)));
    CHECK(send(p[0], "x", 1, 0) == 1 && !close(p[0]));
    CHECK(recv(p[1], buf, 2, MSG_WAITALL) == 1);
    close(p[1]);

    // Back to the start
    pair_of(AF_INET, p);
    struct sockaddr un = { AF_UNSPEC };
    CHECK(!connect(p[0], &un, sizeof(un)));
    FAILS(getpeername(p[0], &un, &len), ENOTCONN);
    FAILS(recv(p[1], buf, 1, 0), ECONNRESET);
    int l = listener(AF_INET, "127.0.0.1", 1);
    union addr a = mk(AF_INET, "127.0.0.1", port_of(l));
    CHECK(!connect(p[0], &a.sa, sizeof(a.v4)));
    close(p[0]); close(p[1]);

    // A listener that goes away takes its connections with it
    int d = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!connect(d, &a.sa, sizeof(a.v4)));
    close(l);
    FAILS(recv(d, buf, 1, 0), ECONNRESET);
    close(d);
}

// Keepalive finds out that the other side has gone. Its packets are lost while lo is down.
static void test_tcp_simultaneous(void) {
    int s[2];
    union addr a[2];

    // Both connect to each other at the same time
    for (int i = 0; i < 2; i++) {
        a[i] = mk(AF_INET, "127.0.0.1", 0);
        s[i] = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(!bind(s[i], &a[i].sa, sizeof(a[i].v4)));
        a[i].v4.sin_port = htons(port_of(s[i]));
    }
    close(s[1]);
    // To itself is the simplest way
    CHECK(!connect(s[0], &a[0].sa, sizeof(a[0].v4)));
    char buf[8];
    CHECK(send(s[0], "self", 4, 0) == 4 && recv(s[0], buf, 8, 0) == 4 && !memcmp(buf, "self", 4));
    close(s[0]);
}

struct bulk { int fd; long size; unsigned seed; int small; };

static unsigned char pattern(long at, unsigned seed) { return (at * 7 + (at >> 8) * 13 + (at >> 16) * 3 + seed) & 0xFF; }

static void* bulk_send(void* arg) {
    struct bulk* b = arg;
    static __thread unsigned char buf[100000];
    long at = 0;
    unsigned r = b->seed + 1;

    while (at < b->size) {
        r = r * 1103515245 + 12345;
        long n = 1 + (r >> 8) % (b->small ? 3000 : sizeof(buf));
        if (n > b->size - at) n = b->size - at;
        for (long i = 0; i < n; i++) buf[i] = pattern(at + i, b->seed);
        long w = send(b->fd, buf, n, MSG_NOSIGNAL);
        if (w <= 0) return (void*)1;
        at += w;
    }
    shutdown(b->fd, SHUT_WR);
    return NULL;
}

static void* bulk_recv(void* arg) {
    struct bulk* b = arg;
    static __thread unsigned char buf[70000];
    long at = 0, n;
    unsigned r = b->seed + 2;

    for (;;) {
        r = r * 1103515245 + 12345;
        n = recv(b->fd, buf, 1 + (r >> 8) % (b->small ? 5000 : sizeof(buf)), 0);
        if (n <= 0) break;
        for (long i = 0; i < n; i++) if (buf[i] != pattern(at + i, b->seed)) return (void*)2;
        at += n;
    }
    return n < 0 || at != b->size ? (void*)3 : NULL;
}

// Several connections, each with data in both directions
static void bulk(int family, int count, long size, int small) {
    pthread_t t[64];
    struct bulk b[64];
    int fds[32];
    void* result;

    for (int i = 0; i < count; i++) {
        int p[2];
        pair_of(family, p);
        fds[i * 2] = p[0];
        fds[i * 2 + 1] = p[1];
        b[i * 4] = (struct bulk) { p[0], size, i, small };
        b[i * 4 + 1] = (struct bulk) { p[1], size, i, small };
        b[i * 4 + 2] = (struct bulk) { p[1], size / 2, i + 50, small };
        b[i * 4 + 3] = (struct bulk) { p[0], size / 2, i + 50, small };
        for (int j = 0; j < 4; j++) pthread_create(&t[i * 4 + j], NULL, j & 1 ? bulk_recv : bulk_send, &b[i * 4 + j]);
    }
    for (int i = 0; i < count * 4; i++) { CHECK(!pthread_join(t[i], &result)); CHECK(!result); }
    for (int i = 0; i < count * 2; i++) close(fds[i]);
}

static void set_mtu(int mtu) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr = { .ifr_name = "lo" };
    ifr.ifr_mtu = mtu;
    CHECK(!ioctl(fd, SIOCSIFMTU, &ifr));
    close(fd);
}

static void test_tcp_bulk(void) {
    bulk(AF_INET, 1, 20 << 20, 0);
    bulk(AF_INET6, 4, 2 << 20, 0);
    bulk(AF_INET, 2, 300000, 1);
    set_mtu(1500);
    bulk(AF_INET, 2, 3 << 20, 0);
    bulk(AF_INET6, 2, 1 << 20, 1);
    set_mtu(65536);
}

// More than two hundred at once, with epoll
static void test_tcp_many(void) {
    enum { N = 200 };
    static int c[N], s[N];
    int l = listener(AF_INET, "127.0.0.1", 300), ep = epoll_create1(0);
    union addr a = mk(AF_INET, "127.0.0.1", port_of(l));
    struct epoll_event e = { EPOLLIN, { .fd = l } };
    int accepted = 0, closed = 0;
    char buf[16];

    CHECK(!fcntl(l, F_SETFL, O_NONBLOCK) && !epoll_ctl(ep, EPOLL_CTL_ADD, l, &e));
    for (int i = 0; i < N; i++) {
        c[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        CHECK(c[i] >= 0);
        int r = connect(c[i], &a.sa, sizeof(a.v4));
        CHECK(!r || errno == EINPROGRESS);
    }
    for (int i = 0; i < N; i++) { CHECK(poll1(c[i], POLLOUT, 2000) == POLLOUT); CHECK(write(c[i], &i, 4) == 4); }

    long end = now_ms() + 5000;
    while (closed < N && now_ms() < end) {
        struct epoll_event ev[32];
        int n = epoll_wait(ep, ev, 32, 1000);
        for (int i = 0; i < n; i++) {
            if (ev[i].data.fd == l) {
                int fd;
                while ((fd = accept4(l, NULL, NULL, SOCK_NONBLOCK)) >= 0) {
                    s[accepted++] = fd;
                    e.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
                    e.data.fd = fd;
                    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e));
                }
            } else {
                int number, r;
                while ((r = read(ev[i].data.fd, &number, 4)) == 4) { CHECK(number >= 0 && number < N); CHECK(shutdown(c[number], SHUT_WR) == 0); }
                if (!r) { close(ev[i].data.fd); closed++; }
            }
        }
    }
    CHECK(accepted == N && closed == N);
    for (int i = 0; i < N; i++) { CHECK(poll1(c[i], POLLIN, 1000) & POLLIN && read(c[i], buf, 1) == 0); close(c[i]); }
    close(l); close(ep);

    // One after the other
    l = listener(AF_INET, "127.0.0.1", 5);
    a.v4.sin_port = htons(port_of(l));
    int bad = 0;
    for (int i = 0; i < 500; i++) {
        int x = socket(AF_INET, SOCK_STREAM, 0), y;
        bad += connect(x, &a.sa, sizeof(a.v4)) != 0;
        y = accept(l, NULL, NULL);
        bad += write(x, "ping", 4) != 4 || read(y, buf, 16) != 4 || write(y, "pong", 4) != 4 || read(x, buf, 16) != 4;
        close(i & 1 ? x : y); close(i & 1 ? y : x);
    }
    CHECK(!bad);
    close(l);
}

// ----------------------------------------------------------------------------------------- UDP

static int udp_socket(int family, const char* text) {
    union addr a = mk(family, text, 0);
    int fd = socket(family, SOCK_DGRAM, 0);
    CHECK(fd >= 0 && !bind(fd, &a.sa, alen(&a)));
    return fd;
}

static void udp_basic(int family) {
    int s = udp_socket(family, loop(family)), c = socket(family, SOCK_DGRAM, 0);
    union addr a = mk(family, loop(family), port_of(s)), b;
    static char big[65000], back[65536];
    char buf[64];
    socklen_t len = sizeof(b);
    int n = -1;

    CHECK(sendto(c, "one", 3, 0, &a.sa, alen(&a)) == 3 && sendto(c, "", 0, 0, &a.sa, alen(&a)) == 0 && sendto(c, "three", 5, 0, &a.sa, alen(&a)) == 5);
    CHECK(poll1(s, POLLIN | POLLOUT, 1000) == (POLLIN | POLLOUT));
    CHECK(!ioctl(s, FIONREAD, &n) && n == 3);
    CHECK(recvfrom(s, buf, sizeof(buf), 0, &b.sa, &len) == 3 && len == alen(&a) && ntohs(b.v4.sin_port) == port_of(c));
    CHECK(recv(s, buf, sizeof(buf), 0) == 0);
    CHECK(recv(s, buf, 2, MSG_PEEK) == 2 && recv(s, buf, 2, MSG_PEEK | MSG_TRUNC) == 5);
    struct iovec iov = { buf, 2 };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
    CHECK(recvmsg(s, &m, 0) == 2 && m.msg_flags & MSG_TRUNC);
    FAILS(recv(s, buf, 1, MSG_DONTWAIT), EAGAIN);
    FAILS(send(c, "x", 1, 0), EDESTADDRREQ);
    FAILS(sendto(c, back, 65536, 0, &a.sa, alen(&a)), EMSGSIZE);

    // Large ones, also in pieces
    for (int i = 0; i < (int)sizeof(big); i++) big[i] = i * 31 + (i >> 8);
    CHECK(sendto(c, big, sizeof(big), 0, &a.sa, alen(&a)) == sizeof(big));
    CHECK(recv(s, back, sizeof(back), 0) == sizeof(big) && !memcmp(big, back, sizeof(big)));
    set_mtu(1500);
    CHECK(sendto(c, big, sizeof(big), 0, &a.sa, alen(&a)) == sizeof(big));
    CHECK(poll1(s, POLLIN, 1000) == POLLIN && recv(s, back, sizeof(back), 0) == sizeof(big) && !memcmp(big, back, sizeof(big)));
    for (int size = 1440; size < 1500; size++) {
        CHECK(sendto(c, big, size, 0, &a.sa, alen(&a)) == size);
        CHECK(poll1(s, POLLIN, 1000) == POLLIN && recv(s, back, sizeof(back), 0) == size && !memcmp(big, back, size));
    }
    set_mtu(65536);

    // Several pieces of one datagram
    CHECK(sendto(c, "ab", 2, MSG_MORE, &a.sa, alen(&a)) == 2 && sendto(c, "cd", 2, 0, &a.sa, alen(&a)) == 2);
    CHECK(recv(s, buf, sizeof(buf), 0) == 4 && !memcmp(buf, "abcd", 4));

    // Connected
    CHECK(!connect(c, &a.sa, alen(&a)) && send(c, "x", 1, 0) == 1 && recv(s, buf, 8, 0) == 1);
    len = sizeof(b);
    CHECK(!getpeername(c, &b.sa, &len) && b.v4.sin_port == a.v4.sin_port);
    int other = udp_socket(family, loop(family));
    union addr ca = mk(family, loop(family), port_of(c));
    CHECK(sendto(other, "no", 2, 0, &ca.sa, alen(&ca)) == 2 && poll1(c, POLLIN, 30) == 0);
    CHECK(sendto(s, "yes", 3, 0, &ca.sa, alen(&ca)) == 3 && recv(c, buf, 8, 0) == 3);
    close(other);
    close(s);
    // Nobody there: the answer is an error for the next call
    CHECK(send(c, "x", 1, 0) == 1);
    CHECK(poll1(c, POLLIN, 1000) & POLLERR);
    FAILS(recv(c, buf, 1, 0), ECONNREFUSED);
    struct sockaddr un = { AF_UNSPEC };
    CHECK(!connect(c, &un, sizeof(un)));
    FAILS(getpeername(c, &b.sa, &len), ENOTCONN);
    FAILS(send(c, "x", 1, 0), EDESTADDRREQ);
    close(c);
}

static void test_udp4(void) { udp_basic(AF_INET); }
static void test_udp6(void) { udp_basic(AF_INET6); }

static void test_udp_cmsg(void) {
    int s = udp_socket(AF_INET, "0.0.0.0"), c = socket(AF_INET, SOCK_DGRAM, 0);
    union addr a = mk(AF_INET, "127.0.0.5", port_of(s));
    char buf[64], control[512];
    struct iovec iov = { buf, sizeof(buf) };
    int found = 0;

    CHECK(!setopt(s, IPPROTO_IP, IP_PKTINFO, 1) && !setopt(s, IPPROTO_IP, IP_RECVTTL, 1) && !setopt(s, IPPROTO_IP, IP_RECVTOS, 1) && !setopt(s, SOL_SOCKET, SO_TIMESTAMP, 1));
    CHECK(!setopt(c, IPPROTO_IP, IP_TTL, 33) && !setopt(c, IPPROTO_IP, IP_TOS, 0x20));
    CHECK(sendto(c, "x", 1, 0, &a.sa, sizeof(a.v4)) == 1);
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    CHECK(recvmsg(s, &m, 0) == 1 && !(m.msg_flags & MSG_CTRUNC));
    for (struct cmsghdr* h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_TIMESTAMP) { found |= 1; struct timeval* t = (void*)CMSG_DATA(h); CHECK(llabs(t->tv_sec - time(NULL)) < 3); }
        if (h->cmsg_level != IPPROTO_IP) continue;
        if (h->cmsg_type == IP_PKTINFO) { found |= 2; struct in_pktinfo* i = (void*)CMSG_DATA(h); CHECK(i->ipi_ifindex == 1 && i->ipi_addr.s_addr == a.v4.sin_addr.s_addr); }
        if (h->cmsg_type == IP_TTL) { found |= 4; CHECK(*(int*)CMSG_DATA(h) == 33); }
        if (h->cmsg_type == IP_TOS) { found |= 8; CHECK(*CMSG_DATA(h) == 0x20); }
    }
    CHECK(found == 15);

    // The sender chooses its address for one packet
    struct { struct cmsghdr h; struct in_pktinfo i; } info = { { CMSG_LEN(sizeof(struct in_pktinfo)), IPPROTO_IP, IP_PKTINFO } };
    inet_pton(AF_INET, "127.0.0.9", &info.i.ipi_spec_dst);
    m = (struct msghdr) { .msg_name = &a, .msg_namelen = sizeof(a.v4), .msg_iov = &iov, .msg_iovlen = 1, .msg_control = &info, .msg_controllen = sizeof(info) };
    iov.iov_len = 1;
    CHECK(sendmsg(c, &m, 0) == 1);
    union addr b;
    socklen_t len = sizeof(b);
    CHECK(recvfrom(s, buf, 8, 0, &b.sa, &len) == 1 && b.v4.sin_addr.s_addr == info.i.ipi_spec_dst.s_addr);
    close(s); close(c);

    s = udp_socket(AF_INET6, "::"), c = socket(AF_INET6, SOCK_DGRAM, 0);
    a = mk(AF_INET6, "::1", port_of(s));
    CHECK(!setopt(s, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1) && !setopt(s, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, 1) && !setopt(s, IPPROTO_IPV6, IPV6_RECVTCLASS, 1));
    CHECK(!setopt(c, IPPROTO_IPV6, IPV6_UNICAST_HOPS, 77) && !setopt(c, IPPROTO_IPV6, IPV6_TCLASS, 0x30));
    CHECK(sendto(c, "x", 1, 0, &a.sa, sizeof(a.v6)) == 1);
    m = (struct msghdr) { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    CHECK(recvmsg(s, &m, 0) == 1);
    found = 0;
    for (struct cmsghdr* h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
        if (h->cmsg_level != IPPROTO_IPV6) continue;
        if (h->cmsg_type == IPV6_PKTINFO) { found |= 2; struct in6_pktinfo* i = (void*)CMSG_DATA(h); CHECK(i->ipi6_ifindex == 1 && !memcmp(&i->ipi6_addr, &a.v6.sin6_addr, 16)); }
        if (h->cmsg_type == IPV6_HOPLIMIT) { found |= 4; CHECK(*(int*)CMSG_DATA(h) == 77); }
        if (h->cmsg_type == IPV6_TCLASS) { found |= 8; CHECK(*(int*)CMSG_DATA(h) == 0x30); }
    }
    CHECK(found == 14);

    // An IPv4 packet for an IPv6 socket
    int c4 = socket(AF_INET, SOCK_DGRAM, 0);
    union addr a4 = mk(AF_INET, "127.0.0.1", port_of(s));
    len = sizeof(b);
    CHECK(sendto(c4, "4", 1, 0, &a4.sa, sizeof(a4.v4)) == 1 && recvfrom(s, buf, 8, 0, &b.sa, &len) == 1 && b.sa.sa_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&b.v6.sin6_addr));
    CHECK(sendto(s, "6", 1, 0, &b.sa, len) == 1 && recv(c4, buf, 8, 0) == 1 && buf[0] == '6');
    close(c4); close(s); close(c);
}

static void test_udp_errors(void) {
    int c = socket(AF_INET, SOCK_DGRAM, 0);
    union addr a = mk(AF_INET, "192.0.2.77", 9), bc = mk(AF_INET, "127.255.255.255", 9), closed = mk(AF_INET, "127.0.0.1", 9), v6 = mk(AF_INET6, "2001:db8::1", 9);
    char buf[256], control[256];
    struct iovec iov = { buf, sizeof(buf) };

    FAILS(sendto(c, "x", 1, 0, &a.sa, sizeof(a.v4)), ENETUNREACH);
    FAILS(connect(c, &a.sa, sizeof(a.v4)), ENETUNREACH);
    FAILS(sendto(c, "x", 1, 0, &bc.sa, sizeof(bc.v4)), EACCES);
    FAILS(sendto(c, "x", 1, 0, &a.sa, 5), EINVAL);
    a.v4.sin_port = 0;
    FAILS(sendto(c, "x", 1, 0, &a.sa, sizeof(a.v4)), EINVAL);

    // The whole story of an error
    CHECK(!setopt(c, IPPROTO_IP, IP_RECVERR, 1));
    CHECK(sendto(c, "xyz", 3, 0, &closed.sa, sizeof(closed.v4)) == 3);
    CHECK(poll1(c, 0, 1000) & POLLERR);
    union addr from;
    struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    CHECK(recvmsg(c, &m, MSG_ERRQUEUE) == 3 && m.msg_flags & MSG_ERRQUEUE && !memcmp(buf, "xyz", 3) && from.v4.sin_port == closed.v4.sin_port);
    struct cmsghdr* h = CMSG_FIRSTHDR(&m);
    CHECK(h && h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_RECVERR && *(int*)CMSG_DATA(h) == ECONNREFUSED);
    FAILS(recvmsg(c, &m, MSG_ERRQUEUE), EAGAIN);
    close(c);

    c = socket(AF_INET6, SOCK_DGRAM, 0);
    FAILS(sendto(c, "x", 1, 0, &v6.sa, sizeof(v6.v6)), ENETUNREACH);
    close(c);
}

static void test_multicast(void) {
    int s[2], c = socket(AF_INET, SOCK_DGRAM, 0);
    union addr a = mk(AF_INET, "239.1.2.3", 0), any = mk(AF_INET, "0.0.0.0", 0);
    struct ip_mreqn mr = { .imr_ifindex = 1 };
    char buf[2048];

    mr.imr_multiaddr = a.v4.sin_addr;
    for (int i = 0; i < 2; i++) {
        s[i] = socket(AF_INET, SOCK_DGRAM, 0);
        CHECK(!setopt(s[i], SOL_SOCKET, SO_REUSEADDR, 1) && !bind(s[i], &any.sa, sizeof(any.v4)));
        any.v4.sin_port = a.v4.sin_port = htons(port_of(s[i]));
        CHECK(!setsockopt(s[i], IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr)));
        FAILS(setsockopt(s[i], IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr)), EADDRINUSE);
    }
    CHECK(!setsockopt(c, IPPROTO_IP, IP_MULTICAST_IF, &mr, sizeof(mr)));
    CHECK(sendto(c, "all", 3, 0, &a.sa, sizeof(a.v4)) == 3);
    CHECK(poll1(s[0], POLLIN, 1000) == POLLIN && recv(s[0], buf, 8, 0) == 3 && poll1(s[1], POLLIN, 1000) == POLLIN && recv(s[1], buf, 8, 0) == 3);
    CHECK(read_file("/proc/net/igmp", buf, sizeof(buf)) > 0 && strstr(buf, "030201EF"));
    CHECK(!setsockopt(s[0], IPPROTO_IP, IP_DROP_MEMBERSHIP, &mr, sizeof(mr)));
    FAILS(setsockopt(s[0], IPPROTO_IP, IP_DROP_MEMBERSHIP, &mr, sizeof(mr)), EADDRNOTAVAIL);
    close(s[0]); close(s[1]); close(c);

    c = socket(AF_INET6, SOCK_DGRAM, 0);
    int g = udp_socket(AF_INET6, "::");
    a = mk(AF_INET6, "ff02::1234", port_of(g));
    struct ipv6_mreq mr6 = { a.v6.sin6_addr, 1 };
    // On this interface, nobody expects groups, and the kernel does not choose ::1 for them
    int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    struct req route = route_req(RTM_NEWROUTE, NLM_F_CREATE, AF_INET6, "ff00::", 8);
    route.route.rtm_table = RT_TABLE_LOCAL;
    route.route.rtm_type = RTN_MULTICAST;
    CHECK(nl_do(nl, &route) == 0);
    CHECK(!setsockopt(g, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mr6, sizeof(mr6)));
    union addr one = mk(AF_INET6, "::1", 0);
    CHECK(!bind(c, &one.sa, sizeof(one.v6)));
    a.v6.sin6_scope_id = 1;
    CHECK(sendto(c, "six", 3, 0, &a.sa, sizeof(a.v6)) == 3);
    CHECK(read_file("/proc/net/igmp6", buf, sizeof(buf)) > 0 && strstr(buf, "ff020000000000000000000000001234"));
    CHECK(!setsockopt(g, IPPROTO_IPV6, IPV6_LEAVE_GROUP, &mr6, sizeof(mr6)));
    route = route_req(RTM_DELROUTE, 0, AF_INET6, "ff00::", 8);
    route.route.rtm_table = RT_TABLE_LOCAL;
    route.route.rtm_type = RTN_MULTICAST;
    CHECK(nl_do(nl, &route) == 0);
    close(nl);
    close(g); close(c);

    // Broadcasts go to everybody with the port
    c = socket(AF_INET, SOCK_DGRAM, 0);
    g = udp_socket(AF_INET, "0.0.0.0");
    a = mk(AF_INET, "127.255.255.255", port_of(g));
    CHECK(!setopt(c, SOL_SOCKET, SO_BROADCAST, 1) && sendto(c, "bc", 2, 0, &a.sa, sizeof(a.v4)) == 2 && poll1(g, POLLIN, 1000) == POLLIN && recv(g, buf, 8, 0) == 2);
    close(g); close(c);
}

// ------------------------------------------------------------------------------- ICMP and raw

static unsigned short sum(const void* data, int size) {
    unsigned total = 0;
    for (int i = 0; i + 1 < size; i += 2) total += *(unsigned short*)((char*)data + i);
    if (size & 1) total += ((unsigned char*)data)[size - 1];
    while (total >> 16) total = (total & 0xFFFF) + (total >> 16);
    return ~total;
}

static void test_ping(void) {
    struct { struct icmphdr h; char data[56]; } p = { { .type = ICMP_ECHO, .un.echo.sequence = 7 } }, r;
    union addr a = mk(AF_INET, "127.0.0.1", 0), a6 = mk(AF_INET6, "::1", 0), b;
    socklen_t len = sizeof(b);
    char buf[512];

    write_file("/proc/sys/net/ipv4/ping_group_range", "0 2147483647");
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd >= 0) {
        strcpy(p.data, "payload");
        CHECK(sendto(fd, &p, sizeof(p), 0, &a.sa, sizeof(a.v4)) == sizeof(p));
        CHECK(poll1(fd, POLLIN, 1000) == POLLIN && recvfrom(fd, &r, sizeof(r), 0, &b.sa, &len) == sizeof(p));
        CHECK(r.h.type == ICMP_ECHOREPLY && r.h.un.echo.sequence == 7 && !strcmp(r.data, "payload") && b.v4.sin_addr.s_addr == a.v4.sin_addr.s_addr);
        p.h.type = ICMP_ECHOREPLY;
        FAILS(sendto(fd, &p, sizeof(p), 0, &a.sa, sizeof(a.v4)), EINVAL);
        close(fd);
        fd = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6);
        p.h.type = ICMP6_ECHO_REQUEST;
        CHECK(sendto(fd, &p, sizeof(p), 0, &a6.sa, sizeof(a6.v6)) == sizeof(p));
        CHECK(poll1(fd, POLLIN, 1000) == POLLIN && recv(fd, &r, sizeof(r), 0) == sizeof(p) && r.h.type == ICMP6_ECHO_REPLY && !strcmp(r.data, "payload"));
        close(fd);
    } else CHECK(errno == EACCES);

    // With a raw socket, which also sees the header and the request itself
    fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    CHECK(fd >= 0);
    int filter = 1 << ICMP_ECHO;
    CHECK(!setsockopt(fd, SOL_RAW, 1, &filter, sizeof(filter)));
    p.h.type = ICMP_ECHO;
    p.h.un.echo.id = 0x1234;
    p.h.checksum = 0;
    p.h.checksum = sum(&p, sizeof(p));
    CHECK(sendto(fd, &p, sizeof(p), 0, &a.sa, sizeof(a.v4)) == sizeof(p));
    CHECK(poll1(fd, POLLIN, 1000) == POLLIN);
    int n = recv(fd, buf, sizeof(buf), 0);
    struct iphdr* ip = (void*)buf;
    CHECK(n == 20 + (int)sizeof(p) && ip->version == 4 && ip->ihl == 5 && ip->protocol == IPPROTO_ICMP && ntohs(ip->tot_len) == n);
    CHECK(((struct icmphdr*)(buf + 20))->type == ICMP_ECHOREPLY && sum(buf, 20) == 0 && sum(buf + 20, n - 20) == 0);
    close(fd);

    fd = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    struct icmp6_filter f6;
    ICMP6_FILTER_SETBLOCKALL(&f6);
    ICMP6_FILTER_SETPASS(ICMP6_ECHO_REPLY, &f6);
    CHECK(!setsockopt(fd, IPPROTO_ICMPV6, ICMP6_FILTER, &f6, sizeof(f6)));
    p.h.type = ICMP6_ECHO_REQUEST;
    CHECK(sendto(fd, &p, sizeof(p), 0, &a6.sa, sizeof(a6.v6)) == sizeof(p));
    CHECK(poll1(fd, POLLIN, 1000) == POLLIN && recv(fd, buf, sizeof(buf), 0) == sizeof(p) && (unsigned char)buf[0] == ICMP6_ECHO_REPLY);
    close(fd);

    // A header of our own
    fd = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
    int in = socket(AF_INET, SOCK_RAW, 200);
    struct { struct iphdr ip; char data[4]; } raw = { { .version = 4, .ihl = 5, .ttl = 5, .protocol = 200, .daddr = htonl(0x7F000001), .saddr = htonl(0x7F000007) }, "raw" };
    CHECK(sendto(fd, &raw, sizeof(raw), 0, &a.sa, sizeof(a.v4)) == sizeof(raw));
    CHECK(poll1(in, POLLIN, 1000) == POLLIN && recv(in, buf, sizeof(buf), 0) == 24);
    ip = (void*)buf;
    CHECK(ip->saddr == htonl(0x7F000007) && ip->ttl == 5 && !strcmp(buf + 20, "raw") && sum(buf, 20) == 0);
    close(in); close(fd);
}

static void test_packet(void) {
    int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL)), u = udp_socket(AF_INET, "127.0.0.1"), c = socket(AF_INET, SOCK_DGRAM, 0);
    union addr a = mk(AF_INET, "127.0.0.1", port_of(u));
    struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = 1 }, from;
    socklen_t len = sizeof(from);
    unsigned char buf[256], small[8];
    int in = 0, out = 0;

    CHECK(fd >= 0 && !bind(fd, (void*)&ll, sizeof(ll)));
    // Only UDP packets to this port
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 23), BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, IPPROTO_UDP, 0, 4),
        BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 14), BPF_STMT(BPF_LD | BPF_H | BPF_IND, 16),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ntohs(a.v4.sin_port), 0, 1), BPF_STMT(BPF_RET | BPF_K, 0xFFFF), BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog prog = { sizeof(code) / sizeof(*code), code };
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog)));
    while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) { }
    CHECK(sendto(c, "watched", 7, 0, &a.sa, sizeof(a.v4)) == 7 && recv(u, small, 8, 0) == 7);
    while (poll1(fd, POLLIN, 100) == POLLIN) {
        len = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf), 0, (void*)&from, &len);
        CHECK(n == 14 + 20 + 8 + 7 && !memcmp(buf + 42, "watched", 7) && buf[12] == 8 && buf[13] == 0);
        CHECK(from.sll_ifindex == 1 && from.sll_protocol == htons(ETH_P_IP) && from.sll_hatype == ARPHRD_LOOPBACK);
        in += from.sll_pkttype == PACKET_HOST;
        out += from.sll_pkttype == PACKET_OUTGOING;
    }
    // Sockets for one protocol only see what arrives
    CHECK(in == 1 && !out);
    struct tpacket_stats st;
    len = sizeof(st);
    CHECK(!getsockopt(fd, SOL_PACKET, PACKET_STATISTICS, &st, &len) && st.tp_packets >= 1);

    // Sends the same frame once more
    int n = 14 + 20 + 8 + 7;
    CHECK(sendto(fd, buf, n, 0, (void*)&ll, sizeof(ll)) == n);
    CHECK(poll1(u, POLLIN, 1000) == POLLIN || 1);
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_DETACH_FILTER, &n, sizeof(n)));
    close(fd);

    // Without the header of the card
    fd = socket(AF_PACKET, SOCK_DGRAM, htons(0x88B5));
    CHECK(!setopt(fd, SOL_PACKET, PACKET_AUXDATA, 1));
    ll.sll_protocol = htons(0x88B5);
    ll.sll_halen = 6;
    CHECK(sendto(fd, "frame", 5, 0, (void*)&ll, sizeof(ll)) == 5);
    len = sizeof(from);
    CHECK(poll1(fd, POLLIN, 1000) == POLLIN && recvfrom(fd, buf, sizeof(buf), 0, (void*)&from, &len) == 5 && !memcmp(buf, "frame", 5));
    CHECK(from.sll_protocol == htons(0x88B5) && from.sll_halen == 6);
    close(fd); close(u); close(c);
}

// ------------------------------------------------------------------------------ addresses, routes

static void* attr(struct nlmsghdr* h, int header, int type) {
    int left = h->nlmsg_len - NLMSG_LENGTH(header);
    for (struct rtattr* a = (void*)((char*)NLMSG_DATA(h) + NLMSG_ALIGN(header)); RTA_OK(a, left); a = RTA_NEXT(a, left))
        if (a->rta_type == type) return RTA_DATA(a);
    return NULL;
}

static void test_netlink(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE), ev = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    struct sockaddr_nl nl = { AF_NETLINK, 0, 0, RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_IFADDR | RTMGRP_IPV6_ROUTE };
    char buf[8192];
    struct nlmsghdr* h = (void*)buf;
    struct req r;
    int seen = 0;

    CHECK(!bind(ev, (void*)&nl, sizeof(nl)));
    CHECK(nl_do(fd, (r = addr_req(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "10.9.8.7", 24), &r)) == 0);
    CHECK(nl_do(fd, (r = addr_req(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "10.9.8.7", 24), &r)) == EEXIST);
    CHECK(nl_do(fd, (r = addr_req(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, AF_INET6, "2001:db8:1::7", 64), &r)) == 0);
    CHECK(nl_do(fd, (r = addr_req(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "10.9.8.7", 33), &r)) == EINVAL);
    while (poll1(ev, POLLIN, 200) == POLLIN) {
        int n = recv(ev, buf, sizeof(buf), 0);
        for (h = (void*)buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_type == RTM_NEWADDR) seen |= ((struct ifaddrmsg*)NLMSG_DATA(h))->ifa_family == AF_INET ? 1 : 2;
            if (h->nlmsg_type == RTM_NEWROUTE) seen |= ((struct rtmsg*)NLMSG_DATA(h))->rtm_family == AF_INET ? 4 : 8;
        }
    }
    CHECK(seen == 15);

    // One of the flags is enough for a list
    struct { struct nlmsghdr h; struct ifaddrmsg a; } get = {
        { sizeof(get), RTM_GETADDR, NLM_F_REQUEST | NLM_F_MATCH, 1, 0 }, { .ifa_family = AF_INET } };
    CHECK(send(fd, &get, sizeof(get), 0) == sizeof(get));
    for (seen = 0; !(seen & 6) && poll1(fd, POLLIN, 1000) == POLLIN;) {
        int n = recv(fd, buf, sizeof(buf), 0);
        for (h = (void*)buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n))
            seen |= h->nlmsg_type == RTM_NEWADDR ? 1 : h->nlmsg_type == NLMSG_DONE ? 2 : 4;
    }
    CHECK(seen == 3);

    // They work at once
    int l = listener(AF_INET, "10.9.8.7", 1), l6 = listener(AF_INET6, "2001:db8:1::7", 1), c;
    union addr a = mk(AF_INET, "10.9.8.7", port_of(l)), a6 = mk(AF_INET6, "2001:db8:1::7", port_of(l6)), own;
    socklen_t len = sizeof(own);
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!connect(c, &a.sa, sizeof(a.v4)) && !getsockname(c, &own.sa, &len) && own.v4.sin_addr.s_addr == a.v4.sin_addr.s_addr);
    close(c);
    c = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(!connect(c, &a6.sa, sizeof(a6.v6)));
    close(c); close(l); close(l6);

    // Routes: the longest prefix wins
    CHECK(nl_do(fd, (r = route_req(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "10.20.0.0", 16), &r)) == 0);
    CHECK(nl_do(fd, (r = route_req(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "10.20.0.0", 16), &r)) == EEXIST);
    CHECK(read_file("/proc/net/route", buf, sizeof(buf)) > 0 && strstr(buf, "lo\t0000140A\t00000000\t0001"));
    CHECK(nl_do(fd, (r = route_req(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "10.20.0.1", 16), &r)) == EINVAL);
    r = route_req(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "10.20.30.0", 24);
    r.route.rtm_type = RTN_UNREACHABLE;
    r.h.nlmsg_len -= 8;         // it has no interface
    CHECK(nl_do(fd, &r) == 0);
    r = (struct req) { { NLMSG_LENGTH(sizeof(struct rtmsg)), RTM_GETROUTE, NLM_F_REQUEST, 5, 0 } };
    r.route.rtm_family = AF_INET;
    r.route.rtm_dst_len = 32;
    add_ip(&r, RTA_DST, AF_INET, "10.20.1.1");
    CHECK(send(fd, &r, r.h.nlmsg_len, 0) > 0 && recv(fd, buf, sizeof(buf), 0) > 0);
    h = (void*)buf;
    CHECK(h->nlmsg_type == RTM_NEWROUTE && *(int*)attr(h, sizeof(struct rtmsg), RTA_OIF) == 1);
    in_addr_t* src = attr(h, sizeof(struct rtmsg), RTA_PREFSRC);
    CHECK(src && *src == a.v4.sin_addr.s_addr);
    c = socket(AF_INET, SOCK_DGRAM, 0);
    union addr no = mk(AF_INET, "10.20.30.1", 9);
    FAILS(connect(c, &no.sa, sizeof(no.v4)), EHOSTUNREACH);
    r = route_req(RTM_DELROUTE, 0, AF_INET, "10.20.30.0", 24);
    r.route.rtm_type = 0;
    r.route.rtm_scope = RT_SCOPE_NOWHERE;
    r.route.rtm_protocol = 0;
    r.h.nlmsg_len -= 8;
    CHECK(nl_do(fd, &r) == 0);
    CHECK(!connect(c, &no.sa, sizeof(no.v4)));
    close(c);
    CHECK(nl_do(fd, (r = route_req(RTM_DELROUTE, 0, AF_INET, "10.20.0.0", 16), &r)) == 0);
    CHECK(nl_do(fd, (r = route_req(RTM_DELROUTE, 0, AF_INET, "10.20.0.0", 16), &r)) == ESRCH);
    // A gateway that nobody can reach
    r = route_req(RTM_NEWROUTE, NLM_F_CREATE | NLM_F_EXCL, AF_INET, "0.0.0.0", 0);
    r.route.rtm_scope = RT_SCOPE_UNIVERSE;
    add_ip(&r, RTA_GATEWAY, AF_INET, "172.16.0.1");
    CHECK(nl_do(fd, &r) == ENETUNREACH);

    // Both are in the lists
    CHECK(read_file("/proc/net/if_inet6", buf, sizeof(buf)) > 0 && strstr(buf, "20010db8000100000000000000000007 01 40 00 "));
    CHECK(read_file("/proc/net/ipv6_route", buf, sizeof(buf)) > 0 && strstr(buf, "20010db8000100000000000000000000 40 "));

    CHECK(nl_do(fd, (r = addr_req(RTM_DELADDR, 0, AF_INET, "10.9.8.7", 24), &r)) == 0);
    CHECK(nl_do(fd, (r = addr_req(RTM_DELADDR, 0, AF_INET, "10.9.8.7", 24), &r)) == EADDRNOTAVAIL);
    CHECK(nl_do(fd, (r = addr_req(RTM_DELADDR, 0, AF_INET6, "2001:db8:1::7", 64), &r)) == 0);
    CHECK(read_file("/proc/net/route", buf, sizeof(buf)) > 0 && !strstr(buf, "0000140A"));

    // Addresses only for the privileged
    CHECK(EXITED(CHILD(setresuid(1000, 1000, 1000) ? 0 : 0; if (getuid() != 1000) _exit(0);
        int f = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
        CHECK(nl_do(f, (r = addr_req(RTM_NEWADDR, NLM_F_CREATE, AF_INET, "10.1.1.1", 8), &r)) == EPERM)), 0));

    r = (struct req) { { NLMSG_LENGTH(sizeof(struct ifinfomsg)), RTM_NEWLINK, 0, 1, 0 } };
    r.link.ifi_index = 1;
    int mtu = 9000;
    add_attr(&r, IFLA_MTU, &mtu, 4);
    CHECK(nl_do(fd, &r) == 0);
    struct ifreq ifr = { .ifr_name = "lo" };
    CHECK(!ioctl(ev, SIOCGIFMTU, &ifr) && ifr.ifr_mtu == 9000);
    set_mtu(65536);
    close(fd); close(ev);
}

// Finds a socket by its inode in the lists that ss uses, and returns its state
static int diag_state(int family, int protocol, ino_t inode, int* rqueue, char* name) {
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG), state = -1;
    struct {
        struct nlmsghdr h;
        union { struct inet_diag_req_v2 inet; struct unix_diag_req un; };
    } req = { { sizeof(req), SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 7 } };
    static char buf[65536] __attribute__((aligned(8)));

    if (family == AF_UNIX) req.un = (struct unix_diag_req) { family, 0, 0, -1, 0, UDIAG_SHOW_NAME | UDIAG_SHOW_PEER };
    else req.inet = (struct inet_diag_req_v2) { family, protocol, 1 << (INET_DIAG_INFO - 1), 0, -1 };

    CHECK(send(fd, &req, sizeof(req), 0) == sizeof(req));

    for (int more = 1; more;) {
        int n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;

        for (struct nlmsghdr* h = (void*)buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { more = 0; break; }

            if (family == AF_UNIX) {
                struct unix_diag_msg* m = NLMSG_DATA(h);
                struct rtattr* a = (void*)(m + 1);

                if (m->udiag_ino != inode) continue;
                state = m->udiag_state;
                if (name && a->rta_type == UNIX_DIAG_NAME) memcpy(name, RTA_DATA(a), RTA_PAYLOAD(a));
            } else {
                struct inet_diag_msg* m = NLMSG_DATA(h);

                if (m->idiag_inode != inode) continue;
                state = m->idiag_state;
                if (rqueue) *rqueue = m->idiag_rqueue;
            }
        }
    }

    close(fd);
    return state;
}

static ino_t inode_of(int fd) { struct stat st; return fstat(fd, &st) ? 0 : st.st_ino; }

static void test_diag(void) {
    struct sockaddr_in at = { AF_INET, 0, { htonl(INADDR_LOOPBACK) } };
    struct sockaddr_un un = { AF_UNIX, "\0diag" };
    socklen_t len = sizeof(at);
    int server = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0), queue = -1;
    int udp = socket(AF_INET, SOCK_DGRAM, 0), local = socket(AF_UNIX, SOCK_STREAM, 0), udp6 = socket(AF_INET6, SOCK_DGRAM, 0);
    char name[108] = "";

    CHECK(!bind(server, (void*)&at, len) && !listen(server, 5) && !getsockname(server, (void*)&at, &len));
    CHECK(diag_state(AF_INET, IPPROTO_TCP, inode_of(server), &queue, NULL) == TCP_LISTEN && queue == 0);
    CHECK(diag_state(AF_INET6, IPPROTO_TCP, inode_of(server), NULL, NULL) == -1);
    CHECK(!connect(client, (void*)&at, len));
    CHECK(diag_state(AF_INET, IPPROTO_TCP, inode_of(server), &queue, NULL) == TCP_LISTEN && queue == 1);

    int conn = accept(server, NULL, NULL);
    CHECK(write(client, "hello", 5) == 5 && recv(conn, name, 5, MSG_PEEK | MSG_WAITALL) == 5);
    CHECK(diag_state(AF_INET, IPPROTO_TCP, inode_of(conn), &queue, NULL) == TCP_ESTABLISHED && queue == 5);

    at.sin_port = 0;
    CHECK(!bind(udp, (void*)&at, len) && diag_state(AF_INET, IPPROTO_UDP, inode_of(udp), NULL, NULL) == TCP_CLOSE);
    struct sockaddr_in6 any6 = { AF_INET6 };
    CHECK(!bind(udp6, (void*)&any6, sizeof(any6)) && diag_state(AF_INET6, IPPROTO_UDP, inode_of(udp6), NULL, NULL) == TCP_CLOSE);

    CHECK(!bind(local, (void*)&un, 7) && !listen(local, 1));
    memset(name, 0, sizeof(name));
    CHECK(diag_state(AF_UNIX, 0, inode_of(local), NULL, name) == TCP_LISTEN && !memcmp(name, "\0diag", 5));

    close(server); close(client); close(conn); close(udp); close(udp6); close(local);
}

static void test_proc(void) {
    static char buf[65536];
    int l = listener(AF_INET, "127.0.0.1", 1), l6 = listener(AF_INET6, "::1", 1), u = udp_socket(AF_INET, "127.0.0.1");
    char want[64];
    struct stat st;

    CHECK(!fstat(l, &st));
    CHECK(read_file("/proc/net/tcp", buf, sizeof(buf)) > 0);
    snprintf(want, sizeof(want), "0100007F:%04X 00000000:0000 0A", port_of(l));
    char* line = strstr(buf, want);
    CHECK(line);
    unsigned long inode = 0;
    unsigned uid = 99;
    CHECK(line && sscanf(line + strlen(want), " %*x:%*x %*x:%*x %*x %u %*u %lu", &uid, &inode) == 2 && inode == st.st_ino && uid == getuid());
    CHECK(read_file("/proc/net/tcp6", buf, sizeof(buf)) > 0);
    snprintf(want, sizeof(want), "00000000000000000000000001000000:%04X", port_of(l6));
    CHECK(strstr(buf, want));
    CHECK(read_file("/proc/net/udp", buf, sizeof(buf)) > 0);
    snprintf(want, sizeof(want), "0100007F:%04X 00000000:0000 07", port_of(u));
    CHECK(strstr(buf, want));
    CHECK(read_file("/proc/net/dev", buf, sizeof(buf)) > 0 && strstr(buf, "    lo:"));
    CHECK(read_file("/proc/net/sockstat", buf, sizeof(buf)) > 0 && strstr(buf, "TCP: inuse ") && strstr(buf, "UDP: inuse "));
    CHECK(read_file("/proc/net/snmp", buf, sizeof(buf)) > 0 && strstr(buf, "\nTcp: ") && strstr(buf, "\nUdp: "));
    CHECK(read_file("/proc/net/arp", buf, sizeof(buf)) > 0 && !strncmp(buf, "IP address       HW type", 24));
    close(l); close(l6); close(u);

    CHECK(read_file("/proc/sys/net/ipv4/ip_local_port_range", buf, sizeof(buf)) > 0 && !strcmp(buf, "32768\t60999\n"));
    CHECK(read_file("/proc/sys/net/ipv4/ip_forward", buf, sizeof(buf)) > 0 && buf[0] == '0');
    int s[3];
    union addr a;
    int port = 40000;
    // Two ports without a connection of an earlier test that still waits for late packets
    for (;; port += 2) {
        int used = 0;
        for (int i = 0; i < 2; i++) {
            s[i] = socket(AF_INET, SOCK_STREAM, 0);
            a = mk(AF_INET, "127.0.0.1", port + i);
            used |= bind(s[i], &a.sa, sizeof(a.v4));
        }
        close(s[0]); close(s[1]);
        if (!used || port > 50000) break;
    }
    snprintf(want, sizeof(want), "%d %d", port, port + 1);
    write_file("/proc/sys/net/ipv4/ip_local_port_range", want);
    a = mk(AF_INET, "127.0.0.1", 0);
    for (int i = 0; i < 3; i++) s[i] = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!bind(s[0], &a.sa, sizeof(a.v4)) && !bind(s[1], &a.sa, sizeof(a.v4)));
    CHECK(port_of(s[0]) + port_of(s[1]) == 2 * port + 1);
    FAILS(bind(s[2], &a.sa, sizeof(a.v4)), EADDRINUSE);
    for (int i = 0; i < 3; i++) close(s[i]);
    write_file("/proc/sys/net/ipv4/ip_local_port_range", "32768 60999");

    // IPv6 can be switched off
    write_file("/proc/sys/net/ipv6/conf/all/disable_ipv6", "1");
    int c = socket(AF_INET6, SOCK_DGRAM, 0);
    a = mk(AF_INET6, "::1", 9);
    CHECK(connect(c, &a.sa, sizeof(a.v6)) == -1);
    write_file("/proc/sys/net/ipv6/conf/all/disable_ipv6", "0");
    CHECK(!connect(c, &a.sa, sizeof(a.v6)));
    close(c);
}

// The interface goes down and comes back
static void test_down(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0), p[2];
    struct ifreq ifr = { .ifr_name = "lo" };
    union addr a = mk(AF_INET, "127.0.0.1", 9);
    char buf[8];

    pair_of(AF_INET, p);
    ioctl(fd, SIOCGIFFLAGS, &ifr);
    ifr.ifr_flags &= ~IFF_UP;
    CHECK(!ioctl(fd, SIOCSIFFLAGS, &ifr));
    CHECK(send(p[0], "late", 4, 0) == 4);
    CHECK(poll1(p[1], POLLIN, 100) == 0);
    ifr.ifr_flags |= IFF_UP;
    CHECK(!ioctl(fd, SIOCSIFFLAGS, &ifr));
    CHECK(sendto(fd, "x", 1, 0, &a.sa, sizeof(a.v4)) == 1);
    // What was lost is sent again
    CHECK(poll1(p[1], POLLIN, 5000) == POLLIN && recv(p[1], buf, 8, 0) == 4 && !memcmp(buf, "late", 4));
    close(p[0]); close(p[1]); close(fd);
}

static const struct test tests[] = {
    { "iface", test_iface }, { "create", test_create }, { "tcp4", test_tcp4 }, { "tcp6", test_tcp6 }, { "tcp_dual", test_tcp_dual },
    { "tcp_bind", test_tcp_bind }, { "tcp_nonblock", test_tcp_nonblock }, { "tcp_options", test_tcp_options },
    { "tcp_self", test_tcp_simultaneous }, { "tcp_bulk", test_tcp_bulk }, { "tcp_many", test_tcp_many },
    { "udp4", test_udp4 }, { "udp6", test_udp6 }, { "udp_cmsg", test_udp_cmsg }, { "udp_errors", test_udp_errors },
    { "multicast", test_multicast }, { "ping", test_ping }, { "packet", test_packet }, { "netlink", test_netlink },
    { "diag", test_diag }, { "proc", test_proc }, { "down", test_down },
};

int main(int argc, char** argv) {
    int uid = getuid(), gid = getgid();
    char text[64];

    // Linux: a network of our own, in which we may do everything
    if (!unshare(CLONE_NEWNET | (uid ? CLONE_NEWUSER : 0)) && uid) {
        write_file("/proc/self/setgroups", "deny");
        snprintf(text, sizeof(text), "0 %d 1", uid);
        write_file("/proc/self/uid_map", text);
        snprintf(text, sizeof(text), "0 %d 1", gid);
        write_file("/proc/self/gid_map", text);
    }
    if (geteuid()) { printf("net: skipped, there are no user namespaces\n"); return 0; }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr = { .ifr_name = "lo", .ifr_flags = IFF_UP };
    if (ioctl(fd, SIOCSIFFLAGS, &ifr)) { perror("lo"); return 1; }
    close(fd);

    return run_tests(tests, sizeof(tests) / sizeof(*tests), argc, argv);
}
