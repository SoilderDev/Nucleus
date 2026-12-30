#ifndef _DMA_BUF_H
#define _DMA_BUF_H

#include <nucleus/dev/dma_fence.h>
#include <nucleus/fs/vfs.h>

// Memory that several devices and programs share. It is a file: a driver exports one of its
// buffers, the program gives the descriptor to another driver or program, and that imports it.

#define DMA_BUF_NAME_LEN 32

struct dma_buf;

struct dma_buf_ops {
    // The physical address of each page. They stay there as long as the buffer exists. NULL if
    // it is in the memory of a card, and only that card can use it.
    const u64* (*pages)(struct dma_buf* buf);
    void (*release)(struct dma_buf* buf);
    // Before and after a program uses it. Optional.
    int (*begin_cpu_access)(struct dma_buf* buf, bool write);
    int (*end_cpu_access)(struct dma_buf* buf, bool write);
};

struct dma_buf {
    struct file* file;
    const struct dma_buf_ops* ops;
    usize size;                     // whole pages
    void* priv;                     // for the exporter
    cstr exp_name;
    struct dma_resv* resv;          // of the exporter
    spinlock_t lock;
    char name[DMA_BUF_NAME_LEN];
    wait_queue_head_t poll;
    struct dma_buf_poll {
        struct dma_buf* buf;
        struct dma_fence_cb cb;
        struct dma_fence* fence;    // that wakes `poll`, or NULL
    } poll_in, poll_out;
};

struct dma_buf* dma_buf_export(const struct dma_buf_ops* ops, cstr exp_name, usize size, struct dma_resv* resv,
                               void* priv, u32 flags);
int dma_buf_fd(struct dma_buf* buf, u32 flags);     // takes over the reference if it succeeds
struct dma_buf* dma_buf_get(int fd);                // with a reference, or an error

static inline void get_dma_buf(struct dma_buf* buf) {
    get_file(buf->file);
}

static inline void dma_buf_put(struct dma_buf* buf) {
    if (buf)
        fput(buf->file);
}

#endif // _DMA_BUF_H
