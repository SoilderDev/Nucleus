#include "nv.h"

#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>
#include <nucleus/string.h>

// The BIOS of the card. It has several images, and in one of them is a program that only NVIDIA
// can sign ("FWSEC"), which the card needs before the firmware can be started.

#define MAX_SIZE     0x100000
#define PROM         0x300000
#define PRAMIN       0x700000
#define PRAMIN_BASE  0x1700
#define DISP_BIOS    0x625F04

#define IMAGE_LEGACY 0x00
#define IMAGE_FWSEC  0xE0
#define PMU_FWSEC    0x85

struct image {
    u32 base, size;
    u8 type;
    bool last;
};

static u16 get16(const struct nv* nv, u32 offset) {
    return offset + 2 <= nv->bios_size ? nv->bios[offset] | nv->bios[offset + 1] << 8 : 0;
}

static u32 get32(const struct nv* nv, u32 offset) {
    return get16(nv, offset) | (u32)get16(nv, offset + 2) << 16;
}

static bool read_image(const struct nv* nv, u32 base, struct image* image) {
    u16 magic = get16(nv, base);

    if (magic != 0xAA55 && magic != 0xBB77 && magic != 0x4E56) return false;

    u32 pcir = base + get16(nv, base + 0x18);
    u32 name = get32(nv, pcir);

    if (name != 0x52494350 && name != 0x53494752 && name != 0x5344504E) return false;   // PCIR, RGIS, NPDS

    *image = (struct image) {
        .base = base, .size = get16(nv, pcir + 0x10) * 512, .type = nv->bios[pcir + 0x14],
        .last = nv->bios[pcir + 0x15] & 0x80,
    };

    u32 npde = (pcir + get16(nv, pcir + 0x0A) + 0xF) & ~0xFU;

    // This knows about images that others should not see
    if (get32(nv, npde) == 0x4544504E) {
        image->size = get16(nv, npde + 8) * 512;
        image->last = nv->bios[npde + 0xA] & 0x80;
    }

    return image->size;
}

static int copy(struct nv* nv, u32 source) {
    u32 start = 0;

    // Some start with a header of their own
    while (start < 0x20000 && (nv_rd32(nv, source + start) & 0xFFFF) != 0xAA55)
        start += 0x200;

    if (start == 0x20000) return -ENOENT;

    nv->bios_size = MAX_SIZE - start;

    for (u32 i = 0; i < nv->bios_size; i += 4)
        ((u32*)nv->bios)[i / 4] = nv_rd32(nv, source + start + i);

    return 0;
}

static int parse(struct nv* nv) {
    struct image image;
    u32 base = 0, fwsec = 0;

    nv->image0_size = nv->imaged_addr = 0;

    while (read_image(nv, base, &image)) {
        if (!base)
            nv->image0_size = image.size;
        if (image.type == IMAGE_FWSEC && !fwsec)
            fwsec = base;

        base += image.size;

        if (image.last) break;
    }

    // Offsets behind the first image continue in this one
    if (fwsec)
        nv->imaged_addr = fwsec - nv->image0_size;

    return nv_bios_find_fwsec(nv) ? 0 : -ENOENT;
}

const u8* nv_bios_at(struct nv* nv, u32 offset, u32 size) {
    if (offset >= nv->image0_size)
        offset += nv->imaged_addr;

    return offset < nv->bios_size && size <= nv->bios_size - offset ? nv->bios + offset : NULL;
}

static u32 at32(struct nv* nv, u32 offset) {
    const u8* data = nv_bios_at(nv, offset, 4);

    return data ? data[0] | data[1] << 8 | data[2] << 16 | (u32)data[3] << 24 : 0;
}

// The table of tables starts with this
static u32 find_bit(const struct nv* nv) {
    static const u8 magic[] = { 0xFF, 0xB8, 'B', 'I', 'T' };

    for (u32 i = 0; i + 12 <= nv->image0_size && i + 12 <= nv->bios_size; i++) {
        if (!memcmp(nv->bios + i, magic, sizeof(magic))) return i;
    }

    return 0;
}

u32 nv_bios_find_fwsec(struct nv* nv) {
    u32 bit = find_bit(nv), table = 0;

    if (!bit) return 0;

    u32 entry_size = nv->bios[bit + 9], count = nv->bios[bit + 10];

    for (u32 i = 0; i < count; i++) {
        const u8* entry = nv_bios_at(nv, bit + 12 + i * entry_size, 6);

        // Falcon data
        if (entry && entry[0] == 'p' && entry[1] == 2 && (entry[2] | entry[3] << 8) >= 4)
            table = at32(nv, entry[4] | entry[5] << 8);
    }

    const u8* header = table ? nv_bios_at(nv, table, 4) : NULL;

    for (u32 i = 0; header && i < header[3]; i++) {
        u32 offset = table + header[1] + i * header[2];
        const u8* entry = nv_bios_at(nv, offset, 6);

        if (entry && entry[0] == PMU_FWSEC) return at32(nv, offset + 2);
    }

    return 0;
}

// The copy that the card has in video memory
static int copy_shadow(struct nv* nv) {
    u32 where = nv_rd32(nv, DISP_BIOS), old = nv_rd32(nv, PRAMIN_BASE);

    if ((where & 0xB) != 9) return -ENOENT;

    u64 addr = (u64)(where & 0xFFFFFF00) << 8;

    if (!addr)
        addr = ((u64)old << 16) + 0xF0000;

    nv_wr32(nv, PRAMIN_BASE, addr >> 16);

    int error = copy(nv, PRAMIN);

    nv_wr32(nv, PRAMIN_BASE, old);

    return error;
}

int nv_bios_load(struct nv* nv) {
    nv->bios = vzalloc(MAX_SIZE);

    if (!nv->bios) return -ENOMEM;

    if (!copy(nv, PROM) && !parse(nv)) return 0;
    if (!copy_shadow(nv) && !parse(nv)) return 0;

    nv_err(nv, "the BIOS of the card has no FWSEC (%x %x, %x)\n", nv_rd32(nv, PROM), nv_rd32(nv, DISP_BIOS),
           nv->image0_size);

    return -ENOENT;
}
