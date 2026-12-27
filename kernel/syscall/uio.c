#include "internal.h"

int import_iovec(const struct iovec* user, usize nr, struct iovec** out, struct iov_iter* iter) {
    *out = NULL;
    memset(iter, 0, sizeof(*iter));

    if (nr > IOV_MAX) return -EINVAL;
    if (!nr) return 0;

    struct iovec* iov = kmalloc(nr * sizeof(*iov));
    if (!iov) return -ENOMEM;

    if (copy_from_user(iov, user, nr * sizeof(*iov))) {
        kfree(iov);
        return -EFAULT;
    }

    usize total = 0;

    for (usize i = 0; i < nr; i++) {
        int error = (ssize_t)iov[i].iov_len < 0 ? -EINVAL :
                    !access_ok(iov[i].iov_base, iov[i].iov_len) ? -EFAULT : 0;

        if (error) {
            kfree(iov);
            return error;
        }

        if (iov[i].iov_len > MAX_RW_COUNT - total)
            iov[i].iov_len = MAX_RW_COUNT - total;

        total += iov[i].iov_len;
    }

    iter->iov = iov;
    iter->nr = nr;
    iter->left = total;
    *out = iov;

    return 0;
}

static usize copy_iter(void* kernel, usize size, struct iov_iter* iter, bool to_user) {
    usize done = 0;

    if (size > iter->left)
        size = iter->left;

    while (done < size) {
        usize chunk = iter->iov->iov_len - iter->offset;

        if (!chunk) {
            iter->iov++;
            iter->offset = 0;
            continue;
        }

        if (chunk > size - done)
            chunk = size - done;

        void* user = (u8*)iter->iov->iov_base + iter->offset;
        usize missing = to_user ? copy_to_user(user, (u8*)kernel + done, chunk)
                                : copy_from_user((u8*)kernel + done, user, chunk);

        done += chunk - missing;
        iter->offset += chunk - missing;
        iter->left -= chunk - missing;

        if (missing)
            break;
    }

    return done;
}

usize copy_from_iter(void* to, usize size, struct iov_iter* iter) {
    return copy_iter(to, size, iter, false);
}

usize copy_to_iter(const void* from, usize size, struct iov_iter* iter) {
    return copy_iter((void*)from, size, iter, true);
}
