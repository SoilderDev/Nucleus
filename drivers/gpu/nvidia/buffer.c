#include "render.h"

#include <nucleus/arch/vmm.h>
#include <nucleus/drm/nouveau_uapi.h>
#include <nucleus/mem/slab.h>
#include <nucleus/mem/vmalloc.h>

// Buffers of programs, in video memory or in that of the computer. If the video memory is not in
// one piece, a buffer has several.

#define SMALLEST_PIECE 0x10000U
#define MAX_PIECES     4096U

static void free_pieces(struct nv* nv, struct nv_buffer* buffer) {
    for (u32 i = 0; i < buffer->num_pieces; i++)
        nv_vram_free(nv, &buffer->pieces[i]);

    kvfree(buffer->pieces);
}

static void free_buffer(struct drm_gem_object* obj) {
    struct nv_buffer* buffer = container_of(obj, struct nv_buffer, base);
    struct nv* nv = to_nv(to_shadow_card(obj->dev));

    // This also ends the mapping of the kernel
    drm_gem_object_fini(obj);
    free_pieces(nv, buffer);
    kfree(buffer);
}

static u64 buffer_page(struct drm_gem_object* obj, usize index) {
    struct nv_buffer* buffer = container_of(obj, struct nv_buffer, base);
    u64 offset = (u64)index * PAGE_SIZE;

    for (u32 i = 0; i < buffer->num_pieces; offset -= buffer->pieces[i++].size) {
        if (offset >= buffer->pieces[i].size) continue;

        u64 addr = nv_window_addr(to_nv(to_shadow_card(obj->dev)), buffer->pieces[i].addr + offset);

        return addr ? addr | PAGE_WRITECOMBINE : 0;
    }

    return 0;
}

static const struct drm_gem_object_funcs host_funcs = { .free = free_buffer };
static const struct drm_gem_object_funcs vram_funcs = { .free = free_buffer, .page = buffer_page };

struct nv_buffer* nv_to_buffer(struct drm_gem_object* obj) {
    return obj->funcs == &host_funcs || obj->funcs == &vram_funcs ? container_of(obj, struct nv_buffer, base) : NULL;
}

struct nv_backing nv_gem_backing(struct drm_gem_object* obj) {
    const struct nv_buffer* buffer = nv_to_buffer(obj);

    if (buffer && buffer->num_pieces)
        return (struct nv_backing) { .pieces = buffer->pieces, .count = buffer->num_pieces };

    return (struct nv_backing) { .pages = obj->pages, .host = true };
}

static int add_piece(struct nv_buffer* buffer, const struct nv_vram* piece) {
    u32 count = buffer->num_pieces;

    // Room for 1, 2, 4 and so on
    if (!(count & (count - 1))) {
        struct nv_vram* pieces = count < MAX_PIECES ? kvmalloc((count ? 2 * count : 1) * sizeof(*pieces)) : NULL;

        if (!pieces) return -ENOMEM;

        for (u32 i = 0; i < count; i++)
            pieces[i] = buffer->pieces[i];

        kvfree(buffer->pieces);
        buffer->pieces = pieces;
    }

    buffer->pieces[buffer->num_pieces++] = *piece;

    return 0;
}

// In one piece if possible, and otherwise in large ones
static int alloc_pieces(struct nv* nv, struct nv_buffer* buffer, u64 size, bool visible) {
    u64 piece_size = size;

    while (size) {
        struct nv_vram piece;
        u32 align = piece_size >= NV_LARGE_PAGE ? NV_LARGE_PAGE :
                    piece_size >= SMALLEST_PIECE ? SMALLEST_PIECE : PAGE_SIZE;
        int error = nv_vram_alloc(nv, piece_size, align, visible, &piece);

        if (error && piece_size <= SMALLEST_PIECE) return error;

        if (error) {
            piece_size = nv_align(piece_size / 2, piece_size / 2 > NV_LARGE_PAGE ? NV_LARGE_PAGE : SMALLEST_PIECE);
            continue;
        }

        if ((error = add_piece(buffer, &piece))) {
            nv_vram_free(nv, &piece);
            return error;
        }

        size -= piece.size;

        if (piece_size > size)
            piece_size = size;
    }

    return 0;
}

static int make_vram(struct nv* nv, struct nv_buffer* buffer, u64 size, bool visible) {
    int error = drm_gem_object_init_device(&nv->shadow.drm, &buffer->base, &vram_funcs, size);

    if (!error) {
        error = alloc_pieces(nv, buffer, buffer->base.size, visible);

        if (error) {
            drm_gem_object_fini(&buffer->base);
            free_pieces(nv, buffer);
            buffer->pieces = NULL;
            buffer->num_pieces = 0;
            buffer->base = (struct drm_gem_object) { 0 };
        }
    }

    return error;
}

