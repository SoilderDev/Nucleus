#!/bin/sh
# Builds the tests for every kind of executable, runs them on this Linux, and
# then the same files on Nucleus.
#
#   tests/run.sh [QEMU options]
#
# DISKS says how the two disks are attached: "ahci ide" (default), "ahci ahci" or
# "ide ide".
# GPU is the graphics card: "virtio-vga" (default), "VGA" for one without a driver, or another
# one of QEMU.
# SOUND is the sound cards: "virtio" (default), "hda" or "ac97".
# Needs the C compiler of the host with static libraries, cpio and QEMU. The file
# systems are only tested if sfdisk and the mkfs and fsck programs for ext2, FAT
# and exFAT are there.

set -e

SOUND_DRIVER=virtio-snd
play="-device virtio-sound-pci,audiodev=play"
record="-device virtio-sound-pci,audiodev=record"

case ${SOUND:-virtio} in
hda)
    SOUND_DRIVER=HDA-Intel
    play="-device intel-hda,id=hda0 -device hda-output,bus=hda0.0,audiodev=play"
    record="-device ich9-intel-hda,id=hda1 -device hda-micro,bus=hda1.0,audiodev=record"
    ;;
ac97)
    SOUND_DRIVER=ICH
    play="-device AC97,audiodev=play"
    record="-device AC97,audiodev=record"
    ;;
esac

cd "$(dirname "$0")/.."

OUT=$PWD/build/tests
ROOT=$OUT/root
CFLAGS="-O1 -w -pthread"
KINDS="static static-pie dynamic dynamic-nopie io debug dev block fs sysfs usb media net sound drm ns sysvipc seccomp events ia32-64"

rm -rf "$OUT"
mkdir -p "$ROOT/tests"

cc $CFLAGS -static -no-pie -o "$ROOT/init" tests/init.c &
cc $CFLAGS -o "$OUT/ext1" tests/ext1.c &
cc $CFLAGS -static -no-pie -o "$ROOT/tests/static" tests/syscalls.c &
cc $CFLAGS -static-pie -fPIE -o "$ROOT/tests/static-pie" tests/syscalls.c &
cc $CFLAGS -pie -fPIE -o "$ROOT/tests/dynamic" tests/syscalls.c &
cc $CFLAGS -no-pie -fno-pie -o "$ROOT/tests/dynamic-nopie" tests/syscalls.c &
cc $CFLAGS -static -no-pie -o "$ROOT/tests/ia32-64" tests/ia32.c &
for name in io debug dev block fs sysfs usb media net sound drm ns sysvipc seccomp events; do
    cc $CFLAGS -static -no-pie -o "$ROOT/tests/$name" "tests/$name.c" &
done
wait

# The same as 32-bit programs, if the compiler has the libraries for them. The old numbers
# of the system calls with times are used without _TIME_BITS.
if echo 'int main(void) { return 0; }' | cc -m32 -static -x c -o "$OUT/ia32" - 2>/dev/null; then
    NEW_TIMES="-D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64"
    LIBRARIES32=$ROOT/tests/ia32-dynamic

    cc -m32 $CFLAGS -static -no-pie -o "$ROOT/tests/ia32" tests/ia32.c &
    cc -m32 $CFLAGS -static -no-pie -o "$ROOT/tests/ia32-syscalls" tests/syscalls.c &
    cc -m32 $CFLAGS $NEW_TIMES -pie -fPIE -o "$LIBRARIES32" tests/syscalls.c &
    cc -m32 $CFLAGS -static -no-pie -o "$ROOT/tests/ia32-old-events" tests/events.c &
    KINDS="$KINDS ia32 ia32-syscalls ia32-dynamic ia32-old-events"
    for name in io dev ns sysvipc seccomp events; do
        cc -m32 $CFLAGS $NEW_TIMES -static -no-pie -o "$ROOT/tests/ia32-$name" "tests/$name.c" &
        KINDS="$KINDS ia32-$name"
    done
    wait
else
    echo "No 32-bit libraries for the compiler: their tests are left out"
fi

# The dynamic linker and libraries, at the paths the programs expect
ldd "$ROOT/tests/dynamic" "$ROOT/tests/dynamic-nopie" $LIBRARIES32 | grep -o '/[^ ]*' | grep -v ':$' | sort -u |
while read -r lib; do
    mkdir -p "$ROOT$(dirname "$lib")"
    cp -L "$lib" "$ROOT$lib"
