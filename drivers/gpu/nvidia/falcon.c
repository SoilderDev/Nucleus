#include "nv.h"

#include <nucleus/string.h>
#include <nucleus/time/timer.h>

// Falcons are small processors on the card. Two of them are used: one is part of the GSP, and
// SEC2 checks what runs there. Only programs with a signature of NVIDIA may do that.

#define ENGINE_MAILBOX0 0x040
#define ENGINE_MAILBOX1 0x044
#define CPU_CONTROL     0x100
#define CPU_BOOT        0x104
#define CPU_HALTED      0x10

#define BLOCK 256

static bool has_dma(const struct nv* nv) {
    return nv->chip->family != NV_TURING;
}

bool nv_riscv_active(struct nv* nv) {
    if (nv->chip->family == NV_TURING) return nv_flcn_rd32(&nv->gsp, 0x1240) & 1;

    return nv_flcn_rd32(&nv->gsp, 0x1388) & 0x80;
}

// Resetting ----------------------------------------------------------------------------------------

static bool wait_scrubbed(struct nv_falcon* falcon) {
    nv_flcn_rd32(falcon, ENGINE_MAILBOX0);

    return has_dma(falcon->nv) ? nv_wait(falcon->nv, falcon->base + 0x0F4, 0x1000, 0, 100) :
           nv_wait(falcon->nv, falcon->base + 0x10C, 6, 0, 100);
}

int nv_falcon_reset_engine(struct nv_falcon* falcon) {
    if (has_dma(falcon->nv)) {
        nv_flcn_rd32(falcon, 0x0F4);

        // Not all of them ever say that they are ready
        for (u32 i = 0; i < 15 && !(nv_flcn_rd32(falcon, 0x0F4) & 0x80000000); i++)
            udelay(10);
    }

    nv_mask(falcon->nv, falcon->base + 0x3C0, 1, 1);
    udelay(10);
    nv_mask(falcon->nv, falcon->base + 0x3C0, 1, 0);

    if (wait_scrubbed(falcon)) return 0;

    nv_err(falcon->nv, "%s: the reset takes too long\n", falcon->name);

    return -ETIMEDOUT;
}

// There is also a RISC-V processor, which shares the memory
static int select_falcon(struct nv_falcon* falcon) {
    if (!has_dma(falcon->nv) || !(nv_flcn_rd32(falcon, 0x1668) & 0x10)) return 0;

    nv_flcn_wr32(falcon, 0x1668, 0);

    return nv_wait(falcon->nv, falcon->base + 0x1668, 1, 1, 20) ? 0 : -ETIMEDOUT;
}

int nv_falcon_reset(struct nv_falcon* falcon) {
    int error = select_falcon(falcon);

    if (error) return error;

    nv_mask(falcon->nv, falcon->base + 0x048, 3, 0);
    nv_flcn_wr32(falcon, 0x014, ~0U);

    if (!(error = nv_falcon_reset_engine(falcon)) && !(error = nv_falcon_reset_engine(falcon)))
        error = select_falcon(falcon);
    if (error) return error;
    if (!wait_scrubbed(falcon)) return -ETIMEDOUT;

    nv_flcn_wr32(falcon, 0x084, nv_rd32(falcon->nv, 0));

    return 0;
}

// Loading ---------------------------------------------------------------------------------------------

static int dma_load(struct nv_falcon* falcon, u64 addr, u32 offset, u32 to, u32 size, bool code) {
    u32 command = 6 << 8 | (code ? 0x14 : 0);       // 256 bytes at once, code is secure

    // The offset is the address that code believes to be at
    if (!code) {
        addr += offset;
        offset = 0;
    }

    nv_flcn_wr32(falcon, 0x110, addr >> 8);
    nv_flcn_wr32(falcon, 0x128, 0);

    for (u32 i = 0; i < size; i += BLOCK) {
        nv_flcn_wr32(falcon, 0x114, to + i);
        nv_flcn_wr32(falcon, 0x11C, offset + i);
        nv_flcn_wr32(falcon, 0x118, command);

        if (!nv_wait(falcon->nv, falcon->base + 0x118, 2, 2, 2000)) return -ETIMEDOUT;
    }

    return 0;
}

