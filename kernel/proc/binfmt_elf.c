#include <nucleus/kernel.h>
#include <nucleus/elf.h>
#include <nucleus/errno.h>
#include <nucleus/random.h>
#include <nucleus/syscall.h>
#include <nucleus/string.h>
#include <nucleus/arch/cpu.h>
#include <nucleus/boot/limine_req.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/proc/sched.h>
#include <nucleus/uaccess.h>
#include "internal.h"

#define PAGE_DOWN(x) ((x) & ~(u64)(PAGE_SIZE - 1))
#define PAGE_UP(x)   PAGE_DOWN((x) + PAGE_SIZE - 1)

// Two thirds of the address space, where Linux puts position-independent
// programs
#define ELF_ET_DYN_BASE 0x555555554000ULL

#define MMAP_RND_PAGES  (1ULL << 28)
#define STACK_RND_PAGES (1ULL << 22)
#define BRK_RND_PAGES   (1ULL << 13)
#define MIN_STACK_GAP   (128ULL << 20)
#define MAX_STACK_GAP(mm) ((mm)->task_size / 6 * 5)

// The same for 32-bit programs, with the numbers of Linux
#define IA32_TASK_SIZE       0xFFFFE000ULL
#define IA32_ELF_ET_DYN_BASE 0x56555000ULL
#define IA32_MMAP_RND_PAGES  (1ULL << 8)
#define IA32_STACK_RND_PAGES (1ULL << 11)

#define MAX_PHDRS (65536 / sizeof(Elf64_Phdr))
#define AUXV_ENTRIES (AUXV_SIZE / 2)

struct elf_image {
    Elf64_Ehdr header;
    Elf64_Phdr* phdrs;
    u64 bias;           // difference between real and linked addresses
    u64 end;            // end of the last segment
    u64 start_code, end_code, start_data, end_data;
    bool ia32;          // header and phdrs are converted
};

static bool randomize(void) {
    return !(current->personality & ADDR_NO_RANDOMIZE) && cmdline_get("norandmaps", NULL, 0) < 0;
}

static u64 random_offset(u64 pages) {
    return randomize() ? get_random_u64() % pages * PAGE_SIZE : 0;
}

#ifdef CONFIG_IA32_EMULATION
static int read_image32(struct file* file, struct elf_image* image) {
    Elf32_Ehdr from;
    Elf64_Ehdr* header = &image->header;

    memcpy(&from, header, sizeof(from));

    if (from.e_machine != EM_386 || (from.e_type != ET_EXEC && from.e_type != ET_DYN) ||
        from.e_phentsize != sizeof(Elf32_Phdr) || !from.e_phnum || from.e_phnum > MAX_PHDRS)
        return -ENOEXEC;

    usize count = from.e_phnum;
    Elf32_Phdr* phdrs = kmalloc(count * sizeof(*phdrs));

    image->ia32 = true;
    image->phdrs = kmalloc(count * sizeof(*image->phdrs));

    int result = !phdrs || !image->phdrs ? -ENOMEM :
                 kernel_read(file, phdrs, count * sizeof(*phdrs), from.e_phoff) ? -ENOEXEC : 0;

    for (usize i = 0; !result && i < count; i++) {
        Elf32_Phdr* ph = &phdrs[i];

        image->phdrs[i] = (Elf64_Phdr) {
            .p_type = ph->p_type, .p_flags = ph->p_flags, .p_offset = ph->p_offset, .p_vaddr = ph->p_vaddr,
            .p_paddr = ph->p_paddr, .p_filesz = ph->p_filesz, .p_memsz = ph->p_memsz, .p_align = ph->p_align,
        };

        if (ph->p_type == PT_LOAD && (u64)ph->p_vaddr + ph->p_memsz > IA32_TASK_SIZE)
            result = -ENOEXEC;
    }

    kfree(phdrs);
    header->e_type = from.e_type;
    header->e_entry = from.e_entry;
    header->e_phoff = from.e_phoff;
    header->e_phentsize = from.e_phentsize;
    header->e_phnum = from.e_phnum;

    return result;
}
#endif

