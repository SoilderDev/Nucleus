# make test: boots the kernel with BusyBox as init, shell and tools, and an ATA disk
# with a FAT32 and an ext2 partition
#
# BUSYBOX=file      uses another static BusyBox
# SOUND=pipewire    plays sound, with an audio driver of QEMU: pipewire, pa, alsa ...
# GPU=virtio-vga-gl also 3D, with QEMUFLAGS="-display gtk,gl=on"; GPU=VGA has no driver
# QEMUFLAGS="..."   adds options for QEMU

TEST_DIR = $(BUILD_DIR)/test
TEST_ROOT = $(TEST_DIR)/root
TEST_DISK = $(TEST_DIR)/disk.img

BUSYBOX_URL = https://busybox.net/downloads/binaries/1.35.0-x86_64-linux-musl/busybox
BUSYBOX_SHA256 = 6e123e7f3202a8c1e9b1f94d8941580a25135382b99e8d3e34fb858bba311348
BUSYBOX ?= toolchain/busybox
SOUND ?= none
GPU ?= virtio-vga

toolchain/busybox:
	@mkdir -p $(@D)
	wget -O $@.tmp $(BUSYBOX_URL)
	@echo "$(BUSYBOX_SHA256)  $@.tmp" | sha256sum -c --quiet
	@mv $@.tmp $@

# Puts BusyBox into a root filesystem as init and shell. etc/rcS installs the other commands.
define add_busybox
	@mkdir -p $(1)/bin $(1)/sbin
	@cp $(BUSYBOX) $(1)/bin/busybox
	@chmod 755 $(1)/bin/busybox $(1)/etc/rcS
	@ln -s busybox $(1)/bin/sh
	@ln -s ../bin/busybox $(1)/sbin/init
endef

# Partitions of 100 and 154 MiB. Kept until `make clean`, so files on it survive.
$(TEST_DISK):
	@mkdir -p $(@D)
	@rm -f $@.tmp
	@truncate -s 256M $@.tmp
	@printf 'label: gpt\nstart=1MiB, size=100MiB, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\nstart=101MiB, size=154MiB\n' | \
		PATH="$$PATH:/usr/sbin:/sbin" sfdisk -q $@.tmp
	@PATH="$$PATH:/usr/sbin:/sbin" mkfs.fat -F 32 -n FAT32 --offset 2048 $@.tmp 102400 >/dev/null
	@PATH="$$PATH:/usr/sbin:/sbin" mkfs.ext2 -q -F -L ext2 -E offset=105906176 $@.tmp 154M
	@mv $@.tmp $@
	@echo "  DISK $@"

test: $(BUSYBOX) $(TEST_DISK)
	@rm -rf $(TEST_ROOT)
	@mkdir -p $(TEST_ROOT)
	@cp -r tests/rootfs/. $(TEST_ROOT)
	$(call add_busybox,$(TEST_ROOT))
	@$(MAKE) --no-print-directory iso INITRAMFS=$(TEST_ROOT)
	@# QEMU gives keys to the USB keyboard if there is one, so only with its drivers
	@echo "Shells: QEMU window and this terminal (Ctrl-A X quits). Kernel log: $(TEST_DIR)/kernel.log"
	@usb=; \
	if grep -q '^CONFIG_USB_XHCI_HCD=y' $(CONFIG_FILE); then usb="-device qemu-xhci,id=usb"; \
	elif grep -q '^CONFIG_USB_EHCI_HCD=y' $(CONFIG_FILE); then usb="-device usb-ehci,id=usb"; \
	elif grep -q '^CONFIG_USB_UHCI_HCD=y' $(CONFIG_FILE); then usb="-device piix3-usb-uhci,id=usb"; fi; \
	net="-nic none"; \
	if grep -q '^CONFIG_VIRTIO_NET=y' $(CONFIG_FILE); then net="-nic user,model=virtio-net-pci"; fi; \
	sound=; \
	if grep -q '^CONFIG_SND_VIRTIO=y' $(CONFIG_FILE); then \
		sound="-audiodev $(SOUND),id=snd -device virtio-sound-pci,audiodev=snd"; fi; \
	gpu=VGA; \
	if grep -q '^CONFIG_DRM_VIRTIO_GPU=y' $(CONFIG_FILE); then gpu=$(GPU); fi; \
	disk="-device piix3-ide,id=pata -device ide-hd,drive=disk,bus=pata.0"; \
	if grep -q '^CONFIG_SATA_AHCI=y' $(CONFIG_FILE); then disk="-device ide-hd,drive=disk,bus=ide.0"; fi; \
	if [ "$$usb" ] && grep -q '^CONFIG_USB_KBD=y' $(CONFIG_FILE); then usb="$$usb -device usb-kbd,bus=usb.0"; fi; \
	qemu-system-x86_64 -machine q35 -accel kvm -accel tcg -cpu max -m 1G -smp 4 \
		-cdrom $(BUILD_DIR)/kernel.iso -boot d \
		-serial mon:stdio -debugcon file:$(TEST_DIR)/kernel.log \
		-drive if=none,id=disk,format=raw,file=$(TEST_DISK) $$disk \
		-vga none -device $$gpu $$usb $$net $$sound $(QEMUFLAGS)

.PHONY: test
