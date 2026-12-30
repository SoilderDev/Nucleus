#include "nv.h"

#include <nucleus/arch/vmm.h>
#include <nucleus/elf.h>
#include <nucleus/mem/pmm.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>

// Starting and stopping the firmware. FWSEC makes a region in video memory that only the
// GSP can use ("WPR2"), then a program on SEC2 checks the firmware and copies it there.

#define CLOCK_LOW    0x009400
#define CLOCK_HIGH   0x009410
#define CLOCK_ACCESS 0x009430
#define IRQ_OFF      0xB81610

#define LOCK_ACCESS  0x1FA7C8
#define LOCK_LOW     0x1FA82C
#define LOCK_HIGH    0x1FA830

#define NO_METHOD    0xFFFF         // the status if ACPI does not have something

#define WPR2_LOW    0x1FA824
#define WPR2_HIGH   0x1FA828
#define DISP_VGA    0x625F04
#define SEC2_STATUS 0x1180F8
#define BOOT_LOCK   0x118128
#define BOOT_STATE  0x118234
#define FLUSH_PAGE  0x100C10
#define FLUSH_HIGH  0x100C40

#define MB 0x100000ULL

// Printed if the firmware cannot start: the chip, its clock, PCI, the page for flushes, protected and
// locked memory, the graphics and display engines, and what the GSP has left behind
static const u32 state_regs[] = {
    0x000000, CLOCK_LOW, CLOCK_HIGH, CLOCK_ACCESS, 0x088004, 0x088010, 0x088014, 0x088018, FLUSH_PAGE, FLUSH_HIGH,
    0x1180FC, LOCK_ACCESS, LOCK_LOW, LOCK_HIGH, WPR2_LOW, WPR2_HIGH, 0x400100, 0x400108, DISP_VGA, 0x110040, 0x110044,
    0x110094, 0x110100, 0xB80F40,
};

#define QUEUE_SIZE 0x40000U
#define LOG_SIZE   0x10000U

#define PHYS_TO_VIRT(addr) ((void*)((u64)(addr) + hhdm_offset))

extern u64 hhdm_offset;

typedef struct {
    u32 sh_name, sh_type;
    u64 sh_flags, sh_addr, sh_offset, sh_size;
    u32 sh_link, sh_info;
    u64 sh_addralign, sh_entsize;
} Elf64_Shdr;

int nv_gsp_reset(struct nv* nv) {
    int error = nv_falcon_reset_engine(&nv->gsp);

    // The RISC-V processor is to be used
    if (!error && nv->chip->family != NV_TURING)
        nv_mask(nv, nv->gsp.base + 0x1668, 0x111, 0x111);

    return error;
}

static void write_libos(struct nv* nv) {
    nv_flcn_wr32(&nv->gsp, 0x040, nv->libos.addr);
    nv_flcn_wr32(&nv->gsp, 0x044, nv->libos.addr >> 32);
}

// The card makes sure that its writes have arrived in the memory of the computer by reading a page
// there. The programs on it rely on that, and the firmware expects that the driver has set it.
static int set_flush_page(struct nv* nv) {
    int error = nv_mem_alloc(&nv->flush, PAGE_SIZE);

    if (error) return error;

    if (nv->chip->family != NV_TURING)
        nv_wr32(nv, FLUSH_HIGH, nv->flush.addr >> 40);

    nv_wr32(nv, FLUSH_PAGE, nv->flush.addr >> 8);

    return 0;
}

static void clear_flush_page(struct nv* nv) {
    if (!nv->flush.data) return;

    nv_wr32(nv, FLUSH_PAGE, 0);
    nv_rd32(nv, FLUSH_PAGE);
    nv_mem_free(&nv->flush);
}

// The card has firmware of its own, which sets it up after it was switched on
static bool wait_ready(struct nv* nv) {
    return nv_wait(nv, BOOT_LOCK, 1, 1, 4000) && nv_wait(nv, BOOT_STATE, 0xFF, 0xFF, 4000);
}

