#include <nucleus/kernel.h>
#include <nucleus/errno.h>
#include <nucleus/string.h>
#include <nucleus/arch/io.h>
#include <nucleus/arch/process.h>
#include <nucleus/fs/vfs.h>
#include <nucleus/mem/mm.h>
#include <nucleus/proc/ptrace.h>
#include <nucleus/proc/sched.h>
#include <nucleus/syscall.h>
#include <nucleus/uaccess.h>
#include "ia32.h"

#ifdef CONFIG_IA32_EMULATION

// The system calls of the i386. Most are the native ones with another number, which look at
// in_ia32_syscall() where longs, pointers or times are in memory. Those with other
// arguments or structures are here. They often let the native call fill a structure in
// scratch memory first.

typedef i64 (*ia32_fn_t)(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f);

#define IA32(name) static i64 call_##name(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f)
#define UNUSED     ((void)a, (void)b, (void)c, (void)d, (void)e, (void)f)

#define RED_ZONE 128

void* ia32_scratch(usize size) {
    struct thread_struct* t = &current->thread;
    u64 from = t->scratch ? t->scratch : task_pt_regs(current)->rsp - RED_ZONE;

    t->scratch = (from - size) & ~15ULL;

    return (void*)t->scratch;
}

static i64 native_call(u32 nr, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    return syscall_dispatch(nr, a, b, c, d, e, f);
}

#define NATIVE_(nr, a, b, c, d, e, f, ...) \
    native_call(nr, (u64)(a), (u64)(b), (u64)(c), (u64)(d), (u64)(e), (u64)(f))
#define NATIVE(name, ...) NATIVE_(__NR_##name, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)

static u64 join(u32 low, u32 high) {
    return low | (u64)high << 32;
}

static void* pointer(u32 value) {
    return (void*)(u64)value;
}

// Files

#define STAT64_SIZE   96
#define STAT_WORDS    18            // of the native structure
#define STAT_NLINK    2
#define STAT_MODE_UID 3
#define STAT_GID      4
#define STAT_RDEV     5
#define STAT_SIZE     6
#define STAT_BLKSIZE  7
#define STAT_BLOCKS   8
#define STAT_TIMES    9

struct stat32 {
    u32 dev, ino;
    u16 mode, nlink, uid, gid;
    u32 rdev, size, blksize, blocks;
    u32 times[6];
    u32 unused[2];
};

struct stat64_32 {
    u64 dev;
    u32 pad0, short_ino, mode, nlink, uid, gid;
    u64 rdev;
    u32 pad1;
    i64 size;
    u32 blksize;
    u64 blocks;
    u32 times[6];
    u64 ino;
} __attribute__((packed));

_Static_assert(sizeof(struct stat32) == 64, "bad stat layout");
_Static_assert(sizeof(struct stat64_32) == STAT64_SIZE, "bad stat64 layout");

static u16 short_id(u32 id) {
    return id > 0xFFFF ? 65534 : id;
}

static i64 put_stat(i64 result, const u64* native, u32 user, bool large) {
    u64 st[STAT_WORDS];

    if (result) return result;
    if (copy_from_user(st, native, sizeof(st))) return -EFAULT;

    if (large) {
        struct stat64_32 out = {
            .dev = st[0], .short_ino = st[1], .ino = st[1], .nlink = st[STAT_NLINK], .mode = st[STAT_MODE_UID],
            .uid = st[STAT_MODE_UID] >> 32, .gid = st[STAT_GID], .rdev = st[STAT_RDEV], .size = st[STAT_SIZE],
            .blksize = st[STAT_BLKSIZE], .blocks = st[STAT_BLOCKS],
        };

        for (int i = 0; i < 6; i++)
            out.times[i] = st[STAT_TIMES + i];

        return copy_to_user(pointer(user), &out, sizeof(out)) ? -EFAULT : 0;
    }

    struct stat32 out = {
        .dev = st[0], .ino = st[1], .nlink = st[STAT_NLINK], .mode = st[STAT_MODE_UID],
        .uid = short_id(st[STAT_MODE_UID] >> 32), .gid = short_id(st[STAT_GID]), .rdev = st[STAT_RDEV],
        .size = st[STAT_SIZE], .blksize = st[STAT_BLKSIZE], .blocks = st[STAT_BLOCKS],
    };

    if (st[STAT_SIZE] > INT32_MAX || out.ino != st[1]) return -EOVERFLOW;

    for (int i = 0; i < 6; i++)
        out.times[i] = st[STAT_TIMES + i];

    return copy_to_user(pointer(user), &out, sizeof(out)) ? -EFAULT : 0;
}

#define STAT_CALL(name, large, call)                        \
    IA32(name) {                                            \
        UNUSED;                                             \
        u64* st = ia32_scratch(STAT_WORDS * 8 + 32);        \
        return put_stat(call, st, b, large);                \
    }

STAT_CALL(stat, false, NATIVE(stat, a, st))
STAT_CALL(lstat, false, NATIVE(lstat, a, st))
STAT_CALL(fstat, false, NATIVE(fstat, a, st))
STAT_CALL(stat64, true, NATIVE(stat, a, st))
STAT_CALL(lstat64, true, NATIVE(lstat, a, st))
STAT_CALL(fstat64, true, NATIVE(fstat, a, st))

IA32(fstatat64) {
    UNUSED;
    u64* st = ia32_scratch(STAT_WORDS * 8 + 32);

    return put_stat(NATIVE(newfstatat, a, b, st, d), st, c, true);
}

