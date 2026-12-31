.PHONY: all modules kernel clean menuconfig toolchain version ver_export iso

all: version modules kernel

ARCH ?= x86_64

MAJOR = 3
MINOR = 0
PATCH = 0
EXTRA = rc2
NAME  = Lyra


VER_STRING = "$(MAJOR).$(MINOR).$(PATCH)$(if $(EXTRA),-$(EXTRA))"
VER_NAME   = "$(NAME)"
# With SOURCE_DATE_EPOCH, a time in seconds, the same sources always give the same kernel
VER_BUILD  = "$(shell $(if $(SOURCE_DATE_EPOCH),LC_ALL=C date -u -d @$(SOURCE_DATE_EPOCH),date))"

include build_scripts/config.mk
include build_scripts/toolchain.mk
include build_scripts/test.mk
include build_scripts/release.mk

CONFIG_FILE = .config
VERSION_HEADER := include/generated/version.h
AUTOCONF_HEADER := include/generated/autoconf.h

menuconfig:
	@rm -rf include/config
	@rm -rf include/generated/autoconf.h

	@VER_STRING=$(VER_STRING) \
	VER_INT=$(VER_INT) \
	VER_NAME=$(VER_NAME) \
	KCONFIG_CONFIG=$(CONFIG_FILE) \
	tools/kconfig/mconf Kconfig

	@VER_STRING=$(VER_STRING) \
	VER_INT=$(VER_INT) \
	VER_NAME=$(VER_NAME) \
	KCONFIG_CONFIG=$(CONFIG_FILE) \
	tools/kconfig/conf --syncconfig Kconfig

MODULES := \
	arch/$(ARCH) \
	kernel/std \
	kernel/mem \
	kernel/boot \
	kernel/time \
	kernel/proc \
	kernel/syscall \
	kernel/fs \
	kernel/fs/proc \
	kernel/fs/sysfs \
	kernel/fs/ext1 \
	kernel/fs/ext4 \
	kernel/fs/fat \
	kernel/fs/exfat \
	kernel/fs/isofs \
	kernel/dev \
	kernel/block \
	kernel/ipc \
	kernel/net \
	kernel/net/core \
	kernel/net/inet \
	kernel/net/packet \
	kernel/input \
	kernel/usb \
	kernel/sound \
	kernel/dma-buf \
	kernel/drm \
	kernel/scsi \
	kernel/font \
	kernel/video \
	kernel/tty \
	drivers/ata \
	drivers/input \
	drivers/net \
	drivers/sound \
	drivers/gpu \
	drivers/gpu/nvidia \
	drivers/nvme \
	drivers/scsi \
	drivers/usb \
	drivers/usb/host \
	drivers/video \
	drivers/tty \
	drivers/virtio

MODULE_OBJS := $(foreach m,$(MODULES),$(BUILD_DIR)/$(m)/$(notdir $(m)).o)

# First build without a configuration: start from the defaults
$(CONFIG_FILE):
	@VER_STRING=$(VER_STRING) \
	VER_INT=$(VER_INT) \
	VER_NAME=$(VER_NAME) \
	KCONFIG_CONFIG=$(CONFIG_FILE) \
	tools/kconfig/conf --olddefconfig Kconfig

KCONFIG_FILES := $(shell find Kconfig kernel drivers -name Kconfig)

# The configuration as a header, also after .config was edited by hand. New
# options get their defaults.
$(AUTOCONF_HEADER): $(CONFIG_FILE) $(KCONFIG_FILES)
	@mkdir -p $(dir $@)
	@VER_STRING=$(VER_STRING) \
	VER_INT=$(VER_INT) \
	VER_NAME=$(VER_NAME) \
	KCONFIG_CONFIG=$(CONFIG_FILE) \
	tools/kconfig/conf --olddefconfig Kconfig >/dev/null
	@VER_STRING=$(VER_STRING) \
	VER_INT=$(VER_INT) \
	VER_NAME=$(VER_NAME) \
	KCONFIG_CONFIG=$(CONFIG_FILE) \
	tools/kconfig/conf --syncconfig Kconfig
	@touch $@