// The firmware takes its time from the card. Before that, the clock of the card starts at 0.
static void set_clock(struct nv* nv) {
    u64 now = ktime_get_real_ns();

    if (!(nv_rd32(nv, CLOCK_ACCESS) & 0x10)) {
        nv_info(nv, "the clock of the card cannot be set: %x\n", nv_rd32(nv, CLOCK_ACCESS));
        return;
    }

    nv_wr32(nv, CLOCK_HIGH, now >> 32);
    // This takes over both
    nv_wr32(nv, CLOCK_LOW, now);
}

// Video memory ------------------------------------------------------------------------------------

static u64 vram_size(struct nv* nv) {
    if (nv->chip->family != NV_TURING) return (u64)nv_rd32(nv, 0x1183A4) << 20;

    u32 value = nv_rd32(nv, 0x100CE0);
    u64 size = (u64)(value >> 4 & 0x3F) << ((value & 0xF) + 20);

    return value & 0x40000000 ? size / 16 * 15 : size;
}

static u64 vga_workspace(struct nv* nv, u64 size) {
    u64 base = size - MB, value = nv_rd32(nv, DISP_VGA);

    if (!(value & 8)) return base;

    value = (value & 0xFFFFFF00) << 8;

    return value < base ? size - 0x20000 : value;
}

// The BIOS can lock a part of the memory, and the firmware has to be below it. Returns its start, or `size`.
static u64 locked_memory(struct nv* nv, u64 size) {
    if (nv->chip->family == NV_TURING || !(nv_rd32(nv, LOCK_ACCESS) & 1)) return size;

    u64 low = (u64)(nv_rd32(nv, LOCK_LOW) >> 4) << 12, high = (u64)(nv_rd32(nv, LOCK_HIGH) >> 4) << 12;

    if (!low || high < low || low >= size) return size;

    nv_info(nv, "the BIOS has locked %llx to %llx of %llx\n", low, high, size);

    // Only the end of the memory is empty from the start, and the firmware needs that
    return size - low < 32 * MB ? low : size;
}

// From the end: what the BIOS uses, the region of FWSEC, the loader, the firmware and its heap
void nv_layout_init(struct nv_layout* fb, enum nv_family family, u64 size, u64 vga, u64 locked, u64 boot_size,
                    u64 elf_size) {
    bool old = family == NV_TURING;
    u64 heap = (old ? GSP_FW_HEAP_PARAM_OS_SIZE_LIBOS2 : GSP_FW_HEAP_PARAM_OS_SIZE_LIBOS3_BAREMETAL) +
               GSP_FW_HEAP_PARAM_BASE_RM_SIZE_TU10X +
               nv_align(GSP_FW_HEAP_PARAM_SIZE_PER_GB_FB * nv_align(size, 1024 * MB) / (1024 * MB), MB) +
               nv_align(GSP_FW_HEAP_PARAM_CLIENT_ALLOC_SIZE, MB);
    u64 least = MB * (old ? GSP_FW_HEAP_SIZE_OVERRIDE_LIBOS2_MIN_MB : GSP_FW_HEAP_SIZE_OVERRIDE_LIBOS3_BAREMETAL_MIN_MB);

    if (heap < least)
        heap = least;

    fb->size = size;
    fb->vga = vga;
    fb->end = nv_align_down(locked < vga ? locked : vga, 0x20000);
    fb->frts = fb->end - MB;
    fb->boot = nv_align_down(fb->frts - boot_size, 0x1000);
    fb->elf_size = elf_size;
    fb->elf = nv_align_down(fb->boot - elf_size, 0x10000);
    fb->heap = nv_align_down(fb->elf - heap, MB);
    fb->heap_size = nv_align_down(fb->elf - fb->heap, MB);
    fb->wpr = nv_align_down(fb->heap - sizeof(GspFwWprMeta), MB);
    fb->rsvd = fb->wpr - MB;
}

