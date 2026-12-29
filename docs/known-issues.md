# Known issues

Remove entries as they are fixed.

- Large pages are never split, so the VMM cannot change mappings inside them.
- A CPU halted by `smp_stop_cpu` cannot be restarted.
- USB keyboards and mice on OHCI controllers work only if the firmware emulates PS/2 devices for them.
- `reboot` does not write back cached disk data, as in Linux: call `sync` first.
- What disks do not support is listed in [Block devices](block.md#limitations) and [Disk filesystems](filesystems.md#limitations).
- What USB storage and CD drives do not support is listed in [SCSI](scsi.md#limitations).
- What USB does not support is listed in [USB](usb.md#limitations).
- What the network does not support is listed in [Networking](networking.md#limitations).
- What graphics cards do not support is listed in [Graphics cards](drm.md#limitations).
- What sound does not support is listed in [Sound](sound.md#limitations).
- What terminals, `/proc` and `/sys` do not support is listed in [Terminals](terminals.md#limitations), [/proc](procfs.md#limitations) and [/sys](sysfs.md#limitations).
- Executables can be written to while they run; Linux refuses with `ETXTBSY`.
- `umount` can fail with `EBUSY` for a moment while another program reads `/proc/PID/maps` of a process that uses the filesystem.
- `ramfs` has no size limit, so files can use up all memory.
- What processes and system calls do not support is listed in [Processes](processes.md#limitations) and [System calls](syscalls.md#implemented).
