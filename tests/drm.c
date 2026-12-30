#include "check.h"
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <drm/virtgpu_drm.h>
#include <linux/fb.h>
#include <linux/sync_file.h>
#include <linux/dma-buf.h>

// Graphics cards, with the system calls that libdrm makes. Only the virtio card of a virtual
// machine is used, never a real one. What is on the screen can be seen with
//
//   drm --show SECONDS [MODE]
//
// On other cards, that and trying all modes with "drm --modes" need DRM_ANY=1.

#define PTR(p) ((uint64_t)(uintptr_t)(p))
#define CHECK_OK(call) CHECK((call) == 0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static char card_path[64], render_path[64], card_name[32];
static uint32_t crtc, connector, encoder, primary, cursor_plane;
static struct drm_mode_modeinfo mode, modes[128];
static uint32_t mode_count;

// DRM_ON_LINUX=1 leaves out what its virtio driver does not check
static int on_linux;
static int is_virtio = 1;

// Helpers ---------------------------------------------------------------------------------

// Without opening it: a card that nobody uses would make us its master
static void find_card(void) {
    for (int i = 0; i < 16; i++) {
        char path[128], line[128];
        snprintf(path, sizeof(path), "/sys/class/drm/card%d/device/uevent", i);
        FILE* f = fopen(is_virtio ? path : "/proc/self/comm", "r");

        // Any card will do if it is there
        if (!is_virtio) snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        while (f && fgets(line, sizeof(line), f)) {
            if (card_path[0] || (is_virtio ? strcmp(line, "PCI_ID=1AF4:1050\n") : access(path, F_OK))) continue;
            snprintf(card_name, sizeof(card_name), "card%d", i);
            snprintf(card_path, sizeof(card_path), "/dev/dri/card%d", i);
            snprintf(render_path, sizeof(render_path), "/dev/dri/renderD%d", 128 + i);
        }

        if (f) fclose(f);
    }
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static uint64_t get_cap(int fd, uint64_t cap) {
    struct drm_get_cap arg = { cap, 0 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_GET_CAP, &arg));
    return arg.value;
}

static int set_cap(int fd, uint64_t cap, uint64_t value) {
    struct drm_set_client_cap arg = { cap, value };
    return ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &arg);
}

struct buffer {
    uint32_t handle, pitch, fb, width, height;
    uint64_t size;
    uint32_t* map;
};

// A mapping keeps the file open, and with it the master
static struct { int fd; void* map; uint64_t size; } maps[32];

static void close_card(int fd) {
    for (unsigned i = 0; i < COUNT(maps); i++) {
        if (maps[i].map && maps[i].fd == fd) munmap(maps[i].map, maps[i].size);
        if (maps[i].fd == fd) maps[i].map = NULL;
    }
    CHECK_OK(close(fd));
}

static void make_buffer(int fd, struct buffer* b, uint32_t width, uint32_t height, uint32_t format) {
    struct drm_mode_create_dumb create = { .width = width, .height = height, .bpp = 32 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create));
    CHECK(create.pitch >= width * 4 && create.size >= (uint64_t)create.pitch * height);
    *b = (struct buffer) { create.handle, create.pitch, 0, width, height, create.size, NULL };

    struct drm_mode_map_dumb map = { .handle = b->handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(b->map != MAP_FAILED);
    for (unsigned i = 0; i < COUNT(maps); i++) {
        if (maps[i].map) continue;
        maps[i].fd = fd;
        maps[i].map = b->map;
        maps[i].size = b->size;
        break;
    }

    struct drm_mode_fb_cmd2 add = {
        .width = width, .height = height, .pixel_format = format, .handles = { b->handle }, .pitches = { b->pitch },
    };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &add));
    CHECK(add.fb_id);
    b->fb = add.fb_id;
}

static void unmap(struct buffer* b) {
    for (unsigned i = 0; i < COUNT(maps); i++) if (maps[i].map == b->map) maps[i].map = NULL;
    CHECK_OK(munmap(b->map, b->size));
}

static void free_buffer(int fd, struct buffer* b) {
    struct drm_mode_destroy_dumb destroy = { b->handle };
    unmap(b);
    if (b->fb) CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_RMFB, &b->fb));
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy));
}

static void fill(struct buffer* b, uint32_t color) {
    for (uint32_t y = 0; y < b->height; y++)
        for (uint32_t x = 0; x < b->width; x++) b->map[y * b->pitch / 4 + x] = color;
}

static int set_crtc(int fd, uint32_t fb, const struct drm_mode_modeinfo* m) {
    struct drm_mode_crtc arg = { .crtc_id = crtc, .fb_id = fb, .set_connectors_ptr = PTR(&connector) };
    if (m) {
        arg.mode = *m;
        arg.mode_valid = 1;
        arg.count_connectors = 1;
    }
    return ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &arg);
}

static struct drm_mode_crtc get_crtc(int fd) {
    struct drm_mode_crtc arg = { .crtc_id = crtc };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &arg));
    return arg;
}

// The properties of an object by name
static uint32_t find_property(int fd, uint32_t object, uint32_t type, const char* name, uint64_t* value) {
    uint32_t ids[64];
    uint64_t values[64];
    struct drm_mode_obj_get_properties get = { PTR(ids), PTR(values), 64, object, type };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &get));

    for (uint32_t i = 0; i < get.count_props; i++) {
        struct drm_mode_get_property p = { .prop_id = ids[i] };
        CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p));
        if (strcmp(p.name, name)) continue;
        if (value) *value = values[i];
        return ids[i];
    }

    return 0;
}

static uint64_t plane_value(int fd, uint32_t plane, const char* name) {
    uint64_t value = 0;
    CHECK(find_property(fd, plane, DRM_MODE_OBJECT_PLANE, name, &value));
    return value;
}

static uint64_t crtc_value(int fd, const char* name) {
    uint64_t value = 0;
    CHECK(find_property(fd, crtc, DRM_MODE_OBJECT_CRTC, name, &value));
    return value;
}

static int read_event(int fd, struct drm_event_vblank* event, int timeout) {
    struct pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, timeout) != 1) return 0;
    CHECK(read(fd, event, sizeof(*event)) == sizeof(*event));
    return 1;
}

static int page_flip(int fd, uint32_t fb, uint64_t data) {
    struct drm_mode_crtc_page_flip flip = { crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, 0, data };
    return ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip);
}

// A new file that is the master, with everything about the first screen
static int open_card(void) {
    int fd = open(card_path, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK_OK(set_cap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1));

    uint32_t crtcs[16], connectors[16], encoders[16];
    struct drm_mode_card_res res = {
        .crtc_id_ptr = PTR(crtcs), .connector_id_ptr = PTR(connectors), .encoder_id_ptr = PTR(encoders),
        .count_crtcs = 16, .count_connectors = 16, .count_encoders = 16,
    };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res));
    CHECK(res.count_crtcs >= 1 && res.count_connectors >= 1 && res.count_encoders >= 1);
    crtc = crtcs[0];
    connector = connectors[0];
    encoder = encoders[0];

    // The first one with a monitor
    struct drm_mode_get_connector get;
    uint32_t bit = 0;
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        uint32_t ids[16];
        get = (struct drm_mode_get_connector) { .connector_id = connectors[i], .encoders_ptr = PTR(ids), .count_encoders = 16 };
        CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &get));
        if (get.connection != 1 || !get.count_encoders) continue;

        struct drm_mode_get_encoder enc = { .encoder_id = ids[0] };
        CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc));
        CHECK(enc.possible_crtcs);
        connector = connectors[i];
        encoder = ids[0];
        bit = __builtin_ctz(enc.possible_crtcs);
        crtc = crtcs[bit];
        break;
    }
    CHECK(get.count_modes > 0 && get.count_modes <= 128);
    get.modes_ptr = PTR(modes);
    get.count_props = get.count_encoders = 0;
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &get));
    mode = modes[0];
    mode_count = get.count_modes;

    uint32_t planes[32];
    struct drm_mode_get_plane_res plane_res = { PTR(planes), 32 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &plane_res));
    primary = cursor_plane = 0;

    for (uint32_t i = 0; i < plane_res.count_planes; i++) {
        struct drm_mode_get_plane plane = { .plane_id = planes[i] };
        CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane));
        if (!(plane.possible_crtcs & 1U << bit)) continue;
        uint64_t type = plane_value(fd, planes[i], "type");
        if (type == 1) primary = planes[i];
        if (type == 2) cursor_plane = planes[i];
    }

    CHECK(primary && (cursor_plane || !is_virtio));
    return fd;
}

// Atomic requests
struct request {
    uint32_t objects[8], counts[8], properties[64];
    uint64_t values[64];
    uint32_t num_objects, num_values;
};

static void add(int fd, struct request* r, uint32_t object, uint32_t type, const char* name, uint64_t value) {
    if (!r->num_objects || r->objects[r->num_objects - 1] != object) {
        r->objects[r->num_objects] = object;
        r->counts[r->num_objects++] = 0;
    }
    r->counts[r->num_objects - 1]++;
    r->properties[r->num_values] = find_property(fd, object, type, name, NULL);
    CHECK(r->properties[r->num_values]);
    r->values[r->num_values++] = value;
}