// Memory for the firmware -----------------------------------------------------------------------------

static const void* find_section(const struct firmware* firmware, cstr name, u64* size) {
    const Elf64_Ehdr* header = (const Elf64_Ehdr*)firmware->data;

    if (firmware->size < sizeof(*header) || memcmp(header->e_ident, ELFMAG, SELFMAG) ||
        header->e_shentsize != sizeof(Elf64_Shdr) || header->e_shstrndx >= header->e_shnum ||
        header->e_shoff > firmware->size || header->e_shnum * sizeof(Elf64_Shdr) > firmware->size - header->e_shoff)
        return NULL;

    const Elf64_Shdr* sections = (const Elf64_Shdr*)(firmware->data + header->e_shoff);
    const Elf64_Shdr* names = &sections[header->e_shstrndx];

    for (u32 i = 0; i < header->e_shnum; i++) {
        const Elf64_Shdr* section = &sections[i];
        u64 at = names->sh_offset + section->sh_name;

        if (at + strlen(name) + 1 > firmware->size || strcmp((cstr)firmware->data + at, name)) continue;
        if (section->sh_offset > firmware->size || section->sh_size > firmware->size - section->sh_offset) return NULL;

        *size = section->sh_size;

        return firmware->data + section->sh_offset;
    }

    return NULL;
}

static u64* alloc_pages(u32 count) {
    u64* pages = kvzalloc(count * sizeof(u64));

    for (u32 i = 0; pages && i < count; i++)
        pages[i] = (u64)pmm_alloc();

    return pages;
}

static bool have_all(const u64* pages, u32 count) {
    for (u32 i = 0; i < count; i++) {
        if (!pages[i]) return false;
    }

    return true;
}

static void free_pages(u64* pages, u32 count) {
    for (u32 i = 0; pages && i < count; i++) {
        if (pages[i])
            pmm_free((void*)pages[i]);
    }

    kvfree(pages);
}

static int make_radix3(struct nv_radix3* image, const u8* data, u64 size) {
    image->num_pages = nv_align(size, PAGE_SIZE) / PAGE_SIZE;
    image->num_tables = nv_align(image->num_pages * sizeof(u64), PAGE_SIZE) / PAGE_SIZE;

    if (image->num_tables > PAGE_SIZE / sizeof(u64)) return -E2BIG;

    image->pages = alloc_pages(image->num_pages);
    image->tables = alloc_pages(image->num_tables);

    if (!image->pages || !image->tables || !have_all(image->pages, image->num_pages) ||
        !have_all(image->tables, image->num_tables) || nv_mem_alloc(&image->top, PAGE_SIZE) ||
        nv_mem_alloc(&image->middle, PAGE_SIZE))
        return -ENOMEM;

    *(u64*)image->top.data = image->middle.addr;

    for (u32 i = 0; i < image->num_tables; i++) {
        ((u64*)image->middle.data)[i] = image->tables[i];
        memset(PHYS_TO_VIRT(image->tables[i]), 0, PAGE_SIZE);
    }

    for (u32 i = 0; i < image->num_pages; i++) {
        u64 offset = (u64)i * PAGE_SIZE, part = size - offset < PAGE_SIZE ? size - offset : PAGE_SIZE;
        u8* page = PHYS_TO_VIRT(image->pages[i]);

        memcpy(page, data + offset, part);
        memset(page + part, 0, PAGE_SIZE - part);
        ((u64*)PHYS_TO_VIRT(image->tables[i / 512]))[i % 512] = image->pages[i];
    }

    return 0;
}

static void free_radix3(struct nv_radix3* image) {
    free_pages(image->pages, image->num_pages);
    free_pages(image->tables, image->num_tables);
    nv_mem_free(&image->top);
    nv_mem_free(&image->middle);
    *image = (struct nv_radix3) { 0 };
}