// type, bsize, blocks, bfree, bavail, files, ffree, fsid, namelen, frsize, flags
#define STATFS_WORDS 11

struct statfs64_32 {
    u32 type, bsize;
    u64 blocks, bfree, bavail, files, ffree;
    u32 fsid[2], namelen, frsize, flags, spare[4];
} __attribute__((packed));

_Static_assert(sizeof(struct statfs64_32) == 84, "bad statfs64 layout");

static i64 put_statfs(i64 result, const u64* native, u32 user, bool large) {
    u64 st[STATFS_WORDS];

    if (result) return result;
    if (copy_from_user(st, native, sizeof(st))) return -EFAULT;

    if (large) {
        struct statfs64_32 out = {
            .type = st[0], .bsize = st[1], .blocks = st[2], .bfree = st[3], .bavail = st[4],
            .files = st[5], .ffree = st[6],
            .fsid = { st[7], st[7] >> 32 }, .namelen = st[8], .frsize = st[9], .flags = st[10],
        };

        return copy_to_user(pointer(user), &out, sizeof(out)) ? -EFAULT : 0;
    }

    u32 out[16] = { st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7], st[7] >> 32, st[8], st[9], st[10] };

    if ((st[2] | st[3] | st[4] | st[5] | st[6]) >> 32) return -EOVERFLOW;

    return copy_to_user(pointer(user), out, sizeof(out)) ? -EFAULT : 0;
}

IA32(statfs) { UNUSED; u64* st = ia32_scratch(128); return put_statfs(NATIVE(statfs, a, st), st, b, false); }
IA32(fstatfs) { UNUSED; u64* st = ia32_scratch(128); return put_statfs(NATIVE(fstatfs, a, st), st, b, false); }

IA32(statfs64) {
    UNUSED;
    u64* st = ia32_scratch(128);

    return b != 84 && b != 88 ? -EINVAL : put_statfs(NATIVE(statfs, a, st), st, c, true);
}

IA32(fstatfs64) {
    UNUSED;
    u64* st = ia32_scratch(128);

    return b != 84 && b != 88 ? -EINVAL : put_statfs(NATIVE(fstatfs, a, st), st, c, true);
}

IA32(lseek) { UNUSED; return NATIVE(lseek, a, (i64)(i32)b, c); }

IA32(llseek) {
    UNUSED;
    i64 result = NATIVE(lseek, a, join(c, b), e);

    return result < 0 ? result : put_user(result, (i64*)pointer(d)) ? -EFAULT : 0;
}

IA32(truncate) { UNUSED; return NATIVE(truncate, a, (i64)(i32)b); }
IA32(ftruncate) { UNUSED; return NATIVE(ftruncate, a, (i64)(i32)b); }
IA32(truncate64) { UNUSED; return NATIVE(truncate, a, join(b, c)); }
IA32(ftruncate64) { UNUSED; return NATIVE(ftruncate, a, join(b, c)); }
IA32(pread64) { UNUSED; return NATIVE(pread64, a, b, c, join(d, e)); }
IA32(pwrite64) { UNUSED; return NATIVE(pwrite64, a, b, c, join(d, e)); }
IA32(preadv) { UNUSED; return NATIVE(preadv, a, b, c, join(d, e)); }
IA32(pwritev) { UNUSED; return NATIVE(pwritev, a, b, c, join(d, e)); }
IA32(preadv2) { UNUSED; return NATIVE(preadv2, a, b, c, join(d, e), 0, f); }
IA32(pwritev2) { UNUSED; return NATIVE(pwritev2, a, b, c, join(d, e), 0, f); }
IA32(readahead) { UNUSED; return NATIVE(readahead, a, join(b, c), d); }
IA32(fadvise64) { UNUSED; return NATIVE(fadvise64, a, join(b, c), d, e); }
IA32(fadvise64_64) { UNUSED; return NATIVE(fadvise64, a, join(b, c), join(d, e), f); }
IA32(fallocate) { UNUSED; return NATIVE(fallocate, a, b, join(c, d), join(e, f)); }
IA32(umount) { UNUSED; return NATIVE(umount2, a, 0); }

IA32(sendfile) {
    UNUSED;
    if (!c) return NATIVE(sendfile, a, b, 0, d);

    i64* scratch = ia32_scratch(sizeof(i64));
    i32 start;
    i64 end;

    if (get_user(start, (i32*)pointer(c)) || put_user((i64)start, scratch)) return -EFAULT;

    i64 result = NATIVE(sendfile, a, b, scratch, d);

    if (get_user(end, scratch) || put_user((i32)end, (i32*)pointer(c))) return -EFAULT;

    return result;
}

struct flock64_32 {
    i16 type, whence;
    i64 start, len;
    i32 pid;
} __attribute__((packed));

struct flock32 {
    i16 type, whence;
    i32 start, len, pid;
};