static void write_code(struct nv_falcon* falcon, const u8* data, u32 to, u32 size, u32 tag, bool secure) {
    nv_flcn_wr32(falcon, 0x180, (secure ? 1U << 28 : 0) | 1U << 24 | to);

    for (u32 i = 0; i < size; i += 4) {
        if (i % BLOCK == 0)
            nv_flcn_wr32(falcon, 0x188, tag + i / BLOCK);

        nv_flcn_wr32(falcon, 0x184, *(const u32*)(data + i));
    }
}

static void write_data(struct nv_falcon* falcon, const u8* data, u32 to, u32 size) {
    nv_flcn_wr32(falcon, 0x1C0, 1U << 24 | to);

    for (u32 i = 0; i < size; i += 4)
        nv_flcn_wr32(falcon, 0x1C4, *(const u32*)(data + i));
}

// This loads the rest on its own
static void write_loader(struct nv_falcon* falcon, const struct nv_ucode* ucode) {
    struct {
        u32 reserved[4], signature[4];
        u32 dma;
        u64 code;
        u32 code_offset, code_size, secure_offset, secure_size, entry;
        u64 data;
        u32 data_size, argc, argv;
    } __attribute__((packed)) args = {
        .dma = 4, .code = ucode->img.addr, .code_offset = ucode->nmem_base, .code_size = ucode->nmem_size,
        .secure_offset = ucode->imem_base, .secure_size = ucode->imem_size,
        .data = ucode->img.addr + ucode->dmem_img, .data_size = ucode->dmem_size,
    };
    u32 end = (nv_flcn_rd32(falcon, 0x108) & 0x1FF) << 8;
    u32 size = nv_align(ucode->loader_size, BLOCK);

    write_code(falcon, ucode->loader, end - size, ucode->loader_size, ucode->boot_addr >> 8, false);
    nv_mask(falcon->nv, falcon->base + 0x600 + 4 * 4, 7, 5);
    write_data(falcon, (const u8*)&args, 0, sizeof(args));
}

static int load(struct nv_falcon* falcon, const struct nv_ucode* ucode) {
    const u8* img = ucode->img.data;

    nv_mask(falcon->nv, falcon->base + 0x624, 0x80, 0x80);
    nv_flcn_wr32(falcon, 0x10C, 0);

    if (has_dma(falcon->nv)) {
        nv_mask(falcon->nv, falcon->base + 0x600, 0x10007, 5);

        int error = dma_load(falcon, ucode->img.addr, ucode->imem_img, ucode->imem_base, ucode->imem_size, true);

        return error ? error :
               dma_load(falcon, ucode->img.addr, ucode->dmem_img, ucode->dmem_base, ucode->dmem_size, false);
    }

    if (ucode->loader) {
        write_loader(falcon, ucode);
        return 0;
    }

    write_code(falcon, img + ucode->nmem_img, ucode->nmem_base, ucode->nmem_size, ucode->nmem_base >> 8, false);
    write_code(falcon, img + ucode->imem_img, ucode->imem_base, ucode->imem_size, ucode->imem_base >> 8, true);
    write_data(falcon, img + ucode->dmem_img, ucode->dmem_base, ucode->dmem_size);

    return 0;
}

void nv_falcon_start(struct nv_falcon* falcon) {
    // Some may only be started through another register
    if (nv_flcn_rd32(falcon, CPU_CONTROL) & 0x40)
        nv_flcn_wr32(falcon, 0x130, 2);
    else
        nv_flcn_wr32(falcon, CPU_CONTROL, 2);
}

static bool part_fits(const struct nv_ucode* ucode, u32 offset, u32 size) {
    return !(size % 4) && offset <= ucode->img.size && size <= ucode->img.size - offset;
}

