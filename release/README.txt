TRYING OUT NUCLEUS
==================

Nucleus is a small operating system kernel that runs Linux programs. This
image starts it with BusyBox, which has a shell and the usual commands. It
runs from memory: nothing is installed, and all files are gone when you
switch it off.


IN A VIRTUAL MACHINE (easiest)
------------------------------

With QEMU:

    qemu-system-x86_64 -machine q35 -cpu max -m 1G -smp 4 \
        -nic user,model=virtio-net-pci -cdrom nucleus.iso

On Linux, add  -accel kvm  to make it much faster.

In other programs, create a 64-bit machine of the type "Other" with 1 GB of
memory, and insert nucleus.iso as its CD. If you can choose the type of the
network card, take "virtio".


ON A REAL COMPUTER
------------------

You need a 64-bit PC with UEFI, and a USB stick. EVERYTHING ON THE STICK
WILL BE ERASED.

1. Write nucleus.iso to the stick.

   Linux:    Find the name of the stick with  lsblk , for example /dev/sdX.
             Check it twice: the wrong name erases another disk. Then:

             sudo dd if=nucleus.iso of=/dev/sdX bs=4M conv=fsync

   Windows:  Use Rufus. If it asks, choose "DD image" mode.

2. Turn off "Secure Boot" in the firmware settings of the computer.

3. Restart, open the boot menu (often F12, F11, F8 or Esc), and choose the
   stick.

The keyboard has to be a PS/2 or USB one. Most built-in laptop keyboards are
one of these. If a USB keyboard does not work, try another port, without a
hub.


THINGS TO TRY
-------------

    ls /bin                       all commands
    uname -a                      the kernel and its version
    cat /proc/cpuinfo             your processor
    free -m                       memory
    ps                            running programs
    top                           the same, live (q quits)
    vi hello.txt                  an editor (:wq saves and quits)
    dmesg | less                  what the kernel found (q quits)
    ls /sys/bus/pci/devices       your hardware
    lsusb                         USB devices; plug something in and repeat

Alt+F1 to Alt+F4 switch between four shells.

    poweroff                      switches off
    reboot                        restarts; so does Ctrl+Alt+Del


GOOD TO KNOW
------------

- Your disks are not touched unless you mount them yourself. If you do, use
  read-only mode:  mount -o ro /dev/sda1 /mnt
  FAT, exFAT, ext2, ext3 and ext4 work. SATA disks and USB sticks appear as /dev/sda and so on,
  also when you plug them in later. NVMe SSDs are /dev/nvme0n1, and their
  partitions /dev/nvme0n1p1. "cat /proc/partitions" lists them all.
- To read a CD:  mount -t iso9660 -o ro /dev/sr0 /mnt
- Before you pull out a stick or disk:  umount /mnt
- A PS/2 or USB mouse works, but only programs that read /dev/input/mice see
  it. Try:  hexdump -C /dev/input/mice
- Network cards for a cable work if they are from Realtek (RTL8125, RTL8111,
  RTL8168) or Intel (most with 1 or 2.5 Gbit/s). There is no WiFi. The network
  is set up by itself. Try:
  ip addr ; dmesg | grep eth0 ; wget -O - http://example.org
- There is no sound yet.
- If it stops with a "kernel panic", take a photo of the screen. The lines
  above that message are the important ones.

BusyBox is free software under the GPL, version 2: https://busybox.net