static void add_region(struct nv* nv, u32 index, cstr name, const struct nv_mem* mem) {
    LibosMemoryRegionInitArgument* region = (LibosMemoryRegionInitArgument*)nv->libos.data + index;

    for (u32 i = 0; name[i]; i++)
        region->id8 = region->id8 << 8 | (u8)name[i];

    region->pa = mem->addr;
    region->size = mem->size;
    region->kind = LIBOS_MEMORY_REGION_CONTIGUOUS;
    region->loc = LIBOS_MEMORY_REGION_LOC_SYSMEM;
}

static int make_queues(struct nv* nv) {
    u32 pages = 2 * QUEUE_SIZE / PAGE_SIZE;
    // The list of pages has its own pages in it as well
    u32 list = (pages + 1) * sizeof(u64) <= PAGE_SIZE ? 1 : 2;
    int error = nv_mem_alloc(&nv->shared, (usize)list * PAGE_SIZE + 2 * QUEUE_SIZE);

    if (error) return error;

    u8* commands = (u8*)nv->shared.data + (usize)list * PAGE_SIZE;
    u8* answers = commands + QUEUE_SIZE;

    for (u32 i = 0; i < pages + list; i++)
        ((u64*)nv->shared.data)[i] = nv->shared.addr + (u64)i * PAGE_SIZE;

    msgqTxHeader* header = (msgqTxHeader*)commands;

    *header = (msgqTxHeader) {
        .size = QUEUE_SIZE, .msgSize = PAGE_SIZE, .msgCount = QUEUE_SIZE / PAGE_SIZE - 1, .flags = 1,
        .rxHdrOff = sizeof(msgqTxHeader), .entryOff = PAGE_SIZE,
    };

    // Whoever reads a queue tells in the other one how far they are
    nv->cmdq = (struct nv_queue) {
        .write = &header->writePtr, .read = (u32*)(answers + sizeof(msgqTxHeader)), .entries = commands + PAGE_SIZE,
        .count = header->msgCount,
    };
    nv->msgq = (struct nv_queue) {
        .write = &((msgqTxHeader*)answers)->writePtr, .read = (u32*)(commands + sizeof(msgqTxHeader)),
        .entries = answers + PAGE_SIZE, .count = header->msgCount,
    };

    GSP_ARGUMENTS_CACHED* args = nv->rmargs.data;

    args->messageQueueInitArguments.sharedMemPhysAddr = nv->shared.addr;
    args->messageQueueInitArguments.pageTableEntryCount = pages + list;
    args->messageQueueInitArguments.cmdQueueOffset = commands - (u8*)nv->shared.data;
    args->messageQueueInitArguments.statQueueOffset = answers - (u8*)nv->shared.data;
    args->bDmemStack = 1;

    return 0;
}

static int make_arguments(struct nv* nv) {
    static const cstr names[] = { "LOGINIT", "LOGINTR", "LOGRM" };
    int error = nv_mem_alloc(&nv->libos, PAGE_SIZE);

    for (u32 i = 0; !error && i < 3; i++) {
        error = nv_mem_alloc(&nv->logs[i], LOG_SIZE);

        if (error) break;

        // The first value is a position, then come the addresses of the pages
        for (u32 page = 0; page < LOG_SIZE / PAGE_SIZE; page++)
            ((u64*)nv->logs[i].data)[1 + page] = nv->logs[i].addr + (u64)page * PAGE_SIZE;

        add_region(nv, i, names[i], &nv->logs[i]);
    }

    if (!error)
        error = nv_mem_alloc(&nv->rmargs, PAGE_SIZE);
    if (!error)
        error = make_queues(nv);
    if (!error)
        add_region(nv, 3, "RMARGS", &nv->rmargs);

    return error;
}

