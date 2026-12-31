#include <nucleus/fs/fsnotify.h>
#include <nucleus/ipc.h>
#include <nucleus/net/inet_sock.h>
#include <nucleus/net/socket.h>
#include <nucleus/random.h>
#include <nucleus/syscall.h>
#include <nucleus/tty/tty.h>
#include "internal.h"

// /proc/sys. Most values are fixed: they tell programs what the limits are.

#define STRING(x)  STRING_(x)
#define STRING_(x) #x

static void show_uts(struct seq_file* m, enum uts_name which) {
    char text[UTS_LENGTH + 1];

    uts_get(which, text);
    seq_printf(m, "%s\n", text);
}

static int write_uts(char* text, enum uts_name which) {
    if (!ns_capable(current->nsproxy->uts_ns->user_ns, CAP_SYS_ADMIN)) return -EPERM;

    usize length = 0;

    while (text[length] && text[length] != '\n')
        length++;

    uts_set(which, text, length);

    return 0;
}

static void show_ostype(struct seq_file* m) {
    show_uts(m, UTS_SYSNAME);
}

static void show_osrelease(struct seq_file* m) {
    show_uts(m, UTS_RELEASE);
}

static void show_version(struct seq_file* m) {
    show_uts(m, UTS_VERSION);
}

static void show_hostname(struct seq_file* m) {
    show_uts(m, UTS_NODENAME);
}

static void show_domainname(struct seq_file* m) {
    show_uts(m, UTS_DOMAINNAME);
}

static int write_hostname(struct task_struct* task, char* text, usize size) {
    (void)task;
    (void)size;

    return write_uts(text, UTS_NODENAME);
}

static int write_domainname(struct task_struct* task, char* text, usize size) {
    (void)task;
    (void)size;

    return write_uts(text, UTS_DOMAINNAME);
}

static void show_uuid(struct seq_file* m, const u8 id[16]) {
    for (int i = 0; i < 16; i++) {
        // Version 4, variant 1
        u8 byte = i == 6 ? (id[i] & 0x0F) | 0x40 : i == 8 ? (id[i] & 0x3F) | 0x80 : id[i];

        seq_printf(m, i == 4 || i == 6 || i == 8 || i == 10 ? "-%02x" : "%02x", byte);
    }

    seq_putc(m, '\n');
}

static void show_random_uuid(struct seq_file* m) {
    u8 id[16];

    get_random_bytes(id, sizeof(id));
    show_uuid(m, id);
}

static void show_boot_id(struct seq_file* m) {
    static mutex_t lock = MUTEX_INIT;
    static u8 id[16];
    static bool made = false;

    mutex_lock(&lock);

    if (!made)
        get_random_bytes(id, sizeof(id));

    made = true;
    mutex_unlock(&lock);
    show_uuid(m, id);
}

static void show_legacy_tiocsti(struct seq_file* m) {
    seq_printf(m, "%d\n", tty_legacy_tiocsti);
}

static int write_legacy_tiocsti(struct task_struct* task, char* text, usize size) {
    (void)task;
    (void)size;

    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if ((text[0] != '0' && text[0] != '1') || (text[1] && text[1] != '\n')) return -EINVAL;

    tty_legacy_tiocsti = text[0] == '1';

    return 0;
}

static const struct proc_entry random_table[] = {
    PROC_FILE("boot_id", show_boot_id),
    PROC_TEXT("entropy_avail", "256\n"),
    PROC_TEXT("poolsize", "256\n"),
    PROC_FILE("uuid", show_random_uuid),
    { 0 },
};