int nv_ucode_run(struct nv_falcon* falcon, struct nv_ucode* ucode, u32 mbox0, u32 mbox1) {
    if (!part_fits(ucode, ucode->nmem_img, ucode->nmem_size) || !part_fits(ucode, ucode->imem_img, ucode->imem_size) ||
        !part_fits(ucode, ucode->dmem_img, ucode->dmem_size))
        return -EINVAL;

    int error = nv_falcon_reset(falcon);

    if (!error)
        error = load(falcon, ucode);
    if (error) {
        nv_err(falcon->nv, "%s: a program cannot be loaded: %d\n", falcon->name, error);
        return error;
    }

    if (has_dma(falcon->nv)) {
        nv_flcn_wr32(falcon, 0x1210, ucode->dmem_sign);
        nv_flcn_wr32(falcon, 0x119C, ucode->engine_id);
        nv_flcn_wr32(falcon, 0x1198, ucode->ucode_id);
        nv_flcn_wr32(falcon, 0x1180, 1);
    }

    nv_flcn_wr32(falcon, ENGINE_MAILBOX0, mbox0);
    nv_flcn_wr32(falcon, ENGINE_MAILBOX1, mbox1);
    nv_flcn_wr32(falcon, CPU_BOOT, ucode->boot_addr);
    nv_flcn_wr32(falcon, CPU_CONTROL, 2);

    bool halted = nv_wait(falcon->nv, falcon->base + CPU_CONTROL, CPU_HALTED, CPU_HALTED, 4000);
    u32 result = nv_flcn_rd32(falcon, ENGINE_MAILBOX0);

    if (halted && !result) return 0;

    nv_err(falcon->nv, "%s: a program has %s: %x %x\n", falcon->name, halted ? "failed" : "not finished", result,
           nv_flcn_rd32(falcon, ENGINE_MAILBOX1));

    return halted ? -EIO : -ETIMEDOUT;
}

// Signatures ----------------------------------------------------------------------------------------------

static u32 last_bit(u32 value) {
    return value ? 32 - (u32)__builtin_clz(value) : 0;
}

// Each revision of a program has its own signature, and the card has a fuse for the oldest one
// that it still accepts
static int fuse_version(struct nv* nv, const struct nv_ucode* ucode) {
    u32 base = ucode->engine_id & 1 ? 0x824140 : ucode->engine_id & 4 ? 0x824100 :
               ucode->engine_id & 0x400 ? 0x8241C0 : 0;

    if (!base || !ucode->ucode_id || ucode->ucode_id > 16) return -EINVAL;

    return last_bit(nv_rd32(nv, base + (ucode->ucode_id - 1) * 4));
}

// The program that loads or unloads the firmware ------------------------------------------------------------

struct bin_header {
    u32 magic, version, size, header, data, data_size;
};

struct hs_header {
    u32 signatures, signatures_size, patch_where, patch_first, meta, meta_size, count, load, load_size;
};

struct load_header {
    u32 os_code, os_code_size, os_data, os_data_size, num_apps, app, app_size;
};

static const void* at(const struct firmware* firmware, u32 offset, u32 size) {
    return offset <= firmware->size && size <= firmware->size - offset ? firmware->data + offset : NULL;
}

static u32 at32(const struct firmware* firmware, u32 offset) {
    const u32* value = at(firmware, offset, 4);

    return value ? *value : ~0U;
}

static int prepare_booter(struct nv* nv, const struct firmware* firmware, struct nv_ucode* ucode) {
    const struct bin_header* bin = at(firmware, 0, sizeof(*bin));
    const struct hs_header* hs = bin ? at(firmware, bin->header, sizeof(*hs)) : NULL;
    const struct load_header* load = hs ? at(firmware, hs->load, sizeof(*load)) : NULL;
    const void* data = load ? at(firmware, bin->data, bin->data_size) : NULL;

    if (!data) return -EINVAL;

    u32 where = at32(firmware, hs->patch_where), first = at32(firmware, hs->patch_first);
    u32 count = at32(firmware, hs->count), index = 0;

    if (!count || count > 64) return -EINVAL;

    ucode->boot_addr = load->os_code;
    ucode->imem_size = load->app_size;
    ucode->dmem_img = load->os_data;
    ucode->dmem_size = load->os_data_size;
    ucode->dmem_sign = where - load->os_data;

    if (has_dma(nv)) {
        u32 version = at32(firmware, hs->meta);

        ucode->imem_img = ucode->boot_addr = load->app;
        ucode->engine_id = at32(firmware, hs->meta + 4);
        ucode->ucode_id = at32(firmware, hs->meta + 8);

        int fuse = fuse_version(nv, ucode);

        if (fuse < 0 || (u32)fuse > version) return -EINVAL;

        index = fuse ? version - fuse : count - 1;
    } else {
        ucode->nmem_base = load->os_code;
        ucode->nmem_size = ucode->imem_img = load->os_code_size;
        ucode->imem_base = load->app;
    }

    u32 size = hs->signatures_size / count;
    const void* signature = index < count ? at(firmware, hs->signatures + first + index * size, size) : NULL;

    if (!signature || where > bin->data_size || size > bin->data_size - where) return -EINVAL;

    int error = nv_mem_alloc(&ucode->img, nv_align(bin->data_size, BLOCK));

    if (error) return error;

    memcpy(ucode->img.data, data, bin->data_size);
    memcpy((u8*)ucode->img.data + where, signature, size);

    return 0;
}

