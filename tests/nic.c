// Talks to another machine over a network card. tests/nic.sh runs it as the peer on Linux and as
// init on Nucleus, on both ends of one cable.
//
//   nic peer                 answers until it is killed
//   nic [name=value ...]     as process 1: sets up the card, tests, prints the result, powers off

#include "check.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>

#define PEER4 "10.55.0.1"
#define PEER6 "fd55::1"
#define OWN4 "10.55.0.2"
#define OWN6 "fd55::2"
#define GROUP4 "239.5.5.5"
#define GROUP6 "ff02::5555"
#define PORT 7000

union addr { struct sockaddr sa; struct sockaddr_in v4; struct sockaddr_in6 v6; };
struct order { unsigned long up, down; unsigned seed, pad; };

static socklen_t alen(const union addr* a) { return a->sa.sa_family == AF_INET ? sizeof(a->v4) : sizeof(a->v6); }

static union addr mk(const char* text) {
    union addr a = { 0 };
    a.sa.sa_family = strchr(text, ':') ? AF_INET6 : AF_INET;
    a.v4.sin_port = htons(PORT);            // at the same place in both
    inet_pton(a.sa.sa_family, text, a.sa.sa_family == AF_INET ? (void*)&a.v4.sin_addr : (void*)&a.v6.sin6_addr);
    return a;
}

static unsigned char pattern(unsigned long at, unsigned seed) { return at * 7 + (at >> 8) * 13 + (at >> 16) * 3 + seed; }

// ------------------------------------------------------------------------------- one connection

struct half { int fd; unsigned long size; unsigned seed; };

static void* send_all(void* arg) {
    struct half* h = arg;
    unsigned char* buf = malloc(65536);
    unsigned long at = 0;

    while (at < h->size) {
        long n = h->size - at < 65536 ? h->size - at : 65536;
        for (long i = 0; i < n; i++) buf[i] = pattern(at + i, h->seed);
        for (long done = 0, w; done < n; done += w)
            if ((w = send(h->fd, buf + done, n - done, MSG_NOSIGNAL)) <= 0) { free(buf); return (void*)1; }
        at += n;
    }
    free(buf);
    shutdown(h->fd, SHUT_WR);
    return NULL;
}

static void* recv_all(void* arg) {
    struct half* h = arg;
    unsigned char* buf = malloc(65536);
    unsigned long at = 0;
    long n;

    while ((n = recv(h->fd, buf, 65536, 0)) > 0) {
        for (long i = 0; i < n; i++) if (buf[i] != pattern(at + i, h->seed)) { free(buf); return (void*)2; }
        at += n;
    }
    free(buf);
    return n < 0 || at != h->size ? (void*)3 : NULL;
}

static long both(int fd, struct half out, struct half in) {
    pthread_t t;
    void *a, *b;
    out.fd = in.fd = fd;
    pthread_create(&t, NULL, send_all, &out);
    b = recv_all(&in);
    pthread_join(t, &a);
    return (long)a * 10 + (long)b;
}

// ------------------------------------------------------------------------------------- the peer

static void* serve_one(void* arg) {
    int fd = (long)arg;
    struct order o;
    if (recv(fd, &o, sizeof(o), MSG_WAITALL) == sizeof(o)) {
        long bad = both(fd, (struct half) { 0, o.down, o.seed + 1 }, (struct half) { 0, o.up, o.seed });
        if (bad) printf("peer: transfer failed: %ld (%m)\n", bad);
    }
    close(fd);
    return NULL;
}

// Everything comes back. A first byte of 'c' asks for a call to the other side.
static void* echo_udp(void* arg) {
    int fd = (long)arg;
    static __thread char buf[65536];
    union addr from;
    for (;;) {
        socklen_t len = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf), 0, &from.sa, &len);
        if (n < 0) continue;
        sendto(fd, buf, n, 0, &from.sa, len);
        if (n == 5 && !memcmp(buf, "call!", 5)) {
            pthread_t t;
            int c = socket(from.sa.sa_family, SOCK_STREAM, 0);
            from.v4.sin_port = htons(PORT);
            if (connect(c, &from.sa, len)) { printf("peer: call failed: %m\n"); close(c); continue; }
            pthread_create(&t, NULL, serve_one, (void*)(long)c);
            pthread_detach(t);
        }
    }
}