static int commit(int fd, const struct request* r, uint32_t flags, uint64_t data) {
    struct drm_mode_atomic atomic = {
        flags, r->num_objects, PTR(r->objects), PTR(r->counts), PTR(r->properties), PTR(r->values), 0, data,
    };
    return ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &atomic);
}

static void add_picture(int fd, struct request* r, const struct buffer* b) {
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", b->fb);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_ID", crtc);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_W", mode.hdisplay);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_H", mode.vdisplay);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "SRC_X", 0);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "SRC_W", (uint64_t)mode.hdisplay << 16);
    add(fd, r, primary, DRM_MODE_OBJECT_PLANE, "SRC_H", (uint64_t)mode.vdisplay << 16);
}

static uint32_t make_blob(int fd, const void* data, uint32_t size) {
    struct drm_mode_create_blob blob = { PTR(data), size, 0 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob));
    CHECK(blob.blob_id);
    return blob.blob_id;
}

static uint32_t new_syncobj(int fd, uint32_t flags) {
    struct drm_syncobj_create create = { 0, flags };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &create));
    CHECK(create.handle);
    return create.handle;
}

static int wait_syncobj(int fd, uint32_t* handles, uint32_t count, uint32_t flags, int64_t timeout_ms) {
    struct drm_syncobj_wait wait = {
        .handles = PTR(handles), .count_handles = count, .flags = flags,
        .timeout_nsec = timeout_ms ? (int64_t)now_ns() + timeout_ms * 1000000 : 0,
    };
    return ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &wait);
}

// Tests --------------------------------------------------------------------------------------

static void test_basics(void) {
    char name[64] = "", desc[64] = "", date[64] = "";
    struct drm_version version = { .name_len = 63, .name = name, .desc_len = 63, .desc = desc, .date_len = 63, .date = date };
    int fd = open(card_path, O_RDWR);
    CHECK(fd >= 0);
    CHECK_OK(ioctl(fd, DRM_IOCTL_VERSION, &version));
    CHECK(!strcmp(name, "virtio_gpu") && version.name_len == 10 && version.desc_len == strlen("virtio GPU"));
    CHECK(version.version_major == 0 && version.version_minor == 1);

    // Too little room: the whole length, and only what fits
    memset(name, 'x', sizeof(name));
    version.name_len = 3;
    version.desc_len = version.date_len = 0;
    CHECK_OK(ioctl(fd, DRM_IOCTL_VERSION, &version));
    CHECK(version.name_len == 10 && !memcmp(name, "virxx", 5));

    CHECK(get_cap(fd, DRM_CAP_DUMB_BUFFER) == 1);
    CHECK(get_cap(fd, DRM_CAP_TIMESTAMP_MONOTONIC) == 1);
    CHECK(get_cap(fd, DRM_CAP_PRIME) == 3);
    CHECK(get_cap(fd, DRM_CAP_SYNCOBJ) == 1);
    CHECK(get_cap(fd, DRM_CAP_SYNCOBJ_TIMELINE) == 1);
    CHECK(get_cap(fd, DRM_CAP_CRTC_IN_VBLANK_EVENT) == 1);
    CHECK(get_cap(fd, DRM_CAP_VBLANK_HIGH_CRTC) == 1);
    CHECK(get_cap(fd, DRM_CAP_CURSOR_WIDTH) == 64 && get_cap(fd, DRM_CAP_CURSOR_HEIGHT) == 64);
    CHECK(get_cap(fd, DRM_CAP_ADDFB2_MODIFIERS) == 0);
    CHECK(get_cap(fd, DRM_CAP_ASYNC_PAGE_FLIP) == 0);
    CHECK(get_cap(fd, DRM_CAP_DUMB_PREFER_SHADOW) == 0);
    struct drm_get_cap cap = { 0x99, 0 };
    FAILS(ioctl(fd, DRM_IOCTL_GET_CAP, &cap), EINVAL);
    FAILS(set_cap(fd, 77, 1), EINVAL);
    FAILS(set_cap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 2), EINVAL);
    FAILS(set_cap(fd, DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT, 1), EINVAL);     // only with atomic

    struct drm_client client = { .idx = 0 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_GET_CLIENT, &client));
    CHECK(client.auth == 1);

    // The name only after it was asked for with a version
    char unique[64] = "";
    struct drm_unique u = { 63, unique };
    CHECK_OK(ioctl(fd, DRM_IOCTL_GET_UNIQUE, &u));
    CHECK(u.unique_len == 0);
    struct drm_set_version sv = { 1, 4, -1, -1 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SET_VERSION, &sv));
    CHECK(sv.drm_di_major == 1 && sv.drm_di_minor == 4 && sv.drm_dd_major == 0 && sv.drm_dd_minor == 1);
    u.unique_len = 63;
    CHECK_OK(ioctl(fd, DRM_IOCTL_GET_UNIQUE, &u));
    CHECK(u.unique_len == strlen(unique) && u.unique_len > 0);
    sv = (struct drm_set_version) { 2, 0, -1, -1 };
    FAILS(ioctl(fd, DRM_IOCTL_SET_VERSION, &sv), EINVAL);

    // Unknown ones
    FAILS(ioctl(fd, DRM_IO(0x9F), 0), EINVAL);
    FAILS(ioctl(fd, _IO('x', 1), 0), ENOTTY);
    FAILS(ioctl(fd, DRM_IOCTL_VERSION, NULL), EFAULT);

    // Shorter and longer structures than ours
    struct { struct drm_get_cap cap; uint64_t more; } longer = { { DRM_CAP_PRIME, 0 }, 5 };
    CHECK_OK(ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, 'd', 0x0C, sizeof(longer)), &longer));
    CHECK(longer.cap.value == 3 && longer.more == 5);
    struct drm_mode_create_dumb dumb = { .width = 64, .height = 64, .bpp = 32, .handle = 99 };
    CHECK_OK(ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, 'd', 0xB2, 16), &dumb));
    CHECK(dumb.handle == 99);
    CHECK_OK(close(fd));
}

static void test_files(void) {
    struct stat st;
    char path[256], text[256];
    int number = atoi(card_name + 4);

    CHECK_OK(stat(card_path, &st));
    CHECK(S_ISCHR(st.st_mode) && major(st.st_rdev) == 226 && minor(st.st_rdev) == (unsigned)number);
    CHECK_OK(stat(render_path, &st));
    CHECK(S_ISCHR(st.st_mode) && major(st.st_rdev) == 226 && minor(st.st_rdev) == 128U + number);

    // What libdrm looks at
    snprintf(path, sizeof(path), "/sys/dev/char/226:%d/device/drm", number);
    DIR* dir = opendir(path);
    int cards = 0, renders = 0;
    CHECK(dir);
    for (struct dirent* e; (e = readdir(dir));) {
        cards += !strncmp(e->d_name, "card", 4);
        renders += !strncmp(e->d_name, "renderD", 7);
    }
    closedir(dir);
    CHECK(cards == 1 && renders == 1);
    snprintf(path, sizeof(path), "/sys/dev/char/226:%d/device/subsystem", number);
    ssize_t length = readlink(path, text, sizeof(text) - 1);
    CHECK(length > 3 && !memcmp(text + length - 3, "pci", 3));

    int fd = open("/sys/class/drm/version", O_RDONLY);
    CHECK((length = read(fd, text, sizeof(text) - 1)) > 0);
    text[length] = 0;
    CHECK(!strcmp(text, "drm 1.1.0 20060810\n"));
    close(fd);

    static const char* const expected[][2] = { { "status", "connected\n" }, { "dpms", NULL }, { "enabled", NULL }, { "modes", NULL }, { "connector_id", NULL } };
    for (unsigned i = 0; i < COUNT(expected); i++) {
        snprintf(path, sizeof(path), "/sys/class/drm/%s-Virtual-1/%s", card_name, expected[i][0]);
        fd = open(path, O_RDONLY);
        CHECK(fd >= 0);
        CHECK((length = read(fd, text, sizeof(text) - 1)) > 0);
        text[length] = 0;
        if (expected[i][1]) CHECK(!strcmp(text, expected[i][1]));
        close(fd);
    }
    snprintf(path, sizeof(path), "/sys/class/drm/%s-Virtual-1/device", card_name);
    length = readlink(path, text, sizeof(text));
    CHECK(length > 0);
}