static i64 lock_call(u32 fd, u32 cmd, u32 user, bool large) {
    struct flock* scratch = ia32_scratch(sizeof(struct flock));
    struct flock lock;
    struct flock64_32 l;
    struct flock32 s;

    memset(&lock, 0, sizeof(lock));

    if (large ? copy_from_user(&l, pointer(user), sizeof(l)) : copy_from_user(&s, pointer(user), sizeof(s)))
        return -EFAULT;

    if (large)
        lock = (struct flock) { l.type, l.whence, l.start, l.len, l.pid };
    else
        lock = (struct flock) { s.type, s.whence, s.start, s.len, s.pid };

    if (copy_to_user(scratch, &lock, sizeof(lock))) return -EFAULT;

    i64 result = NATIVE(fcntl, fd, cmd, scratch);

    if (result || (cmd != F_GETLK && cmd != F_OFD_GETLK)) return result;
    if (copy_from_user(&lock, scratch, sizeof(lock))) return -EFAULT;

    if (large) {
        l = (struct flock64_32) { lock.l_type, lock.l_whence, lock.l_start, lock.l_len, lock.l_pid };
        return copy_to_user(pointer(user), &l, sizeof(l)) ? -EFAULT : 0;
    }

    if (lock.l_start > INT32_MAX || lock.l_len > INT32_MAX) return -EOVERFLOW;

    s = (struct flock32) { lock.l_type, lock.l_whence, lock.l_start, lock.l_len, lock.l_pid };

    return copy_to_user(pointer(user), &s, sizeof(s)) ? -EFAULT : 0;
}

#define F_GETLK64_32 12

IA32(fcntl) {
    UNUSED;

    if (b >= F_GETLK && b < F_GETLK + 3) return lock_call(a, b, c, false);
    if (b >= F_GETLK64_32 && b < F_GETLK64_32 + 3) return lock_call(a, b - F_GETLK64_32 + F_GETLK, c, true);
    if (b >= F_OFD_GETLK && b <= F_OFD_SETLKW) return lock_call(a, b, c, true);

    return NATIVE(fcntl, a, b, c);
}

// Device requests whose structures have pointers or longs. A command contains the size of
// its structure, so that a native driver rejects all others by itself.

#define SIOCGIFCONF  0x8912
#define SIOCETHTOOL  0x8946
#define SIOC_FIRST   0x8901
#define SIOC_LAST    0x89FF
#define SIOC_ARP_FIRST 0x8953           // plain structures from here to SIOCGRARP
#define SIOC_ARP_LAST  0x8962
#define BLKGETSIZE   0x1260
#define BLKGETSIZE64 0x80041272
#define BLKBSZGET    0x80041270
#define BLKBSZSET    0x40041271
#define DRM_VERSION32    0xC0246400
#define DRM_VERSION      0xC0406400
#define DRM_GET_UNIQUE32 0xC0086401
#define DRM_GET_UNIQUE   0xC0106401
#define DRM_WAIT_VBLANK32 0xC010643A
#define DRM_WAIT_VBLANK   0xC018643A

#define IFREQ_SIZE     40
#define IFREQ32_SIZE   32
#define IFREQ_DATA     16               // of the pointer
#define MAX_INTERFACES 32

static i64 interface_ioctl(u32 fd, u32 cmd, u32 user) {
    u8 ifr[IFREQ_SIZE] = { 0 };
    u8* scratch = ia32_scratch(sizeof(ifr));

    // The kernel's structure is only longer. The pointer in one for ethtool gets its upper
    // half from the zeros.
    if (copy_from_user(ifr, pointer(user), IFREQ32_SIZE)) return -EFAULT;

    if (cmd == SIOCETHTOOL)
        memset(ifr + IFREQ_DATA + sizeof(u32), 0, sizeof(u32));

    if (copy_to_user(scratch, ifr, sizeof(ifr))) return -EFAULT;

    i64 result = NATIVE(ioctl, fd, cmd, scratch);

    if (result >= 0 && cmd != SIOCETHTOOL &&
        (copy_from_user(ifr, scratch, IFREQ32_SIZE) || copy_to_user(pointer(user), ifr, IFREQ32_SIZE))) return -EFAULT;

    return result;
}

static i64 interface_list(u32 fd, u32 user) {
    struct { i32 length; u32 buffer; } conf;
    struct { i32 length; u32 pad; u64 buffer; } native = { 0 };

    if (copy_from_user(&conf, pointer(user), sizeof(conf))) return -EFAULT;

    int room = conf.length < 0 ? 0 : conf.length / IFREQ32_SIZE;

    if (room > MAX_INTERFACES)
        room = MAX_INTERFACES;

    u8* list = ia32_scratch(MAX_INTERFACES * IFREQ_SIZE);
    void* scratch = ia32_scratch(sizeof(native));

    native.length = room * IFREQ_SIZE;
    native.buffer = conf.buffer ? (u64)list : 0;

    if (copy_to_user(scratch, &native, sizeof(native))) return -EFAULT;

    i64 result = NATIVE(ioctl, fd, SIOCGIFCONF, scratch);

    if (result < 0) return result;
    if (copy_from_user(&native, scratch, sizeof(native))) return -EFAULT;

    int count = native.length / IFREQ_SIZE;

    for (int i = 0; conf.buffer && i < count; i++) {
        u8 ifr[IFREQ32_SIZE];

        if (copy_from_user(ifr, list + i * IFREQ_SIZE, sizeof(ifr)) ||
            copy_to_user((u8*)pointer(conf.buffer) + i * IFREQ32_SIZE, ifr, sizeof(ifr))) return -EFAULT;
    }

    return put_user(count * IFREQ32_SIZE, (i32*)pointer(user)) ? -EFAULT : 0;
}

