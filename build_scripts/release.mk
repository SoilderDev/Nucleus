# make release: out/nucleus.iso, for trying the system out in a VM or on a real
# computer, and out/README.txt, which explains how
#
# Unlike `make test`, it has no shell on the serial port, which many computers do
# not have, and does not mount disks.
#
# BUSYBOX=file      uses another static BusyBox

RELEASE_DIR = $(BUILD_DIR)/release
RELEASE_ROOT = $(RELEASE_DIR)/root

release: $(BUSYBOX)
	@rm -rf $(RELEASE_DIR)
	@mkdir -p $(RELEASE_ROOT)
	@cp -r release/rootfs/. tests/rootfs/usr $(RELEASE_ROOT)
	@cp release/README.txt $(RELEASE_ROOT)
	$(call add_busybox,$(RELEASE_ROOT))
	@$(MAKE) --no-print-directory iso INITRAMFS=$(RELEASE_ROOT) ISO_DIR=$(RELEASE_DIR)/iso \
		ISO_FILE=$(OUT_DIR)/nucleus.iso ISO_TITLE=Nucleus
	@cp release/README.txt $(OUT_DIR)/README.txt
	@if grep -q '^CONFIG_SYSCALL_TRACE=y' $(CONFIG_FILE); then \
		echo "Warning: SYSCALL_TRACE is on, which makes programs slow. See make menuconfig."; fi
	@echo "Ready: out/nucleus.iso, explained in out/README.txt"

.PHONY: release