static void test_master(void) {
    int a = open(card_path, O_RDWR), b = open(card_path, O_RDWR);
    CHECK(a >= 0 && b >= 0);
    CHECK_OK(ioctl(a, DRM_IOCTL_SET_MASTER, 0));    // it is already
    FAILS(ioctl(b, DRM_IOCTL_SET_MASTER, 0), EBUSY);
    FAILS(ioctl(b, DRM_IOCTL_DROP_MASTER, 0), EINVAL);
    open_card();
    FAILS(set_crtc(b, 0, NULL), EACCES);

    // Trust
    struct drm_auth auth = { 0 }, again = { 0 };
    CHECK_OK(ioctl(b, DRM_IOCTL_GET_MAGIC, &auth));
    CHECK(auth.magic);
    CHECK_OK(ioctl(b, DRM_IOCTL_GET_MAGIC, &again));
    CHECK(again.magic == auth.magic);
    FAILS(ioctl(b, DRM_IOCTL_AUTH_MAGIC, &auth), EACCES);
    CHECK_OK(ioctl(a, DRM_IOCTL_AUTH_MAGIC, &auth));
    FAILS(ioctl(a, DRM_IOCTL_AUTH_MAGIC, &auth), EINVAL);

    // Somebody else can take over
    CHECK_OK(ioctl(a, DRM_IOCTL_DROP_MASTER, 0));
    FAILS(set_crtc(a, 0, NULL), EACCES);
    CHECK_OK(ioctl(b, DRM_IOCTL_SET_MASTER, 0));
    FAILS(ioctl(a, DRM_IOCTL_SET_MASTER, 0), EBUSY);
    CHECK_OK(set_crtc(b, 0, NULL));
    CHECK_OK(close(b));
    CHECK_OK(ioctl(a, DRM_IOCTL_SET_MASTER, 0));
    CHECK_OK(close(a));

    // Others have no rights on the card, but can draw
    chmod(render_path, 0666);
    pid_t pid = fork();
    if (!pid) {
        int c = open(card_path, O_RDWR);
        if (setgid(12345) || setuid(12345)) _exit(1);
        if (open(card_path, O_RDWR) >= 0 || errno != EACCES) _exit(2);
        if (ioctl(c, DRM_IOCTL_DROP_MASTER, 0)) _exit(3);
        if (ioctl(c, DRM_IOCTL_SET_MASTER, 0)) _exit(4);        // it was before
        int r = open(render_path, O_RDWR);
        if (r < 0) _exit(5);
        struct drm_mode_card_res res = { 0 };
        if (!ioctl(r, DRM_IOCTL_MODE_GETRESOURCES, &res) || errno != EACCES) _exit(6);
        struct drm_get_cap cap = { DRM_CAP_PRIME };
        if (ioctl(r, DRM_IOCTL_GET_CAP, &cap)) _exit(7);
        if (!ioctl(r, DRM_IOCTL_SET_MASTER, 0) || errno != EACCES) _exit(8);
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    if (WEXITSTATUS(status)) printf("exit code %d\n", WEXITSTATUS(status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_buffers(void) {
    int fd = open_card();
    struct drm_mode_create_dumb bad[] = {
        { .width = 0, .height = 10, .bpp = 32 }, { .width = 10, .height = 0, .bpp = 32 },
        { .width = 10, .height = 10, .bpp = 0 }, { .width = 10, .height = 10, .bpp = 16 },
        { .width = 0x10000, .height = 0x10000, .bpp = 32 }, { .width = 0x40000000, .height = 1, .bpp = 32 },
    };
    for (unsigned i = 0; i < COUNT(bad); i++) FAILS(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bad[i]), EINVAL);

    struct buffer b;
    make_buffer(fd, &b, 100, 50, DRM_FORMAT_XRGB8888);
    CHECK(b.map[0] == 0 && b.map[b.size / 4 - 1] == 0);
    fill(&b, 0x123456);

    // Mappings: the offset has to be right, and only for those who have the buffer
    struct drm_mode_map_dumb map = { .handle = b.handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    uint32_t* second = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, map.offset);
    CHECK(second != MAP_FAILED && second[1] == b.map[1]);
    munmap(second, 4096);
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, map.offset + 4096) == MAP_FAILED && errno == EINVAL);
    CHECK(mmap(NULL, b.size + 4096, PROT_READ, MAP_SHARED, fd, map.offset) == MAP_FAILED && errno == EINVAL);
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, map.offset) == MAP_FAILED && errno == EINVAL);
    int other = open(render_path, O_RDWR);
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, other, map.offset) == MAP_FAILED);
    map.handle = 777;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map), ENOENT);

    // The mapping stays without the handle
    struct drm_gem_close gem_close = { .handle = b.handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_RMFB, &b.fb));
    CHECK_OK(ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gem_close));
    FAILS(ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gem_close), EINVAL);
    CHECK(b.map[0] == 0x123456);
    b.map[10] = 5;
    CHECK(b.map[10] == 5);
    pid_t pid = fork();
    if (!pid) {
        b.map[11] = 6;
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    CHECK(b.map[11] == 6);
    unmap(&b);

    // Global names
    make_buffer(fd, &b, 64, 64, DRM_FORMAT_XRGB8888);
    struct drm_gem_flink flink = { .handle = b.handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_GEM_FLINK, &flink));
    CHECK(flink.name);
    int friend = open(card_path, O_RDWR);
    struct drm_gem_open gem_open = { .name = flink.name };
    CHECK_OK(ioctl(friend, DRM_IOCTL_GEM_OPEN, &gem_open));
    CHECK(gem_open.size == b.size && gem_open.handle);
    gem_open.name = 12345;
    FAILS(ioctl(friend, DRM_IOCTL_GEM_OPEN, &gem_open), ENOENT);
    FAILS(ioctl(other, DRM_IOCTL_GEM_OPEN, &gem_open), EACCES);
    close(friend);
    close(other);
    free_buffer(fd, &b);
    close(fd);
}

static void test_framebuffers(void) {
    int fd = open_card();
    struct buffer b;
    make_buffer(fd, &b, 640, 480, DRM_FORMAT_XRGB8888);

    struct drm_mode_fb_cmd2 good = {
        .width = 640, .height = 480, .pixel_format = DRM_FORMAT_XRGB8888, .handles = { b.handle }, .pitches = { b.pitch },
    }, c;
#define BAD(change, error) do { c = good; change; FAILS(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &c), error); } while (0)
    BAD(c.pixel_format = 0x12345678, EINVAL);
    BAD(c.pixel_format = DRM_FORMAT_NV12, EINVAL);
    BAD(c.width = 0, EINVAL);
    BAD(c.width = 100000, EINVAL);
    BAD(c.width = 641, EINVAL);
    if (!on_linux) BAD(c.height = 482, EINVAL);
    BAD(c.handles[0] = 0, EINVAL);
    CHECK((c = good, c.handles[0] = 555, ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &c)) == -1);
    BAD(c.pitches[0] = 100, EINVAL);
    if (!on_linux) BAD(c.offsets[0] = 4096, EINVAL);
    BAD(c.flags = 0x80, EINVAL);
    BAD(c.flags = DRM_MODE_FB_MODIFIERS, EINVAL);

    // The older one
    struct drm_mode_fb_cmd old = { .width = 640, .height = 480, .pitch = b.pitch, .bpp = 32, .depth = 24, .handle = b.handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_ADDFB, &old));
    struct drm_mode_fb_cmd get = { .fb_id = old.fb_id };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETFB, &get));
    CHECK(get.width == 640 && get.height == 480 && get.bpp == 32 && get.depth == 24 && get.pitch == b.pitch && get.handle);
    struct drm_mode_fb_cmd2 get2 = { .fb_id = old.fb_id };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETFB2, &get2));
    CHECK(get2.pixel_format == DRM_FORMAT_XRGB8888 && get2.handles[0] && !get2.handles[1] && get2.pitches[0] == b.pitch);
    get.fb_id = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_GETFB, &get), ENOENT);
    old.depth = 13;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_ADDFB, &old), EINVAL);

    // They belong to the file
    int other = open(card_path, O_RDWR);
    uint32_t id = b.fb;
    FAILS(ioctl(other, DRM_IOCTL_MODE_RMFB, &id), ENOENT);
    uint32_t fbs[8];
    struct drm_mode_card_res res = { .fb_id_ptr = PTR(fbs), .count_fbs = 8 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res));
    CHECK(res.count_fbs == 2 && fbs[0] == old.fb_id && fbs[1] == b.fb);
    CHECK(res.max_width >= 1024 && res.max_height >= 768);
    struct drm_mode_closefb close_fb = { old.fb_id, 1 };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_CLOSEFB, &close_fb), EINVAL);
    close_fb.pad = 0;
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CLOSEFB, &close_fb));
    FAILS(ioctl(fd, DRM_IOCTL_MODE_CLOSEFB, &close_fb), ENOENT);
    free_buffer(fd, &b);
    close(other);
    close(fd);
}