// Three numbers, and three pairs of a length and a pointer
static i64 drm_version(u32 fd, u32 user) {
    u32 v[9];
    u64* scratch = ia32_scratch(64);

    if (copy_from_user(v, pointer(user), sizeof(v))) return -EFAULT;

    u64 native[8] = { join(v[0], v[1]), v[2], v[3], v[4], v[5], v[6], v[7], v[8] };

    if (copy_to_user(scratch, native, sizeof(native))) return -EFAULT;

    i64 result = NATIVE(ioctl, fd, DRM_VERSION, scratch);

    if (result) return result;
    if (copy_from_user(native, scratch, sizeof(native))) return -EFAULT;

    v[0] = native[0];
    v[1] = native[0] >> 32;

    for (int i = 1; i < 8; i++)
        v[i + 1] = native[i];

    return copy_to_user(pointer(user), v, sizeof(v)) ? -EFAULT : 0;
}

// A structure of `count` longs and pointers
static i64 words_ioctl(u32 fd, u32 cmd, u32 user, usize count) {
    u64 values[2];
    u64* scratch = ia32_scratch(sizeof(values));

    if (get_user_words(values, pointer(user), count) || copy_to_user(scratch, values, count * sizeof(u64)))
        return -EFAULT;

    i64 result = NATIVE(ioctl, fd, cmd, scratch);

    if (result < 0) return result;
    if (copy_from_user(values, scratch, count * sizeof(u64)) || put_user_words(pointer(user), values, count))
        return -EFAULT;

    return result;
}

static i64 wait_vblank(u32 fd, u32 user) {
    struct { u32 type, sequence; i32 sec, usec; } v;
    struct { u32 type, sequence; i64 sec, usec; } native;
    void* scratch = ia32_scratch(sizeof(native));

    if (copy_from_user(&v, pointer(user), sizeof(v))) return -EFAULT;

    native.type = v.type;
    native.sequence = v.sequence;
    native.sec = (u32)v.sec;                // user data in a request
    native.usec = 0;

    if (copy_to_user(scratch, &native, sizeof(native))) return -EFAULT;

    i64 result = NATIVE(ioctl, fd, DRM_WAIT_VBLANK, scratch);

    if (result) return result;
    if (copy_from_user(&native, scratch, sizeof(native))) return -EFAULT;

    v.type = native.type;
    v.sequence = native.sequence;
    v.sec = native.sec;
    v.usec = native.usec;

    return copy_to_user(pointer(user), &v, sizeof(v)) ? -EFAULT : 0;
}

IA32(ioctl) {
    UNUSED;

    switch (b) {
    case SIOCGIFCONF: return interface_list(a, c);
    case BLKGETSIZE: return words_ioctl(a, b, c, 1);
    // Their numbers contain the size of size_t, but what they store does not have it
    case BLKGETSIZE64: return NATIVE(ioctl, a, 0x80081272, c);
    case BLKBSZGET: return NATIVE(ioctl, a, 0x80081270, c);
    case BLKBSZSET: return NATIVE(ioctl, a, 0x40081271, c);
    case DRM_VERSION32: return drm_version(a, c);
    case DRM_GET_UNIQUE32: return words_ioctl(a, DRM_GET_UNIQUE, c, 2);
    case DRM_WAIT_VBLANK32: return wait_vblank(a, c);
    }

    // Not those for sockets with other structures
    if (b > 0x890F && b <= SIOC_LAST && (b < SIOC_ARP_FIRST || b > SIOC_ARP_LAST)) return interface_ioctl(a, b, c);

    return NATIVE(ioctl, a, b, c);
}

// Memory

IA32(mmap2) {
    UNUSED;

    // A 64-bit program that calls this can only use the lower half of the result
    if (!mm_is_ia32(current->mm))
        d |= MAP_32BIT;

    return NATIVE(mmap, a, b, c, d, (i64)(i32)e, (u64)f * PAGE_SIZE);
}

IA32(mmap) {
    UNUSED;
    u32 args[6];

    if (copy_from_user(args, pointer(a), sizeof(args))) return -EFAULT;
    if (args[5] & (PAGE_SIZE - 1)) return -EINVAL;

    return call_mmap2(args[0], args[1], args[2], args[3], args[4], args[5] / PAGE_SIZE);
}

// Processes

IA32(waitpid) { UNUSED; return NATIVE(wait4, a, b, c, 0); }
IA32(clone) { UNUSED; return NATIVE(clone, a, b, c, e, d); }
IA32(set_thread_area) { UNUSED; return ia32_set_thread_area(pointer(a)); }
IA32(get_thread_area) { UNUSED; return ia32_get_thread_area(pointer(a)); }
IA32(sigreturn) { UNUSED; return ia32_sigreturn(); }
IA32(rt_sigreturn) { UNUSED; return ia32_rt_sigreturn(); }
IA32(ptrace) { UNUSED; return a ? -EIO : NATIVE(ptrace, a, b, c, d); }

// Numbers of users with 16 bits, where the highest one stands for -1

static u32 long_id(u32 id) {
    return (u16)id == 0xFFFF ? ~0U : (u16)id;
}