static const struct proc_entry kernel_table[] = {
    PROC_TEXT("cap_last_cap", "40\n"),
    { .name = "domainname", .mode = S_IFREG | 0644, .show = show_domainname, .write = write_domainname },
    { .name = "hostname", .mode = S_IFREG | 0644, .show = show_hostname, .write = write_hostname },
    PROC_TEXT("ngroups_max", STRING(NGROUPS_MAX) "\n"),
#ifdef CONFIG_SYSVIPC
    PROC_TEXT("msgmax", STRING(MSGMAX) "\n"),
    PROC_TEXT("msgmnb", STRING(MSGMNB) "\n"),
    PROC_TEXT("msgmni", STRING(MSGMNI) "\n"),
#endif
    PROC_FILE("osrelease", show_osrelease),
    PROC_FILE("ostype", show_ostype),
    PROC_TEXT("overflowgid", "65534\n"),
    PROC_TEXT("overflowuid", "65534\n"),
    PROC_TEXT("pid_max", STRING(PID_MAX) "\n"),
    PROC_DIR("random", random_table),
    PROC_TEXT("randomize_va_space", "2\n"),
#ifdef CONFIG_SYSVIPC
    PROC_TEXT("sem", STRING(SEMMSL) "\t1024000000\t" STRING(SEMOPM) "\t" STRING(SEMMNI) "\n"),
    PROC_TEXT("shmall", "18446744073692774399\n"),
    PROC_TEXT("shmmax", "18446744073692774399\n"),
    PROC_TEXT("shmmni", STRING(SHMMNI) "\n"),
#endif
    PROC_TEXT("tainted", "0\n"),
    PROC_TEXT("threads-max", STRING(PID_MAX) "\n"),
    PROC_FILE("version", show_version),
    { 0 },
};

#ifdef CONFIG_INOTIFY
static const struct proc_entry inotify_table[] = {
    PROC_TEXT("max_queued_events", STRING(INOTIFY_MAX_EVENTS) "\n"),
    PROC_TEXT("max_user_instances", "1024\n"),
    PROC_TEXT("max_user_watches", STRING(INOTIFY_MAX_WATCHES) "\n"),
    { 0 },
};
#endif

static const struct proc_entry fs_table[] = {
#ifdef CONFIG_INOTIFY
    PROC_DIR("inotify", inotify_table),
#endif
    PROC_TEXT("nr_open", STRING(VFS_MAX_FDS) "\n"),
    PROC_TEXT("overflowgid", "65534\n"),
    PROC_TEXT("overflowuid", "65534\n"),
    PROC_TEXT("pipe-max-size", "65536\n"),
    { 0 },
};

// Memory is never promised in advance, so nothing is ever refused
static const struct proc_entry vm_table[] = {
    PROC_TEXT("max_map_count", STRING(MAX_MAP_COUNT) "\n"),
    PROC_TEXT("mmap_min_addr", "65536\n"),
    PROC_TEXT("overcommit_memory", "1\n"),
    { 0 },
};

static const struct proc_entry net_core_table[] = {
    PROC_TEXT("rmem_default", STRING(SOCK_BUF_SIZE) "\n"),
    PROC_TEXT("rmem_max", STRING(SOCK_BUF_SIZE) "\n"),
    PROC_TEXT("somaxconn", STRING(SOMAXCONN) "\n"),
    PROC_TEXT("wmem_default", STRING(SOCK_BUF_SIZE) "\n"),
    PROC_TEXT("wmem_max", STRING(SOCK_BUF_SIZE) "\n"),
    { 0 },
};

static const struct proc_entry net_unix_table[] = {
    PROC_TEXT("max_dgram_qlen", STRING(UNIX_MAX_DGRAM_QLEN) "\n"),
    { 0 },
};