static void test_modeset(void) {
    int fd = open_card();
    struct buffer b, small;
    make_buffer(fd, &b, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    make_buffer(fd, &small, 640, 480, DRM_FORMAT_XRGB8888);
    fill(&b, 0x2040C0);

    FAILS(set_crtc(fd, 9999, &mode), ENOENT);
    FAILS(set_crtc(fd, small.fb, &mode), ENOSPC);
    struct drm_mode_modeinfo wrong = mode;
    wrong.htotal = 10;
    FAILS(set_crtc(fd, b.fb, &wrong), EINVAL);
    struct drm_mode_crtc arg = { .crtc_id = 9999 };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &arg), ENOENT);
    arg = (struct drm_mode_crtc) { .crtc_id = crtc, .fb_id = b.fb, .mode_valid = 1, .mode = mode };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &arg), EINVAL);     // no connector
    arg.x = 0x10000;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &arg), ERANGE);

    CHECK_OK(set_crtc(fd, b.fb, &mode));
    struct drm_mode_crtc now = get_crtc(fd);
    CHECK(now.mode_valid && now.fb_id == b.fb && now.mode.hdisplay == mode.hdisplay && now.mode.clock == mode.clock);
    struct drm_mode_get_encoder enc = { .encoder_id = encoder };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc));
    CHECK(enc.crtc_id == crtc && (enc.possible_crtcs & 1));

    CHECK_OK(set_crtc(fd, -1, &mode));                              // the same picture
    CHECK(get_crtc(fd).fb_id == b.fb);

    // Damage
    struct drm_clip_rect clips[2] = { { 10, 10, 20, 20 }, { 100, 100, 200, 150 } };
    struct drm_mode_fb_dirty_cmd dirty = { .fb_id = b.fb };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty));
    dirty.num_clips = 2;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty), EINVAL);
    dirty.clips_ptr = PTR(clips);
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty));
    dirty.fb_id = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty), ENOENT);

    // Another mode from the list
    struct drm_mode_modeinfo modes[128];
    struct drm_mode_get_connector get = { .connector_id = connector, .modes_ptr = PTR(modes), .count_modes = 128 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &get));
    CHECK(get.connection == 1 && get.encoder_id == encoder && get.connector_type == DRM_MODE_CONNECTOR_VIRTUAL);
    int found = 0;
    for (uint32_t i = 0; i < get.count_modes && !found; i++) {
        if (modes[i].hdisplay != 640 || modes[i].vdisplay != 480) continue;
        CHECK_OK(set_crtc(fd, small.fb, &modes[i]));
        CHECK(get_crtc(fd).mode.hdisplay == 640);
        found = 1;
    }
    CHECK(found);

    // Power
    uint64_t value;
    uint32_t dpms = find_property(fd, connector, DRM_MODE_OBJECT_CONNECTOR, "DPMS", &value);
    CHECK(dpms && value == 0);
    struct drm_mode_connector_set_property set = { DRM_MODE_DPMS_OFF, dpms, connector };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_SETPROPERTY, &set));
    find_property(fd, connector, DRM_MODE_OBJECT_CONNECTOR, "DPMS", &value);
    CHECK(value == DRM_MODE_DPMS_OFF && get_crtc(fd).mode_valid);
    FAILS(page_flip(fd, small.fb, 0), EINVAL);
    set.value = 9;                                                  // everything else is off
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_SETPROPERTY, &set));
    find_property(fd, connector, DRM_MODE_OBJECT_CONNECTOR, "DPMS", &value);
    CHECK(value == DRM_MODE_DPMS_OFF);
    set.value = DRM_MODE_DPMS_ON;
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_SETPROPERTY, &set));

    // Without its buffer, the screen is off
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_RMFB, &small.fb));
    CHECK(get_crtc(fd).fb_id == 0);
    small.fb = 0;
    CHECK_OK(set_crtc(fd, b.fb, &mode));
    CHECK_OK(set_crtc(fd, 0, NULL));
    CHECK(!get_crtc(fd).mode_valid);
    free_buffer(fd, &b);
    free_buffer(fd, &small);
    close(fd);
}

static void test_flips(void) {
    int fd = open_card();
    struct buffer b[2];
    struct drm_event_vblank event;
    make_buffer(fd, &b[0], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    make_buffer(fd, &b[1], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    CHECK_OK(set_crtc(fd, 0, NULL));
    FAILS(page_flip(fd, b[0].fb, 0), EBUSY);        // nothing to flip
    CHECK_OK(set_crtc(fd, b[0].fb, &mode));

    CHECK_OK(page_flip(fd, b[1].fb, 0xABCDEF));
    FAILS(page_flip(fd, b[0].fb, 0), EBUSY);        // one after another
    CHECK(read_event(fd, &event, 1000));
    CHECK(event.base.type == DRM_EVENT_FLIP_COMPLETE && event.base.length == sizeof(event));
    CHECK(event.user_data == 0xABCDEF && event.crtc_id == crtc);
    CHECK(get_crtc(fd).fb_id == b[1].fb);
    CHECK_OK(fcntl(fd, F_SETFL, O_NONBLOCK));
    FAILS(read(fd, &event, sizeof(event)), EAGAIN);
    CHECK_OK(fcntl(fd, F_SETFL, 0));

    // The refresh rate
    uint64_t start = now_ns();
    uint32_t last = event.sequence;
    for (int i = 0; i < 30; i++) {
        CHECK_OK(page_flip(fd, b[i % 2].fb, i));
        CHECK(read_event(fd, &event, 1000));
        CHECK(event.user_data == (uint64_t)i && event.sequence > last);
        last = event.sequence;
        uint64_t time = event.tv_sec * 1000000000ULL + event.tv_usec * 1000ULL;
        CHECK(time <= now_ns() + 1000000 && time + 500000000 > now_ns());
    }
    double rate = 30e9 / (now_ns() - start);
    CHECK(rate < mode.vrefresh * 1.1);
    if (!getenv("SLOW")) CHECK(rate > mode.vrefresh * 0.4);

    // Wrong ones
    struct drm_mode_crtc_page_flip flip = { crtc, b[0].fb, DRM_MODE_PAGE_FLIP_ASYNC };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip), EINVAL);
    flip.flags = 0x100;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip), EINVAL);
    FAILS(page_flip(fd, 9999, 0), ENOENT);

    // An event that is not read does not disturb a file that is closed
    CHECK_OK(page_flip(fd, b[0].fb, 1));
    close_card(fd);

    // Room for events is limited
    fd = open_card();
    union drm_wait_vblank vbl;
    make_buffer(fd, &b[0], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    CHECK_OK(set_crtc(fd, b[0].fb, &mode));
    int count = 0;
    for (; count < 1000; count++) {
        vbl.request.type = _DRM_VBLANK_RELATIVE | _DRM_VBLANK_EVENT;
        vbl.request.sequence = 1000;
        if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl)) break;
    }
    CHECK(errno == ENOMEM && count == 4096 / 32);
    close_card(fd);
}

static void test_vblank(void) {
    int fd = open_card();
    struct buffer b;
    union drm_wait_vblank vbl = { .request = { _DRM_VBLANK_RELATIVE, 0 } };
    make_buffer(fd, &b, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    CHECK_OK(set_crtc(fd, 0, NULL));
    vbl.request.sequence = 1;
    FAILS(ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl), EINVAL);      // it is off
    CHECK_OK(set_crtc(fd, b.fb, &mode));

    vbl = (union drm_wait_vblank) { .request = { _DRM_VBLANK_RELATIVE, 1 } };
    CHECK_OK(ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl));
    uint32_t first = vbl.reply.sequence;
    vbl = (union drm_wait_vblank) { .request = { _DRM_VBLANK_RELATIVE, 5 } };
    CHECK_OK(ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl));
    CHECK(vbl.reply.sequence - first >= 5 && vbl.reply.sequence - first < 50);
    vbl = (union drm_wait_vblank) { .request = { _DRM_VBLANK_ABSOLUTE, vbl.reply.sequence + 2 } };
    CHECK_OK(ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl));
    vbl = (union drm_wait_vblank) { .request = { _DRM_VBLANK_ABSOLUTE | _DRM_VBLANK_EVENT, first, 77 } };
    CHECK_OK(ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl));               // long ago, so at once
    struct drm_event_vblank event;
    CHECK(read_event(fd, &event, 100));
    CHECK(event.base.type == DRM_EVENT_VBLANK && event.user_data == 77 && event.crtc_id == crtc);
    vbl = (union drm_wait_vblank) { .request = { _DRM_VBLANK_RELATIVE | (15 << _DRM_VBLANK_HIGH_CRTC_SHIFT), 1 } };
    FAILS(ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl), EINVAL);
    vbl = (union drm_wait_vblank) { .request = { _DRM_VBLANK_SIGNAL, 1 } };
    FAILS(ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl), EINVAL);

    struct drm_crtc_get_sequence get = { .crtc_id = crtc };
    CHECK_OK(ioctl(fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &get));
    CHECK(get.active == 1 && (uint32_t)get.sequence >= first && (uint64_t)get.sequence_ns <= now_ns());
    struct drm_crtc_queue_sequence queue = { crtc, DRM_CRTC_SEQUENCE_RELATIVE, 2, 88 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_CRTC_QUEUE_SEQUENCE, &queue));
    CHECK(queue.sequence >= get.sequence + 2);
    struct drm_event_crtc_sequence sequence;
    CHECK(read(fd, &sequence, 8) == 0);                             // not a part of one
    CHECK(read(fd, &sequence, sizeof(sequence)) == sizeof(sequence));
    CHECK(sequence.base.type == DRM_EVENT_CRTC_SEQUENCE && sequence.user_data == 88 && sequence.sequence >= queue.sequence);
    queue.crtc_id = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_CRTC_QUEUE_SEQUENCE, &queue), ENOENT);

    // The count goes on while nobody asks, with the right speed
    CHECK_OK(ioctl(fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &get));
    uint64_t before = get.sequence, start = get.sequence_ns;
    usleep(300000);
    CHECK_OK(ioctl(fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &get));
    double frames = (get.sequence_ns - start) / 1e9 * mode.vrefresh;
    CHECK(get.sequence - before > frames - 3 && get.sequence - before < frames + 3);

    // Switching off sends what is left
    queue = (struct drm_crtc_queue_sequence) { crtc, DRM_CRTC_SEQUENCE_RELATIVE, 10000, 99 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_CRTC_QUEUE_SEQUENCE, &queue));
    CHECK_OK(set_crtc(fd, 0, NULL));
    struct pollfd p = { fd, POLLIN, 0 };
    CHECK(poll(&p, 1, 1000) == 1);
    CHECK(read(fd, &sequence, sizeof(sequence)) == sizeof(sequence) && sequence.user_data == 99);
    free_buffer(fd, &b);
    close_card(fd);
}