IA32(getuid16) { UNUSED; return short_id(NATIVE(getuid)); }
IA32(getgid16) { UNUSED; return short_id(NATIVE(getgid)); }
IA32(geteuid16) { UNUSED; return short_id(NATIVE(geteuid)); }
IA32(getegid16) { UNUSED; return short_id(NATIVE(getegid)); }
IA32(setuid16) { UNUSED; return NATIVE(setuid, long_id(a)); }
IA32(setgid16) { UNUSED; return NATIVE(setgid, long_id(a)); }
IA32(setreuid16) { UNUSED; return NATIVE(setreuid, long_id(a), long_id(b)); }
IA32(setregid16) { UNUSED; return NATIVE(setregid, long_id(a), long_id(b)); }
IA32(setresuid16) { UNUSED; return NATIVE(setresuid, long_id(a), long_id(b), long_id(c)); }
IA32(setresgid16) { UNUSED; return NATIVE(setresgid, long_id(a), long_id(b), long_id(c)); }
IA32(chown16) { UNUSED; return NATIVE(chown, a, long_id(b), long_id(c)); }
IA32(lchown16) { UNUSED; return NATIVE(lchown, a, long_id(b), long_id(c)); }
IA32(fchown16) { UNUSED; return NATIVE(fchown, a, long_id(b), long_id(c)); }

static i64 get_limit(u32 resource, u32 user, u32 infinity) {
    u64* scratch = ia32_scratch(16);
    u64 limit[2];
    i64 result = NATIVE(getrlimit, resource, scratch);

    if (result) return result;
    if (copy_from_user(limit, scratch, sizeof(limit))) return -EFAULT;

    for (int i = 0; i < 2; i++)
        limit[i] = limit[i] > infinity ? infinity : limit[i];

    return put_user_words(pointer(user), limit, 2);
}

IA32(old_getrlimit) { UNUSED; return get_limit(a, b, INT32_MAX); }
IA32(getrlimit) { UNUSED; return get_limit(a, b, ~0U); }

IA32(setrlimit) {
    UNUSED;
    u64* scratch = ia32_scratch(16);
    u64 limit[2];

    if (get_user_words(limit, pointer(b), 2)) return -EFAULT;

    for (int i = 0; i < 2; i++)
        limit[i] = limit[i] == ~0U ? ~0ULL : limit[i];

    return copy_to_user(scratch, limit, sizeof(limit)) ? -EFAULT : NATIVE(setrlimit, a, scratch);
}

// Signals, with masks that have 32 bits

struct old_sigaction {
    u32 handler, mask, flags, restorer;
};

IA32(sigaction) {
    UNUSED;
    struct old_sigaction in, out;
    struct sigaction action, old;

    if (b) {
        if (copy_from_user(&in, pointer(b), sizeof(in))) return -EFAULT;

        action = (struct sigaction) { in.handler, in.flags, in.restorer, in.mask };
    }

    i64 result = do_sigaction(a, b ? &action : NULL, &old);

    if (result || !c) return result;

    out = (struct old_sigaction) { old.sa_handler, old.sa_mask, old.sa_flags, old.sa_restorer };

    return copy_to_user(pointer(c), &out, sizeof(out)) ? -EFAULT : 0;
}

IA32(sigprocmask) {
    UNUSED;
    u64 old = current->blocked;
    u32 set;

    if (b) {
        if (get_user(set, (u32*)pointer(b))) return -EFAULT;

        switch (a) {
        case SIG_BLOCK: set_current_blocked(old | set); break;
        case SIG_UNBLOCK: set_current_blocked(old & ~(u64)set); break;
        case SIG_SETMASK: set_current_blocked((old >> 32 << 32) | set); break;
        default: return -EINVAL;
        }
    }

    return c && put_user((u32)old, (u32*)pointer(c)) ? -EFAULT : 0;
}

IA32(sigpending) {
    UNUSED;
    u64* scratch = ia32_scratch(sizeof(u64));
    u64 set;
    i64 result = NATIVE(rt_sigpending, scratch, sizeof(u64));

    if (result) return result;

    return get_user(set, scratch) || put_user((u32)set, (u32*)pointer(a)) ? -EFAULT : 0;
}

IA32(sigsuspend) {
    UNUSED;
    u64* scratch = ia32_scratch(sizeof(u64));

    return put_user((u64)c, scratch) ? -EFAULT : NATIVE(rt_sigsuspend, scratch, sizeof(u64));
}

// Sockets and System V IPC, once each a single call

static const struct {
    u16 native;
    u8 args;
} socket_calls[] = {
    [1] = { __NR_socket, 3 }, [2] = { __NR_bind, 3 }, [3] = { __NR_connect, 3 }, [4] = { __NR_listen, 2 },
    [5] = { __NR_accept, 3 }, [6] = { __NR_getsockname, 3 }, [7] = { __NR_getpeername, 3 },
    [8] = { __NR_socketpair, 4 },
    [9] = { __NR_sendto, 4 }, [10] = { __NR_recvfrom, 4 }, [11] = { __NR_sendto, 6 }, [12] = { __NR_recvfrom, 6 },
    [13] = { __NR_shutdown, 2 }, [14] = { __NR_setsockopt, 5 }, [15] = { __NR_getsockopt, 5 },
    [16] = { __NR_sendmsg, 3 },
    [17] = { __NR_recvmsg, 3 }, [18] = { __NR_accept4, 4 }, [19] = { __NR_recvmmsg, 5 }, [20] = { __NR_sendmmsg, 4 },
};

IA32(socketcall) {
    UNUSED;
    u32 args[6] = { 0 };

    if (!a || a >= sizeof(socket_calls) / sizeof(*socket_calls)) return -EINVAL;
    if (copy_from_user(args, pointer(b), socket_calls[a].args * sizeof(u32))) return -EFAULT;

    current->thread.time32 = true;

    return native_call(socket_calls[a].native, args[0], args[1], args[2], args[3], args[4], args[5]);
}

