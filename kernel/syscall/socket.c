#include <nucleus/mem/vmalloc.h>
#include <nucleus/net/socket.h>
#include "internal.h"

#define OPTION_MAX   1024
#define CONTROL_MAX  20480
#define MESSAGE_SIZE 262144     // moved at once; larger than any datagram

struct msghdr {
    struct sockaddr* msg_name;
    i32 msg_namelen;
    struct iovec* msg_iov;
    usize msg_iovlen;
    void* msg_control;
    usize msg_controllen;
    u32 msg_flags;
};

// Large enough for the address of any family
union address {
    struct sockaddr addr;
    u8 bytes[SOCKADDR_MAX];
};

static int get_address(union address* out, const struct sockaddr* user, int len) {
    if (len < 0 || len > SOCKADDR_MAX) return -EINVAL;

    return copy_from_user(out, user, len) ? -EFAULT : 0;
}

// Copies as much as fits, but reports the full length
static int put_address(const union address* address, socklen_t len, struct sockaddr* user, int* user_len) {
    int room;

    if (get_user(room, user_len)) return -EFAULT;
    if (room < 0) return -EINVAL;

    if ((socklen_t)room > len)
        room = len;

    if (copy_to_user(user, address, room)) return -EFAULT;

    return put_user((int)len, user_len);
}

SYSCALL_DEFINE3(socket, int, family, int, type, int, protocol) {
    return vfs_socket(family, type, protocol);
}

SYSCALL_DEFINE4(socketpair, int, family, int, type, int, protocol, int*, user) {
    int fds[2];
    int result = vfs_socketpair(family, type, protocol, fds);

    if (result < 0) return result;

    if (copy_to_user(user, fds, sizeof(fds))) {
        vfs_close(fds[0]);
        vfs_close(fds[1]);
        return -EFAULT;
    }

    return 0;
}

SYSCALL_DEFINE3(bind, int, fd, const struct sockaddr*, user, int, len) {
    union address address;
    int error = get_address(&address, user, len);

    return error ? error : vfs_bind(fd, &address.addr, len);
}

SYSCALL_DEFINE3(connect, int, fd, const struct sockaddr*, user, int, len) {
    union address address;
    int error = get_address(&address, user, len);

    return error ? error : vfs_connect(fd, &address.addr, len);
}

SYSCALL_DEFINE2(listen, int, fd, int, backlog) {
    return vfs_listen(fd, backlog);
}

static i64 do_accept(int fd, struct sockaddr* user, int* user_len, int flags) {
    union address address;
    socklen_t len = sizeof(address);

    int result = vfs_accept4(fd, user ? &address.addr : NULL, user ? &len : NULL, flags);

    if (result >= 0 && user) {
        int error = put_address(&address, len, user, user_len);

        if (error) {
            vfs_close(result);
            return error;
        }
    }

    return result;
}

SYSCALL_DEFINE3(accept, int, fd, struct sockaddr*, addr, int*, len) {
    return do_accept(fd, addr, len, 0);
}

SYSCALL_DEFINE4(accept4, int, fd, struct sockaddr*, addr, int*, len, int, flags) {
    return do_accept(fd, addr, len, flags);
}

SYSCALL_DEFINE2(shutdown, int, fd, int, how) {
    return vfs_shutdown(fd, how);
}

SYSCALL_DEFINE3(getsockname, int, fd, struct sockaddr*, user, int*, user_len) {
    union address address;
    socklen_t len = sizeof(address);
    int result = vfs_getsockname(fd, &address.addr, &len);

    return result < 0 ? result : put_address(&address, len, user, user_len);
}

SYSCALL_DEFINE3(getpeername, int, fd, struct sockaddr*, user, int*, user_len) {
    union address address;
    socklen_t len = sizeof(address);
    int result = vfs_getpeername(fd, &address.addr, &len);

    return result < 0 ? result : put_address(&address, len, user, user_len);
}

// Options that consist of longs and pointers: how many
static usize option_words(int level, int name) {
    return level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO || name == SO_ATTACH_FILTER) ? 2 : 0;
}

