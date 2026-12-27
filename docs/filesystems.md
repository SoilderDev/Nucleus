# Disk filesystems

`kernel/fs/ext2/`, `kernel/fs/fat/`, `kernel/fs/isofs/`

| Type | Option | For |
|---|---|---|
| `ext2` | `EXT2_FS` | ext2, and ext3 that was unmounted cleanly |
| `vfat` | `VFAT_FS` | FAT12, FAT16 and FAT32 with long names |
| `msdos` | `MSDOS_FS`, off by default | The same with names of 8 and 3 characters only |
| `iso9660` | `ISO9660_FS` | CDs and DVDs, read-only |

All use the formats and mount options of Linux.

## Trying it

Format a partition of a [disk image](block.md#trying-it) on your Linux, or in Nucleus if your initramfs has the tools:

```sh
mkfs.ext2 /dev/sda1
mkfs.vfat -F 32 /dev/sda2

mount /dev/sda1 /mnt
mount -t vfat -o umask=022 /dev/sda2 /media
```

Without `-t`, the `mount` program finds out the type. For ext3, give `-t ext2`.

Unmount before you turn the machine off, or at least call `sync`. Changes are otherwise written after about 30 seconds.

## ext2

| File | Contents |
|---|---|
| `super.c` | Mounting, options, `statfs` |
| `inode.c` | Reading and writing inodes, finding the blocks of a file |
| `balloc.c`, `ialloc.c` | Allocating blocks and inodes |
| `dir.c`, `namei.c` | Directories, and the operations on them |
| `ioctl.c` | Attributes, for `lsattr` and `chattr` |

- Blocks can have 1, 2 or 4 KiB, inodes 128 bytes or more.
- `chattr +i` and `+a` are enforced.
- Some blocks are reserved for user 0, or for `resuid=` and `resgid=`.
- `errors=` chooses what happens when the filesystem turns out to be damaged: `continue`, `remount-ro` or `panic`.
- The superblock is marked while it is mounted for writing, so `e2fsck` notices a crash.

Mounting fails if the filesystem has features that the driver does not know, as ext4 does. The log then shows their bits. Extended attributes, ACLs and quotas are kept but have no effect. Hashed directories work, but are searched from the start, and lose their index when they change.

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

## Limitations

- No UDF, which Blu-ray discs, some DVDs and the installation images of Windows use.
- No compressed files (zisofs) on CDs.

- ext4, ext3 with a journal that has to be replayed, and exFAT are not supported.
- The root filesystem is always the initramfs. A program there can mount a disk and `chroot` to it.
- No `O_DIRECT`, `fallocate`, `FITRIM` or quotas.

[Virtual filesystem](vfs.md#adding-a-filesystem) explains how to write another one.