#ifdef CONFIG_INET
static const struct proc_entry net_ipv4_table[] = {
    PROC_INT("icmp_echo_ignore_all", &net_sysctls.icmp_echo_ignore_all, 0, 1),
    PROC_INT("icmp_echo_ignore_broadcasts", &net_sysctls.icmp_echo_ignore_broadcasts, 0, 1),
    PROC_INT("ip_default_ttl", &net_sysctls.ip_default_ttl, 1, 255),
    PROC_INT("ip_forward", &net_sysctls.ip_forward, 0, 1),
    { .name = "ip_local_port_range", .mode = S_IFREG | 0644, .value = net_sysctls.local_port_range, .count = 2, .min = 1,
      .max = 65535 },
    PROC_INT("ip_unprivileged_port_start", &net_sysctls.unprivileged_port_start, 0, 65535),
    { .name = "ping_group_range", .mode = S_IFREG | 0644, .value = net_sysctls.ping_group_range, .count = 2 },
    PROC_TEXT("tcp_available_congestion_control", "cubic\n"),
    PROC_TEXT("tcp_congestion_control", "cubic\n"),
    PROC_INT("tcp_fin_timeout", &net_sysctls.tcp_fin_timeout, 1, 3600),
    PROC_INT("tcp_keepalive_intvl", &net_sysctls.tcp_keepalive_intvl, 1, 32767),
    PROC_INT("tcp_keepalive_probes", &net_sysctls.tcp_keepalive_probes, 1, 127),
    PROC_INT("tcp_keepalive_time", &net_sysctls.tcp_keepalive_time, 1, 32767),
    PROC_INT("tcp_max_syn_backlog", &net_sysctls.tcp_max_syn_backlog, 1, 65535),
    PROC_INT("tcp_retries2", &net_sysctls.tcp_retries2, 1, 255),
    PROC_INT("tcp_sack", &net_sysctls.tcp_sack, 0, 1),
    PROC_INT("tcp_syn_retries", &net_sysctls.tcp_syn_retries, 1, 127),
    PROC_INT("tcp_synack_retries", &net_sysctls.tcp_synack_retries, 1, 255),
    PROC_INT("tcp_timestamps", &net_sysctls.tcp_timestamps, 0, 2),
    PROC_INT("tcp_window_scaling", &net_sysctls.tcp_window_scaling, 0, 1),
    { 0 },
};

#ifdef CONFIG_IPV6
#define CONF6(field, high, func) \
    { .name = #field, .mode = S_IFREG | 0644, .value = &CONF6_OF.field, .max = high, .changed = func }
#define CONF6_TABLE(func) \
    CONF6(accept_dad, 2, func), CONF6(accept_ra, 2, func), CONF6(accept_ra_defrtr, 1, func), \
    CONF6(accept_ra_pinfo, 1, func), CONF6(addr_gen_mode, 3, func), CONF6(autoconf, 1, func), \
    CONF6(disable_ipv6, 1, func), CONF6(forwarding, 1, func), CONF6(hop_limit, 255, func), { 0 }

// "all" changes every interface at once, "default" is for those that come later
#define CONF6_OF net_sysctls.all6
static const struct proc_entry conf6_all_table[] = { CONF6_TABLE(addrconf_all_changed) };
#undef CONF6_OF
#define CONF6_OF net_sysctls.conf6
static const struct proc_entry conf6_default_table[] = { CONF6_TABLE(NULL) };

static const struct proc_entry net_ipv6_conf_table[] = {
    PROC_DIR("all", conf6_all_table),
    PROC_DIR("default", conf6_default_table),
    { 0 },
};

static const struct proc_entry net_ipv6_table[] = {
    PROC_INT("bindv6only", &net_sysctls.bindv6only, 0, 1),
    PROC_DIR("conf", net_ipv6_conf_table),
    { 0 },
};
#endif
#endif

static const struct proc_entry net_table[] = {
    PROC_DIR("core", net_core_table),
#ifdef CONFIG_INET
    PROC_DIR("ipv4", net_ipv4_table),
#ifdef CONFIG_IPV6
    PROC_DIR("ipv6", net_ipv6_table),
#endif
#endif
    PROC_DIR("unix", net_unix_table),
    { 0 },
};

static const struct proc_entry tty_table[] = {
    { .name = "legacy_tiocsti", .mode = S_IFREG | 0644, .show = show_legacy_tiocsti, .write = write_legacy_tiocsti },
    { 0 },
};

static const struct proc_entry dev_table[] = {
    PROC_DIR("tty", tty_table),
    { 0 },
};

static const struct proc_entry user_table[] = {
    { .name = "max_user_namespaces", .mode = S_IFREG | 0666, .show = show_max_user_namespaces,
      .write = write_max_user_namespaces },
    { 0 },
};

const struct proc_entry proc_sys_table[] = {
    PROC_DIR("dev", dev_table),
    PROC_DIR("fs", fs_table),
    PROC_DIR("kernel", kernel_table),
    PROC_DIR("net", net_table),
    PROC_DIR("user", user_table),
    PROC_DIR("vm", vm_table),
    { 0 },
};