SYSCALL_DEFINE5(setsockopt, int, fd, int, level, int, name, const void*, user, int, len) {
    if (len < 0 || len > OPTION_MAX) return -EINVAL;

    u8 value[OPTION_MAX] __attribute__((aligned(8)));

    usize words = in_ia32_syscall() ? option_words(level, name) : 0;

    if (words) {
        if (len < (int)(words * sizeof(u32))) return -EINVAL;

        // Times have a sign, pointers do not
        if (name == SO_ATTACH_FILTER ? get_user_words(value, user, words) : get_user_longs(value, user, words))
            return -EFAULT;

        return vfs_setsockopt(fd, level, name, value, words * sizeof(u64));
    }

    if (copy_from_user(value, user, len)) return -EFAULT;

    return vfs_setsockopt(fd, level, name, value, len);
}

SYSCALL_DEFINE5(getsockopt, int, fd, int, level, int, name, void*, user, int*, user_len) {
    u8 value[OPTION_MAX] __attribute__((aligned(8)));
    int room;

    if (get_user(room, user_len)) return -EFAULT;
    if (room < 0) return -EINVAL;

    socklen_t len = room < OPTION_MAX ? room : OPTION_MAX;

    // The value can be longer here than in the program
    if (in_ia32_syscall() && option_words(level, name))
        len = OPTION_MAX;

    int result = vfs_getsockopt(fd, level, name, value, &len);

    if (result < 0) return result;

    usize words = in_ia32_syscall() ? option_words(level, name) : 0;

    if (words && room >= (int)(words * sizeof(u32))) {
        int bytes = words * sizeof(u32);

        return put_user_words(user, value, words) || put_user(bytes, user_len) ? -EFAULT : 0;
    }

    if (len > (socklen_t)room)
        len = room;

    if (copy_to_user(user, value, len)) return -EFAULT;

    return put_user((int)len, user_len);
}

static usize buffer_size(usize left) {
    return left < MESSAGE_SIZE ? left : MESSAGE_SIZE;
}

// Sends one message. Only streams accept what does not fit in the buffer.
static i64 send_iter(int fd, struct iov_iter* iter, int flags, struct sockaddr* addr, socklen_t len,
                     struct scm_cookie* scm, const void* control, usize control_len) {
    usize size = buffer_size(iter->left);
    u8* buf = kvmalloc(size ? size : 1);
    if (!buf) return -ENOBUFS;

    i64 done = 0;

    do {
        usize chunk = buffer_size(iter->left);
        struct socket_msg msg = { .name = addr, .name_len = len, .data = buf, .len = chunk, .flags = flags,
                                  .control = control, .control_len = control_len };

        if (scm)
            msg.scm = *scm;
        else
            msg.scm.creds = current_ucred();

        i64 result = copy_from_iter(buf, chunk, iter) == chunk ? vfs_sendmsg(fd, &msg) : -EFAULT;

        if (scm)
            *scm = msg.scm;

        if (result < 0) {
            if (!done)
                done = result;
            break;
        }

        done += result;
        flags |= MSG_NOSIGNAL;

        if ((usize)result < chunk) break;
    } while (iter->left);

    kvfree(buf);

    return done;
}

static i64 recv_iter(int fd, struct iov_iter* iter, struct socket_msg* msg) {
    usize size = buffer_size(iter->left);
    u8* buf = kvmalloc(size ? size : 1);
    if (!buf) return -ENOMEM;

    msg->data = buf;
    msg->len = size;

    i64 result = vfs_recvmsg(fd, msg);
    i64 last = result;
    i64 done = 0;

    while (last > 0) {
        usize count = (usize)last < size ? (usize)last : size;

        if (copy_to_iter(buf, count, iter) < count) {
            result = -EFAULT;
            break;
        }

        // Only those who want all of it get more than one buffer
        if ((msg->flags & (MSG_WAITALL | MSG_PEEK)) != MSG_WAITALL || (usize)last != MESSAGE_SIZE || !iter->left) break;

        done += last;
        msg->len = size = buffer_size(iter->left);
        last = vfs_recvmsg(fd, msg);

        if (last >= 0)
            result = done + last;
    }

    kvfree(buf);

    return result;
}