static int udp6(void) {
    union addr a = mk("::");
    struct ip_mreqn g4 = { 0 };
    struct ipv6_mreq g6 = { 0 };
    int fd = socket(AF_INET6, SOCK_DGRAM, 0), g = 1;
    CHECK(!bind(fd, &a.sa, sizeof(a.v6)));
    inet_pton(AF_INET, GROUP4, &g4.imr_multiaddr);
    inet_pton(AF_INET6, GROUP6, &g6.ipv6mr_multiaddr);
    for (int i = 1; i < 4; i++) {
        char name[16];
        if (!if_indextoname(i, name) || !strcmp(name, "lo")) continue;
        g4.imr_ifindex = g6.ipv6mr_interface = i;
        CHECK(!setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &g4, sizeof(g4)));
        CHECK(!setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &g6, sizeof(g6)));
    }
    return fd;
}

static int listen6(void) {
    union addr a = mk("::");
    int fd = socket(AF_INET6, SOCK_STREAM, 0), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    CHECK(!bind(fd, &a.sa, sizeof(a.v6)) && !listen(fd, 128));
    return fd;
}

static int peer(void) {
    int l = listen6();
    pthread_t t;
    pthread_create(&t, NULL, echo_udp, (void*)(long)udp6());
    printf("peer: ready\n");
    for (;;) {
        int fd = accept(l, NULL, NULL);
        if (fd < 0) continue;
        pthread_create(&t, NULL, serve_one, (void*)(long)fd);
        pthread_detach(t);
    }
}

// ------------------------------------------------------------------------------------- Nucleus

static int lossy;
static long mbytes = 32;
static int mtu; // for cards that do not get it from the other end

static long transfer(const char* to, unsigned long up, unsigned long down, unsigned seed) {
    union addr a = mk(to);
    struct order o = { up, down, seed, 0 };
    int fd = socket(a.sa.sa_family, SOCK_STREAM, 0);
    if (connect(fd, &a.sa, alen(&a))) { printf("connect to %s: %m\n", to); close(fd); return 100; }
    long bad = send(fd, &o, sizeof(o), 0) != sizeof(o);
    if (!bad) bad = both(fd, (struct half) { 0, up, seed }, (struct half) { 0, down, seed + 1 });
    close(fd);
    return bad;
}

static void speed(const char* to, unsigned long up, unsigned long down) {
    long before = now_ms();
    CHECK(transfer(to, up, down, 5) == 0);
    long ms = now_ms() - before;
    printf("nic: %s: %lu KiB up, %lu KiB down in %ld ms, %lu MiB/s\n", to, up >> 10, down >> 10, ms, (up + down) * 1000 / (ms ? ms : 1) >> 20);
}

static void test_tcp(void) {
    const char* to[] = { PEER4, PEER6 };
    for (int i = 0; i < 2; i++) {
        CHECK(transfer(to[i], 0, 0, 1) == 0);
        CHECK(transfer(to[i], 1, 100, 2) == 0);
        speed(to[i], mbytes << 20, 0);
        speed(to[i], 0, mbytes << 20);
        speed(to[i], mbytes << 19, mbytes << 19);
    }
}

static void* small_ones(void* arg) {
    long bad = 0, number = (long)arg;
    for (int i = 0; i < (lossy ? 5 : 40); i++) bad += transfer(i & 1 ? PEER4 : PEER6, (i * 7919 + number * 31) % 50000, (i * 104729) % 90000, i) != 0;
    return (void*)bad;
}

static void test_many(void) {
    pthread_t t[16];
    void* bad;
    for (long i = 0; i < 16; i++) pthread_create(&t[i], NULL, small_ones, (void*)i);
    for (int i = 0; i < 16; i++) { pthread_join(t[i], &bad); CHECK(!bad); }
}

// The other side calls us
static void test_accept(void) {
    int l = listen6();
    const char* to[] = { PEER4, PEER6 };
    for (int i = 0; i < 2; i++) {
        union addr a = mk(to[i]);
        int fd = socket(a.sa.sa_family, SOCK_DGRAM, 0), c = -1;
        struct pollfd p = { l, POLLIN };
        CHECK(!connect(fd, &a.sa, alen(&a)));
        send(fd, "call!", 5, 0);
        for (int j = 0; j < 10 && poll(&p, 1, 1000) <= 0; j++) send(fd, "call!", 5, 0);
        CHECK((c = accept(l, NULL, NULL)) >= 0);
        struct order o = { 300000, 200000, 9 };
        CHECK(send(c, &o, sizeof(o), 0) == sizeof(o));
        CHECK(both(c, (struct half) { 0, o.up, 9 }, (struct half) { 0, o.down, 10 }) == 0);
        close(c); close(fd);
    }
    close(l);
}