#define IPC_RMID  0
#define IPC_SET   1
#define IPC_STAT  2
#define IPC_INFO  3
#define SHM_STAT  13
#define SHM_INFO  14
#define SHM_STAT_ANY 15
#define SEM_STAT  18
#define SEM_STAT_ANY 20
#define MSG_STAT  11
#define MSG_STAT_ANY 13
#define IPC_64    0x100

#define PERM_WORDS   9
#define NATIVE_PERM  48                 // bytes

// Tells of each field behind the permissions how it is stored natively: 'l' is a long,
// 't' a time, for which the i386 has two words, 'i' is an int,
// '-' is a long that the i386 does not have
static i64 ipc_status(u32 nr, u32 id, u32 number, u32 cmd, u32 user, cstr fields, usize size) {
    u8 native[128] = { 0 };
    u32 out[32] = { 0 };
    u8* scratch = ia32_scratch(sizeof(native));

    if (cmd == IPC_SET) {
        if (copy_from_user(out, pointer(user), size)) return -EFAULT;

        memcpy(native, out, 5 * sizeof(u32));
        *(u32*)(native + 20) = (u16)out[5];

        // The size of a message queue is the only other thing that can be set
        if (nr == __NR_msgctl)
            *(u64*)(native + NATIVE_PERM + 5 * sizeof(u64)) = out[PERM_WORDS + 8];

        if (copy_to_user(scratch, native, sizeof(native))) return -EFAULT;
    }

    i64 result = nr == __NR_semctl ? NATIVE(semctl, id, number, cmd, scratch)
                                   : native_call(nr, id, cmd, (u64)scratch, 0, 0, 0);

    if (result < 0 || cmd == IPC_SET) return result;
    if (copy_from_user(native, scratch, sizeof(native))) return -EFAULT;

    memset(out, 0, sizeof(out));
    memcpy(out, native, 5 * sizeof(u32));
    out[5] = *(u16*)(native + 20);
    out[6] = *(u16*)(native + 24);

    usize from = NATIVE_PERM, to = PERM_WORDS;

    for (; *fields; fields++) {
        if (*fields != '-')
            out[to++] = *(u32*)(native + from);

        if (*fields == 't')
            out[to++] = *(u32*)(native + from + 4);

        from += *fields == 'i' ? 4 : 8;
    }

    return copy_to_user(pointer(user), out, size) ? -EFAULT : result;
}

static i64 shm_control(u32 id, u32 cmd, u32 user) {
    if (cmd == IPC_SET || cmd == IPC_STAT || cmd == SHM_STAT || cmd == SHM_STAT_ANY)
        return ipc_status(__NR_shmctl, id, 0, cmd, user, "ltttiil", 84);

    if (cmd == IPC_INFO || cmd == SHM_INFO) {
        u64 values[9] = { 0 };
        u64* scratch = ia32_scratch(sizeof(values));
        i64 result = NATIVE(shmctl, id, cmd, scratch);

        if (result < 0) return result;
        if (copy_from_user(values, scratch, cmd == IPC_INFO ? 72 : 48)) return -EFAULT;

        for (int i = 0; i < 9; i++)
            values[i] = values[i] > ~0U ? ~0U : values[i];

        return put_user_words(pointer(user), values, cmd == IPC_INFO ? 9 : 6) ?: result;
    }

    return NATIVE(shmctl, id, cmd, user);
}

static i64 sem_control(u32 id, u32 number, u32 cmd, u32 arg) {
    if (cmd == IPC_SET || cmd == IPC_STAT || cmd == SEM_STAT || cmd == SEM_STAT_ANY) {
        return ipc_status(__NR_semctl, id, number, cmd, arg, "t-t-l", 64);
    }

    return NATIVE(semctl, id, number, cmd, arg);
}

static i64 msg_control(u32 id, u32 cmd, u32 user) {
    if (cmd == IPC_SET || cmd == IPC_STAT || cmd == MSG_STAT || cmd == MSG_STAT_ANY)
        return ipc_status(__NR_msgctl, id, 0, cmd, user, "tttlllii", 88);

    return NATIVE(msgctl, id, cmd, user);
}

IA32(shmctl) { UNUSED; return b & IPC_64 ? -EINVAL : shm_control(a, b, c); }
IA32(semctl) { UNUSED; return c & IPC_64 ? -EINVAL : sem_control(a, b, c, d); }
IA32(msgctl) { UNUSED; return b & IPC_64 ? -EINVAL : msg_control(a, b, c); }
IA32(msgrcv) { UNUSED; return NATIVE(msgrcv, a, b, c, (i64)(i32)d, e); }