$(VERSION_HEADER): version ;

version:
	@mkdir -p $(dir $(VERSION_HEADER))
	@printf '%s\n' \
		'#ifndef GENERATED_VERSION_H' \
		'#define GENERATED_VERSION_H' \
		'' \
		'#define VER_STRING $(VER_STRING)' \
		'#define VER_NAME $(VER_NAME)' \
		'#define VER_BUILD $(VER_BUILD)' \
		'' \
		'#endif /* GENERATED_VERSION_H */' \
		> $(VERSION_HEADER)
	@echo "  GEN  $(VERSION_HEADER)"

INCLUDE_PATHS := \
	-I$(CURDIR)/include \
	-I$(CURDIR)/arch/$(ARCH)/include


kernel: $(OUT_DIR)/Image


# The module objects are produced by the 'modules' step
$(MODULE_OBJS): modules ;

$(OUT_DIR)/Image: $(VERSION_HEADER) $(MODULE_OBJS) $(CONFIG_FILE) linker.ld
	@mkdir -p $(@D)

	@$(TARGET_LD) \
		-T linker.ld -nostdlib \
		-o $@ \
		$(MODULE_OBJS) \
		$(TARGET_LIBS)

	@echo "  LD   Image"



modules: $(AUTOCONF_HEADER) $(VERSION_HEADER)
	@for m in $(MODULES); do \
		$(MAKE) --no-print-directory -C $$m \
			ROOT_DIR=$(CURDIR) \
			BUILD_DIR=$(BUILD_DIR) \
			INCLUDE_PATHS="$(INCLUDE_PATHS)" \
			TARGET_CC="$(TARGET_CC)" \
			TARGET_LD="$(TARGET_LD)" \
			TARGET_ASM="$(TARGET_ASM)" \
			TARGET_CFLAGS="$(TARGET_CFLAGS)" \
			TARGET_ASMFLAGS="$(TARGET_ASMFLAGS)" || exit 1; \
	done


# INITRAMFS=dir   packs a directory as the first file system
# CMDLINE="..."   replaces the kernel command line of iso/limine.conf
# ISO_TITLE="..."  replaces its name in the boot menu
# ISO_FILE=file    where the image goes, and ISO_DIR=dir where its files are collected
ISO_FILE = $(BUILD_DIR)/kernel.iso
ISO_DIR = $(BUILD_DIR)/iso

iso: $(ISO_FILE)

$(ISO_FILE): modules kernel
	@mkdir -p $(ISO_DIR)
	@cp -r iso/* $(ISO_DIR)
	@cp $(OUT_DIR)/Image $(ISO_DIR)/Image
	@rm -f $(ISO_DIR)/initramfs.cpio
ifneq ($(INITRAMFS),)
	@cd $(INITRAMFS) && find . | LC_ALL=C sort | cpio -o -H newc -R 0:0 --quiet > $(ISO_DIR)/initramfs.cpio
	@sed -i '/kernel_path/a\    module_path: boot():/initramfs.cpio' $(ISO_DIR)/limine.conf
	@echo "  CPIO initramfs.cpio"
endif
ifneq ($(CMDLINE),)
	@sed -i 's|^    cmdline:.*|    cmdline: $(CMDLINE)|' $(ISO_DIR)/limine.conf
endif
ifneq ($(ISO_TITLE),)
	@sed -i 's|^/.*|/$(ISO_TITLE)|' $(ISO_DIR)/limine.conf
endif
	@xorriso -as mkisofs \
		-R -r -J \
		-b limine-bios-cd.bin \
		-no-emul-boot \
		-boot-load-size 4 \
		-boot-info-table \
		--protective-msdos-label \
		--efi-boot limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image \
		$(ISO_DIR) \
		-o $@

clean:
	@rm -rf $(OUT_DIR)/*
	@rm -rf $(BUILD_DIR)/*
