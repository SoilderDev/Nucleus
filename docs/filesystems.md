# Disk filesystems

`kernel/fs/ext4/`, `kernel/fs/ext1/`, `kernel/fs/fat/`, `kernel/fs/exfat/`, `kernel/fs/isofs/`

| Type | Option | For |
|---|---|---|
| `ext4` | `EXT4_FS` | ext4, and also ext2 and ext3 |
| `ext3` | `EXT3_FS` | ext3 |
| `ext2` | `EXT2_FS` | ext2 |
| `ext` | `EXT_FS` | The original ext of 1992 |
| `vfat` | `VFAT_FS` | FAT12, FAT16 and FAT32 with long names |
| `msdos` | `MSDOS_FS`, off by default | The same with names of 8 and 3 characters only |
| `exfat` | `EXFAT_FS` | exFAT, on large memory cards and many USB sticks |
| `iso9660` | `ISO9660_FS` | CDs and DVDs, read-only |

All use the formats and mount options of Linux.

## Trying it

Format a partition of a [disk image](block.md#trying-it) on your Linux, or in Nucleus if your initramfs has the tools:

```sh
mkfs.ext4 /dev/sda1
mkfs.vfat -F 32 /dev/sda2

mount /dev/sda1 /mnt
mount -t vfat -o umask=022 /dev/sda2 /media
```

Without `-t`, the `mount` program finds out the type.

Unmount before you turn the machine off, or at least call `sync`. Changes are otherwise written after about 30 seconds.

## ext2, ext3 and ext4

`kernel/fs/ext4/` is one driver for all three, as they differ only in features. The type limits what is accepted: `ext2` has no journal, `ext3` has one, and `ext4` takes everything.

| File | Contents |
|---|---|
| `super.c` | Mounting, options, `statfs` |
| `inode.c` | Reading and writing inodes, finding the blocks of a file |
| `extents.c` | The same for files of ext4, which store ranges of blocks |
| `balloc.c`, `ialloc.c` | Allocating blocks and inodes |
| `dir.c`, `htree.c`, `namei.c` | Directories, their index, and the operations on them |
| `journal.c` | Changing metadata through the journal |
| `recovery.c`, `orphan.c` | Repairing after a crash: replaying the journal, then finishing what was being deleted |
| `checksum.c` | Checksums of metadata |
| `ioctl.c` | Attributes, for `lsattr` and `chattr` |

- Blocks can have 1, 2 or 4 KiB, inodes 128 bytes or more.
- `chattr +i` and `+a` are enforced.
- Some blocks are reserved for user 0, or for `resuid=` and `resgid=`.
- `errors=` chooses what happens when the filesystem turns out to be damaged: `continue`, `remount-ro` or `panic`.
- The superblock is marked while it is mounted for writing, so `e2fsck` notices a crash.

Extended attributes and ACLs are kept but have no effect.

### The journal

Changes of metadata are collected in a transaction, which is written to the journal as a whole every 5 seconds (`commit=`), or on `fsync` and `sync`. After a crash, mounting replays the complete transactions, so the filesystem is as it was at the last one. This also happens with a read-only mount, unless you add `noload`.

The contents of files are not in the journal. They are written before the transaction that makes them visible (`data=ordered`), so a file never shows old contents of the disk. `data=writeback` does not wait for them. `data=journal` is treated as `data=ordered`.

Code that changes metadata does so between `ext4_start` and `ext4_stop`, and calls `ext4_dirty` for each block it changes. Everything in between gets to the disk together or not at all. Do not wait for pages of files there, as whoever writes them may be waiting for the journal.

### What is not supported

Mounting fails if the filesystem has one of these, and the log shows the bits of the unknown features:

- Encryption, names that ignore case, data inside inodes (`inline_data`), values of attributes in inodes (`ea_inode`) or protection against multiple mounts (`mmp`)
- A journal on another device
- Changes in a fast-commit area that would have to be replayed. Run `e2fsck` first, or mount it on Linux once

With `bigalloc`, quotas, project IDs or `verity`, only a read-only mount works.

## The original ext

`kernel/fs/ext1/` is for disks of 1992 and 1993, before there was ext2. Its type is `ext`, as it was in Linux until version 2.1.21. It has no mount options except `ro`.

- Each file has one time for everything, and there are no types in directories.
- Files can have up to 2 GiB, and names 255 characters. User and group IDs must fit into 16 bits.
- Free blocks and inodes are in lists instead of bitmaps, so files become fragmented quickly.

No current Linux can mount or check it. `tests/ext1.c` makes and checks such filesystems. It follows the headers of Linux 1.0, but nothing here was compared with a disk that an original Linux wrote, so work on a copy.

## FAT

| File | Contents |
|---|---|
| `super.c` | Mounting, options, `statfs` |
| `fatent.c` | The table: chains of clusters, free space |
| `dir.c`, `inode.c` | Directory entries, files and their attributes |
| `nls.c` | Character sets |
| `vfat.c`, `msdos.c` | Names, and the operations on directories |

FAT stores no owners or permissions. All files belong to `uid=` and `gid=`, and `umask=`, `fmask=` and `dmask=` set their permissions. Only the write permission can be changed, which is the read-only attribute.

- Upper and lower case mean the same. Long names keep the case they were made with.
- Names are UTF-8 unless you turn off `FAT_DEFAULT_UTF8` or mount with `utf8=0`. `iocharset=iso8859-1` is the only other character set.
- `codepage=` is the character set of short names: 437 (the default) or 850.
- Files can have up to 4 GiB - 1 byte, without holes. There are no links, device files or FIFOs.
- Times are stored in steps of 2 seconds, as UTC unless you set `time_offset=`.

## exFAT

| File | Contents |
|---|---|
| `super.c` | Mounting, options, `statfs` |
| `balloc.c` | The table and the bitmap of clusters |
| `dir.c`, `inode.c` | Directory entries, files and their attributes |
| `upcase.c` | Comparing names, with the table of the disk |

The options `uid=`, `gid=`, `umask=`, `fmask=`, `dmask=` and `time_offset=` and the read-only attribute work as with FAT. What differs:

- Files can have more than 4 GiB. A file that is made longer without writing takes up its space at once, but reads as zeros.
- Times are exact to 10 milliseconds and stored with their time zone.
- Dots at the end of a name are dropped, unless you mount with `keep_last_dots`.
- `errors=` works as with ext4.
- There is no journal. If it was not unmounted, the log tells you to run `fsck.exfat`.

Filesystems that use the second table (TexFAT) cannot be mounted.

## ISO 9660

| File | Contents |
|---|---|
| `super.c` | Mounting, options |
| `inode.c` | Files, directories and links |
| `dir.c` | Reading directories, names |
| `rock.c` | Rock Ridge |

```sh
mount /dev/sr0 /mnt
umount /mnt
eject /dev/sr0
```

A disc can have up to three kinds of names. The driver takes the first of these that is there:

1. Rock Ridge, with everything that Linux needs: long names, permissions, owners and links. `norock` ignores it.
2. Joliet, with long names for Windows. `nojoliet` ignores it.
3. Plain names, which are shown in lower case and without `;1`. `map=off` shows them as they are.

- `uid=` and `gid=` set the owner of all files. `mode=` and `dmode=` set the permissions if there is no Rock Ridge, or with `overriderockperm`.
- If the disc has several sessions, the last one is mounted. `sbsector=` chooses another one.
- Files can have more than 4 GiB.
- It also works on a USB stick with the image of a CD, such as the release image.

## The root filesystem

The first root filesystem is the initramfs. With `root=` on the [kernel command line](building.md#kernel-command-line), `mount_root` (`kernel/boot/mount_root.c`) replaces it with a disk before it starts pid 1. An initramfs with an `/init` takes precedence, as on Linux. The device can be:

| `root=` | |
|---|---|
| `/dev/sda2` | The name, which can change when disks are added |
| `PARTUUID=...` | The unique id of the partition, as in `/sys` and `blkid`; also works with MBR disks |
| `PARTLABEL=...` | The name of a GPT partition |
| `8:2` | The device number |

`UUID=` is not possible, as on Linux: the id of a filesystem is only known to programs. Drivers find disks in the background, so the kernel waits up to 10 seconds for the device. If it does not appear, or cannot be mounted, the kernel lists all partitions and panics.

The new root gets a `devtmpfs` on its `/dev`, so that directory has to exist. Everything else is up to init. The root is read-only without `rw`; `mount -o remount,rw /` changes that later.

`umount /` makes the root read-only instead of removing it, as on Linux. Init does this before `poweroff`, once no program has files open for writing. Otherwise it fails with `EBUSY`, and the journal has to be replayed at the next start.

## Limitations

- No UDF, which Blu-ray discs, some DVDs and the installation images of Windows use.
- No compressed files (zisofs) on CDs.
- Labels cannot be changed while a filesystem is mounted.
- No bind mounts and no `pivot_root`. `root=` is the only way to change the root of the whole system.
- No `O_DIRECT`, `FITRIM` or quotas. `fallocate` only works for files in memory.

[Virtual filesystem](vfs.md#adding-a-filesystem) explains how to write another one.