int nv_booter_run(struct nv* nv, const struct firmware* firmware, u64 argument) {
    struct nv_ucode ucode = { 0 };
    int error = prepare_booter(nv, firmware, &ucode);

    if (error)
        nv_err(nv, "a program for %s is not usable: %d\n", nv->sec2.name, error);
    else
        error = nv_ucode_run(&nv->sec2, &ucode, argument, argument >> 32);

    nv_mem_free(&ucode.img);

    return error;
}

// FWSEC, from the BIOS of the card. It protects a part of video memory for the firmware. ---------------------

struct fwsec_v2 {
    u32 header, stored_size, uncompressed_size, entry, interface;
    u32 imem_base, imem_size, imem_virtual, secure_base, secure_size;
    u32 dmem_offset, dmem_base, dmem_size, alt_imem_size, alt_dmem_size;
};

struct fwsec_v3 {
    u32 header, stored_size, pkc_offset, interface;
    u32 imem_base, imem_size, imem_virtual, dmem_base, dmem_size;
    u16 engine_mask;
    u8 ucode_id, num_signatures;
    u16 versions, reserved;
};

struct fwsec_args {
    struct {
        u32 version, size;
        u64 addr;
        u32 bytes, flags;
    } __attribute__((packed)) bios;
    struct {
        u32 version, size, addr, bytes, type;
    } region;
} __attribute__((packed));

#define SIGNATURE_SIZE 384
#define APP_MAPPER     4

static int patch_command(struct nv* nv, struct nv_ucode* ucode, u32 interface, u32 command) {
    u8* data = (u8*)ucode->img.data + ucode->dmem_img;
    u32 size = ucode->dmem_size;

    if (interface > size || size - interface < 4) return -EINVAL;

    const u8* header = data + interface;

    if (header[0] != 1) return -EINVAL;

    for (u32 i = 0; i < header[3]; i++) {
        u32 offset = interface + header[1] + i * header[2];

        if (offset > size || size - offset < 8) return -EINVAL;

        const u32* app = (const u32*)(data + offset);

        if (app[0] != APP_MAPPER) continue;
        if (app[1] > size || size - app[1] < 64) return -EINVAL;

        u32* mapper = (u32*)(data + app[1]);
        u32 in = mapper[2];

        if (in > size || size - in < sizeof(struct fwsec_args)) return -EINVAL;

        struct fwsec_args* args = (struct fwsec_args*)(data + in);

        mapper[11] = command;
        args->bios.version = 1;
        args->bios.size = sizeof(args->bios);
        args->bios.addr = 0;
        args->bios.bytes = 0;
        args->bios.flags = 2;

        if (command == NV_FWSEC_FRTS) {
            args->region.version = 1;
            args->region.size = sizeof(args->region);
            args->region.addr = nv->fb.frts >> 12;
            args->region.bytes = 0x100000 >> 12;
            args->region.type = 2;          // video memory
        }

        return 0;
    }

    return -ENOENT;
}