// ipc(call, first, second, third, pointer, fifth)
IA32(ipc) {
    UNUSED;
    u32 value = 0;

    switch (a & 0xFFFF) {
    case 1: return NATIVE(semop, b, e, c);
    case 2: return NATIVE(semget, b, c, d);
    case 3: return get_user(value, (u32*)pointer(e)) ? -EFAULT : sem_control(b, c, d & ~IPC_64, value);
    case 4:
        current->thread.time32 = true;
        return NATIVE(semtimedop, b, e, c, f);
    case 11: return NATIVE(msgsnd, b, e, c, d);
    case 12:
        // The first version of the call has the type in a structure, for want of an argument
        if (!(a >> 16)) {
            u32 pair[2];

            return copy_from_user(pair, pointer(e), sizeof(pair)) ? -EFAULT
                       : NATIVE(msgrcv, b, pair[0], c, (i64)(i32)pair[1], d);
        }

        return NATIVE(msgrcv, b, e, c, (i64)(i32)f, d);
    case 14: return msg_control(b, c & ~IPC_64, e);
    case 13: return NATIVE(msgget, b, c);
    case 21: {
        i64 address = NATIVE(shmat, b, e, c);

        return address < 0 ? address : put_user((u32)address, (u32*)pointer(d)) ? -EFAULT : 0;
    }
    case 22: return NATIVE(shmdt, e);
    case 23: return NATIVE(shmget, b, c, d);
    case 24: return shm_control(b, c & ~IPC_64, e);
    default: return -ENOSYS;
    }
}

IA32(old_select) {
    UNUSED;
    u32 args[5];

    return copy_from_user(args, pointer(a), sizeof(args)) ? -EFAULT
               : NATIVE(select, args[0], args[1], args[2], args[3], args[4]);
}

IA32(arch_prctl) { UNUSED; return -EINVAL; }

enum { TIME32 = 1 };

struct ia32_call {
    ia32_fn_t fn;               // or
    u16 native;                 // number plus 1
    u8 flags;
};

#define N(nr, name)  [nr] = { .native = __NR_##name + 1 }
#define T(nr, name)  [nr] = { .native = __NR_##name + 1, .flags = TIME32 }
#define C(nr, name)  [nr] = { .fn = call_##name }