static int read_image(struct file* file, struct elf_image* image) {
    Elf64_Ehdr* header = &image->header;

#ifdef CONFIG_IA32_EMULATION
    if (!memcmp(header->e_ident, ELFMAG, SELFMAG) && header->e_ident[EI_CLASS] == ELFCLASS32 &&
        header->e_ident[EI_DATA] == ELFDATA2LSB)
        return read_image32(file, image);
#endif

    if (memcmp(header->e_ident, ELFMAG, SELFMAG) || header->e_ident[EI_CLASS] != ELFCLASS64 ||
        header->e_ident[EI_DATA] != ELFDATA2LSB || header->e_machine != EM_X86_64 ||
        (header->e_type != ET_EXEC && header->e_type != ET_DYN))
        return -ENOEXEC;

    if (header->e_phentsize != sizeof(Elf64_Phdr) || !header->e_phnum || header->e_phnum > MAX_PHDRS ||
        header->e_phoff > INT64_MAX)
        return -ENOEXEC;

    usize size = header->e_phnum * sizeof(Elf64_Phdr);

    image->phdrs = kmalloc(size);
    if (!image->phdrs) return -ENOMEM;

    if (kernel_read(file, image->phdrs, size, header->e_phoff)) return -ENOEXEC;

    return 0;
}

// Checks the segments and returns the size of the range they span
static i64 image_span(struct elf_image* image, u64* lowest, u64* align) {
    u64 low = ~0ULL, high = 0;

    *align = PAGE_SIZE;

    for (int i = 0; i < image->header.e_phnum; i++) {
        Elf64_Phdr* ph = &image->phdrs[i];

        if (ph->p_type != PT_LOAD) continue;

        if (ph->p_filesz > ph->p_memsz || ph->p_memsz > TASK_SIZE || ph->p_vaddr > TASK_SIZE - ph->p_memsz ||
            ph->p_offset > (u64)INT64_MAX - ph->p_filesz)
            return -ENOEXEC;

        // Pages can only be mapped if both start at the same place in a page
        if (ph->p_filesz && (ph->p_offset ^ ph->p_vaddr) % PAGE_SIZE) return -ENOEXEC;

        // Segments are sorted, so an earlier one is never replaced by the next
        if (high && ph->p_vaddr < high) return -ENOEXEC;

        if (low == ~0ULL)
            low = PAGE_DOWN(ph->p_vaddr);

        high = ph->p_vaddr + ph->p_memsz;

        if (ph->p_align > *align && !(ph->p_align & (ph->p_align - 1)))
            *align = ph->p_align;
    }

    if (low == ~0ULL) return -ENOEXEC;

    *lowest = low;

    return PAGE_UP(high) - low;
}

static u32 segment_prot(u32 flags) {
    return (flags & PF_R ? PROT_READ : 0) | (flags & PF_W ? PROT_WRITE : 0) | (flags & PF_X ? PROT_EXEC : 0);
}

static int map_segment(struct file* file, Elf64_Phdr* ph, u64 bias, u32 fixed) {
    struct mm_struct* mm = current->mm;
    u64 address = bias + ph->p_vaddr;
    u64 start = PAGE_DOWN(address);
    u64 file_end = address + ph->p_filesz;
    u64 end = PAGE_UP(address + ph->p_memsz);
    u64 mapped = start;
    u32 prot = segment_prot(ph->p_flags);

    if (ph->p_filesz) {
        mapped = PAGE_UP(file_end);

        i64 result = vm_mmap(mm, file, start, mapped - start, prot, MAP_PRIVATE | fixed,
                             PAGE_DOWN(ph->p_offset));
        if (result < 0) return result;

        // The rest of the last page shows what follows in the file. It is part
        // of the zeroed data, if the segment has any.
        if (ph->p_memsz > ph->p_filesz && (ph->p_flags & PF_W) && clear_user((void*)file_end, mapped - file_end))
            return -EFAULT;
    }

    if (end > mapped) {
        i64 result = vm_mmap(mm, NULL, mapped, end - mapped, prot, MAP_PRIVATE | MAP_ANONYMOUS | fixed, 0);
        if (result < 0) return result;
    }

    return 0;
}

