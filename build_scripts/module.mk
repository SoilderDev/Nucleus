TARGET_ASMFLAGS += -f elf64

MODULE_CFLAGS := \
	$(TARGET_CFLAGS) \
	-ffreestanding \
	-nostdlib \
	-mcmodel=kernel \
	-mno-red-zone \
	-mgeneral-regs-only \
	-Werror \
	-MMD -MP \
	-include $(ROOT_DIR)/include/generated/autoconf.h \
	$(INCLUDE_PATHS)

# CONFIG_* variables
-include $(ROOT_DIR)/include/config/auto.conf



MODULE_NAME := $(notdir $(CURDIR))

MODULE_REL := $(patsubst $(ROOT_DIR)/%,%,$(CURDIR))


# A directory with a Kbuild file only compiles what that lists for the current
# configuration, as in Linux: obj-$(CONFIG_NAME) += file.o
obj-y :=

ifneq ($(wildcard Kbuild),)
include Kbuild
SOURCES_C := $(filter $(obj-y:.o=.c),$(wildcard *.c))
SOURCES_ASM := $(filter $(obj-y:.o=.asm),$(wildcard *.asm))
else
SOURCES_C := $(wildcard *.c)
SOURCES_ASM := $(wildcard *.asm)
endif

HEADERS_ASM := $(wildcard *.inc)



OBJECTS_C := \
	$(patsubst %.c,$(BUILD_DIR)/$(MODULE_REL)/c/%.obj,$(SOURCES_C))


OBJECTS_ASM := \
	$(patsubst %.asm,$(BUILD_DIR)/$(MODULE_REL)/asm/%.obj,$(SOURCES_ASM))


MODULE_OBJ := \
	$(BUILD_DIR)/$(MODULE_REL)/$(MODULE_NAME).o



.PHONY: all clean


all: $(MODULE_OBJ)



# The configuration can take files away, which make would not notice
$(MODULE_OBJ): $(OBJECTS_C) $(OBJECTS_ASM) $(wildcard Kbuild $(ROOT_DIR)/include/config/auto.conf)
	@mkdir -p $(@D)
ifeq ($(OBJECTS_C)$(OBJECTS_ASM),)
	@$(TARGET_CC) -c -x c -o $@ /dev/null
else
	@$(TARGET_LD) -r -o $@ $(OBJECTS_C) $(OBJECTS_ASM)
endif
	@echo "  LD   $(notdir $@)"



$(BUILD_DIR)/$(MODULE_REL)/c/%.obj: %.c Makefile $(ROOT_DIR)/build_scripts/config.mk
	@mkdir -p $(@D)

	@$(TARGET_CC) \
		$(MODULE_CFLAGS) \
		-c \
		-o $@ \
		$<

	@echo "  CC   $(notdir $@)"



$(BUILD_DIR)/$(MODULE_REL)/asm/%.obj: %.asm $(HEADERS_ASM) Makefile
	@mkdir -p $(@D)

	@$(TARGET_ASM) \
		$(TARGET_ASMFLAGS) \
		-o $@ \
		$<

	@echo "  AS   $(notdir $@)"



# Header dependencies written by the compiler (-MMD)
-include $(OBJECTS_C:.obj=.d)



clean:
	rm -rf $(BUILD_DIR)/$(MODULE_REL)