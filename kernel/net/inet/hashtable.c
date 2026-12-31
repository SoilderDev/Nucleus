#include <nucleus/random.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/proc/sched.h>

// Finds sockets by their ports and addresses, for UDP, TCP and ping

void inet_hashinfo_init(struct inet_hashinfo* info) {
    for (u32 i = 0; i < INET_HASH_SIZE; i++)
        INIT_LIST_HEAD(&info->bind[i].list);
    for (u32 i = 0; i < INET_CONN_SIZE; i++)
        INIT_LIST_HEAD(&info->conn[i].list);
}

static struct inet_bucket* bind_bucket(struct inet_hashinfo* info, u16 port) {
    return &info->bind[port % INET_HASH_SIZE];
}

static u32 hash_conn(const struct in6_addr* a, be16_t aport, const struct in6_addr* b, be16_t bport) {
    static u32 secret = 0;
    u32 hash;

    // Otherwise somebody could choose connections that all land in one bucket
    if (!secret)
        secret = (u32)get_random_u64() | 1;

    hash = secret ^ ((u32)aport << 16 | bport);

    for (int i = 0; i < 4; i++) {
        hash = (hash ^ a->s6_addr32[i]) * 0x9E3779B1U;
        hash = (hash ^ hash >> 15 ^ b->s6_addr32[i]) * 0x85EBCA6BU;
    }

    return hash ^ hash >> 16;
}

// Ports ------------------------------------------------------------------------------------

// Whether two sockets would both get packets for the same address
static bool overlap(const struct inet_sock* a, const struct inet_sock* b) {
    const struct inet_sock* any = inet_addr_any(&a->rcv_saddr) ? a : inet_addr_any(&b->rcv_saddr) ? b : NULL;
    const struct inet_sock* other = any == a ? b : a;

    if (!any) return ipv6_addr_equal(&a->rcv_saddr, &b->rcv_saddr);

    bool any_v4 = ipv6_addr_v4mapped(&any->rcv_saddr), other_v4 = ipv6_addr_v4mapped(&other->rcv_saddr);

    if (any_v4 == other_v4) return true;

    // One of them is 0.0.0.0 or an IPv4 address, and the other :: or an IPv6 address
    const struct inet_sock* v6 = any_v4 ? other : any;

    return inet_addr_any(&v6->rcv_saddr) && !v6->v6only;
}

// Whether b, which has the port already, keeps a from getting it
static bool conflicts(const struct sock* a, const struct sock* b) {
    if (a->net != b->net) return false;
    if (a->bound_dev_if && b->bound_dev_if && a->bound_dev_if != b->bound_dev_if) return false;
    if (sock_flag(a, SO_REUSEPORT) && sock_flag(b, SO_REUSEPORT) && a->uid == b->uid) return false;

    // For TCP, only as long as the other one is not listening. Old connections do not matter.
    if (sock_flag(a, SO_REUSEADDR) && sock_flag(b, SO_REUSEADDR) &&
        (a->type != SOCK_STREAM || b->state != TCP_LISTEN)) return false;

    return overlap(inet_sk(a), inet_sk(b));
}

static bool try_port(struct inet_hashinfo* info, struct sock* sk, u16 port) {
    struct inet_bucket* bucket = bind_bucket(info, port);
    struct inet_sock* other;
    bool ok = true;

    spin_lock_bh(&bucket->lock);

    list_for_each_entry(other, &bucket->list, bind_node) {
        if (other->num == port && &other->sk != sk && conflicts(sk, &other->sk)) {
            ok = false;
            break;
        }
    }

    if (ok && list_empty(&inet_sk(sk)->bind_node)) {
        inet_sk(sk)->num = port;
        inet_sk(sk)->sport = htons(port);
        list_add_tail(&inet_sk(sk)->bind_node, &bucket->list);
    }

    spin_unlock_bh(&bucket->lock);

    return ok;
}

int inet_get_port(struct inet_hashinfo* info, struct sock* sk, u16 port) {
    u32 low = net_sysctls.local_port_range[0], high = net_sysctls.local_port_range[1];

    if (port) return try_port(info, sk, port) ? 0 : -EADDRINUSE;

    u32 count = high - low + 1;
    u32 start = get_random_u64() % count;

    for (u32 i = 0; i < count; i++) {
        if (try_port(info, sk, low + (start + i) % count)) return 0;
    }

    return -EADDRINUSE;
}

void inet_put_port(struct inet_hashinfo* info, struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);

    if (!inet->num) return;

    struct inet_bucket* bucket = bind_bucket(info, inet->num);

    spin_lock_bh(&bucket->lock);
    list_del(&inet->bind_node);
    spin_unlock_bh(&bucket->lock);
    inet->num = 0;
}

void inet_inherit_port(struct inet_hashinfo* info, struct sock* sk, struct sock* child) {
    struct inet_bucket* bucket = bind_bucket(info, inet_sk(sk)->num);

    spin_lock_bh(&bucket->lock);
    inet_sk(child)->num = inet_sk(sk)->num;
    list_add_tail(&inet_sk(child)->bind_node, &bucket->list);
    spin_unlock_bh(&bucket->lock);
}