// Maps all segments. Position-independent images go to `base`, or anywhere if
// that is 0.
static int map_image(struct file* file, struct elf_image* image, u64 base) {
    struct mm_struct* mm = current->mm;
    u64 lowest, align;
    i64 span = image_span(image, &lowest, &align);
    u32 fixed = MAP_FIXED_NOREPLACE;

    if (span < 0) return span;

    image->bias = 0;

    if (image->header.e_type == ET_DYN) {
        if (base) {
            base = (base + align - 1) & ~(align - 1);
        } else {
            // Find a range with room for the alignment
            i64 area = vm_mmap(mm, NULL, 0, span + align, PROT_NONE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, 0);
            if (area < 0) return area;

            vm_munmap(mm, area, span + align);
            base = ((u64)area + align - 1) & ~(align - 1);
        }

        image->bias = base - (lowest & ~(align - 1));
    }

    for (int i = 0; i < image->header.e_phnum; i++) {
        Elf64_Phdr* ph = &image->phdrs[i];

        if (ph->p_type != PT_LOAD || !ph->p_memsz) continue;

        int result = map_segment(file, ph, image->bias, fixed);
        if (result < 0) return result;

        image->end = image->bias + ph->p_vaddr + ph->p_memsz;

        u64 start = image->bias + ph->p_vaddr;

        if ((ph->p_flags & PF_X) && !image->start_code) {
            image->start_code = start;
            image->end_code = start + ph->p_filesz;
        }

        // The last one with data
        image->start_data = start;
        image->end_data = start + ph->p_filesz;
    }

    return 0;
}

// Opens the dynamic linker that the program asks for, if any
static int open_interpreter(struct linux_binprm* bprm, struct elf_image* image, struct file** out) {
    for (int i = 0; i < image->header.e_phnum; i++) {
        Elf64_Phdr* ph = &image->phdrs[i];

        if (ph->p_type != PT_INTERP) continue;
        if (ph->p_filesz < 2 || ph->p_filesz > VFS_PATH_MAX || ph->p_offset > INT64_MAX) return -ENOEXEC;

        char* name = kmalloc(ph->p_filesz);
        if (!name) return -ENOMEM;

        int result = kernel_read(bprm->file, name, ph->p_filesz, ph->p_offset);

        if (!result && name[ph->p_filesz - 1])
            result = -ENOEXEC;

        if (!result)
            result = filp_open(AT_FDCWD, name, O_RDONLY | FMODE_EXEC, 0, out);

        kfree(name);

        return result;
    }

    return 0;
}

// Address of the program headers in memory
static u64 phdr_address(struct elf_image* image) {
    u64 offset = image->header.e_phoff;

    for (int i = 0; i < image->header.e_phnum; i++) {
        Elf64_Phdr* ph = &image->phdrs[i];

        if (ph->p_type == PT_LOAD && ph->p_offset <= offset && offset < ph->p_offset + ph->p_filesz)
            return image->bias + ph->p_vaddr + (offset - ph->p_offset);
    }

    return 0;
}

// Words have the size of those of the program
static bool put_word(u64* sp, u64 value) {
    bool ia32 = mm_is_ia32(current->mm);
    int error = ia32 ? put_user((u32)value, (u32*)*sp) : put_user(value, (u64*)*sp);

    *sp += ia32 ? sizeof(u32) : sizeof(u64);

    return !error;
}