static void test_cursor(void) {
    int fd = open_card();
    struct buffer b, c;
    make_buffer(fd, &b, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    make_buffer(fd, &c, 64, 64, DRM_FORMAT_ARGB8888);
    fill(&c, 0x80FF0000);
    CHECK_OK(set_crtc(fd, b.fb, &mode));

    struct drm_mode_cursor cur = { DRM_MODE_CURSOR_BO, crtc, 0, 0, 64, 64, c.handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur));
    uint64_t start = now_ns();
    for (int i = 0; i < 200; i++) {
        cur = (struct drm_mode_cursor) { DRM_MODE_CURSOR_MOVE, crtc, i * 5 - 100, i };
        CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur));
    }
    CHECK(now_ns() - start < 1000000000);               // does not wait for vblanks
    struct drm_mode_cursor2 cur2 = { DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE, crtc, 50, 60, 64, 64, c.handle, 7, 9 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CURSOR2, &cur2));

    CHECK_OK(set_cap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
    CHECK(plane_value(fd, cursor_plane, "CRTC_X") == 50 && plane_value(fd, cursor_plane, "CRTC_Y") == 60);
    CHECK(plane_value(fd, cursor_plane, "CRTC_W") == 64 && plane_value(fd, cursor_plane, "FB_ID") != 0);

    cur = (struct drm_mode_cursor) { DRM_MODE_CURSOR_BO, crtc, 0, 0, 0, 0, 0 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur));
    CHECK(plane_value(fd, cursor_plane, "FB_ID") == 0);
    cur.flags = 0;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur), EINVAL);
    cur = (struct drm_mode_cursor) { DRM_MODE_CURSOR_BO, crtc, 0, 0, 64, 64, 9999 };
    CHECK(ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur) == -1);
    cur.crtc_id = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur), ENOENT);

    // The cursor plane is only for those who know about the hotspot
    uint32_t planes[32];
    struct drm_mode_get_plane_res res = { PTR(planes), 32 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res));
    uint32_t without = res.count_planes;
    CHECK_OK(set_cap(fd, DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT, 1));
    res.count_planes = 32;
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res));
    CHECK(res.count_planes > without);

    // SETPLANE
    struct drm_mode_set_plane set = {
        .plane_id = primary, .crtc_id = crtc, .fb_id = b.fb, .crtc_w = mode.hdisplay, .crtc_h = mode.vdisplay,
        .src_w = mode.hdisplay << 16, .src_h = mode.vdisplay << 16,
    };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_SETPLANE, &set));
    set.crtc_w /= 2;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_SETPLANE, &set), ERANGE);    // no scaling
    set.src_w /= 2;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_SETPLANE, &set), EINVAL);    // and not a part of the screen
    set.src_w = (mode.hdisplay + 1) << 16;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_SETPLANE, &set), ENOSPC);
    set.fb_id = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_SETPLANE, &set), ENOENT);
    close_card(fd);
}

static void test_properties(void) {
    int fd = open_card();

    // Without the capability, nothing about atomic changes
    CHECK(!find_property(fd, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL));
    CHECK(find_property(fd, primary, DRM_MODE_OBJECT_PLANE, "type", NULL));
    struct request empty = { .num_objects = 0 };
    FAILS(commit(fd, &empty, 0, 0), EINVAL);
    CHECK_OK(set_cap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
    uint32_t id = find_property(fd, primary, DRM_MODE_OBJECT_PLANE, "type", NULL);

    struct drm_mode_property_enum enums[8];
    uint64_t values[8];
    struct drm_mode_get_property get = { .prop_id = id, .enum_blob_ptr = PTR(enums), .count_enum_blobs = 8, .values_ptr = PTR(values), .count_values = 8 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &get));
    CHECK(get.count_enum_blobs == 3 && get.flags == (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE));
    int seen = 0;
    for (int i = 0; i < 3; i++) seen += !strcmp(enums[i].name, "Primary") && enums[i].value == 1;
    CHECK(seen == 1);

    get = (struct drm_mode_get_property) { .prop_id = find_property(fd, primary, DRM_MODE_OBJECT_PLANE, "CRTC_X", NULL), .values_ptr = PTR(values), .count_values = 8 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &get));
    CHECK(get.count_values == 2 && get.flags == (DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC));
    CHECK((int64_t)values[0] == INT32_MIN && values[1] == INT32_MAX);
    get = (struct drm_mode_get_property) { .prop_id = find_property(fd, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL), .values_ptr = PTR(values), .count_values = 8 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &get));
    CHECK(get.count_values == 1 && values[0] == DRM_MODE_OBJECT_FB && get.flags == (DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC));
    get.prop_id = 99999;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &get), ENOENT);

    struct drm_mode_obj_set_property set = { 0, id, primary, DRM_MODE_OBJECT_PLANE };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_OBJ_SETPROPERTY, &set), EINVAL);     // cannot be changed
    set.obj_id = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_MODE_OBJ_SETPROPERTY, &set), ENOENT);
    struct drm_mode_obj_get_properties props = { .obj_id = encoder, .obj_type = DRM_MODE_OBJECT_ENCODER };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props), EINVAL);
    props = (struct drm_mode_obj_get_properties) { .obj_id = primary, .obj_type = DRM_MODE_OBJECT_CRTC };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props), ENOENT);

    // Blobs
    char data[100], back[100];
    memset(data, 'a', sizeof(data));
    uint32_t blob = make_blob(fd, data, sizeof(data));
    struct drm_mode_get_blob read_blob = { .blob_id = blob };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &read_blob));
    CHECK(read_blob.length == 100);
    read_blob.data = PTR(back);
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &read_blob));
    CHECK(!memcmp(data, back, 100));
    int other = open(card_path, O_RDWR);
    struct drm_mode_destroy_blob destroy = { blob };
    FAILS(ioctl(other, DRM_IOCTL_MODE_DESTROYPROPBLOB, &destroy), EPERM);
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &destroy));
    FAILS(ioctl(fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &destroy), ENOENT);
    FAILS(ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &read_blob), ENOENT);
    struct drm_mode_create_blob create = { PTR(data), 0 };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &create), EINVAL);
    create = (struct drm_mode_create_blob) { 1, 100 };
    FAILS(ioctl(fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &create), EFAULT);
    close(other);

    // The description of the monitor
    uint64_t edid = 0;
    if (find_property(fd, connector, DRM_MODE_OBJECT_CONNECTOR, "EDID", &edid) && edid) {
        unsigned char bytes[1024], sum = 0;
        read_blob = (struct drm_mode_get_blob) { .blob_id = edid };
        CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &read_blob));
        CHECK(read_blob.length >= 128 && read_blob.length <= 1024);
        read_blob.data = PTR(bytes);
        CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &read_blob));
        for (int i = 0; i < 128; i++) sum += bytes[i];
        CHECK(!sum && !memcmp(bytes, "\0\377\377\377\377\377\377\0", 8));
    }
    close_card(fd);
}