static int make_meta(struct nv* nv, const RM_RISCV_UCODE_DESC* desc, u64 signature_size) {
    int error = nv_mem_alloc(&nv->wpr_meta, PAGE_SIZE);

    if (error) return error;

    const struct nv_layout* fb = &nv->fb;

    *(GspFwWprMeta*)nv->wpr_meta.data = (GspFwWprMeta) {
        .magic = GSP_FW_WPR_META_MAGIC, .revision = GSP_FW_WPR_META_REVISION,
        .sysmemAddrOfRadix3Elf = nv->image.top.addr, .sizeOfRadix3Elf = fb->elf_size,
        .sysmemAddrOfBootloader = nv->boot.addr, .sizeOfBootloader = nv->boot_size,
        .bootloaderCodeOffset = desc->monitorCodeOffset, .bootloaderDataOffset = desc->monitorDataOffset,
        .bootloaderManifestOffset = desc->manifestOffset,
        .sysmemAddrOfSignature = nv->signature.addr, .sizeOfSignature = signature_size,
        .gspFwRsvdStart = fb->rsvd, .nonWprHeapOffset = fb->rsvd, .nonWprHeapSize = MB,
        .gspFwWprStart = fb->wpr, .gspFwHeapOffset = fb->heap, .gspFwHeapSize = fb->heap_size,
        .gspFwOffset = fb->elf, .bootBinOffset = fb->boot, .frtsOffset = fb->frts, .frtsSize = MB,
        .gspFwWprEnd = fb->end, .fbSize = fb->size,
        .vgaWorkspaceOffset = fb->vga, .vgaWorkspaceSize = fb->size - fb->vga,
    };

    return 0;
}

static int prepare(struct nv* nv) {
    const struct firmware* loader = nv->fw_boot;
    const u32* header = (const u32*)loader->data;       // magic, version, size, header, data, size of the data
    u64 image_size, signature_size;
    const u8* image = find_section(nv->fw_gsp, ".fwimage", &image_size);
    const u8* signature = find_section(nv->fw_gsp, nv->chip->signature, &signature_size);

    if (loader->size < 24 || header[4] > loader->size || header[5] > loader->size - header[4] ||
        header[3] > loader->size - sizeof(RM_RISCV_UCODE_DESC) || !image || !signature) {
        nv_err(nv, "the firmware is damaged\n");
        return -EINVAL;
    }

    const RM_RISCV_UCODE_DESC* desc = (const RM_RISCV_UCODE_DESC*)(loader->data + header[3]);
    u64 size = vram_size(nv);

    if (size < 1024 * MB) {
        nv_err(nv, "the size of the video memory is not known\n");
        return -EINVAL;
    }

    nv->app_version = desc->appVersion;
    nv->boot_size = header[5];
    nv_layout_init(&nv->fb, nv->chip->family, size, vga_workspace(nv, size), locked_memory(nv, size),
                   nv->boot_size, image_size);

    int error = make_radix3(&nv->image, image, image_size);

    if (!error)
        error = nv_mem_alloc(&nv->boot, nv->boot_size);
    if (!error)
        error = nv_mem_alloc(&nv->signature, nv_align(signature_size, 256));
    if (error) return error;

    memcpy(nv->boot.data, loader->data + header[4], nv->boot_size);
    memcpy(nv->signature.data, signature, signature_size);
    error = make_meta(nv, desc, nv_align(signature_size, 256));

    return error ? error : make_arguments(nv);
}

// The first messages ------------------------------------------------------------------------------------

static int send_system_info(struct nv* nv) {
    const struct pci_dev* pdev = nv->pdev;
    const struct pci_address* at = &pdev->address;
    GspSystemInfo info = {
        .gpuPhysAddr = pdev->areas[0].start, .gpuPhysFbAddr = pdev->areas[1].start,
        .gpuPhysInstAddr = pdev->areas[3].start,
        .nvDomainBusDeviceFunc = (u32)at->bus << 8 | at->device << 3 | at->function,
        .maxUserVa = 0x7FFFFFFFF000, .pciConfigMirrorBase = 0x88000, .pciConfigMirrorSize = 0x1000,
        .PCIDeviceID = (u32)pdev->device << 16 | pdev->vendor,
        .PCISubDeviceID = (u32)pdev->subsystem_device << 16 | pdev->subsystem_vendor,
        .PCIRevisionID = pdev->revision, .bIsPrimary = 1,
        // It was asked, and there is nothing. Otherwise the firmware does not know that.
        .acpiMethodData = {
            .bValid = 1, .dodMethodData.status = NO_METHOD, .jtMethodData.status = NO_METHOD,
            .capsMethodData.status = NO_METHOD,
        },
    };

    return nv_rpc_send(nv, NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO, &info, sizeof(info));
}