static int single(struct iovec* iov, struct iov_iter* iter, const void* buf, usize count) {
    if (!access_ok(buf, count)) return -EFAULT;

    iov->iov_base = (void*)buf;
    iov->iov_len = count < MAX_RW_COUNT ? count : MAX_RW_COUNT;
    *iter = (struct iov_iter) { iov, 1, 0, iov->iov_len };

    return 0;
}

SYSCALL_DEFINE6(sendto, int, fd, const void*, buf, usize, count, int, flags, const struct sockaddr*, user, int, len) {
    union address address;
    struct iovec iov;
    struct iov_iter iter;
    int error = single(&iov, &iter, buf, count);

    if (!error && user)
        error = get_address(&address, user, len);

    return error ? error : send_iter(fd, &iter, flags, user ? &address.addr : NULL, user ? len : 0, NULL, NULL, 0);
}

SYSCALL_DEFINE6(recvfrom, int, fd, void*, buf, usize, count, int, flags, struct sockaddr*, user, int*, user_len) {
    union address address;
    struct socket_msg msg = { .name = user ? &address.addr : NULL, .flags = flags };
    struct iovec iov;
    struct iov_iter iter;
    int error = single(&iov, &iter, buf, count);

    if (error) return error;

    i64 result = recv_iter(fd, &iter, &msg);

    scm_destroy(&msg.scm);

    if (result >= 0 && user) {
        error = put_address(&address, msg.name_len, user, user_len);
        if (error) return error;
    }

    return result;
}

// Control messages

static int add_files(struct scm_cookie* scm, const int* fds, usize count) {
    if (!count) return 0;
    if (count > SCM_MAX_FD || scm->nr_files + count > SCM_MAX_FD) return -EINVAL;

    if (!scm->files) {
        scm->files = kmalloc(SCM_MAX_FD * sizeof(*scm->files));
        if (!scm->files) return -ENOMEM;
    }

    for (usize i = 0; i < count; i++) {
        struct file* file = fget(fds[i]);

        if (!file || (file->flags & O_PATH)) {
            fput(file);
            return -EBADF;
        }

        scm->files[scm->nr_files++] = file;
    }

    return 0;
}

// Only a privileged process may pretend to be somebody else
static int check_creds(struct ucred* creds) {
    const struct cred* cred = &current->cred;
    struct task_struct* task;

    creds->pid = vpid_to_pid(creds->pid);
    creds->uid = make_kuid(cred->user_ns, creds->uid);
    creds->gid = make_kgid(cred->user_ns, creds->gid);

    if (creds->uid == INVALID_ID || creds->gid == INVALID_ID) return -EINVAL;

    if (capable(CAP_SYS_ADMIN)) {
        task = creds->pid == current->tgid ? NULL : find_get_task(creds->pid);

        if (!task && creds->pid != current->tgid) return -ESRCH;
        if (task)
            put_task_struct(task);

        return 0;
    }

    bool uid_ok = creds->uid == cred->uid || creds->uid == cred->euid || creds->uid == cred->suid;
    bool gid_ok = creds->gid == cred->gid || creds->gid == cred->egid || creds->gid == cred->sgid;

    return creds->pid == current->tgid && uid_ok && gid_ok ? 0 : -EPERM;
}

