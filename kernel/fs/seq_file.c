#include <nucleus/kernel.h>
#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/fs/seq_file.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include "internal.h"

#define SEQ_START_SIZE 4096
#define SEQ_MAX_SIZE   (4ULL << 20)

void seq_write(struct seq_file* m, const void* data, usize size) {
    if (size > m->size - m->count) {
        m->overflow = true;
        return;
    }

    memcpy(m->buf + m->count, data, size);
    m->count += size;
}

void seq_puts(struct seq_file* m, cstr text) {
    seq_write(m, text, strlen(text));
}

void seq_putc(struct seq_file* m, char c) {
    seq_write(m, &c, 1);
}

void seq_printf(struct seq_file* m, cstr fmt, ...) {
    usize room = m->size - m->count;

    if (!room) {
        m->overflow = true;
        return;
    }

    va_list args;
    va_start(args, fmt);
    usize length = kvprintf(m->buf + m->count, room, fmt, args);
    va_end(args);

    // The result is cut off at the end, so this may be too little already
    if (length + 1 >= room)
        m->overflow = true;
    else
        m->count += length;
}

void seq_escape(struct seq_file* m, cstr text) {
    for (; *text; text++) {
        if (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\\')
            seq_printf(m, "\\%03o", (u8)*text);
        else
            seq_putc(m, *text);
    }
}

void seq_path(struct seq_file* m, const struct path* path) {
    char* name = kmalloc(VFS_PATH_MAX);

    if (!name) return;

    if (d_path(path, name, VFS_PATH_MAX) >= 0) {
        for (char* c = name; *c; c++) {
            if (*c == '\n')
                seq_puts(m, "\\012");
            else
                seq_putc(m, *c);
        }
    }

    kfree(name);
}

int single_open(struct file* file, int (*show)(struct seq_file*, void*), void* data) {
    struct seq_file* m = kzalloc(sizeof(*m));
    if (!m) return -ENOMEM;

    mutex_init(&m->lock);
    m->show = show;
    m->data = data;
    m->file = file;
    file->private_data = m;

    return 0;
}

void single_release(struct inode* inode, struct file* file) {
    (void)inode;

    struct seq_file* m = file->private_data;

    kvfree(m->buf);
    kfree(m);
}

static int generate(struct seq_file* m) {
    usize size = m->size ? m->size : SEQ_START_SIZE;

    for (;;) {
        if (size != m->size) {
            kvfree(m->buf);
            m->buf = kvmalloc(size);
            m->size = m->buf ? size : 0;

            if (!m->buf) return -ENOMEM;
        }

        m->count = 0;
        m->overflow = false;

        int result = m->show(m, m->data);

        if (result < 0) return result;

        if (!m->overflow) return 0;
        if (size >= SEQ_MAX_SIZE) return -EFBIG;

        size *= 2;
    }
}

ssize_t seq_read(struct file* file, void* buf, usize count, off_t* pos) {
    struct seq_file* m = file->private_data;
    ssize_t result = 0;

    mutex_lock(&m->lock);

    // Reading from the start gives current contents
    if (!m->generated || !*pos) {
        result = generate(m);
        m->generated = !result;
    }

    if (!result && (u64)*pos < m->count) {
        result = m->count - *pos < count ? m->count - *pos : count;
        memcpy(buf, m->buf + *pos, result);
        *pos += result;
    }

    mutex_unlock(&m->lock);

    return result;
}

off_t seq_lseek(struct file* file, off_t offset, int whence) {
    off_t base = whence == SEEK_CUR ? file->pos : 0;

    if (whence != SEEK_SET && whence != SEEK_CUR) return -EINVAL;
    if (base + offset < 0) return -EINVAL;

    return file->pos = base + offset;
}