static void test_atomic(void) {
    int fd = open_card();
    struct buffer b[2];
    struct drm_event_vblank event;
    CHECK_OK(set_cap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
    make_buffer(fd, &b[0], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    make_buffer(fd, &b[1], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    fill(&b[0], 0x00FF00);
    CHECK_OK(set_crtc(fd, 0, NULL));
    uint32_t blob = make_blob(fd, &mode, sizeof(mode));

    struct request on = { 0 };
    add(fd, &on, connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", crtc);
    add(fd, &on, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob);
    add(fd, &on, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1);
    add_picture(fd, &on, &b[0]);

    FAILS(commit(fd, &on, 0, 0), EINVAL);                       // may not set a mode
    CHECK_OK(commit(fd, &on, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, 0));
    CHECK(crtc_value(fd, "ACTIVE") == 0);                           // only a test
    FAILS(commit(fd, &on, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_EVENT, 0), EINVAL);
    FAILS(commit(fd, &on, 0x10000, 0), EINVAL);
    CHECK_OK(commit(fd, &on, DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_PAGE_FLIP_EVENT, 42));
    CHECK(read_event(fd, &event, 1000));
    CHECK(event.user_data == 42 && event.base.type == DRM_EVENT_FLIP_COMPLETE && event.crtc_id == crtc);
    CHECK(crtc_value(fd, "ACTIVE") == 1 && crtc_value(fd, "MODE_ID") == blob);
    CHECK(plane_value(fd, primary, "FB_ID") == b[0].fb && plane_value(fd, primary, "CRTC_ID") == crtc);
    CHECK(plane_value(fd, primary, "SRC_W") == (uint64_t)mode.hdisplay << 16);

    // Everything or nothing
    struct request wrong = { 0 };
    add(fd, &wrong, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", b[1].fb);
    add(fd, &wrong, primary, DRM_MODE_OBJECT_PLANE, "CRTC_W", 100);
    CHECK(commit(fd, &wrong, 0, 0) == -1);
    CHECK(plane_value(fd, primary, "FB_ID") == b[0].fb);
    wrong = (struct request) { 0 };
    add(fd, &wrong, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", 0);    // but still a CRTC
    FAILS(commit(fd, &wrong, 0, 0), EINVAL);
    wrong = (struct request) { 0 };
    add(fd, &wrong, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", 9999);
    FAILS(commit(fd, &wrong, 0, 0), EINVAL);
    wrong = (struct request) { 0 };
    add(fd, &wrong, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 2);
    FAILS(commit(fd, &wrong, 0, 0), EINVAL);
    wrong = (struct request) { 0 };
    add(fd, &wrong, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", b[1].fb);
    wrong.properties[0] = 9999;
    FAILS(commit(fd, &wrong, 0, 0), ENOENT);
    wrong.objects[0] = 9999;
    FAILS(commit(fd, &wrong, 0, 0), ENOENT);
    wrong = (struct request) { 0 };
    FAILS(commit(fd, &wrong, DRM_MODE_PAGE_FLIP_EVENT, 0), EINVAL);     // no CRTC to send it
    CHECK_OK(commit(fd, &wrong, 0, 0));
    FAILS(commit(fd, &on, DRM_MODE_PAGE_FLIP_ASYNC, 0), EINVAL);

    // Without waiting
    struct request flip = { 0 };
    add(fd, &flip, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", b[1].fb);
    CHECK_OK(commit(fd, &flip, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, 43));
    FAILS(commit(fd, &flip, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, 44), EBUSY);
    CHECK_OK(commit(fd, &flip, DRM_MODE_PAGE_FLIP_EVENT, 45));      // but this one waits
    CHECK(read_event(fd, &event, 1000) && event.user_data == 43);
    CHECK(read_event(fd, &event, 1000) && event.user_data == 45);

    // Damage
    struct drm_mode_rect clips[2] = { { 0, 0, 10, 10 }, { 50, 50, 60, 70 } };
    struct request damage = { 0 };
    add(fd, &damage, primary, DRM_MODE_OBJECT_PLANE, "FB_DAMAGE_CLIPS", make_blob(fd, clips, sizeof(clips)));
    CHECK_OK(commit(fd, &damage, 0, 0));
    clips[0].x1 = -5;
    damage = (struct request) { 0 };
    add(fd, &damage, primary, DRM_MODE_OBJECT_PLANE, "FB_DAMAGE_CLIPS", make_blob(fd, clips, sizeof(clips)));
    FAILS(commit(fd, &damage, 0, 0), EINVAL);
    damage = (struct request) { 0 };
    add(fd, &damage, primary, DRM_MODE_OBJECT_PLANE, "FB_DAMAGE_CLIPS", make_blob(fd, clips, 17));
    FAILS(commit(fd, &damage, 0, 0), EINVAL);

    // Off and on again, and then an event from one that stays off
    struct request off = { 0 };
    add(fd, &off, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 0);
    CHECK_OK(commit(fd, &off, DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_PAGE_FLIP_EVENT, 46));
    CHECK(read_event(fd, &event, 1000) && event.user_data == 46);
    FAILS(commit(fd, &flip, DRM_MODE_PAGE_FLIP_EVENT, 47), EINVAL);
    CHECK_OK(commit(fd, &flip, 0, 0));
    CHECK_OK(commit(fd, &on, DRM_MODE_ATOMIC_ALLOW_MODESET, 0));
    CHECK(plane_value(fd, primary, "FB_ID") == b[0].fb);

    // A mode that makes no sense
    struct drm_mode_modeinfo nonsense = mode;
    nonsense.vsync_end = 1;
    wrong = (struct request) { 0 };
    add(fd, &wrong, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", make_blob(fd, &nonsense, sizeof(nonsense)));
    FAILS(commit(fd, &wrong, DRM_MODE_ATOMIC_ALLOW_MODESET, 0), EINVAL);
    wrong = (struct request) { 0 };
    add(fd, &wrong, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", make_blob(fd, &mode, 20));
    FAILS(commit(fd, &wrong, DRM_MODE_ATOMIC_ALLOW_MODESET, 0), EINVAL);

    // Files that are closed take their pictures along
    int other = open(card_path, O_RDWR);
    close_card(fd);
    CHECK_OK(set_cap(other, DRM_CLIENT_CAP_ATOMIC, 1));
    CHECK(plane_value(other, primary, "FB_ID") != b[0].fb);
    close(other);
}

static int fence_status(int fd) {
    struct sync_file_info info = { 0 };
    CHECK_OK(ioctl(fd, SYNC_IOC_FILE_INFO, &info));
    CHECK(info.num_fences >= 1);
    return info.status;
}

static void test_fences(void) {
    int fd = open_card();
    struct buffer b[2];
    CHECK_OK(set_cap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
    make_buffer(fd, &b[0], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    make_buffer(fd, &b[1], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    CHECK_OK(set_crtc(fd, b[0].fb, &mode));

    // Tells when the picture is on the screen
    int32_t out = 5;
    struct request flip = { 0 };
    add(fd, &flip, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", b[1].fb);
    add(fd, &flip, crtc, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR", PTR(&out));
    CHECK_OK(commit(fd, &flip, DRM_MODE_ATOMIC_NONBLOCK, 0));
    CHECK(out >= 0);
    struct pollfd p = { out, POLLIN, 0 };
    CHECK(poll(&p, 1, 1000) == 1);
    CHECK(fence_status(out) == 1);

    // One that a picture waits for: ready already, or the last flip
    int32_t second = -1;
    flip = (struct request) { 0 };
    add(fd, &flip, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", b[0].fb);
    add(fd, &flip, primary, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD", out);
    add(fd, &flip, crtc, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR", PTR(&second));
    CHECK_OK(commit(fd, &flip, 0, 0));
    CHECK(second >= 0 && fence_status(second) == 1);
    flip = (struct request) { 0 };
    add(fd, &flip, primary, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD", fd);
    FAILS(commit(fd, &flip, 0, 0), EINVAL);

    // Two in one
    struct sync_merge_data merge = { .name = "both", .fd2 = second };
    CHECK_OK(ioctl(out, SYNC_IOC_MERGE, &merge));
    CHECK(fence_status(merge.fence) == 1);

    // Nothing is left if it fails
    int32_t failed = 5;
    flip = (struct request) { 0 };
    add(fd, &flip, primary, DRM_MODE_OBJECT_PLANE, "CRTC_W", 5);
    add(fd, &flip, crtc, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR", PTR(&failed));
    CHECK(commit(fd, &flip, 0, 0) == -1 && failed == -1);
    close(merge.fence);
    close(out);
    close(second);
    close_card(fd);
}

static void test_prime(void) {
    int fd = open_card(), render = open(render_path, O_RDWR);
    struct buffer b;
    make_buffer(fd, &b, 256, 256, DRM_FORMAT_XRGB8888);
    fill(&b, 0x55AA55);

    struct drm_prime_handle prime = { b.handle, DRM_CLOEXEC | DRM_RDWR, -1 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime));
    int buf = prime.fd;
    CHECK(fcntl(buf, F_GETFD) == FD_CLOEXEC);
    CHECK(lseek(buf, 0, SEEK_END) == (off_t)b.size && lseek(buf, 0, SEEK_SET) == 0);
    FAILS(lseek(buf, 5, SEEK_SET), EINVAL);

    // The same file gets the same handle, another one its own
    struct drm_prime_handle back = { .fd = buf };
    CHECK_OK(ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &back));
    CHECK(back.handle == b.handle);
    CHECK_OK(ioctl(render, DRM_IOCTL_PRIME_FD_TO_HANDLE, &back));
    CHECK(back.handle);
    uint32_t first = back.handle;
    CHECK_OK(ioctl(render, DRM_IOCTL_PRIME_FD_TO_HANDLE, &back));
    CHECK(back.handle == first);
    struct drm_virtgpu_map map = { .handle = first };
    CHECK_OK(ioctl(render, DRM_IOCTL_VIRTGPU_MAP, &map));
    uint32_t* shared = mmap(NULL, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, render, map.offset);
    CHECK(shared != MAP_FAILED && shared[1000] == 0x55AA55);
    shared[1000] = 1;
    CHECK(b.map[1000] == 1);
    munmap(shared, b.size);

    // The buffer itself
    uint32_t* direct = mmap(NULL, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, buf, 0);
    CHECK(direct != MAP_FAILED);
    struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW };
    CHECK_OK(ioctl(buf, DMA_BUF_IOCTL_SYNC, &sync));
    CHECK(direct[1000] == 1);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
    CHECK_OK(ioctl(buf, DMA_BUF_IOCTL_SYNC, &sync));
    sync.flags = 0x100;
    FAILS(ioctl(buf, DMA_BUF_IOCTL_SYNC, &sync), EINVAL);

    back.fd = fd;
    FAILS(ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &back), EINVAL);
    back.fd = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &back), EBADF);
    prime.handle = 9999;
    FAILS(ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime), ENOENT);

    // It stays as long as anybody has it
    close(fd);
    close(render);
    CHECK(direct[1000] == 1 && b.map[1001] == 0x55AA55);
    close(buf);
    CHECK(direct[1001] == 0x55AA55);
    munmap(direct, b.size);
    unmap(&b);
}

static int64_t signal_later_fd;
static void* signal_later(void* arg) {
    usleep(50000);
    uint32_t handle = *(uint32_t*)arg;
    struct drm_syncobj_array array = { PTR(&handle), 1 };
    CHECK_OK(ioctl(signal_later_fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &array));
    return NULL;
}

static void test_syncobjs(void) {
    int fd = open(render_path, O_RDWR);
    uint32_t h[2] = { new_syncobj(fd, 0), new_syncobj(fd, DRM_SYNCOBJ_CREATE_SIGNALED) };
    FAILS(wait_syncobj(fd, h, 1, 0, 0), EINVAL);                // no fence yet
    CHECK_OK(wait_syncobj(fd, h + 1, 1, 0, 0));
    FAILS(wait_syncobj(fd, h, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, 0), ETIME);
    uint64_t start = now_ns();
    FAILS(wait_syncobj(fd, h, 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, 30), ETIME);
    CHECK(now_ns() - start >= 30000000);
    CHECK_OK(wait_syncobj(fd, h, 2, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, 0));    // one is enough
    FAILS(wait_syncobj(fd, h, 2, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 0), ETIME);

    pthread_t thread;
    signal_later_fd = fd;
    pthread_create(&thread, NULL, signal_later, &h[0]);
    CHECK_OK(wait_syncobj(fd, h, 2, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, 5000));
    pthread_join(thread, NULL);

    struct drm_syncobj_array array = { PTR(h), 2 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &array));
    FAILS(wait_syncobj(fd, h + 1, 1, 0, 0), EINVAL);
    array.count_handles = 0;
    FAILS(ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &array), EINVAL);
    uint32_t bad = 999;
    FAILS(wait_syncobj(fd, &bad, 1, 0, 0), ENOENT);

    // As files
    struct drm_syncobj_handle handle = { .handle = h[0], .fd = -1 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &handle));
    int other = open(render_path, O_RDWR);
    struct drm_syncobj_handle imported = { .fd = handle.fd };
    CHECK_OK(ioctl(other, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imported));
    array = (struct drm_syncobj_array) { PTR(&imported.handle), 1 };
    CHECK_OK(ioctl(other, DRM_IOCTL_SYNCOBJ_SIGNAL, &array));
    CHECK_OK(wait_syncobj(fd, h, 1, 0, 0));
    close(handle.fd);
    close(other);
    handle = (struct drm_syncobj_handle) { .handle = h[0], .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &handle));
    CHECK(fence_status(handle.fd) == 1);
    handle.handle = h[1];
    handle.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &handle));
    CHECK_OK(wait_syncobj(fd, h + 1, 1, 0, 0));
    close(handle.fd);
    handle = (struct drm_syncobj_handle) { .fd = fd };
    FAILS(ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &handle), EINVAL);

    struct drm_syncobj_destroy destroy = { h[0] };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy));
    FAILS(ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy), EINVAL);
    close(fd);
}

static void test_timelines(void) {
    int fd = open(render_path, O_RDWR);
    uint32_t h = new_syncobj(fd, 0), plain = new_syncobj(fd, 0);
    uint64_t point = 5, value = 77;
    struct drm_syncobj_timeline_array array = { PTR(&h), PTR(&point), 1 }, query = { PTR(&h), PTR(&value), 1 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &query));
    CHECK(value == 0);

    int event = eventfd(0, EFD_NONBLOCK);
    struct drm_syncobj_eventfd ev = { .handle = h, .point = 4, .fd = event };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_EVENTFD, &ev));
    uint64_t count;
    FAILS(read(event, &count, 8), EAGAIN);
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &array));
    struct pollfd p = { event, POLLIN, 0 };
    CHECK(poll(&p, 1, 1000) == 1);
    CHECK(read(event, &count, 8) == 8 && count == 1);
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &query));
    CHECK(value == 5);
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_EVENTFD, &ev));            // reached already
    CHECK(poll(&p, 1, 1000) == 1);
    ev.fd = fd;
    FAILS(ioctl(fd, DRM_IOCTL_SYNCOBJ_EVENTFD, &ev), EINVAL);

    struct drm_syncobj_timeline_wait wait = { .handles = PTR(&h), .points = PTR(&point), .count_handles = 1 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait));
    point = 3;
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait));
    point = 6;
    FAILS(ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait), EINVAL);
    wait.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
    FAILS(ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait), ETIME);

    // From one to the other
    struct drm_syncobj_transfer transfer = { .src_handle = h, .dst_handle = plain, .src_point = 5 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &transfer));
    CHECK_OK(wait_syncobj(fd, &plain, 1, 0, 0));
    transfer = (struct drm_syncobj_transfer) { .src_handle = plain, .dst_handle = h, .dst_point = 9 };
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &transfer));
    point = 9;
    wait.flags = 0;
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait));
    query.flags = DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED;
    CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &query));
    CHECK(value == 9);
    close(event);
    close(fd);
}