static int parse_control(const u8* control, usize size, struct scm_cookie* scm) {
    usize pos = 0;

    while (size - pos >= sizeof(struct cmsghdr)) {
        const struct cmsghdr* header = (const struct cmsghdr*)(control + pos);
        const void* data = header + 1;
        usize length = header->cmsg_len;
        int error = 0;

        if (length < sizeof(*header) || length > size - pos) return -EINVAL;

        usize payload = length - sizeof(*header);

        if (header->cmsg_level == SOL_SOCKET) {
            switch (header->cmsg_type) {
            case SCM_RIGHTS:
                error = add_files(scm, data, payload / sizeof(int));
                break;
            case SCM_CREDENTIALS:
                if (payload != sizeof(struct ucred)) return -EINVAL;

                memcpy(&scm->creds, data, sizeof(scm->creds));
                error = check_creds(&scm->creds);
                break;
            case SO_TIMESTAMP:
            case SO_MARK:
                break;
            default:
                return -EINVAL;
            }
        }

        if (error) return error;
        if (CMSG_ALIGN(length) >= size - pos) break;

        pos += CMSG_ALIGN(length);
    }

    return 0;
}

#define MSGHDR_WORDS (sizeof(struct msghdr) / sizeof(u64))

// In 32-bit programs, control messages have a shorter length and are aligned to 4
#define USER_CMSG_HEADER (in_ia32_syscall() ? 12 : sizeof(struct cmsghdr))
#define USER_CMSG_ALIGN(size) (in_ia32_syscall() ? ((size) + 3) & ~3ULL : CMSG_ALIGN(size))

// Copies the control messages to `*out`, and changes the length to what they have there
static int get_control(struct msghdr* msg, u8** out) {
    usize size = msg->msg_controllen;
    bool ia32 = in_ia32_syscall();
    u8* control = kzalloc(ia32 ? size * 2 + sizeof(struct cmsghdr) : size);
    u8* from = ia32 ? kmalloc(size) : control;
    int error = !control || !from ? -ENOBUFS : copy_from_user(from, msg->msg_control, size) ? -EFAULT : 0;

    if (!error && ia32) {
        usize used = 0;

        for (usize pos = 0; pos + 12 <= size;) {
            u32 length;

            memcpy(&length, from + pos, sizeof(length));

            if (length < 12 || length > size - pos) {
                error = -EINVAL;
                break;
            }

            struct cmsghdr* header = (struct cmsghdr*)(control + used);

            header->cmsg_len = length + 4;
            memcpy(&header->cmsg_level, from + pos + 4, length - 4);
            used += CMSG_ALIGN(length + 4);
            pos += (length + 3) & ~3U;
        }

        msg->msg_controllen = used;
    }

    if (ia32)
        kfree(from);

    if (error) {
        kfree(control);
        return error;
    }

    *out = control;

    return 0;
}

static i64 do_sendmsg(int fd, const struct msghdr* user, int flags) {
    struct msghdr msg;
    union address address;
    struct iovec* iov;
    struct iov_iter iter;
    struct scm_cookie scm = { .creds = current_ucred(), .group = -1 };
    u8* control = NULL;

    if (get_user_words(&msg, user, MSGHDR_WORDS)) return -EFAULT;
    if (msg.msg_iovlen > IOV_MAX) return -EMSGSIZE;
    if (msg.msg_controllen > CONTROL_MAX) return -ENOBUFS;
    if (msg.msg_namelen < 0) return -EINVAL;

    if (!msg.msg_name)
        msg.msg_namelen = 0;
    if (msg.msg_namelen > SOCKADDR_MAX)
        msg.msg_namelen = SOCKADDR_MAX;

    bool named = msg.msg_name && msg.msg_namelen;
    int error = named ? get_address(&address, msg.msg_name, msg.msg_namelen) : 0;

    if (!error)
        error = import_iovec(msg.msg_iov, msg.msg_iovlen, &iov, &iter);

    if (error) return error;

    if (msg.msg_control && msg.msg_controllen) {
        error = get_control(&msg, &control);

        if (!error)
            error = parse_control(control, msg.msg_controllen, &scm);
    }

    i64 result = error ? error : send_iter(fd, &iter, flags, named ? &address.addr : NULL, msg.msg_namelen, &scm,
                                          control, control ? msg.msg_controllen : 0);

    kfree(control);
    scm_destroy(&scm);
    kfree(iov);

    return result;
}

SYSCALL_DEFINE3(sendmsg, int, fd, const struct msghdr*, user, int, flags) {
    return do_sendmsg(fd, user, flags);
}