static int prepare_v2(struct nv* nv, u32 offset, u32 desc_size, struct nv_ucode* ucode) {
    const struct fwsec_v2* desc = (const void*)nv_bios_at(nv, offset, sizeof(*desc));
    const struct bin_header* bin = at(nv->fw_loader, 0, sizeof(*bin));
    const u32* loader = bin ? at(nv->fw_loader, bin->header, 24) : NULL;
    u32 size = desc ? desc->imem_size + desc->dmem_size : 0;
    const u8* data = size ? nv_bios_at(nv, offset + desc_size, size) : NULL;

    if (!data || !loader) return -EINVAL;

    ucode->nmem_base = desc->imem_base;
    ucode->nmem_size = desc->imem_size - desc->secure_size;
    ucode->imem_base = desc->secure_base;
    ucode->imem_size = desc->secure_size;
    ucode->dmem_img = desc->dmem_offset;
    ucode->dmem_base = desc->dmem_base;
    ucode->dmem_size = desc->dmem_size;
    ucode->boot_addr = loader[0] << 8;
    ucode->loader_size = loader[3];
    ucode->loader = at(nv->fw_loader, bin->data + loader[2], loader[3]);

    if (!ucode->loader || desc->dmem_offset > size || desc->dmem_size > size - desc->dmem_offset) return -EINVAL;

    int error = nv_mem_alloc(&ucode->img, nv_align(size, BLOCK));

    if (error) return error;

    memcpy(ucode->img.data, data, size);

    return patch_command(nv, ucode, desc->interface, nv->fwsec_command);
}

static int prepare_v3(struct nv* nv, u32 offset, u32 desc_size, struct nv_ucode* ucode) {
    const struct fwsec_v3* desc = (const void*)nv_bios_at(nv, offset, sizeof(*desc));
    u32 size = desc ? desc->imem_size + desc->dmem_size : 0, index = 0;
    const u8* data = size ? nv_bios_at(nv, offset + desc_size, size) : NULL;

    if (!data) return -EINVAL;

    ucode->imem_base = desc->imem_base;
    ucode->imem_size = desc->imem_size;
    ucode->dmem_img = desc->imem_size;
    ucode->dmem_base = desc->dmem_base;
    ucode->dmem_size = nv_align(desc->dmem_size, BLOCK);
    ucode->dmem_sign = desc->pkc_offset;
    ucode->engine_id = desc->engine_mask;
    ucode->ucode_id = desc->ucode_id;

    int fuse = desc->engine_mask & 0x400 ? fuse_version(nv, ucode) : -EINVAL;

    if (fuse < 0 || fuse > 15 || !(desc->versions >> fuse & 1)) return -EINVAL;

    for (int i = 0; i < fuse; i++)
        index += desc->versions >> i & 1;

    const u8* signature = index < desc->num_signatures ?
                          nv_bios_at(nv, offset + 0x2C + index * SIGNATURE_SIZE, SIGNATURE_SIZE) : NULL;

    if (!signature || desc->pkc_offset > desc->dmem_size || desc->dmem_size - desc->pkc_offset < SIGNATURE_SIZE)
        return -EINVAL;

    int error = nv_mem_alloc(&ucode->img, nv_align(desc->imem_size + ucode->dmem_size, BLOCK));

    if (error) return error;

    memcpy(ucode->img.data, data, size);
    memcpy((u8*)ucode->img.data + ucode->dmem_img + desc->pkc_offset, signature, SIGNATURE_SIZE);

    return patch_command(nv, ucode, desc->interface, nv->fwsec_command);
}

int nv_fwsec_run(struct nv* nv, u32 command) {
    u32 offset = nv_bios_find_fwsec(nv);
    const u8* header = offset ? nv_bios_at(nv, offset, 4) : NULL;
    struct nv_ucode ucode = { 0 };
    int error = -EINVAL;

    if (!header || !(header[0] & 1)) return -EINVAL;

    u32 version = header[1], size = header[2] | header[3] << 8;

    nv->fwsec_command = command;

    if (version == 2 && !has_dma(nv))
        error = prepare_v2(nv, offset, size, &ucode);
    else if (version == 3 && has_dma(nv))
        error = prepare_v3(nv, offset, size, &ucode);

    if (error)
        nv_err(nv, "FWSEC (version %u) is not usable: %d\n", version, error);
    else
        error = nv_ucode_run(&nv->gsp, &ucode, 0, 0);

    nv_mem_free(&ucode.img);

    if (error) return error;

    u32 result = command == NV_FWSEC_FRTS ? nv_rd32(nv, 0x1400 + 0xE * 4) >> 16 :
                 nv_rd32(nv, 0x1400 + 0x15 * 4) & 0xFFFF;

    if (!result) return 0;

    nv_err(nv, "FWSEC has failed: %x\n", result);

    return -EIO;
}
