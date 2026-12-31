#include "internal.h"

#define STATX_BASIC_STATS 0x7FF
#define STATX_MNT_ID      0x1000
#define STATX_RESERVED    0x80000000
#define AT_STATX_SYNC_TYPE 0x6000

#define STATX_ATTR_IMMUTABLE  0x0010
#define STATX_ATTR_APPEND     0x0020
#define STATX_ATTR_MOUNT_ROOT 0x2000

#define ST_VALID 0x0020

struct stat {
    u64 st_dev;
    u64 st_ino;
    u64 st_nlink;
    u32 st_mode;
    u32 st_uid;
    u32 st_gid;
    u32 pad0;
    u64 st_rdev;
    i64 st_size;
    i64 st_blksize;
    i64 st_blocks;
    struct timespec st_atim;
    struct timespec st_mtim;
    struct timespec st_ctim;
    i64 unused[3];
};

struct statx_timestamp {
    i64 tv_sec;
    u32 tv_nsec;
    i32 reserved;
};

struct statx {
    u32 stx_mask;
    u32 stx_blksize;
    u64 stx_attributes;
    u32 stx_nlink;
    u32 stx_uid;
    u32 stx_gid;
    u16 stx_mode;
    u16 pad0;
    u64 stx_ino;
    u64 stx_size;
    u64 stx_blocks;
    u64 stx_attributes_mask;
    struct statx_timestamp stx_atime, stx_btime, stx_ctime, stx_mtime;
    u32 stx_rdev_major, stx_rdev_minor;
    u32 stx_dev_major, stx_dev_minor;
    u64 stx_mnt_id;
    u64 spare[13];
};

struct statfs {
    i64 f_type;
    i64 f_bsize;
    u64 f_blocks, f_bfree, f_bavail;
    u64 f_files, f_ffree;
    u64 f_fsid;
    i64 f_namelen;
    i64 f_frsize;
    i64 f_flags;
    i64 f_spare[4];
};

_Static_assert(sizeof(struct stat) == 144, "bad stat layout");
_Static_assert(sizeof(struct statx) == 256, "bad statx layout");
_Static_assert(sizeof(struct statfs) == 120, "bad statfs layout");

// Rounds down, so that the nanoseconds are never negative
static struct timespec to_timespec(i64 ns) {
    i64 sec = ns / NSEC_PER_SEC;
    i64 rest = ns % NSEC_PER_SEC;

    if (rest < 0) {
        sec--;
        rest += NSEC_PER_SEC;
    }

    return (struct timespec) { sec, rest };
}

static struct statx_timestamp to_statx_time(i64 ns) {
    struct timespec ts = to_timespec(ns);

    return (struct statx_timestamp) { ts.tv_sec, ts.tv_nsec, 0 };
}

static i64 put_stat(struct stat* user, const struct kstat* st) {
    struct stat out;

    memset(&out, 0, sizeof(out));
    out.st_dev = encode_dev(st->dev);
    out.st_ino = st->ino;
    out.st_nlink = st->nlink;
    out.st_mode = st->mode;
    out.st_uid = from_kuid_munged(current->cred.user_ns, st->uid);
    out.st_gid = from_kgid_munged(current->cred.user_ns, st->gid);
    out.st_rdev = encode_dev(st->rdev);
    out.st_size = st->size;
    out.st_blksize = st->blksize;
    out.st_blocks = st->blocks;
    out.st_atim = to_timespec(st->atime);
    out.st_mtim = to_timespec(st->mtime);
    out.st_ctim = to_timespec(st->ctime);

    return copy_to_user(user, &out, sizeof(out)) ? -EFAULT : 0;
}

static i64 do_statat(int dirfd, const char* path, int flags, struct kstat* st) {
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_EMPTY_PATH)) return -EINVAL;

    // A missing path is as good as an empty one
    if (!path && (flags & AT_EMPTY_PATH)) return vfs_statat(dirfd, "", flags, st);

    return WITH_PATH(name, path, vfs_statat(dirfd, name, flags, st));
}