// Room for control messages in user memory
struct control_buffer {
    u8* pos;
    usize left;
    bool truncated;
};

// Goes on behind the message
static int put_control_header(struct control_buffer* out, usize length, int level, int type) {
    int rest[2] = { level, type };

    if (put_user_words(out->pos, &length, 1) ||
        copy_to_user(out->pos + USER_CMSG_HEADER - sizeof(rest), rest, sizeof(rest))) return -EFAULT;

    usize used = USER_CMSG_ALIGN(length) < out->left ? USER_CMSG_ALIGN(length) : out->left;

    out->pos += used;
    out->left -= used;

    return 0;
}

static int put_control(struct control_buffer* out, int level, int type, const void* data, usize size) {
    usize length = USER_CMSG_HEADER + size;
    i32 times[2];

    // Both longs
    if (in_ia32_syscall() && level == SOL_SOCKET && (type == SO_TIMESTAMP || type == SO_TIMESTAMPNS)) {
        times[0] = ((const i64*)data)[0];
        times[1] = ((const i64*)data)[1];
        data = times;
        length = USER_CMSG_HEADER + sizeof(times);
    }

    if (out->left < USER_CMSG_HEADER) {
        out->truncated = true;
        return 0;
    }

    if (length > out->left) {
        out->truncated = true;
        length = out->left;
    }

    if (copy_to_user(out->pos + USER_CMSG_HEADER, data, length - USER_CMSG_HEADER)) return -EFAULT;

    return put_control_header(out, length, level, type);
}

// Gives the received files descriptors, as many as there is room for
static int put_files_control(struct control_buffer* out, struct scm_cookie* scm, bool cloexec) {
    usize room = out->left > USER_CMSG_HEADER ? (out->left - USER_CMSG_HEADER) / sizeof(int) : 0;
    int count = room < (usize)scm->nr_files ? (int)room : scm->nr_files;
    int* user = (int*)(out->pos + USER_CMSG_HEADER);
    int done = 0;

    for (; done < count; done++) {
        int fd = fd_install(get_file(scm->files[done]), 0, cloexec);

        if (fd < 0) {
            fput(scm->files[done]);
            break;
        }

        if (put_user(fd, &user[done])) {
            vfs_close(fd);
            break;
        }
    }

    if (done < scm->nr_files)
        out->truncated = true;

    if (!done) return 0;

    return put_control_header(out, USER_CMSG_HEADER + done * sizeof(int), SOL_SOCKET, SCM_RIGHTS);
}

// All fields of a msghdr take as much room as a pointer
static int* msghdr_field(struct msghdr* user, int index) {
    return (int*)((u8*)user + index * (in_ia32_syscall() ? sizeof(u32) : sizeof(u64)));
}