done

# Loaded by pthread_exit() and pthread_cancel()
cp -L "$(cc -print-file-name=libgcc_s.so.1)" "$ROOT$(dirname "$(ldd "$ROOT/tests/dynamic" | grep -o '/[^ ]*libc.so.6')")/"
if [ -n "$LIBRARIES32" ]; then
    cp -L "$(cc -m32 -print-file-name=libgcc_s.so.1)" "$ROOT$(dirname "$(ldd "$LIBRARIES32" | grep -o '/[^ ]*libc.so.6')")/"
fi

echo "== $(uname -s)"
for kind in $KINDS; do
    { "$ROOT/tests/$kind" </dev/null && touch "$OUT/$kind.passed"; } &
done
wait
for kind in $KINDS; do
    test -e "$OUT/$kind.passed"
done

make -j"$(nproc)" iso INITRAMFS="$ROOT" CMDLINE="console=ttyS0 SOUND_DRIVER=$SOUND_DRIVER $CMDLINE" >"$OUT/make.log" 2>&1 || { tail -20 "$OUT/make.log"; exit 1; }

echo "== Nucleus"
rm -f "$OUT/log" "$OUT/disk"

# The marker tells tests/block.c that it may overwrite this disk
printf 'NUCLEUS TEST DISK\0' >"$OUT/disk"
truncate -s 64M "$OUT/disk"

# A second disk with a partition for each kind of file system, for tests/fs.c. Each
# line: size in MiB, and how to format it.
PARTITIONS="24 mkfs.ext2 -q -b 1024
40 mkfs.ext2 -q -b 4096 -I 256
4 mkfs.fat -F 12 -i 12345678
24 mkfs.fat -F 16 -i 12345678
40 mkfs.fat -F 32 -s 1 -i 12345678
12 mkfs.fat -F 16 -i 12345678
48 mkfs.ext3 -q -b 1024
96 mkfs.ext4 -q -b 4096
48 mkfs.ext4 -q -b 1024
24 mkfs.exfat -q -c 512
48 mkfs.exfat -q -c 32K
24 $OUT/ext1 mkfs"
FS_DISK=
DISKS=${DISKS:-ahci ide}
PATH=$PATH:/usr/sbin:/sbin

# The q35 machine has an AHCI controller with the buses ide.0 to ide.5
place() {
    if [ "$2" = ahci ]; then echo "bus=ide.$1"; else echo "bus=pata.0,unit=$1"; fi
}

have_tools() {
    for tool in sfdisk mkfs.ext2 e2fsck mkfs.fat fsck.fat mkfs.exfat fsck.exfat; do
        command -v "$tool" >/dev/null || return 1
    done
}

