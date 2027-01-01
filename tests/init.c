// Process 1 of the test image: runs the programs in /tests at the same time, which
// also keeps the scheduler busy, and turns the machine off. Those that work on
// disks or devices for a long time come last, as the others measure short times.

#include <dirent.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define MAX_TESTS 48

static int is_late(const char* name) {
    return !strcmp(name, "fs") || !strcmp(name, "sysfs") || !strcmp(name, "usb") ||
           !strcmp(name, "media") || !strcmp(name, "ia32-dev"); // there is only one screen
}

// Returns how many failed, and adds the number of programs to `total`
static int run_all(int late, int* total) {
    char tests[MAX_TESTS][300];
    pid_t pids[MAX_TESTS];
    int count = 0, failed = 0;
    struct dirent* entry;
    DIR* dir = opendir("/tests");

    while (dir && (entry = readdir(dir)) && count < MAX_TESTS) {
        if (entry->d_name[0] == '.' || is_late(entry->d_name) != late) continue;

        snprintf(tests[count], sizeof(tests[count]), "/tests/%s", entry->d_name);
        pids[count] = fork();

        if (!pids[count]) {
            execl(tests[count], tests[count], NULL);
            perror(tests[count]);
            _exit(127);
        }

        count++;
    }

    if (dir) closedir(dir);

    for (int left = count; left;) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);

        for (int i = 0; i < count; i++) {
            if (pids[i] != pid) continue;

            dprintf(1, "%s: status 0x%x\n", tests[i], status);
            failed += status != 0;
            left--;
        }
    }

    *total += count;

    return failed;
}

// NAME=value on the command line of the kernel, for the tests
static void read_cmdline(void) {
    char line[1024] = "";
    FILE* file = fopen("/proc/cmdline", "r");

    if (file && fgets(line, sizeof(line), file)) {
        for (char* word = strtok(line, " \n"); word; word = strtok(NULL, " \n")) {
            char* value = strchr(word, '=');

            if (*word < 'A' || *word > 'Z' || !value) continue;

            *value = 0;
            setenv(word, value + 1, 1);
        }
    }

    if (file) fclose(file);
}

int main(void) {
    int count = 0;

    klogctl(8, NULL, 8); // run.sh looks for messages of the kernel
    mkdir("/tmp", 01777);
    mkdir("/proc", 0555);
    mkdir("/sys", 0555);
    mkdir("/dev/pts", 0755);

    if (mount("proc", "/proc", "proc", 0, NULL)) perror("/proc");
    if (mount("sysfs", "/sys", "sysfs", 0, NULL)) perror("/sys");
    if (mount("devpts", "/dev/pts", "devpts", 0, "gid=5,mode=620,ptmxmode=666")) perror("/dev/pts");

    struct ifreq lo = { .ifr_name = "lo", .ifr_flags = IFF_UP };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (ioctl(fd, SIOCSIFFLAGS, &lo)) perror("lo");
    close(fd);

    read_cmdline();

    int failed = run_all(0, &count);
    failed += run_all(1, &count);

    dprintf(1, failed || !count ? "TESTS FAILED\n" : "TESTS PASSED\n");
    tcdrain(1);
    reboot(RB_POWER_OFF);

    return 1;
}