static void test_virtgpu(void) {
    int fd = open(render_path, O_RDWR), value = -1;
    struct drm_virtgpu_getparam param = { VIRTGPU_PARAM_3D_FEATURES, PTR(&value) };
    CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &param));
    CHECK(value == 0 || value == 1);
    int has_3d = value;
    param.param = 99;
    FAILS(ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &param), EINVAL);

    struct drm_virtgpu_resource_create create = {
        .target = 2, .format = 1, .bind = 2, .width = 64, .height = 64, .depth = 1, .array_size = 1, .size = 64 * 64 * 4,
    };
    CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &create));
    CHECK(create.bo_handle && create.res_handle);
    struct drm_virtgpu_resource_info info = { .bo_handle = create.bo_handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info));
    CHECK(info.res_handle == create.res_handle && info.size == 64 * 64 * 4);

    struct drm_virtgpu_map map = { .handle = create.bo_handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &map));
    uint32_t* pixels = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(pixels != MAP_FAILED);
    for (int i = 0; i < 4096; i++) pixels[i] = i * 0x10203;

    struct drm_virtgpu_3d_transfer_to_host to = { .bo_handle = create.bo_handle, .box = { 0, 0, 0, 64, 64, 1 } };
    CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &to));
    struct drm_virtgpu_3d_wait wait = { .handle = create.bo_handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &wait));
    wait.flags = VIRTGPU_WAIT_NOWAIT;
    CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &wait));
    struct drm_virtgpu_3d_transfer_from_host from = { .bo_handle = create.bo_handle, .box = { 0, 0, 0, 64, 64, 1 } };

    if (has_3d) {
        // There and back
        memset(pixels, 0, 16384);
        CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &from));
        wait.flags = 0;
        CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &wait));
        int same = 0;
        for (int i = 0; i < 4096; i++) same += pixels[i] == (uint32_t)i * 0x10203;
        CHECK(same == 4096);

        unsigned char caps[4096];
        struct drm_virtgpu_get_caps get = { 1, 1, PTR(caps), sizeof(caps) };
        CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &get));
        CHECK(*(uint32_t*)caps == 1);
        get.cap_set_id = 55;
        FAILS(ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &get), EINVAL);

        // An empty command stream, with fences and timelines
        uint32_t syncobj = new_syncobj(fd, 0), nop = 0;
        struct drm_virtgpu_execbuffer_syncobj out = { syncobj, 0, 7 };
        struct drm_virtgpu_execbuffer exec = {
            .flags = VIRTGPU_EXECBUF_FENCE_FD_OUT, .size = 4, .command = PTR(&nop), .bo_handles = PTR(&create.bo_handle),
            .num_bo_handles = 1, .fence_fd = -1, .syncobj_stride = sizeof(out), .num_out_syncobjs = 1, .out_syncobjs = PTR(&out),
        };
        CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &exec));
        struct pollfd p = { exec.fence_fd, POLLIN, 0 };
        CHECK(poll(&p, 1, 5000) == 1 && fence_status(exec.fence_fd) == 1);
        uint64_t point = 7;
        struct drm_syncobj_timeline_wait tw = { .handles = PTR(&syncobj), .points = PTR(&point), .count_handles = 1, .timeout_nsec = now_ns() + 1000000000 };
        CHECK_OK(ioctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &tw));
        exec.flags |= VIRTGPU_EXECBUF_FENCE_FD_IN;
        out.point = 8;
        int old = exec.fence_fd;
        CHECK_OK(ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &exec));
        CHECK(exec.fence_fd != old);
        close(exec.fence_fd);
        close(old);
        exec.flags = 0x80;
        FAILS(ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &exec), EINVAL);
    } else {
        FAILS(ioctl(fd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &from), ENOSYS);
        struct drm_virtgpu_execbuffer exec = { .size = 0 };
        FAILS(ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &exec), ENOSYS);
        create.depth = 4;
        FAILS(ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &create), EINVAL);
    }
    munmap(pixels, 16384);
    close(fd);
}