static int make_buffer(struct nv* nv, const struct drm_nouveau_gem_new* args, struct nv_buffer** out) {
    u32 domain = args->info.domain;
    struct nv_buffer* buffer = kzalloc(sizeof(*buffer));
    int error = -EINVAL;

    if (!buffer) return -ENOMEM;

    buffer->tile_mode = args->info.tile_mode;
    buffer->tile_flags = args->info.tile_flags;

    if (domain & NOUVEAU_GEM_DOMAIN_VRAM) {
        buffer->domain = NOUVEAU_GEM_DOMAIN_VRAM;
        error = make_vram(nv, buffer, args->info.size, domain & NOUVEAU_GEM_DOMAIN_MAPPABLE);
    }

    if (error && domain & NOUVEAU_GEM_DOMAIN_GART) {
        buffer->domain = NOUVEAU_GEM_DOMAIN_GART;
        error = drm_gem_object_init(&nv->shadow.drm, &buffer->base, &host_funcs, args->info.size);
    }

    buffer->domain |= domain & NOUVEAU_GEM_DOMAIN_NO_SHARE;

    if (error)
        kfree(buffer);
    else
        *out = buffer;

    return error == -ENOSPC ? -ENOMEM : error;
}

static int fill_info(struct drm_gem_object* obj, struct drm_nouveau_gem_info* info) {
    const struct nv_buffer* buffer = nv_to_buffer(obj);

    info->domain = buffer ? buffer->domain & ~NOUVEAU_GEM_DOMAIN_NO_SHARE : NOUVEAU_GEM_DOMAIN_GART;
    info->size = obj->size;
    info->offset = 0;
    info->tile_mode = buffer ? buffer->tile_mode : 0;
    info->tile_flags = buffer ? (buffer->tile_flags & 0xFF00) |
                       (buffer->num_pieces > 1 ? NOUVEAU_GEM_TILE_NONCONTIG : 0) : 0;

    return drm_gem_create_mmap_offset(obj, &info->map_handle);
}

// Pictures ---------------------------------------------------------------------------------------------

#define KIND_GENERIC 6U             // pixels in blocks, not compressed
#define GOB_LINES    8U

int nv_fb_surface(const struct drm_framebuffer* fb, struct nv_surface* surface) {
    const struct nv_buffer* buffer = nv_to_buffer(fb->obj[0]);
    u32 kind = 0, block_height = 0;

    if (fb->flags & DRM_MODE_FB_MODIFIERS) {
        // See DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(). Linear is 0.
        kind = fb->modifier >> 12 & 0xFF;
        block_height = fb->modifier & 0xF;
    } else if (buffer) {
        kind = buffer->tile_flags >> 8 & 0xFF;
        block_height = buffer->tile_mode >> 4;
    }

    // Without blocks, the CPU can copy it
    int otherwise = kind ? -EINVAL : 0;
    u32 lines = GOB_LINES << block_height, align = kind ? lines * 64 : 256;

    if (kind && (kind != KIND_GENERIC || block_height > 5)) return -EINVAL;
    if (!buffer || buffer->num_pieces != 1 || fb->pitches[0] % 64 || fb->offsets[0] % align) return otherwise;
    if (kind && fb->offsets[0] + nv_align(fb->height, lines) * fb->pitches[0] > buffer->base.size) return -EINVAL;

    *surface = (struct nv_surface) {
        .addr = buffer->pieces[0].addr + fb->offsets[0], .width = fb->width, .height = fb->height,
        .pitch = fb->pitches[0], .block_height = kind ? block_height : 0, .blocks = kind,
    };

    return 1;
}

// For programs -----------------------------------------------------------------------------------------

int nv_gem_new_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_nouveau_gem_new* args = data;
    struct nv_buffer* buffer;

    if (!args->info.size) return -EINVAL;

    int error = make_buffer(to_nv(to_shadow_card(dev)), args, &buffer);

    if (!error) {
        error = drm_gem_handle_create(file, &buffer->base, &args->info.handle);

        if (!error && (error = fill_info(&buffer->base, &args->info)))
            drm_gem_handle_delete(file, args->info.handle);

        drm_gem_object_put(&buffer->base);
    }

    return error;
}

int nv_gem_info_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    struct drm_nouveau_gem_info* args = data;
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);

    (void)dev;

    if (!obj) return -ENOENT;

    int error = fill_info(obj, args);

    drm_gem_object_put(obj);

    return error;
}

int nv_gem_cpu_prep_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_nouveau_gem_cpu_prep* args = data;
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);
    enum dma_resv_usage usage = dma_resv_usage_rw(args->flags & NOUVEAU_GEM_CPU_PREP_WRITE);
    int error;

    (void)dev;

    if (!obj) return -ENOENT;

    if (args->flags & NOUVEAU_GEM_CPU_PREP_NOWAIT)
        error = dma_resv_test_signaled(obj->resv, usage) ? 0 : -EBUSY;
    else
        error = dma_resv_wait(obj->resv, usage, true, timer_ticks() + 30 * TIMER_HZ);

    drm_gem_object_put(obj);

    return error == -ETIME ? -EBUSY : error;
}

int nv_gem_cpu_fini_ioctl(struct drm_device* dev, void* data, struct drm_file* file) {
    const struct drm_nouveau_gem_cpu_fini* args = data;
    struct drm_gem_object* obj = drm_gem_object_lookup(file, args->handle);

    (void)dev;

    if (!obj) return -ENOENT;

    // The memory of x86 and the card agree about what is in it
    drm_gem_object_put(obj);

    return 0;
}