static int send_registry(struct nv* nv) {
    static const cstr names[] = { "RMSecBusResetEnable", "RMForcePcieConfigSave", "RMDevidCheckIgnore" };
    u8 buffer[256] = { 0 };
    PACKED_REGISTRY_TABLE* table = (PACKED_REGISTRY_TABLE*)buffer;
    u32 offset = sizeof(*table) + 3 * sizeof(table->entries[0]);

    table->numEntries = 3;

    for (u32 i = 0; i < 3; i++) {
        u32 length = strlen(names[i]) + 1;

        table->entries[i] = (PACKED_REGISTRY_ENTRY) { .nameOffset = offset, .type = 1, .data = 1, .length = 4 };
        memcpy(buffer + offset, names[i], length);
        offset += length;
    }

    table->size = offset;

    return nv_rpc_send(nv, NV_VGPU_MSG_FUNCTION_SET_REGISTRY, buffer, offset);
}

// What the firmware cannot do itself --------------------------------------------------------------------------

static int resume_core(struct nv* nv) {
    int error = nv_gsp_reset(nv);

    if (error) return error;

    write_libos(nv);
    nv_falcon_start(&nv->sec2);

    if (!nv_wait(nv, SEC2_STATUS, 0x04000000, 0x04000000, 4000)) {
        nv_err(nv, "%s does not continue\n", nv->sec2.name);
        return -ETIMEDOUT;
    }

    u32 result = nv_flcn_rd32(&nv->sec2, 0x040);

    if (result) {
        nv_err(nv, "%s has failed: %x\n", nv->sec2.name, result);
        return -EIO;
    }

    nv_flcn_wr32(&nv->gsp, 0x080, nv->app_version);

    return nv_riscv_active(nv) ? 0 : -EIO;
}

