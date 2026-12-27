#ifndef _LIMINE_REQ_H
#define _LIMINE_REQ_H

#include <nucleus/kernel.h>
#include <nucleus/boot/limine.h>

void limine_init(void);
struct limine_framebuffer_response* limine_get_fb();
void* limine_get_module(cstr name, u64* out_size);

// Copies the value of `key=value` to `out`, cut to fit `size` bytes. Returns the
// full length of the value, 0 for a key without one, or -1 if it is missing.
int cmdline_get(cstr key, char *out, usize size);

// The same for a key that is given several times, counting from 0
int cmdline_get_nth(cstr key, int n, char *out, usize size);

// The whole command line, or NULL
cstr cmdline_get_all(void);

// Copies the bootloader's responses to kernel memory. Returns 0 or -1.
int limine_relocate(void);
void* limine_get_rsdp(void);
u64 limine_get_hhdm(void);

// Seconds since 1970 when the kernel was started, or 0 if unknown
i64 limine_get_boot_date(void);

extern volatile struct limine_bootloader_info_request bootloader_info_request;
extern volatile struct limine_hhdm_request hhdm_request;
extern volatile struct limine_memmap_request memmap_request;
extern volatile struct limine_framebuffer_request framebuffer_request;
extern volatile struct limine_mp_request mp_request;

extern u64 hhdm_offset;
extern struct limine_bootloader_info_response* bootloader_info;
extern struct limine_memmap_response* memmap;
extern struct limine_framebuffer_response* framebuffer;
extern struct limine_mp_response* mp_info;

#endif // _LIMINE_REQ_H