// Writes pointers to strings that follow each other in memory
static bool put_strings(u64* sp, usize count, u64* string) {
    char buf[128];

    while (count--) {
        if (!put_word(sp, *string)) return false;

        ssize_t length;

        do {
            length = strncpy_from_user(buf, (char*)*string, sizeof(buf));
            if (length < 0) return false;

            *string += length;
        } while (length == sizeof(buf));

        (*string)++;
    }

    return put_word(sp, 0);
}

// Lays out argc, argv, envp and the auxiliary vector as the ABI wants them.
// Returns the stack pointer, or 0.
static u64 create_tables(struct linux_binprm* bprm, u64 strings, struct elf_image* image, u64 base) {
    cstr platform = image->ia32 ? "i686" : "x86_64";
    usize platform_size = strlen(platform) + 1;
    usize word = image->ia32 ? sizeof(u32) : sizeof(u64);
    struct cred* cred = &current->cred;
    u8 random[16];
    u32 cpuid[4];
    u64 p = strings & ~15ULL;

    if (randomize())
        p -= get_random_u64() % 8192 & ~15ULL;

    get_random_bytes(random, sizeof(random));
    cpu_cpuid(1, 0, cpuid);

    u64 platform_address = p -= platform_size;
    u64 random_address = p -= sizeof(random);

    if (copy_to_user((void*)platform_address, platform, platform_size) ||
        copy_to_user((void*)random_address, random, sizeof(random)))
        return 0;

    u64 auxv[AUXV_ENTRIES][2] = {
        { AT_HWCAP, cpuid[3] },
        { AT_PAGESZ, PAGE_SIZE },
        { AT_CLKTCK, 100 },
        { AT_PHDR, phdr_address(image) },
        { AT_PHENT, image->header.e_phentsize },
        { AT_PHNUM, image->header.e_phnum },
        { AT_BASE, base },
        { AT_FLAGS, 0 },
        { AT_ENTRY, image->bias + image->header.e_entry },
        { AT_UID, from_kuid_munged(cred->user_ns, cred->uid) },
        { AT_EUID, from_kuid_munged(cred->user_ns, cred->euid) },
        { AT_GID, from_kgid_munged(cred->user_ns, cred->gid) },
        { AT_EGID, from_kgid_munged(cred->user_ns, cred->egid) },
        { AT_SECURE, bprm->secure },
        { AT_RANDOM, random_address },
        { AT_HWCAP2, 0 },
        { AT_EXECFN, bprm->exec },
        { AT_PLATFORM, platform_address },
        { AT_MINSIGSTKSZ, MINSIGSTKSZ },
        { AT_NULL, 0 },
    };

    usize words = 1 + bprm->argc + 1 + bprm->envc + 1 + AUXV_ENTRIES * 2;
    u64 stack = (p - words * word) & ~15ULL;
    u64 sp = stack;
    struct mm_struct* mm = current->mm;

    mm->start_stack = stack;
    mm->arg_start = strings;

    if (!put_word(&sp, bprm->argc) || !put_strings(&sp, bprm->argc, &strings)) return 0;

    mm->arg_end = mm->env_start = strings;

    if (!put_strings(&sp, bprm->envc, &strings)) return 0;

    for (int i = 0; i < AUXV_ENTRIES * 2; i++) {
        u64 value = auxv[i / 2][i % 2];

        if (!put_word(&sp, value)) return 0;

        // Kept as the program sees it
        if (image->ia32)
            ((u32*)mm->auxv)[i] = value;
        else
            mm->auxv[i] = value;
    }

    mm->env_end = strings;

    return stack;
}