static int echo(int fd, const union addr* a, int size, int timeout) {
    static char out[65536], in[65536];
    struct pollfd p = { fd, POLLIN };
    for (int i = 0; i < size; i++) out[i] = pattern(i, size);
    for (int try = 0; try < (lossy ? 60 : 3); try++) {
        if (sendto(fd, out, size, 0, a ? &a->sa : NULL, a ? alen(a) : 0) != size) {
            if (errno == EMSGSIZE) return -1;
            continue;
        }
        // Late answers to earlier ones have other sizes
        while (poll(&p, 1, timeout) > 0) {
            int n = recv(fd, in, sizeof(in), 0);
            if (n == size && !memcmp(in, out, size)) return 1;
        }
    }
    printf("nic: no answer to %d bytes\n", size);
    return 0;
}

static void test_udp(void) {
    const char* to[] = { PEER4, PEER6 };
    int sizes[] = { 1, 17, 18, 100, 1400, 1440, 1441, 1452, 1453, 1472, 1473, 2000, 4000, 9000 };
    for (int i = 0; i < 2; i++) {
        union addr a = mk(to[i]);
        int fd = socket(a.sa.sa_family, SOCK_DGRAM, 0);
        CHECK(!connect(fd, &a.sa, alen(&a)));
        for (int j = 0; j < 14; j++) CHECK(echo(fd, NULL, sizes[j], 200) == 1);
        if (!lossy) CHECK(echo(fd, NULL, 65000, 500) == 1);
        close(fd);
    }
}

static void test_groups(void) {
    int index = if_nametoindex("eth0");
    union addr a = mk(GROUP4), b = mk("255.255.255.255"), c = mk("10.55.0.255"), d = mk(GROUP6);
    struct ip_mreqn m = { .imr_ifindex = index };
    int fd = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
    CHECK(!setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof(m)));
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)));
    CHECK(echo(fd, &a, 50, 200) == 1);
    // Without a default route, nothing but the card itself says where this goes
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "eth0", 5));
    CHECK(echo(fd, &b, 51, 200) == 1);
    CHECK(echo(fd, &c, 52, 200) == 1);
    close(fd);
    fd = socket(AF_INET6, SOCK_DGRAM, 0);
    d.v6.sin6_scope_id = index;
    CHECK(echo(fd, &d, 53, 200) == 1);
    CHECK(echo(fd, &d, 5000, 200) == 1);
    close(fd);
}

// Nobody has these addresses
static void test_nobody(void) {
    const char* to[] = { "10.55.0.99", "fd55::99" };
    for (int i = 0; i < 2; i++) {
        union addr a = mk(to[i]);
        int fd = socket(a.sa.sa_family, SOCK_STREAM, 0);
        long before = now_ms();
        FAILS(connect(fd, &a.sa, alen(&a)), EHOSTUNREACH);
        CHECK(now_ms() - before > 1500 && now_ms() - before < 5000);
        close(fd);
        // And a port that is closed
        a = mk(i ? PEER6 : PEER4);
        a.v4.sin_port = htons(1);
        fd = socket(a.sa.sa_family, SOCK_STREAM, 0);
        FAILS(connect(fd, &a.sa, alen(&a)), ECONNREFUSED);
        close(fd);
    }
}

struct in6_ifreq_ { struct in6_addr addr; unsigned prefix; int index; };

