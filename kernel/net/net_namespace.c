#include <nucleus/errno.h>
#include <nucleus/init.h>
#include <nucleus/mem/slab.h>
#include <nucleus/net/ip.h>
#include <nucleus/net/net_namespace.h>
#include <nucleus/proc/sched.h>

struct net init_net = {
    .ns = { 1, CLONE_NEWNET, PROC_NET_INIT_INO },
    .user_ns = &init_user_ns,
};

// It can take a while until nobody uses the interfaces
static struct workqueue_struct* cleanup_queue;

struct net* maybe_get_net(struct net* net) {
    u32 count = __atomic_load_n(&net->ns.count, __ATOMIC_RELAXED);

    while (count) {
        if (__atomic_compare_exchange_n(&net->ns.count, &count, count + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return net;
    }

    return NULL;
}

// Interfaces go away with locks and waiting, but the last socket can end anywhere
static void cleanup_net(struct work_struct* work) {
    struct net* net = container_of(work, struct net, cleanup);

#ifdef CONFIG_INET
    if (net->loopback_dev) {
        unregister_netdev(net->loopback_dev);
        free_netdev(net->loopback_dev);
    }

    rtnl_lock();
    fib_flush_net(net);
    rtnl_unlock();
    synchronize_rcu();
#endif

    put_user_ns(net->user_ns);
    kfree(net);
}

void put_net(struct net* net) {
    if (net && !__atomic_sub_fetch(&net->ns.count, 1, __ATOMIC_ACQ_REL))
        queue_work(cleanup_queue, &net->cleanup);
}

struct net* create_net_ns(struct user_namespace* user_ns) {
    struct net* net = kzalloc(sizeof(*net));
    if (!net) return ERR_PTR(-ENOMEM);

    net->ns = (struct ns_common) { 1, CLONE_NEWNET, alloc_ns_id() };
    net->user_ns = get_user_ns(user_ns);
    init_work(&net->cleanup, cleanup_net);

#ifdef CONFIG_INET
    int error = loopback_create(net);

    if (error) {
        put_net(net);
        return ERR_PTR(error);
    }
#endif

    return net;
}

static int net_ns_init(void) {
    cleanup_queue = alloc_ordered_workqueue("netns");

    return cleanup_queue ? 0 : -ENOMEM;
}

subsys_initcall(net_ns_init);