if have_tools; then
    FS_DISK=$OUT/fs-disk
    rm -f "$FS_DISK" "$FS_DISK".*
    truncate -s 600M "$FS_DISK"
    { echo "label: gpt"; echo "$PARTITIONS" | sed 's/ .*/M/; s/^/size=/'; } | sfdisk -q "$FS_DISK"
    printf 'NUCLEUS FS TESTS' | dd of="$FS_DISK" conv=notrunc status=none

    start=1 number=1
    echo "$PARTITIONS" | while read -r size format; do
        truncate -s "${size}M" "$FS_DISK.$number"
        $format "$FS_DISK.$number" >/dev/null
        dd if="$FS_DISK.$number" of="$FS_DISK" bs=1M seek="$start" conv=notrunc,sparse status=none
        start=$((start + size)) number=$((number + 1))
    done
    set -- -drive "if=none,id=fs,format=raw,file=$FS_DISK" -device "ide-hd,drive=fs,$(place 1 "${DISKS#* }")" "$@"
fi

# An NVMe disk, a USB stick and a CD, for tests/media.c
for name in "nvme NUCLEUS NVME DISK" "stick NUCLEUS USB STICK"; do
    printf '%s\0' "${name#* }" >"$OUT/${name%% *}"
    truncate -s 64M "$OUT/${name%% *}"
done

CD=$OUT/cd-root
mkdir -p "$CD/d/1/2/3/4/5/6/7/8/9" "$CD/many"
echo hello >"$CD/A long name.txt"
chmod 640 "$CD/A long name.txt"
touch -d @1000000000 "$CD/A long name.txt"
echo deep >"$CD/d/1/2/3/4/5/6/7/8/9/deep"
"$ROOT/tests/media" --random >"$CD/d/random"
ln -s d/../d/ "$CD/link"
: >"$CD/$(printf 'n%.0s' $(seq 250))"
for number in $(seq 300); do echo "$number" >"$CD/many/file number $number"; done
xorriso -as mkisofs -quiet -R -J -joliet-long -V NUCLEUS_CD -o "$OUT/cd" "$CD" 2>/dev/null

# One sound card writes what is played to a file, and the other one can record. QEMU starts the
# file again when nobody uses it, so the PC speaker does.
timeout "${TIMEOUT:-120}" qemu-system-x86_64 -machine q35,pcspk-audiodev=play -m 512M -smp 4 -display none -no-reboot \
    -vga none -device "${GPU:-virtio-vga}" -serial "file:$OUT/log" -cdrom build/kernel.iso -boot d \
    -device piix3-ide,id=pata -drive "if=none,id=disk,format=raw,file=$OUT/disk" \
    -device "ide-hd,drive=disk,$(place 0 "${DISKS% *}")" \
    -device piix3-usb-uhci,id=usb -device usb-hub,bus=usb.0,port=1 -device usb-kbd,bus=usb.0,port=1.1 \
    -device usb-ehci,id=ehci -device usb-kbd,bus=ehci.0 -device usb-mouse,bus=ehci.0 \
    -device qemu-xhci,id=xhci -device usb-hub,bus=xhci.0,port=1 -device usb-kbd,bus=xhci.0,port=1.1 \
    -drive "if=none,id=stick,format=raw,file=$OUT/stick" -device usb-storage,bus=xhci.0,drive=stick \
    -drive "if=none,id=nvme,format=raw,file=$OUT/nvme" -device nvme,serial=nucleus-test,drive=nvme \
    -audiodev "wav,id=play,path=$OUT/sound.wav,out.frequency=48000" $play \
    -audiodev none,id=record $record \
    -drive "if=none,id=cd,media=cdrom,format=raw,file=$OUT/cd" -device ide-cd,bus=pata.1,drive=cd "$@" </dev/null || true
grep -v '^\[' "$OUT/log" || true
grep -q '^TESTS PASSED' "$OUT/log"

# The devices have to be stopped before the power goes off
for message in 'ata.*stopping the disk' 'sd.: stopping' 'nvme0: shut down' 'xhci_hcd .*: stopped' \
    'ehci_hcd .*: stopped' 'uhci_hcd .*: stopped'; do
    grep -q "$message" "$OUT/log" || { echo "not stopped: $message"; exit 1; }
done

# Each virtio device that was used says so
used=$(grep -c 'drm: card.*virtio_gpu' "$OUT/log" || true)
test "$SOUND_DRIVER" != virtio-snd || used=$((used + $(grep -c 'snd: card' "$OUT/log" || true)))
stopped=$(grep -c 'virtio.: shut down' "$OUT/log" || true)
test "$stopped" -ge "$used" || { echo "not stopped: a virtio device"; exit 1; }

if grep -q 'snd: card' "$OUT/log"; then
    echo "== Checking the sound"
    # The cards of QEMU for PCI lose what they have read when they are stopped
    test "$SOUND_DRIVER" = virtio-snd || export SOUND_LOST=2048
    "$ROOT/tests/sound" --check "$OUT/sound.wav"
fi

# What Nucleus left behind has to be right for others as well
if [ "$FS_DISK" ]; then
    echo "== Checking the file systems"
    start=1 number=1
    echo "$PARTITIONS" | while read -r size format; do
        dd if="$FS_DISK" of="$FS_DISK.$number" bs=1M skip="$start" count="$size" status=none

        case $format in
        *ext1*) check="$OUT/ext1 fsck" ;;
        *ext*) check="e2fsck -fn" ;;
        *exfat*) check="fsck.exfat -n" ;;
        *) check="fsck.fat -n" ;;
        esac

        $check "$FS_DISK.$number" >"$OUT/fsck.log" 2>&1 || { cat "$OUT/fsck.log"; exit 1; }
        start=$((start + size)) number=$((number + 1))
    done
    echo "all clean"
fi