static i64 stat_common(int dirfd, const char* path, int flags, struct stat* user) {
    struct kstat st;
    i64 result = do_statat(dirfd, path, flags, &st);

    return result ? result : put_stat(user, &st);
}

SYSCALL_DEFINE2(stat, const char*, path, struct stat*, buf) {
    return stat_common(AT_FDCWD, path, 0, buf);
}

SYSCALL_DEFINE2(lstat, const char*, path, struct stat*, buf) {
    return stat_common(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, buf);
}

SYSCALL_DEFINE4(newfstatat, int, dirfd, const char*, path, struct stat*, buf, int, flags) {
    return stat_common(dirfd, path, flags, buf);
}

SYSCALL_DEFINE2(fstat, int, fd, struct stat*, buf) {
    struct kstat st;
    int result = vfs_fstat(fd, &st);

    return result ? result : put_stat(buf, &st);
}

SYSCALL_DEFINE5(statx, int, dirfd, const char*, path, u32, flags, u32, mask, struct statx*, buf) {
    if (mask & STATX_RESERVED) return -EINVAL;
    if ((flags & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE) return -EINVAL;

    struct kstat st;
    i64 result = do_statat(dirfd, path, flags & ~AT_STATX_SYNC_TYPE, &st);
    if (result) return result;

    struct statx out;

    memset(&out, 0, sizeof(out));
    out.stx_mask = STATX_BASIC_STATS;
    out.stx_blksize = st.blksize;
    out.stx_nlink = st.nlink;
    out.stx_uid = from_kuid_munged(current->cred.user_ns, st.uid);
    out.stx_gid = from_kgid_munged(current->cred.user_ns, st.gid);
    out.stx_mode = st.mode;
    out.stx_ino = st.ino;
    out.stx_size = st.size;
    out.stx_blocks = st.blocks;
    out.stx_atime = to_statx_time(st.atime);
    out.stx_mtime = to_statx_time(st.mtime);
    out.stx_ctime = to_statx_time(st.ctime);
    out.stx_rdev_major = MAJOR(st.rdev);
    out.stx_rdev_minor = MINOR(st.rdev);
    out.stx_dev_major = MAJOR(st.dev);
    out.stx_dev_minor = MINOR(st.dev);
    out.stx_attributes_mask = STATX_ATTR_IMMUTABLE | STATX_ATTR_APPEND | STATX_ATTR_MOUNT_ROOT;
    out.stx_attributes = (st.flags & S_IMMUTABLE ? STATX_ATTR_IMMUTABLE : 0) |
                         (st.flags & S_APPEND ? STATX_ATTR_APPEND : 0) |
                         (st.mount_root ? STATX_ATTR_MOUNT_ROOT : 0);

    if (st.mnt_id) {
        out.stx_mask |= STATX_MNT_ID;
        out.stx_mnt_id = st.mnt_id;
    }

    return copy_to_user(buf, &out, sizeof(out)) ? -EFAULT : 0;
}

static i64 put_statfs(struct statfs* user, const struct kstatfs* st) {
    struct statfs out;

    memset(&out, 0, sizeof(out));
    out.f_type = st->type;
    out.f_bsize = out.f_frsize = st->bsize;
    out.f_blocks = st->blocks;
    out.f_bfree = st->bfree;
    out.f_bavail = st->bavail;
    out.f_files = st->files;
    out.f_ffree = st->ffree;
    out.f_fsid = st->fsid;
    out.f_namelen = st->namelen;
    out.f_flags = st->flags | ST_VALID;

    return copy_to_user(user, &out, sizeof(out)) ? -EFAULT : 0;
}

SYSCALL_DEFINE2(statfs, const char*, path, struct statfs*, buf) {
    struct kstatfs st;
    i64 result = WITH_PATH(name, path, vfs_statfs(name, &st));

    return result ? result : put_statfs(buf, &st);
}

SYSCALL_DEFINE2(fstatfs, int, fd, struct statfs*, buf) {
    struct kstatfs st;
    int result = vfs_fstatfs(fd, &st);

    return result ? result : put_statfs(buf, &st);
}