int nv_gsp_sequencer(struct nv* nv, rpc_run_cpu_sequencer_v17_00* seq, usize size) {
    if (size < sizeof(*seq) || seq->cmdIndex > (size - sizeof(*seq)) / 4) return -EIO;

    // Those that nothing is left of are at the end
    static const u8 sizes[] = {
        [GSP_SEQ_BUF_OPCODE_REG_WRITE] = 2, [GSP_SEQ_BUF_OPCODE_REG_MODIFY] = 3, [GSP_SEQ_BUF_OPCODE_REG_POLL] = 5,
        [GSP_SEQ_BUF_OPCODE_DELAY_US] = 1, [GSP_SEQ_BUF_OPCODE_REG_STORE] = 2, [GSP_SEQ_BUF_OPCODE_CORE_RESUME] = 0,
    };

    for (u32 i = 0; i < seq->cmdIndex;) {
        const u32* args = &seq->commandBuffer[i + 1];
        u32 code = seq->commandBuffer[i];

        if (code >= sizeof(sizes) || i + 1 + sizes[code] > seq->cmdIndex) {
            nv_err(nv, "the firmware wants something unknown: %x\n", code);
            return -EIO;
        }

        i += 1 + sizes[code];

        // The registers are in its messages, so only those that exist are used
        if ((code <= GSP_SEQ_BUF_OPCODE_REG_POLL || code == GSP_SEQ_BUF_OPCODE_REG_STORE) &&
            (args[0] >= NV_REGS_SIZE || args[0] % 4))
            return -EIO;

        int error = 0;

        switch (code) {
        case GSP_SEQ_BUF_OPCODE_REG_WRITE:
            nv_wr32(nv, args[0], args[1]);
            break;
        case GSP_SEQ_BUF_OPCODE_REG_MODIFY:
            nv_mask(nv, args[0], args[1], args[2]);
            break;
        case GSP_SEQ_BUF_OPCODE_REG_POLL:
            if (!nv_wait(nv, args[0], args[1], args[2], args[3] ? args[3] / 1000 + 1 : 4000))
                nv_err(nv, "register %x stays at %x, not %x (%x)\n", args[0], nv_rd32(nv, args[0]), args[2], args[4]);
            break;
        case GSP_SEQ_BUF_OPCODE_DELAY_US:
            if (args[0] >= 2000)
                timer_sleep_ms(args[0] / 1000 + 1);
            else
                udelay(args[0]);
            break;
        case GSP_SEQ_BUF_OPCODE_REG_STORE:
            if (args[1] < 8)
                seq->regSaveArea[args[1]] = nv_rd32(nv, args[0]);
            break;
        case GSP_SEQ_BUF_OPCODE_CORE_RESET:
            error = nv_falcon_reset(&nv->gsp);
            nv_mask(nv, nv->gsp.base + 0x624, 0x80, 0x80);
            nv_flcn_wr32(&nv->gsp, 0x10C, 0);
            break;
        case GSP_SEQ_BUF_OPCODE_CORE_START:
            nv_falcon_start(&nv->gsp);
            break;
        case GSP_SEQ_BUF_OPCODE_CORE_WAIT_FOR_HALT:
            if (!nv_wait(nv, nv->gsp.base + 0x100, 0x10, 0x10, 4000))
                nv_err(nv, "%s: a program of the firmware does not end\n", nv->gsp.name);
            break;
        case GSP_SEQ_BUF_OPCODE_CORE_RESUME:
            error = resume_core(nv);
            break;
        }

        if (error) return error;
    }

    return 0;
}

// What it says about itself ------------------------------------------------------------------------------------

static int read_static_info(struct nv* nv) {
    GspStaticConfigInfo* info = kvzalloc(sizeof(*info));

    if (!info) return -ENOMEM;

    int error = nv_rpc_call(nv, NV_VGPU_MSG_FUNCTION_GET_GSP_STATIC_INFO, info, sizeof(*info));
    const NV2080_CTRL_CMD_FB_GET_FB_REGION_INFO_PARAMS* regions = &info->fbRegionInfoParams;

    // The largest part that is free. What is on the screen now is in it as well, but at the start.
    for (u32 i = 0; !error && i < regions->numFBRegions && i < NV2080_CTRL_CMD_FB_GET_FB_REGION_INFO_MAX_ENTRIES; i++) {
        const NV2080_CTRL_CMD_FB_GET_FB_REGION_FB_REGION_INFO* region = &regions->fbRegion[i];
        u64 end = region->limit + 1;

        if (region->reserved || region->bProtected || !region->supportISO || end > nv->fb.rsvd) continue;

        if (end - region->base > nv->vram_top - nv->vram_low) {
            nv->vram_low = region->base;
            nv->vram_top = end;
        }
    }

    if (!error) {
        nv->internal_client = info->hInternalClient;
        nv->internal_subdevice = info->hInternalSubdevice;
        info->gpuNameString[sizeof(info->gpuNameString) - 1] = '\0';
        nv_info(nv, "%s with %llu MB, firmware " NV_FIRMWARE_VERSION "\n", (cstr)info->gpuNameString,
                nv->fb.size / MB);
        error = nv->vram_top ? nv_bar1_init(nv, info->bar1PdeBase) : -ENOSPC;
    }

    kvfree(info);

    return error;
}