static i64 do_recvmsg(int fd, struct msghdr* user, int flags) {
    struct msghdr msg;
    union address address;
    struct iovec* iov;
    struct iov_iter iter;
    int passcred = 0;
    socklen_t option_len = sizeof(passcred);

    if (get_user_words(&msg, user, MSGHDR_WORDS)) return -EFAULT;
    if (msg.msg_iovlen > IOV_MAX) return -EMSGSIZE;

    int error = import_iovec(msg.msg_iov, msg.msg_iovlen, &iov, &iter);
    if (error) return error;

    struct socket_msg in = { .name = msg.msg_name ? &address.addr : NULL, .flags = flags & ~MSG_CMSG_CLOEXEC };
    i64 result = recv_iter(fd, &iter, &in);

    kfree(iov);

    if (result < 0) {
        scm_destroy(&in.scm);
        return result;
    }

    struct control_buffer control = { msg.msg_control, msg.msg_control ? msg.msg_controllen : 0, false };

    vfs_getsockopt(fd, SOL_SOCKET, SO_PASSCRED, &passcred, &option_len);

    if (passcred && in.scm.has_creds) {
        in.scm.creds.pid = pid_vnr(in.scm.creds.pid);
        in.scm.creds.uid = from_kuid_munged(current->cred.user_ns, in.scm.creds.uid);
        in.scm.creds.gid = from_kgid_munged(current->cred.user_ns, in.scm.creds.gid);
        error = put_control(&control, SOL_SOCKET, SCM_CREDENTIALS, &in.scm.creds, sizeof(in.scm.creds));
    }

    if (!error && in.scm.group >= 0)
        error = put_control(&control, SOL_NETLINK, 3 /* NETLINK_PKTINFO */, &in.scm.group, sizeof(in.scm.group));

    const struct cmsghdr* cmsg = NULL;

    while (!error && (cmsg = cmsg_next(in.cmsg, in.cmsg_len, cmsg)))
        error = put_control(&control, cmsg->cmsg_level, cmsg->cmsg_type, cmsg + 1, cmsg->cmsg_len - sizeof(*cmsg));

    if (!error && in.scm.nr_files)
        error = put_files_control(&control, &in.scm, flags & MSG_CMSG_CLOEXEC);

    scm_destroy(&in.scm);

    if (!error && msg.msg_name)
        error = put_address(&address, in.name_len, msg.msg_name, msghdr_field(user, 1));

    if (error) return error;

    u32 out_flags = in.out_flags | (control.truncated ? MSG_CTRUNC : 0) | (flags & MSG_CMSG_CLOEXEC);
    usize used = control.pos - (u8*)msg.msg_control;

    if (!msg.msg_control)
        used = 0;

    if (put_user((int)out_flags, msghdr_field(user, 6)) || put_user_words(msghdr_field(user, 5), &used, 1))
        return -EFAULT;

    return result;
}

SYSCALL_DEFINE3(recvmsg, int, fd, struct msghdr*, user, int, flags) {
    return do_recvmsg(fd, user, flags);
}

struct mmsghdr {
    struct msghdr msg_hdr;
    u32 msg_len;
};

static struct mmsghdr* mmsghdr_at(struct mmsghdr* user, u32 index) {
    return (struct mmsghdr*)((u8*)user + index * (in_ia32_syscall() ? sizeof(*user) / 2 : sizeof(*user)));
}

SYSCALL_DEFINE4(sendmmsg, int, fd, struct mmsghdr*, user, u32, count, int, flags) {
    u32 done = 0;
    i64 result = 0;

    if (count > IOV_MAX)
        count = IOV_MAX;

    while (done < count) {
        result = do_sendmsg(fd, &mmsghdr_at(user, done)->msg_hdr, flags);
        if (result < 0) break;

        if (put_user((int)result, msghdr_field(&mmsghdr_at(user, done)->msg_hdr, MSGHDR_WORDS))) {
            result = -EFAULT;
            break;
        }

        done++;
    }

    return done ? done : result;
}

SYSCALL_DEFINE5(recvmmsg, int, fd, struct mmsghdr*, user, u32, count, int, flags, struct timespec*, timeout) {
    u32 done = 0;
    i64 result = 0;
    u64 ns = 0;
    u64 start = ktime_get_ns();

    if (timeout) {
        int error = get_timespec_ns(timeout, &ns);
        if (error) return error;
    }

    if (count > IOV_MAX)
        count = IOV_MAX;

    // The time is only checked between messages, which Linux is known for
    while (done < count && (!timeout || !done || ktime_get_ns() - start < ns)) {
        result = do_recvmsg(fd, &mmsghdr_at(user, done)->msg_hdr, flags & ~MSG_WAITFORONE);
        if (result < 0) break;

        if (put_user((int)result, msghdr_field(&mmsghdr_at(user, done)->msg_hdr, MSGHDR_WORDS))) {
            result = -EFAULT;
            break;
        }

        done++;

        if (flags & MSG_WAITFORONE)
            flags |= MSG_DONTWAIT;
    }

    if (timeout && done) {
        u64 passed = ktime_get_ns() - start;

        put_timespec_ns(timeout, passed < ns ? ns - passed : 0);
    }

    return done ? done : result;
}
