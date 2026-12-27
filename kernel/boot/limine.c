#include <nucleus/boot/limine_req.h>
#include <nucleus/boot/limine.h>
#include <nucleus/kernel.h>
#include <nucleus/string.h>
#include <nucleus/mem/slab.h>

__attribute__((used, section(".limine_requests")))
static volatile u64 limine_requests_start[] =
    LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests")))
volatile struct limine_bootloader_info_request bootloader_info_request = {
    .id = LIMINE_BOOTLOADER_INFO_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_mp_request mp_request = {
    .id = LIMINE_MP_REQUEST_ID,
    .revision = 0,
    .response = NULL,
    .flags = 0
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST_ID,
    .revision = 0,
    .response = NULL,
    .internal_module_count = 0,
    .internal_modules = NULL
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
volatile struct limine_date_at_boot_request date_request = {
    .id = LIMINE_DATE_AT_BOOT_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
static volatile u64 limine_requests_end[] =
    LIMINE_REQUESTS_END_MARKER;


u64 hhdm_offset = 0;

struct limine_bootloader_info_response* bootloader_info = NULL;
struct limine_memmap_response* memmap = NULL;
struct limine_framebuffer_response* framebuffer = NULL;
struct limine_mp_response* mp_info = NULL;
struct limine_module_response* modules = NULL;
struct limine_rsdp_response* rsdp_res = NULL;

void* rsdp = NULL;
static i64 boot_date = 0;

char *cmdline = NULL;

void limine_init(void) {

    if (bootloader_info_request.response) {
        bootloader_info = bootloader_info_request.response;
    }

    if (rsdp_request.response) {
        rsdp_res = rsdp_request.response;
        rsdp = rsdp_res->address;
    }

    if (hhdm_request.response) {
        hhdm_offset = hhdm_request.response->offset;
    }

    if (memmap_request.response) {
        memmap = memmap_request.response;
    }

    if (mp_request.response) {
        mp_info = mp_request.response;
    }

    if (module_request.response) {
        modules = module_request.response;
    }

    if (date_request.response) {
        boot_date = date_request.response->timestamp;
    }

    if (cmdline_request.response) {
        cmdline = cmdline_request.response->cmdline;
    }

    if (framebuffer_request.response &&
        framebuffer_request.response->framebuffer_count > 0) {

        framebuffer = framebuffer_request.response;
    }
}

cstr cmdline_get_all(void) {
    return cmdline;
}

struct limine_framebuffer_response* limine_get_fb() {
    return framebuffer;
}

void* limine_get_rsdp(void) {
    return rsdp;
}

i64 limine_get_boot_date(void) {
    return boot_date;
}

u64 limine_get_hhdm(void) {
    return hhdm_offset;
}

void* limine_get_module(cstr name, u64* out_size) {

    if (!modules)
        return NULL;

    for (u64 i = 0; i < modules->module_count; i++) {
        struct limine_file* mod = modules->modules[i];

        if (strstr(mod->path, name)) {
            if (out_size)
                *out_size = mod->size;

            return mod->address;
        }
    }

    return NULL;
}

static void* copy_of(const void* src, usize size)
{
    void* copy = src && size ? kmalloc(size) : NULL;

    if (copy)
        memcpy(copy, src, size);

    return copy;
}

// Copies an array of pointers and every object it points to
static void* copy_array(void* array, u64 count, usize size)
{
    void** copy = kcalloc(count ? count : 1, sizeof(void*));

    for (u64 i = 0; copy && i < count; i++) {
        copy[i] = copy_of(((void**)array)[i], size);

        if (!copy[i])
            return NULL;
    }

    return copy;
}

static bool copy_framebuffers(struct limine_framebuffer_response* fb)
{
    fb->framebuffers = copy_array(fb->framebuffers, fb->framebuffer_count,
                                  sizeof(struct limine_framebuffer));
    if (!fb->framebuffers)
        return false;

    for (u64 i = 0; i < fb->framebuffer_count; i++) {
        struct limine_framebuffer* f = fb->framebuffers[i];

        f->edid = copy_of(f->edid, f->edid_size);
        if (!f->edid)
            f->edid_size = 0;

        // Older responses do not have a mode list
        f->modes = fb->revision >= 1 ?
            copy_array(f->modes, f->mode_count, sizeof(struct limine_video_mode)) : NULL;
        if (!f->modes)
            f->mode_count = 0;
    }

    return true;
}

static bool copy_modules(struct limine_module_response* mods)
{
    mods->modules = copy_array(mods->modules, mods->module_count, sizeof(struct limine_file));
    if (!mods->modules)
        return false;

    for (u64 i = 0; i < mods->module_count; i++) {
        struct limine_file* file = mods->modules[i];

        file->path = kstrdup(file->path ? file->path : "");
        file->string = kstrdup(file->string ? file->string : "");

        if (!file->path || !file->string)
            return false;
    }

    return true;
}

// A failure leaks the copies made so far. It is only possible when memory runs
// out during boot, and the originals then stay in use.
int limine_relocate(void)
{
    struct limine_bootloader_info_response* info = NULL;
    struct limine_memmap_response* map = NULL;
    struct limine_framebuffer_response* fb = NULL;
    struct limine_module_response* mods = NULL;
    char* line = NULL;

    if (bootloader_info) {
        info = copy_of(bootloader_info, sizeof(*info));
        if (!info) return -1;

        info->name = kstrdup(info->name);
        info->version = kstrdup(info->version);
        if (!info->name || !info->version) return -1;
    }

    if (memmap) {
        map = copy_of(memmap, sizeof(*map));
        if (!map) return -1;

        map->entries = copy_array(map->entries, map->entry_count, sizeof(struct limine_memmap_entry));
        if (!map->entries) return -1;
    }

    if (framebuffer) {
        fb = copy_of(framebuffer, sizeof(*fb));
        if (!fb || !copy_framebuffers(fb)) return -1;
    }

    if (modules) {
        mods = copy_of(modules, sizeof(*mods));
        if (!mods || !copy_modules(mods)) return -1;
    }

    if (cmdline) {
        line = kstrdup(cmdline);
        if (!line) return -1;
    }

    bootloader_info = info;
    memmap = map;
    framebuffer = fb;
    modules = mods;
    cmdline = line;

    // smp_init has already taken what it needs from the CPU list. The request
    // structures are in read-only memory and keep their old pointers, so use
    // the variables above instead.
    mp_info = NULL;
    rsdp_res = NULL;

    return 0;
}

int cmdline_get_nth(cstr key, int n, char *out, usize size)
{
    if (!cmdline)
        return -1;

    size_t key_len = strlen(key);
    cstr p = cmdline;

    while (*p) {
        while (*p == ' ')
            p++;

        // A flag without a value
        if (strncmp(p, key, key_len) == 0 && (p[key_len] == ' ' || !p[key_len]) && !n--) {
            if (out && size)
                out[0] = '\0';

            return 0;
        }

        if (strncmp(p, key, key_len) == 0 && p[key_len] == '=' && !n--) {
            cstr value = p + key_len + 1;
            cstr end = value;

            while (*end && *end != ' ')
                end++;

            size_t len = end - value;

            if (out && size) {
                usize copied = len < size ? len : size - 1;

                memcpy(out, value, copied);
                out[copied] = '\0';
            }

            return len;
        }

        while (*p && *p != ' ')
            p++;
    }

    return -1;
}

int cmdline_get(cstr key, char *out, usize size)
{
    return cmdline_get_nth(key, 0, out, size);
}
