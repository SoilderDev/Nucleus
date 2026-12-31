// USB as it looks from programs: /sys/bus/usb and /dev/bus/usb. The first test works on
// every Linux. The second one needs the keyboards behind hubs that tests/run.sh adds,
// one for each kind of controller.

#include "check.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>

#define DEVICES "/sys/bus/usb/devices"

static int nucleus;

static const char* text(const char* device, const char* file) {
    static char buf[4][4200];
    static int next;
    char* out = buf[next++ % 4];
    char path[600];

    snprintf(path, sizeof(path), DEVICES "/%s/%s", device, file);

    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, out, 4199);

    out[n > 0 ? n : 0] = 0;
    if (fd >= 0) close(fd);

    return out;
}

static unsigned number(const char* device, const char* file, int base) {
    return strtoul(text(device, file), NULL, base);
}

static ssize_t read_file(const char* path, uint8_t* buf, size_t size) {
    int fd = open(path, O_RDONLY);
    ssize_t done = 0, n;

    if (fd < 0) return -1;
    // In small pieces, as they have to fit together
    while ((n = read(fd, buf + done, size - done < 50 ? size - done : 50)) > 0) done += n;
    close(fd);

    return n < 0 ? -1 : done;
}

static unsigned version_of_usb(const uint8_t* descriptor) {
    return descriptor[2] | descriptor[3] << 8;
}

static void check_device(const char* name) {
    static uint8_t data[66000], node[66000];
    char path[600], line[100];
    unsigned vendor = number(name, "idVendor", 16), product = number(name, "idProduct", 16);
    unsigned version = number(name, "bcdDevice", 16);
    unsigned bus = number(name, "busnum", 10), device = number(name, "devnum", 10);
    struct stat st;

    snprintf(path, sizeof(path), DEVICES "/%s/descriptors", name);

    ssize_t size = read_file(path, data, sizeof(data));

    CHECK(size >= 18 + 9 && data[0] == 18 && data[1] == 1);
    CHECK((data[8] | data[9] << 8) == vendor && (data[10] | data[11] << 8) == product);
    CHECK(data[17] == number(name, "bNumConfigurations", 10));

    // Behind it are the configurations, each with its length
    ssize_t at = 18;
    int configs = 0;

    while (at + 9 <= size && data[at] == 9 && data[at + 1] == 2) {
        at += data[at + 2] | data[at + 3] << 8;
        configs++;
    }

    CHECK(at == size && configs == data[17]);

    snprintf(path, sizeof(path), "/dev/bus/usb/%03u/%03u", bus, device);
    CHECK(!stat(path, &st) && S_ISCHR(st.st_mode) && st.st_rdev == makedev(189, (bus - 1) * 128 + device - 1));
    snprintf(line, sizeof(line), "189:%u\n", (bus - 1) * 128 + device - 1);
    CHECK(!strcmp(text(name, "dev"), line));

    if (!access(path, R_OK))
        CHECK(read_file(path, node, sizeof(node)) == size && !memcmp(data, node, size));

    double speed = strtod(text(name, "speed"), NULL);

    CHECK(speed == 1.5 || speed == 12 || speed == 480 || (speed >= 5000 && version_of_usb(data) >= 0x300));

    const char* uevent = text(name, "uevent");

    snprintf(line, sizeof(line), "PRODUCT=%x/%x/%x\n", vendor, product, version);
    CHECK(strstr(uevent, "DEVTYPE=usb_device\n") && strstr(uevent, line));
    snprintf(line, sizeof(line), "DEVNAME=bus/usb/%03u/%03u\n", bus, device);
    CHECK(strstr(uevent, line) && strstr(uevent, "DRIVER=usb\n"));
}

static void check_interface(const char* name) {
    char line[200];
    const char* modalias = text(name, "modalias");

    CHECK(!strncmp(modalias, "usb:v", 5));
    snprintf(line, sizeof(line), "MODALIAS=%s", modalias);
    CHECK(strstr(text(name, "uevent"), "DEVTYPE=usb_interface\n") && strstr(text(name, "uevent"), line));
    CHECK(number(name, "bInterfaceClass", 16) <= 0xFF);
}

static void test_devices(void) {
    DIR* d = opendir(DEVICES);
    struct dirent* e;
    int devices = 0;

    CHECK(d);

    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;

        if (strchr(e->d_name, ':')) {
            check_interface(e->d_name);
        } else {
            check_device(e->d_name);
            devices++;
        }
    }

    if (d) closedir(d);
    dprintf(1, "%s: %d devices\n", kind, devices);
}