static const struct ia32_call calls[] = {
    T(0, restart_syscall), N(1, exit), N(2, fork), N(3, read), N(4, write), N(5, open), N(6, close), C(7, waitpid),
    N(8, creat), N(9, link), N(10, unlink), N(11, execve), N(12, chdir), N(13, time), N(14, mknod), N(15, chmod),
    C(16, lchown16), C(19, lseek), N(20, getpid), N(21, mount), C(22, umount), C(23, setuid16), C(24, getuid16),
    C(26, ptrace), N(27, alarm), N(29, pause), N(30, utime), N(33, access), N(36, sync), N(37, kill), N(38, rename),
    N(39, mkdir), N(40, rmdir), N(41, dup), N(42, pipe), N(43, times), N(45, brk), C(46, setgid16), C(47, getgid16),
    C(49, geteuid16), C(50, getegid16), N(52, umount2), C(54, ioctl), C(55, fcntl), N(57, setpgid), N(60, umask),
    N(61, chroot), N(63, dup2), N(64, getppid), N(65, getpgrp), N(66, setsid), C(67, sigaction), C(70, setreuid16),
    C(71, setregid16), C(72, sigsuspend), C(73, sigpending), N(74, sethostname), C(75, setrlimit),
    C(76, old_getrlimit), N(77, getrusage), N(78, gettimeofday), N(79, settimeofday), C(82, old_select),
    N(83, symlink), N(85, readlink), N(88, reboot), C(90, mmap), N(91, munmap), C(92, truncate), C(93, ftruncate),
    N(94, fchmod), C(95, fchown16), N(96, getpriority), N(97, setpriority), C(99, statfs), C(100, fstatfs),
    C(102, socketcall), N(103, syslog), N(104, setitimer), N(105, getitimer), C(106, stat), C(107, lstat),
    C(108, fstat), N(111, vhangup), N(114, wait4), N(116, sysinfo), C(117, ipc), N(118, fsync), C(119, sigreturn),
    C(120, clone), N(121, setdomainname), N(122, uname), N(125, mprotect), C(126, sigprocmask), N(132, getpgid),
    N(133, fchdir), N(136, personality), N(138, setfsuid), N(139, setfsgid), C(140, llseek), N(142, select),
    N(143, flock), N(144, msync), N(145, readv), N(146, writev), N(147, getsid), N(148, fdatasync), N(150, mlock),
    N(151, munlock), N(152, mlockall), N(153, munlockall), N(154, sched_setparam), N(155, sched_getparam),
    N(156, sched_setscheduler), N(157, sched_getscheduler), N(158, sched_yield), N(159, sched_get_priority_max),
    N(160, sched_get_priority_min), T(161, sched_rr_get_interval), T(162, nanosleep), N(163, mremap),
    C(164, setresuid16), N(168, poll), C(170, setresgid16), N(172, prctl), C(173, rt_sigreturn), N(174, rt_sigaction),
    N(175, rt_sigprocmask), N(176, rt_sigpending), T(177, rt_sigtimedwait), N(178, rt_sigqueueinfo),
    N(179, rt_sigsuspend), C(180, pread64), C(181, pwrite64), C(182, chown16), N(183, getcwd), N(184, capget),
    N(185, capset), N(186, sigaltstack), C(187, sendfile), N(190, vfork), C(191, getrlimit), C(192, mmap2),
    C(193, truncate64), C(194, ftruncate64), C(195, stat64), C(196, lstat64), C(197, fstat64), N(198, lchown),
    N(199, getuid), N(200, getgid), N(201, geteuid), N(202, getegid), N(203, setreuid), N(204, setregid),
    N(205, getgroups), N(206, setgroups), N(207, fchown), N(208, setresuid), N(209, getresuid), N(210, setresgid),
    N(211, getresgid), N(212, chown), N(213, setuid), N(214, setgid), N(215, setfsuid), N(216, setfsgid),
    N(217, pivot_root), N(219, madvise), N(220, getdents64), C(221, fcntl), N(224, gettid), C(225, readahead),
    N(226, setxattr), N(227, lsetxattr), N(228, fsetxattr), N(229, getxattr), N(230, lgetxattr), N(231, fgetxattr),
    N(232, listxattr), N(233, llistxattr), N(234, flistxattr), N(235, removexattr), N(236, lremovexattr),
    N(237, fremovexattr), N(238, tkill), N(239, sendfile), T(240, futex), N(241, sched_setaffinity),
    N(242, sched_getaffinity), C(243, set_thread_area), C(244, get_thread_area), C(250, fadvise64), N(252, exit_group),
    N(254, epoll_create), N(255, epoll_ctl), N(256, epoll_wait), N(258, set_tid_address), N(259, timer_create),
    T(260, timer_settime), T(261, timer_gettime), N(262, timer_getoverrun), N(263, timer_delete),
    T(264, clock_settime), T(265, clock_gettime), T(266, clock_getres), T(267, clock_nanosleep), C(268, statfs64),
    C(269, fstatfs64), N(270, tgkill), N(271, utimes), C(272, fadvise64_64), N(284, waitid), N(291, inotify_init),
    N(292, inotify_add_watch), N(293, inotify_rm_watch), N(295, openat), N(296, mkdirat), N(297, mknodat),
    N(298, fchownat), N(299, futimesat), C(300, fstatat64), N(301, unlinkat), N(302, renameat), N(303, linkat),
    N(304, symlinkat), N(305, readlinkat), N(306, fchmodat), N(307, faccessat), T(308, pselect6), T(309, ppoll),
    N(310, unshare), N(311, set_robust_list), N(312, get_robust_list), N(313, splice), N(315, tee), N(316, vmsplice),
    N(318, getcpu), N(319, epoll_pwait), T(320, utimensat), N(321, signalfd), N(322, timerfd_create), N(323, eventfd),
    C(324, fallocate), T(325, timerfd_settime), T(326, timerfd_gettime), N(327, signalfd4), N(328, eventfd2),
    N(329, epoll_create1), N(330, dup3), N(331, pipe2), N(332, inotify_init1), C(333, preadv), C(334, pwritev),
    N(335, rt_tgsigqueueinfo), T(337, recvmmsg), N(340, prlimit64), N(344, syncfs), N(345, sendmmsg), N(346, setns),
    N(347, process_vm_readv), N(348, process_vm_writev), N(351, sched_setattr), N(352, sched_getattr),
    N(353, renameat2), N(354, seccomp), N(355, getrandom), N(356, memfd_create), N(358, execveat), N(359, socket),
    N(360, socketpair), N(361, bind), N(362, connect), N(363, listen), N(364, accept4), N(365, getsockopt),
    N(366, setsockopt), N(367, getsockname), N(368, getpeername), N(369, sendto), N(370, sendmsg), N(371, recvfrom),
    N(372, recvmsg), N(373, shutdown), N(375, membarrier), N(376, mlock2), N(377, copy_file_range), C(378, preadv2),
    C(379, pwritev2), N(383, statx), C(384, arch_prctl), N(393, semget), C(394, semctl), N(395, shmget),
    C(396, shmctl), N(397, shmat), N(398, shmdt), N(399, msgget), N(400, msgsnd), C(401, msgrcv), C(402, msgctl),
    N(403, clock_gettime), N(404, clock_settime), N(406, clock_getres), N(407, clock_nanosleep), N(408, timer_gettime),
    N(409, timer_settime), N(410, timerfd_gettime), N(411, timerfd_settime), N(412, utimensat), N(413, pselect6),
    N(414, ppoll), N(417, recvmmsg), N(420, semtimedop), N(421, rt_sigtimedwait), N(422, futex),
    N(423, sched_rr_get_interval), N(424, pidfd_send_signal), N(434, pidfd_open), N(435, clone3), N(436, close_range),
    N(438, pidfd_getfd), N(439, faccessat2), N(441, epoll_pwait2),
};

static i64 dispatch(u32 nr, interrupt_frame_t* regs) {
    if (nr >= sizeof(calls) / sizeof(*calls)) return -ENOSYS;

    const struct ia32_call* call = &calls[nr];
    struct thread_struct* t = &current->thread;
    u32 a = regs->rbx, b = regs->rcx, c = regs->rdx, d = regs->rsi, e = regs->rdi, f = regs->rbp;

    t->scratch = 0;

    // It goes on with what an earlier call has started
    t->time32 = call->flags & TIME32 && (nr || t->restart_time32);

    i64 result = call->fn ? call->fn(a, b, c, d, e, f) :
                 call->native ? native_call(call->native - 1, a, b, c, d, e, f) : -ENOSYS;

    t->restart_time32 = t->time32;

    return result;
}

// Called by ia32_syscall_entry, for int 0x80
void do_ia32_syscall(interrupt_frame_t* regs) {
    io_enable_interrupts();
    current->thread.ia32_syscall = true;

    i32 nr = regs->error;
    bool traced = current->syscall_work;

    if (traced) {
        regs->rax = -ENOSYS;
        nr = syscall_trace_enter(regs);
    }

    // The tracer has decided the result if the call is skipped
    if (nr != -1 || !traced)
        regs->rax = dispatch(nr, regs);

    if (current->syscall_work)
        syscall_trace_exit(regs);

    exit_to_user_mode(regs);
}

#endif
