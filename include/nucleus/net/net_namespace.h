#ifndef _NET_NAMESPACE_H
#define _NET_NAMESPACE_H

#include <nucleus/proc/cred.h>
#include <nucleus/proc/nsproxy.h>
#include <nucleus/proc/sched.h>
#include <nucleus/util/workqueue.h>

// A network of its own: interfaces, addresses, routes, ports and abstract names of sockets.
// Interfaces cannot move between them yet, so all but the first one only have "lo".

struct net_device;

struct net {
    struct ns_common ns;            // first
    struct user_namespace* user_ns;
    struct net_device* loopback_dev;
    struct work_struct cleanup;
};

extern struct net init_net;

struct net* create_net_ns(struct user_namespace* user_ns);

static inline struct net* get_net(struct net* net) {
    __atomic_add_fetch(&net->ns.count, 1, __ATOMIC_RELAXED);

    return net;
}

struct net* maybe_get_net(struct net* net);     // NULL if it is going away
void put_net(struct net* net);                  // also in a softirq

static inline struct net* current_net(void) {
    return current->nsproxy->net_ns;
}

// Whether the task has a right over this network
static inline bool net_capable(const struct net* net, int cap) {
    return ns_capable(net->user_ns, cap);
}

#endif // _NET_NAMESPACE_H