// Lookup --------------------------------------------------------------------------------------

int inet_score(const struct inet_sock* inet, const struct in6_addr* saddr, be16_t sport,
               const struct in6_addr* daddr, be16_t dport, int iif) {
    bool v4 = ipv6_addr_v4mapped(saddr);
    int score = 1;

    if (inet->num != ntohs(dport)) return -1;
    if (v4 ? inet->v6only : !sk_is_v6(&inet->sk)) return -1;

    if (!inet_addr_any(&inet->rcv_saddr)) {
        if (!ipv6_addr_equal(&inet->rcv_saddr, daddr)) return -1;
        score += 4;
    } else if (!v4 && ipv6_addr_v4mapped(&inet->rcv_saddr)) {
        return -1;
    }

    if (!inet_addr_any(&inet->daddr)) {
        if (!ipv6_addr_equal(&inet->daddr, saddr)) return -1;
        score += 4;
    }

    if (inet->dport) {
        if (inet->dport != sport) return -1;
        score += 4;
    }

    if (inet->sk.bound_dev_if) {
        if (inet->sk.bound_dev_if != iif) return -1;
        score += 4;
    }

    return score + (v4 != sk_is_v6(&inet->sk));
}

struct sock* inet_lookup(struct inet_hashinfo* info, const struct net* net, const struct in6_addr* saddr, be16_t sport,
                         const struct in6_addr* daddr, be16_t dport, int iif, u8 state) {
    struct inet_bucket* bucket = bind_bucket(info, ntohs(dport));
    struct inet_sock* inet;
    struct sock* best = NULL;
    int best_score = 0;
    u32 equals = 0;
    u32 hash = hash_conn(saddr, sport, daddr, dport);

    spin_lock_bh(&bucket->lock);

    list_for_each_entry(inet, &bucket->list, bind_node) {
        if (inet->sk.net != net || (state && inet->sk.state != state)) continue;

        int score = inet_score(inet, saddr, sport, daddr, dport, iif);

        if (score > best_score) {
            best = &inet->sk;
            best_score = score;
            equals = 1;
        } else if (score == best_score && best && sock_flag(&inet->sk, SO_REUSEPORT)) {
            // Several servers share a port: the same client always gets the same one
            if ((hash ^ hash >> 7) * 0x9E3779B1U % ++equals == 0)
                best = &inet->sk;
        }
    }

    if (best && !sock_hold_not_zero(best))
        best = NULL;

    spin_unlock_bh(&bucket->lock);

    return best;
}

static struct inet_sock* find_conn(struct inet_bucket* bucket, const struct net* net, const struct in6_addr* saddr, be16_t sport,
                                   const struct in6_addr* daddr, be16_t dport, int iif) {
    struct inet_sock* inet;

    list_for_each_entry(inet, &bucket->list, hash_node) {
        if (inet->sk.net == net && inet->dport == sport && inet->sport == dport && ipv6_addr_equal(&inet->daddr, saddr) &&
            ipv6_addr_equal(&inet->saddr, daddr) && (!inet->sk.bound_dev_if || !iif || inet->sk.bound_dev_if == iif))
            return inet;
    }

    return NULL;
}

struct sock* inet_lookup_conn(struct inet_hashinfo* info, const struct net* net, const struct in6_addr* saddr, be16_t sport,
                              const struct in6_addr* daddr, be16_t dport, int iif) {
    struct inet_bucket* bucket = &info->conn[hash_conn(saddr, sport, daddr, dport) % INET_CONN_SIZE];

    spin_lock_bh(&bucket->lock);

    struct inet_sock* inet = find_conn(bucket, net, saddr, sport, daddr, dport, iif);
    struct sock* sk = inet && sock_hold_not_zero(&inet->sk) ? &inet->sk : NULL;

    spin_unlock_bh(&bucket->lock);

    return sk;
}

int inet_hash_conn(struct inet_hashinfo* info, struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);
    struct inet_bucket* bucket = &info->conn[hash_conn(&inet->daddr, inet->dport, &inet->saddr, inet->sport) %
                                             INET_CONN_SIZE];

    spin_lock_bh(&bucket->lock);

    bool taken = find_conn(bucket, sk->net, &inet->daddr, inet->dport, &inet->saddr, inet->sport, sk->bound_dev_if);

    if (!taken)
        list_add(&inet->hash_node, &bucket->list);

    spin_unlock_bh(&bucket->lock);

    return taken ? -EADDRNOTAVAIL : 0;
}

void inet_unhash_conn(struct inet_hashinfo* info, struct sock* sk) {
    struct inet_sock* inet = inet_sk(sk);

    if (list_empty(&inet->hash_node)) return;

    struct inet_bucket* bucket = &info->conn[hash_conn(&inet->daddr, inet->dport, &inet->saddr, inet->sport) %
                                             INET_CONN_SIZE];

    spin_lock_bh(&bucket->lock);
    list_del(&inet->hash_node);
    spin_unlock_bh(&bucket->lock);
}
