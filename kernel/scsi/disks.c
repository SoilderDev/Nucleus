#include "internal.h"

// Names and numbers of disks, no matter which driver they have

#define MAX_DISKS 256
#define SD_MINORS 16

static u8 used[MAX_DISKS / 8];
static mutex_t index_lock = MUTEX_INIT;

// Linux has reserved 16 numbers, each for 16 disks
static u32 sd_major(int index) {
    int group = index / 16;

    return !group ? SCSI_DISK0_MAJOR : group < 8 ? 65 + group - 1 : 128 + group - 8;
}

int scsi_disk_get_index(void) {
    int result = -ENOSPC;

    mutex_lock(&index_lock);

    for (int i = 0; i < MAX_DISKS && result < 0; i++) {
        if (!(used[i / 8] & 1 << i % 8)) {
            used[i / 8] |= 1 << i % 8;
            result = i;
        }
    }

    mutex_unlock(&index_lock);

    return result;
}

void scsi_disk_put_index(int index) {
    mutex_lock(&index_lock);
    used[index / 8] &= ~(1 << index % 8);
    mutex_unlock(&index_lock);
}

void scsi_disk_set_name(struct gendisk* disk, int index) {
    char letters[8];
    int count = 0;

    disk->major = sd_major(index);
    disk->first_minor = index % 16 * SD_MINORS;
    disk->minors = SD_MINORS;

    // sda to sdz, then sdaa
    for (int number = index + 1; number > 0; number /= 26)
        letters[count++] = 'a' + --number % 26;

    usize pos = snprintf(disk->disk_name, sizeof(disk->disk_name), "sd");

    while (count && pos + 1 < sizeof(disk->disk_name))
        disk->disk_name[pos++] = letters[--count];

    disk->disk_name[pos] = '\0';
}

static int disks_init(void) {
    for (int i = 0; i < MAX_DISKS; i += 16)
        register_blkdev(sd_major(i), "sd");

    return 0;
}

subsys_initcall(disks_init);
