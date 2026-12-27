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
    if (!capable()) return -EPERM;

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

    if (!capable()) return -EPERM;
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
    PROC_FILE("osrelease", show_osrelease),
    PROC_FILE("ostype", show_ostype),
    PROC_TEXT("overflowgid", "65534\n"),
    PROC_TEXT("overflowuid", "65534\n"),
    PROC_TEXT("pid_max", STRING(PID_MAX) "\n"),
    PROC_DIR("random", random_table),
    PROC_TEXT("randomize_va_space", "2\n"),
    PROC_TEXT("tainted", "0\n"),
    PROC_TEXT("threads-max", STRING(PID_MAX) "\n"),
    PROC_FILE("version", show_version),
    { 0 },
};

static const struct proc_entry fs_table[] = {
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

static const struct proc_entry net_table[] = {
    PROC_DIR("core", net_core_table),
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

const struct proc_entry proc_sys_table[] = {
    PROC_DIR("dev", dev_table),
    PROC_DIR("fs", fs_table),
    PROC_DIR("kernel", kernel_table),
    PROC_DIR("net", net_table),
    PROC_DIR("vm", vm_table),
    { 0 },
};