static void setup(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0), fd6 = socket(AF_INET6, SOCK_DGRAM, 0);
    struct ifreq r = { .ifr_name = "lo", .ifr_flags = IFF_UP };
    // Errors about our own packets take this way
    CHECK(!ioctl(fd, SIOCSIFFLAGS, &r));
    r = (struct ifreq) { .ifr_name = "eth0" };
    struct sockaddr_in* sin = (void*)&r.ifr_addr;
    *sin = mk(OWN4).v4;
    CHECK(!ioctl(fd, SIOCSIFADDR, &r));
    inet_pton(AF_INET, "255.255.255.0", &sin->sin_addr);
    CHECK(!ioctl(fd, SIOCSIFNETMASK, &r));
    inet_pton(AF_INET, "10.55.0.255", &sin->sin_addr);
    CHECK(!ioctl(fd, SIOCSIFBRDADDR, &r));
    CHECK(!ioctl(fd, SIOCGIFFLAGS, &r));
    r.ifr_flags |= IFF_UP;
    CHECK(!ioctl(fd, SIOCSIFFLAGS, &r));
    struct in6_ifreq_ r6 = { mk(OWN6).v6.sin6_addr, 64, if_nametoindex("eth0") };
    CHECK(!ioctl(fd6, SIOCSIFADDR, &r6));
    // While it runs, so that it has to start again with other buffers
    if (mtu) { r = (struct ifreq) { .ifr_name = "eth0", .ifr_mtu = mtu }; CHECK(!ioctl(fd, SIOCSIFMTU, &r)); }
    close(fd); close(fd6);

    // The address is ours after nobody has objected
    union addr a = mk(OWN6);
    a.v6.sin6_port = 0;
    int bound = -1;
    for (int i = 0; i < 40 && bound; i++) {
        fd = socket(AF_INET6, SOCK_DGRAM, 0);
        bound = bind(fd, &a.sa, sizeof(a.v6));
        close(fd);
        if (bound) sleep_ms(100);
    }
    CHECK(!bound);
}

static int has_routes(void) {
    char buf[4096] = "";
    int fd = open("/proc/net/route", O_RDONLY);
    CHECK(read(fd, buf, sizeof(buf) - 1) > 0);
    close(fd);
    return strstr(buf, "eth0\t") != NULL;
}

// Without an address, the routes through the card are gone. This has to be the last test.
static void test_remove(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct rtentry route = { .rt_flags = RTF_UP | RTF_GATEWAY };
    union addr peer = mk(PEER4), none = { .v4.sin_family = AF_INET }, far = { .v4 = { AF_INET, htons(PORT), { htonl(0xC6336401) } } };
    memcpy(&route.rt_gateway, &peer, sizeof(route.rt_gateway));
    ((struct sockaddr_in*)&route.rt_gateway)->sin_port = 0;
    memcpy(&route.rt_dst, &none, sizeof(route.rt_dst));
    memcpy(&route.rt_genmask, &none, sizeof(route.rt_genmask));
    CHECK(!ioctl(fd, SIOCADDRT, &route));
    CHECK(!connect(fd, &far.sa, alen(&far)) && has_routes());
    close(fd);
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq r = { .ifr_name = "eth0", .ifr_addr.sa_family = AF_INET };
    CHECK(!ioctl(fd, SIOCSIFADDR, &r));
    CHECK(!has_routes());
    FAILS(connect(fd, &far.sa, alen(&far)), ENETUNREACH);
    close(fd);
}

static void show(const char* path) {
    char buf[4096];
    int fd = open(path, O_RDONLY), n;
    while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0) write(1, buf, n);
    close(fd);
}

static const struct test tests[] = {
    { "setup", setup }, { "udp", test_udp }, { "tcp", test_tcp }, { "accept", test_accept }, { "many", test_many },
    { "groups", test_groups }, { "nobody", test_nobody },
    { "remove", test_remove },
};

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "peer")) return peer();
    klogctl(8, NULL, 8); // nic.sh looks for messages of the driver
    mkdir("/tmp", 0755);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mkdir("/sys", 0755);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    char line[512] = "", *p;
    int fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    if ((p = strstr(line, "lossy="))) lossy = atoi(p + 6);
    if ((p = strstr(line, "mbytes="))) mbytes = atoi(p + 7);
    if ((p = strstr(line, "mtu="))) mtu = atoi(p + 4);
    if ((p = strstr(line, "only="))) { argv[1] = strtok(p + 5, " \n"); argc = 2; run_tests(tests, 1, 1, argv); } else argc = 1;
    int bad = run_tests(tests, sizeof(tests) / sizeof(*tests), argc, argv);
    show("/proc/net/dev");
    show("/proc/net/snmp");
    if ((p = strstr(line, "irqs"))) show("/proc/interrupts");
    fflush(stdout);
    sleep_ms(50);
    printf(bad ? "TESTS FAILED\n" : "TESTS PASSED\n");
    sync();
    reboot(RB_POWER_OFF);
}