static void test_fbdev(void) {
    char line[128];
    int node = -1;
    FILE* f = fopen("/proc/fb", "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (strstr(line, "virtio_gpudrmfb")) node = atoi(line);
    }
    if (f) fclose(f);
    if (node < 0) {
        printf("  no framebuffer of the card\n");
        return;
    }

    snprintf(line, sizeof(line), "/dev/fb%d", node);
    int fb = open(line, O_RDWR);
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    CHECK(fb >= 0);
    CHECK_OK(ioctl(fb, FBIOGET_VSCREENINFO, &var));
    CHECK_OK(ioctl(fb, FBIOGET_FSCREENINFO, &fix));
    CHECK(var.xres >= 640 && var.bits_per_pixel == 32 && fix.line_length >= var.xres * 4);
    CHECK(var.red.offset == 16 && var.green.offset == 8 && var.blue.offset == 0);
    uint32_t* pixels = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    CHECK(pixels != MAP_FAILED);
    uint32_t old = pixels[5000];

    // Also after the pages were taken away again
    for (int i = 0; i < 5; i++) {
        pixels[5000] = i + 1;
        CHECK(pread(fb, &old, 4, 20000) == 4 && old == (uint32_t)i + 1);
        usleep(50000);
    }
    uint32_t white = 0xFFFFFF;
    CHECK(pwrite(fb, &white, 4, 20000) == 4 && pixels[5000] == white);
    munmap(pixels, fix.smem_len);

    // The console has the screen as long as nobody else
    int fd = open(card_path, O_RDWR);
    CHECK_OK(set_cap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1));
    uint32_t before = get_crtc(fd).fb_id;
    CHECK(before || on_linux);
    struct buffer b;
    make_buffer(fd, &b, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    CHECK_OK(set_crtc(fd, b.fb, &mode));
    CHECK(get_crtc(fd).fb_id == b.fb);
    close(fd);
    unmap(&b);
    fd = open(card_path, O_RDWR);
    CHECK(get_crtc(fd).fb_id == before);
    close(fd);
    close(fb);
}

static volatile int stop;

static void* stress_thread(void* arg) {
    unsigned seed = (long)arg;
    int fd = open(render_path, O_RDWR);

    while (!stop) {
        struct drm_virtgpu_resource_create create = { .target = 2, .format = 1, .bind = 2, .width = 256, .height = 256, .depth = 1, .array_size = 1, .size = 256 * 1024 };
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &create)) { printf("create: %m\n"); return (void*)1; }
        struct drm_virtgpu_map map = { .handle = create.bo_handle };
        ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &map);
        char* p = mmap(NULL, 256 * 1024, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
        if (p == MAP_FAILED) { printf("mmap: %m\n"); return (void*)1; }
        memset(p, seed, 256 * 1024);
        struct drm_virtgpu_3d_transfer_to_host to = { .bo_handle = create.bo_handle, .box = { 0, 0, 0, 256, 256, 1 } };
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &to)) { printf("transfer: %m\n"); return (void*)1; }
        if (rand_r(&seed) & 1) {
            struct drm_virtgpu_3d_wait wait = { .handle = create.bo_handle };
            if (ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &wait)) { printf("wait: %m\n"); return (void*)1; }
        }
        struct drm_gem_close gem_close = { .handle = create.bo_handle };
        ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gem_close);
        munmap(p, 256 * 1024);
        if (!(rand_r(&seed) % 8)) {
            close(fd);
            fd = open(render_path, O_RDWR);
        }
    }

    close(fd);
    return NULL;
}

static void* cursor_thread(void* arg) {
    int fd = *(int*)arg;
    for (int i = 0; !stop; i++) {
        struct drm_mode_cursor cur = { DRM_MODE_CURSOR_MOVE, crtc, i % 500, i % 300 };
        if (ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur)) { printf("cursor: %m\n"); return (void*)1; }
        usleep(500);
    }
    return NULL;
}

static void test_stress(void) {
    int fd = open_card();
    struct buffer b[2], c;
    struct drm_event_vblank event;
    pthread_t threads[4];
    make_buffer(fd, &b[0], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    make_buffer(fd, &b[1], mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    make_buffer(fd, &c, 64, 64, DRM_FORMAT_ARGB8888);
    CHECK_OK(set_crtc(fd, b[0].fb, &mode));
    struct drm_mode_cursor cur = { DRM_MODE_CURSOR_BO, crtc, 0, 0, 64, 64, c.handle };
    CHECK_OK(ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur));

    for (long i = 0; i < 3; i++) pthread_create(&threads[i], NULL, stress_thread, (void*)(i + 1));
    pthread_create(&threads[3], NULL, cursor_thread, &fd);

    for (int i = 0; i < 90; i++) {
        CHECK_OK(page_flip(fd, b[i % 2].fb, i));
        CHECK(read_event(fd, &event, 5000) && event.user_data == (uint64_t)i);
        if (i % 30 == 29) {
            CHECK_OK(set_crtc(fd, 0, NULL));
            CHECK_OK(set_crtc(fd, b[0].fb, &mode));
        }
    }

    stop = 1;
    for (int i = 0; i < 4; i++) {
        void* result;
        pthread_join(threads[i], &result);
        CHECK(!result);
    }
    close_card(fd);
}

// A picture to look at from outside: four colors, a border of one white pixel, and a cursor
static int show(int seconds, uint32_t number) {
    int fd = open_card();
    struct buffer b, c;
    if (number < mode_count) mode = modes[number];
    make_buffer(fd, &b, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888);
    if (cursor_plane) make_buffer(fd, &c, 64, 64, DRM_FORMAT_ARGB8888);

    for (uint32_t y = 0; y < b.height; y++)
        for (uint32_t x = 0; x < b.width; x++) {
            uint32_t color = y < b.height / 2 ? (x < b.width / 2 ? 0xFF0000 : 0x00FF00) : (x < b.width / 2 ? 0x0000FF : 0x808080);
            if (!x || !y || x == b.width - 1 || y == b.height - 1) color = 0xFFFFFF;
            b.map[y * b.pitch / 4 + x] = color;
        }

    if (set_crtc(fd, b.fb, &mode)) return 1;
    if (cursor_plane) {
        fill(&c, 0xFFFFFF00);
        struct drm_mode_cursor cur = { DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE, crtc, 100, 100, 64, 64, c.handle };
        ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur);
    }

    // And a part that changes later
    for (int y = 300; y < 310; y++)
        for (int x = 300; x < 310; x++) b.map[y * b.pitch / 4 + x] = 0xFF00FF;
    struct drm_clip_rect clip = { 300, 300, 310, 305 };
    struct drm_mode_fb_dirty_cmd dirty = { .fb_id = b.fb, .num_clips = 1, .clips_ptr = PTR(&clip) };
    ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
    printf("showing %ux%u\n", b.width, b.height);
    sleep(seconds);
    return 0;
}

// Sets every mode, and shows some pictures with it
static int try_modes(void) {
    int fd = open_card(), bad = 0;

    for (uint32_t i = 0; i < mode_count; i++) {
        struct drm_event_vblank event;
        struct buffer b[2];
        for (int j = 0; j < 2; j++) {
            make_buffer(fd, &b[j], modes[i].hdisplay, modes[i].vdisplay, DRM_FORMAT_XRGB8888);
            fill(&b[j], j ? 0x202020 : 0x404040);
        }

        int error = set_crtc(fd, b[0].fb, &modes[i]) ? errno : 0;
        uint64_t start = now_ns();
        for (int j = 1; j <= 10 && !error; j++) {
            if (page_flip(fd, b[j % 2].fb, j)) error = errno;
            else if (!read_event(fd, &event, 1000) || event.user_data != (uint64_t)j) error = ETIME;
        }

        printf("%ux%u at %u Hz: %s, %d pictures/s\n", modes[i].hdisplay, modes[i].vdisplay, modes[i].vrefresh,
               error ? strerror(error) : "good", (int)(10000000000ULL / (now_ns() - start)));
        bad |= error;
        for (int j = 0; j < 2; j++) free_buffer(fd, &b[j]);
    }

    return bad != 0;
}

int main(int argc, char** argv) {
    static const struct test all[] = {
        { "basics", test_basics }, { "files", test_files }, { "master", test_master }, { "buffers", test_buffers },
        { "framebuffers", test_framebuffers }, { "modeset", test_modeset }, { "flips", test_flips },
        { "vblank", test_vblank }, { "cursor", test_cursor }, { "properties", test_properties },
        { "atomic", test_atomic }, { "fences", test_fences }, { "prime", test_prime }, { "syncobjs", test_syncobjs },
        { "timelines", test_timelines }, { "virtgpu", test_virtgpu }, { "fbdev", test_fbdev }, { "stress", test_stress },
    };

    on_linux = getenv("DRM_ON_LINUX") != NULL;
    is_virtio = !getenv("DRM_ANY");
    find_card();

    if (!card_path[0]) {
        printf("drm: skipped, there is no virtio graphics card\n");
        return 0;
    }

    if (argc >= 3 && !strcmp(argv[1], "--show")) return show(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 0);
    if (argc == 2 && !strcmp(argv[1], "--modes")) return try_modes();

    // The tests know what the virtio card can do
    if (!is_virtio) return 0;

    return run_tests(all, sizeof(all) / sizeof(all[0]), argc, argv);
}
