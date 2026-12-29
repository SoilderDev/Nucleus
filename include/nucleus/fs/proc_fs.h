#ifndef _PROC_FS_H
#define _PROC_FS_H

#include <nucleus/fs/seq_file.h>

// Files in /proc that come and go, such as those of a sound card. What is always there is
// in the tables in kernel/fs/proc instead.
struct proc_dir_entry;

// Writes the whole text. It can sleep.
typedef void (*proc_show_t)(struct seq_file* m, void* data);

#ifdef CONFIG_PROC_FS

// The parent NULL is /proc itself. They return NULL if there is no memory or no /proc, and
// all functions accept that as an entry or parent and do nothing.
struct proc_dir_entry* proc_mkdir(cstr name, struct proc_dir_entry* parent);
struct proc_dir_entry* proc_create_single_data(cstr name, mode_t mode, struct proc_dir_entry* parent,
                                               proc_show_t show, void* data);
struct proc_dir_entry* proc_symlink(cstr name, struct proc_dir_entry* parent, cstr target);

// With everything in it. Afterwards, no show function is running any more.
void proc_remove(struct proc_dir_entry* entry);

#else

#define proc_mkdir(name, parent) ((struct proc_dir_entry*)NULL)
#define proc_create_single_data(name, mode, parent, show, data) ((void)(show), (struct proc_dir_entry*)NULL)
#define proc_symlink(name, parent, target) ((struct proc_dir_entry*)NULL)
#define proc_remove(entry) ((void)(entry))

#endif

#endif // _PROC_FS_H