static void print_state(struct nv* nv) {
    const struct nv_layout* fb = &nv->fb;

    nv_info(nv, "memory %llx, vga %llx, end %llx, firmware %llx, heap %llx, start %llx\n", fb->size, fb->vga, fb->end,
            fb->elf, fb->heap, fb->rsvd);

    for (u32 i = 0; i < sizeof(state_regs) / sizeof(state_regs[0]); i++)
        nv_info(nv, "register %06x is %08x\n", state_regs[i], nv_rd32(nv, state_regs[i]));

    nv_rpc_print_start(nv);
}

int nv_gsp_start(struct nv* nv) {
    if (!wait_ready(nv)) {
        nv_err(nv, "the card is not ready: %x %x\n", nv_rd32(nv, BOOT_LOCK), nv_rd32(nv, BOOT_STATE));
        return -ETIMEDOUT;
    }

    if (nv_rd32(nv, WPR2_HIGH)) {
        nv_err(nv, "there is already firmware on the card, it has to be switched off once\n");
        return -EBUSY;
    }

    // Nobody handles those that the BIOS has left on
    nv_wr32(nv, IRQ_OFF, 0xF);
    set_clock(nv);

    int error = prepare(nv);

    if (!error)
        error = set_flush_page(nv);
    if (!error)
        error = nv_fwsec_run(nv, NV_FWSEC_FRTS);
    if (error) return error;

    nv->loaded = true;

    if (!nv_rd32(nv, WPR2_HIGH)) {
        nv_err(nv, "FWSEC has not protected any memory\n");
        return -EIO;
    }

    if (!(error = nv_gsp_reset(nv))) {
        write_libos(nv);
        mutex_lock(&nv->lock);

        // They wait in the queue until there is somebody to read them
        if (!(error = send_system_info(nv)))
            error = send_registry(nv);

        mutex_unlock(&nv->lock);
    }

    if (!error)
        error = nv_booter_run(nv, nv->fw_load, nv->wpr_meta.addr);
    if (error) return error;

    nv_flcn_wr32(&nv->gsp, 0x080, nv->app_version);

    if (!nv_riscv_active(nv)) {
        nv_err(nv, "the GSP has not started\n");
        return -EIO;
    }

    nv->start_log = kvzalloc(sizeof(*nv->start_log));
    error = nv_rpc_wait(nv, NV_VGPU_MSG_EVENT_GSP_INIT_DONE, NULL, 0, 20000);

    if (error)
        print_state(nv);

    kvfree(nv->start_log);
    nv->start_log = NULL;

    if (error) return error;

    // It is in video memory now
    free_radix3(&nv->image);
    release_firmware(nv->fw_gsp);
    nv->fw_gsp = NULL;
    nv->running = true;

    return read_static_info(nv);
}

void nv_gsp_stop(struct nv* nv) {
    if (!nv->loaded) return;

    if (nv->running) {
        rpc_unloading_guest_driver_v1F_07 rpc = { 0 };

        nv_rpc_call(nv, NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER, &rpc, sizeof(rpc));
        nv->running = false;

        if (!nv_wait(nv, nv->gsp.base + 0x040, ~0U, 0x80000000, 3000))
            nv_err(nv, "the firmware does not stop\n");
    }

    nv_falcon_reset(&nv->gsp);
    nv_fwsec_run(nv, NV_FWSEC_SB);

    if (nv_rd32(nv, WPR2_HIGH) && !nv_booter_run(nv, nv->fw_unload, 0xFF000000FFULL) && nv_rd32(nv, WPR2_HIGH))
        nv_err(nv, "the memory of the firmware is still protected\n");

    nv->loaded = nv_rd32(nv, WPR2_HIGH);
}

void nv_gsp_free(struct nv* nv) {
    // It could not be stopped, and may still write to its memory
    if (nv->loaded) return;

    clear_flush_page(nv);
    free_radix3(&nv->image);

    struct nv_mem* all[] = {
        &nv->boot, &nv->wpr_meta, &nv->signature, &nv->libos, &nv->logs[0], &nv->logs[1], &nv->logs[2], &nv->rmargs,
        &nv->shared,
    };

    for (u32 i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        nv_mem_free(all[i]);
}