// The first entry of a directory that begins with some text
static int find(const char* dir, const char* prefix, char* out, size_t size) {
    DIR* d = opendir(dir);
    struct dirent* e;
    int found = 0;

    while (d && !found && (e = readdir(d))) {
        if (!strncmp(e->d_name, prefix, strlen(prefix))) {
            snprintf(out, size, "%s", e->d_name);
            found = 1;
        }
    }

    if (d) closedir(d);

    return found;
}

static int set_config(const char* device, const char* value) {
    char path[600];

    snprintf(path, sizeof(path), DEVICES "/%s/bConfigurationValue", device);

    int fd = open(path, O_WRONLY);
    int result = fd < 0 ? -1 : write(fd, value, strlen(value)) == (ssize_t)strlen(value) ? 0 : -errno;

    if (fd >= 0) close(fd);

    return result;
}

// Devices are found in the background, so this waits until there are no new ones
static int find_keyboards(char interfaces[][256], int limit) {
    int count = 0, quiet = 0;

    for (int i = 0; i < 100 && (!count || quiet < 20); i++) {
        DIR* d = opendir("/sys/bus/usb/drivers/usbkbd");
        struct dirent* e;
        int now = 0;

        if (!d) return 0;

        while ((e = readdir(d))) {
            if (strchr(e->d_name, ':') && now < limit) snprintf(interfaces[now++], 256, "%s", e->d_name);
        }

        closedir(d);
        quiet = now == count ? quiet + 1 : 0;
        count = now;
        sleep_ms(50);
    }

    return count;
}

static void check_keyboard(const char* interface) {
    char device[256], dir[600], input[64], event[64], path[1024];

    snprintf(device, sizeof(device), "%s", interface);
    *strchr(device, ':') = 0;
    snprintf(dir, sizeof(dir), DEVICES "/%s/input", interface);

    // Behind a hub, except on EHCI, as QEMU has no hub for high speed
    CHECK(strchr(device, '.') || number(device, "speed", 10) == 480);
    CHECK(!strcmp(text(interface, "bInterfaceClass"), "03\n"));
    CHECK(!strcmp(text(interface, "ep_81/type"), "Interrupt\n"));
    CHECK(!strcmp(text(device, "ep_00/type"), "Control\n"));
    CHECK(set_config(device, "77") == -EINVAL && set_config(device, "x") == -EINVAL);
    CHECK(!strcmp(text(device, "bConfigurationValue"), "1\n"));

    // Without a configuration there are no interfaces, so the driver has to let go
    for (int i = 0; i < 10; i++) {
        struct input_event ev;
        struct input_id id = { 0 };
        int ok = find(dir, "input", input, sizeof(input));

        CHECK(ok);
        if (!ok) return;

        snprintf(path, sizeof(path), "%s/%s", dir, input);
        CHECK(find(path, "event", event, sizeof(event)));
        snprintf(path, sizeof(path), "/dev/input/%s", event);

        int fd = open(path, O_RDONLY | O_NONBLOCK);

        CHECK(fd >= 0 && !ioctl(fd, EVIOCGID, &id) && id.bustype == BUS_USB);
        CHECK(id.vendor == number(device, "idVendor", 16));

        CHECK(!set_config(device, "0"));
        CHECK(!strcmp(text(device, "bConfigurationValue"), ""));
        snprintf(path, sizeof(path), DEVICES "/%s", interface);
        FAILS(access(path, F_OK), ENOENT);
        snprintf(path, sizeof(path), "/dev/input/%s", event);
        FAILS(access(path, F_OK), ENOENT);
        FAILS(read(fd, &ev, sizeof(ev)), ENODEV);
        close(fd);

        CHECK(!set_config(device, "1"));
        CHECK(!strcmp(text(device, "bConfigurationValue"), "1\n"));
    }

    check_device(device);
}

static void test_keyboards(void) {
    char interfaces[8][256];

    if (!nucleus) return;

    int count = find_keyboards(interfaces, 8);

    for (int i = 0; i < count; i++) check_keyboard(interfaces[i]);
    dprintf(1, "%s: %d keyboards\n", kind, count);
}

int main(int argc, char** argv) {
    static const struct test tests[] = { { "keyboards", test_keyboards }, { "devices", test_devices } };
    struct utsname u;

    uname(&u);
    nucleus = !!strstr(u.release, "nucleus");

    if (access(DEVICES, F_OK)) {
        dprintf(1, "usb: skipped, there is no USB\n");
        return 0;
    }

    return run_tests(tests, sizeof(tests) / sizeof(tests[0]), argc, argv);
}