// Places the area for mmap() below the largest size the stack may grow to
static void setup_mmap_base(struct mm_struct* mm) {
    u64 gap = rlimit(RLIMIT_STACK);
    bool ia32 = mm_is_ia32(mm);
    u64 pad = (ia32 ? IA32_STACK_RND_PAGES : STACK_RND_PAGES) * PAGE_SIZE + STACK_GUARD_GAP;

    gap = gap + pad > gap ? gap + pad : gap;

    if (gap < MIN_STACK_GAP)
        gap = MIN_STACK_GAP;

    if (gap > MAX_STACK_GAP(mm))
        gap = MAX_STACK_GAP(mm);

    mm->mmap_base = PAGE_DOWN(mm->task_size - gap - random_offset(ia32 ? IA32_MMAP_RND_PAGES : MMAP_RND_PAGES));
}

static int load_images(struct linux_binprm* bprm, struct elf_image* image,
                       struct file* interpreter, struct elf_image* interp_image) {
    struct mm_struct* mm = current->mm;
    bool executable_stack = false;

    for (int i = 0; i < image->header.e_phnum; i++) {
        if (image->phdrs[i].p_type == PT_GNU_STACK)
            executable_stack = image->phdrs[i].p_flags & PF_X;
    }

    if (image->ia32)
        mm->task_size = IA32_TASK_SIZE;

    setup_mmap_base(mm);

    u64 dyn_base = image->ia32 ? IA32_ELF_ET_DYN_BASE : ELF_ET_DYN_BASE;
    u64 rnd_pages = image->ia32 ? IA32_MMAP_RND_PAGES : MMAP_RND_PAGES;
    u64 top = mm->task_size - random_offset(image->ia32 ? IA32_STACK_RND_PAGES : STACK_RND_PAGES);
    i64 strings = setup_arg_pages(bprm, top, executable_stack);
    if (strings < 0) return strings;

    // Without an interpreter this is a static program, or a dynamic linker that
    // was started directly. The latter needs the usual place for its program.
    u64 base = interpreter ? dyn_base + random_offset(rnd_pages) : 0;
    int result = map_image(bprm->file, image, base);
    if (result < 0) return result;

    mm->start_code = image->start_code;
    mm->end_code = image->end_code;
    mm->start_data = image->start_data;
    mm->end_data = image->end_data;

    u64 brk = PAGE_UP(image->end);

    if (image->header.e_type == ET_DYN && !interpreter)
        brk = dyn_base;

    mm->start_brk = mm->brk = brk + random_offset(BRK_RND_PAGES);

    u64 entry = image->bias + image->header.e_entry;

    if (interpreter) {
        result = map_image(interpreter, interp_image, 0);
        if (result < 0) return result;

        entry = interp_image->bias + interp_image->header.e_entry;
    }

    if (entry >= mm->task_size) return -EINVAL;

    u64 stack = create_tables(bprm, strings, image, interpreter ? interp_image->bias : 0);
    if (!stack) return -EFAULT;

    arch_start_thread(task_pt_regs(current), entry, stack, image->ia32);

    return 0;
}

int load_elf_binary(struct linux_binprm* bprm) {
    struct elf_image image = { 0 };
    struct elf_image interp_image = { 0 };
    struct file* interpreter = NULL;
    u64 lowest, align;

    memcpy(&image.header, bprm->buf, sizeof(image.header));

    int result = read_image(bprm->file, &image);

    // Find as many errors as possible while the old program can still get them
    if (!result) {
        i64 span = image_span(&image, &lowest, &align);
        result = span < 0 ? span : open_interpreter(bprm, &image, &interpreter);
    }

    if (!result && interpreter) {
        if (kernel_read(interpreter, &interp_image.header, sizeof(interp_image.header), 0) ||
            read_image(interpreter, &interp_image) || interp_image.ia32 != image.ia32)
            result = -ELIBBAD;
    }

    if (!result)
        result = begin_new_exec(bprm);

    if (!result)
        result = load_images(bprm, &image, interpreter, &interp_image);

    fput(interpreter);
    kfree(image.phdrs);
    kfree(interp_image.phdrs);

    return result;
}
