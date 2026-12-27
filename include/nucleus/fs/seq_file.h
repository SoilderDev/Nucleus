#ifndef _SEQ_FILE_H
#define _SEQ_FILE_H

#include <nucleus/fs/vfs.h>

// Text that is generated when a file is read. The show function writes all of it
// at once. If it does not fit, it is called again with a larger buffer.
struct seq_file {
    char* buf;
    usize size;
    usize count;
    bool overflow;
    struct file* file;
    int (*show)(struct seq_file* m, void* data);
    void* data;
    bool generated;
    int error;
    mutex_t lock;
};

void seq_printf(struct seq_file* m, cstr fmt, ...);
void seq_puts(struct seq_file* m, cstr text);
void seq_putc(struct seq_file* m, char c);
void seq_write(struct seq_file* m, const void* data, usize size);

// Writes a string with blanks, newlines and backslashes as octal numbers
void seq_escape(struct seq_file* m, cstr text);
void seq_path(struct seq_file* m, const struct path* path);

// Use in open, and the other functions as file operations
int single_open(struct file* file, int (*show)(struct seq_file*, void*), void* data);
void single_release(struct inode* inode, struct file* file);
ssize_t seq_read(struct file* file, void* buf, usize count, off_t* pos);
off_t seq_lseek(struct file* file, off_t offset, int whence);

#endif // _SEQ_FILE_H
