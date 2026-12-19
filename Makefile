ROOT_DIR ?= $(abspath $(CURDIR))
CORE_DIR ?= $(ROOT_DIR)/core
ROOT_BUILD_DIR ?= $(ROOT_DIR)/build
ROOT_OBJ_DIR ?= $(ROOT_BUILD_DIR)/root
BUILD ?= $(ROOT_BUILD_DIR)
MODULES_DIR ?= $(ROOT_DIR)/modules
SCRIPT_DIR ?= $(ROOT_DIR)/script
SCRIPT_CONFIG_DIR ?= $(SCRIPT_DIR)/config
SCRIPT_MAKE_DIR ?= $(SCRIPT_DIR)/make
CACHE_DIR ?= $(ROOT_DIR)/.cache
ROOT_QEMU_LOG ?= $(ROOT_DIR)/qemu.log
ROOT_OBJDUMP_LOG ?= $(ROOT_DIR)/objdump.log

-include $(CORE_DIR)/Makefile.env
-include $(CORE_DIR)/kernel/Makefile.env
-include $(CORE_DIR)/arch/Makefile.env
-include $(ROOT_DIR)/Makefile.root.env

SMP ?= 4
MEM_SIZE ?= 256M
DUMP ?= false
DBG ?= false
CMDLINE ?=
# User payload: set to 1 to skip git pull/fetch repair (offline).
USER_SKIP_GIT ?=

# Compat boot argv for /init. Core only accepts CMDLINE= from the caller
# (empty if omitted); this tree injects the busybox default at config time.
LINUX_BOOT_CMDLINE_DEFAULT := sh /disk/tests/run_all.sh

# New `make config`: command-line CMDLINE=... wins; otherwise inject default.
# Do not reuse a stale CMDLINE from included core/Makefile.env as the policy.
ifeq ($(origin CMDLINE),command line)
CONFIG_CMDLINE := $(CMDLINE)
else
CONFIG_CMDLINE := $(LINUX_BOOT_CMDLINE_DEFAULT)
endif

# QEMU -append / rebuild: command-line, else value from core/Makefile.env, else default.
ifeq ($(origin CMDLINE),command line)
RUN_CMDLINE := $(CMDLINE)
else ifneq ($(strip $(CMDLINE)),)
RUN_CMDLINE := $(CMDLINE)
else
RUN_CMDLINE := $(LINUX_BOOT_CMDLINE_DEFAULT)
endif

ROOT_COMPAT_ARCHS := x86_64 aarch64
ifneq ($(filter $(ARCH),$(ROOT_COMPAT_ARCHS)),)
# servers/<module>/*.c (incl. ut harness). Message suites live in
# servers/<module>/tests and are linked only for SERVER_UT=1.
ROOT_SOURCES := $(wildcard $(ROOT_DIR)/linux_layer/*/*.c) \
	$(wildcard $(ROOT_DIR)/linux_layer/*/*/*.c) \
	$(wildcard $(ROOT_DIR)/servers/*/*.c)
ifeq ($(SERVER_UT),1)
ROOT_SOURCES += $(wildcard $(ROOT_DIR)/servers/*/tests/*.c)
endif
else
ROOT_SOURCES :=
endif
ROOT_OBJECTS := $(patsubst $(ROOT_DIR)/%.c,$(ROOT_OBJ_DIR)/%.o,$(ROOT_SOURCES))
ROOT_USER_ARCH_FILE := $(ROOT_BUILD_DIR)/user.arch
ROOT_ROOTFS_CPIO := $(ROOT_BUILD_DIR)/rootfs.cpio
ROOT_ROOTFS_CPIO_S := $(ROOT_BUILD_DIR)/rootfs_cpio.S
ROOT_ROOTFS_CPIO_O := $(ROOT_BUILD_DIR)/rootfs_cpio.o
ROOTFS_FILES := $(shell find $(ROOT_DIR)/rootfs -type f 2>/dev/null)
# Initramfs only: rootfs.cpio is .incbin'd into the kernel (not link_app ELFs).
ROOT_EXTRA_OBJECTS := $(abspath $(ROOT_OBJECTS)) $(abspath $(ROOT_ROOTFS_CPIO_O))

ROOT_COMMON_CFLAGS := -Werror -Wall -Wextra -Werror=return-type -Werror=format -Wmissing-field-initializers -Wunused-result -Os -nostdlib -nostdinc -fno-builtin -fno-stack-protector -std=c11 -DNR_CPUS=$(SMP)
ROOT_COMMON_CFLAGS += -I $(ROOT_DIR)/include -I $(CORE_DIR)/include
# Per-server module headers (quoted includes resolve across modules).
ROOT_COMMON_CFLAGS += -I $(ROOT_DIR)/servers/vfs \
	-I $(ROOT_DIR)/servers/blkdev \
	-I $(ROOT_DIR)/servers/fat32 \
	-I $(ROOT_DIR)/servers/cpio \
	-I $(ROOT_DIR)/servers/ramfs \
	-I $(ROOT_DIR)/servers/ut

# Server message unit tests. When 1: link servers/*/tests, boot runs suites
# then poweroff (no /init). Default 0: tests stay in tree, not in the image.
SERVER_UT ?= 0
ifeq ($(SERVER_UT),1)
ROOT_COMMON_CFLAGS += -DLINUX_COMPAT_SERVER_UT=1
endif
# Rebuild root objects when SERVER_UT toggles (CFLAGS are not make deps).
ROOT_UT_STAMP := $(ROOT_BUILD_DIR)/.server_ut_$(SERVER_UT)

# FAT32 test disk (virtio-blk). Built from build/disk_root/ by `make disk`.
DISK_IMG ?= $(ROOT_BUILD_DIR)/disk.img
DISK2_IMG ?= $(ROOT_BUILD_DIR)/disk2.img
EXTRA_QEMU_FLAGS ?=
ifeq ($(ARCH),x86_64)
EXTRA_QEMU_FLAGS += -drive file=$(DISK_IMG),if=none,format=raw,id=vd0
EXTRA_QEMU_FLAGS += -device virtio-blk-pci,drive=vd0,disable-legacy=on
EXTRA_QEMU_FLAGS += -drive file=$(DISK2_IMG),if=none,format=raw,id=vd1
EXTRA_QEMU_FLAGS += -device virtio-blk-pci,drive=vd1,disable-legacy=on
else ifeq ($(ARCH),aarch64)
EXTRA_QEMU_FLAGS += -drive file=$(DISK_IMG),if=none,format=raw,id=vd0
# Default QEMU virtio-mmio is legacy (v1); driver also accepts modern
# (-global virtio-mmio.force-legacy=false) without Makefile changes.
EXTRA_QEMU_FLAGS += -device virtio-blk-device,drive=vd0
EXTRA_QEMU_FLAGS += -drive file=$(DISK2_IMG),if=none,format=raw,id=vd1
EXTRA_QEMU_FLAGS += -device virtio-blk-device,drive=vd1
endif

CORE_BUILD_ARGS := ARCH=$(ARCH) SMP=$(SMP) MEM_SIZE=$(MEM_SIZE) DBG=$(DBG) DUMP=$(DUMP) CMDLINE="$(RUN_CMDLINE)"
CORE_BUILD_ARGS += EXTRA_OBJECTS="$(ROOT_EXTRA_OBJECTS)"
CORE_BUILD_ARGS += OVERRIDE_CFLAGS="$(CORE_OVERRIDE_CFLAGS)"
CORE_BUILD_ARGS += QEMU_LOG="$(ROOT_QEMU_LOG)"
CORE_BUILD_ARGS += DUMPFILE="$(ROOT_OBJDUMP_LOG)"
CORE_BUILD_ARGS += EXTRA_QEMU_FLAGS="$(EXTRA_QEMU_FLAGS)"
CORE_CONFIG_ARCH := $(shell if [ -f "$(CORE_DIR)/Makefile.env" ]; then awk -F ':=[[:space:]]*' '/^ARCH[[:space:]]*:=/{print $$2; exit}' "$(CORE_DIR)/Makefile.env"; fi)
CORE_CONFIG_SMP := $(shell if [ -f "$(CORE_DIR)/Makefile.env" ]; then awk -F ':=[[:space:]]*' '/^SMP[[:space:]]*:=/{print $$2; exit}' "$(CORE_DIR)/Makefile.env"; fi)
ARCH ?= $(CORE_CONFIG_ARCH)
CC := $(CROSS_COMPLIER)gcc
LD := $(CROSS_COMPLIER)ld
AR := $(CROSS_COMPLIER)ar
OBJCOPY := $(CROSS_COMPLIER)objcopy
OBJDUMP := $(CROSS_COMPLIER)objdump

.PHONY: all root_dirs config build build_lib run clean mrproper dump show_config fmt user have_user_payload rootfs disk

all: build

root_dirs:
	@mkdir -p $(ROOT_BUILD_DIR) $(ROOT_OBJ_DIR)

# Pack build/disk_root → FAT32 disk.img (requires `make user` first).
disk: root_dirs
	@test -d $(ROOT_BUILD_DIR)/disk_root/tests || (echo "ERROR: $(ROOT_BUILD_DIR)/disk_root/tests missing — run make user ARCH=$(ARCH) first" && exit 1)
	@python3 $(ROOT_DIR)/script/rootfs/build_disk.py $(ROOT_BUILD_DIR)/disk_root $(DISK_IMG) 128
	@mkdir -p $(ROOT_BUILD_DIR)/disk2_root
	@printf 'vd1\n' > $(ROOT_BUILD_DIR)/disk2_root/whoami
	@python3 $(ROOT_DIR)/script/rootfs/build_disk.py $(ROOT_BUILD_DIR)/disk2_root $(DISK2_IMG) 16

config: clean root_dirs
	@if [ -z "$(ARCH)" ]; then echo "ARCH is required, for example: make ARCH=x86_64 config"; exit 1; fi
	@$(MAKE) -C $(CORE_DIR) config ARCH=$(ARCH) SMP=$(SMP) MEM_SIZE=$(MEM_SIZE) DBG=$(DBG) CMDLINE="$(CONFIG_CMDLINE)"
	@python3 $(SCRIPT_CONFIG_DIR)/configure_root.py $(ROOT_DIR) $(ARCH)
	@python3 $(CORE_DIR)/script/config/config_summary.py $(CORE_DIR) $(ROOT_BUILD_DIR) $(ROOT_DIR)/Makefile.root.env >/dev/null

user: root_dirs
	@if [ -z "$(ARCH)" ]; then echo "ARCH is required, for example: make ARCH=x86_64 user"; exit 1; fi
	@export RENDEZVOS_USER_SKIP_GIT="$(USER_SKIP_GIT)"; \
	python3 $(SCRIPT_CONFIG_DIR)/user.py $(ARCH) $(ROOT_DIR) $(SCRIPT_CONFIG_DIR)/user.json
	@echo "$(ARCH)" > $(ROOT_USER_ARCH_FILE)
	@echo "User payload stamped at $(ROOT_USER_ARCH_FILE) (ELFs in rootfs/)"

.PHONY: rootfs_pack

rootfs: rootfs_pack $(ROOT_ROOTFS_CPIO_O)

# Always re-pack when building embed objects (cheap); avoids stale zero-byte cpio.
rootfs_pack: $(ROOTFS_FILES) $(ROOT_DIR)/script/rootfs/build_cpio.sh | root_dirs
	@$(ROOT_DIR)/script/rootfs/build_cpio.sh

$(ROOT_ROOTFS_CPIO): rootfs_pack
	@test -s $@ || (echo "ERROR: $@ missing or empty after rootfs_pack" && exit 1)

$(ROOT_ROOTFS_CPIO_S): $(ROOT_ROOTFS_CPIO) $(ROOTFS_FILES) $(ROOT_DIR)/script/rootfs/build_cpio.sh
	@echo "GEN	$(ROOT_ROOTFS_CPIO_S)"
	@{ \
		echo '.section .rodata'; \
		echo '.global rootfs_cpio_start'; \
		echo '.global rootfs_cpio_end'; \
		echo '.align 8'; \
		echo 'rootfs_cpio_start:'; \
		echo ".incbin \"$(abspath $(ROOT_ROOTFS_CPIO))\""; \
		echo 'rootfs_cpio_end:'; \
	} > $@

$(ROOT_ROOTFS_CPIO_O): $(ROOT_ROOTFS_CPIO_S)
	@echo "AS	$(ROOT_ROOTFS_CPIO_O)"
	@$(CC) $(CFLAGS) $(ROOT_COMMON_CFLAGS) $(ROOT_EXTRA_CFLAGS) -c $< -o $@

have_user_payload:
	@if [ ! -f "$(ROOT_USER_ARCH_FILE)" ]; then \
		echo "User payload arch file missing: $(ROOT_USER_ARCH_FILE)"; \
		echo "Please run 'make user ARCH=$(ARCH)' first"; \
		exit 2; \
	fi
	@if [ "$$(cat "$(ROOT_USER_ARCH_FILE)")" != "$(ARCH)" ]; then \
		echo "User payload ARCH mismatch: have=$$(cat "$(ROOT_USER_ARCH_FILE)") want=$(ARCH)"; \
		echo "Please re-generate user payload: make user ARCH=$(ARCH)"; \
		exit 2; \
	fi

build: root_dirs
	@if [ -z "$(CORE_CONFIG_ARCH)" ] || [ "$(CORE_CONFIG_ARCH)" != "$(ARCH)" ] || [ -z "$(CORE_CONFIG_SMP)" ] || [ "$(CORE_CONFIG_SMP)" != "$(SMP)" ]; then \
		$(MAKE) -C $(CORE_DIR) mrproper; \
		$(MAKE) config ARCH=$(ARCH) SMP=$(SMP) MEM_SIZE=$(MEM_SIZE) DBG=$(DBG) CMDLINE="$(CONFIG_CMDLINE)" && \
		$(MAKE) build ARCH=$(ARCH) SMP=$(SMP) MEM_SIZE=$(MEM_SIZE) DBG=$(DBG) CMDLINE="$(CONFIG_CMDLINE)"; \
	else \
		$(MAKE) build_lib $(CORE_BUILD_ARGS); \
	fi

build_lib: have_user_payload rootfs_pack disk $(ROOT_OBJECTS) $(ROOT_ROOTFS_CPIO_O)
	@$(MAKE) -C $(CORE_DIR) all $(CORE_BUILD_ARGS)

run: build
	@test -f "$(DISK_IMG)" || (echo "ERROR: DISK_IMG missing: $(DISK_IMG)" && exit 1)
	@test -f "$(DISK2_IMG)" || (echo "ERROR: DISK2_IMG missing: $(DISK2_IMG)" && exit 1)
	@$(MAKE) -C $(CORE_DIR) run $(CORE_BUILD_ARGS)

show_config:
	@ARCH=$(ARCH) ./show_config.sh

fmt:
	@if ! command -v clang-format >/dev/null 2>&1; then echo "clang-format not found"; exit 1; fi
	@{ \
		git ls-files '*.c' '*.h'; \
		git ls-files --others --exclude-standard '*.c' '*.h'; \
	} | sort -u | while IFS= read -r f; do \
		if [ -f "$$f" ]; then clang-format -i -style=file "$$f"; fi; \
	done

dump: build
	@$(MAKE) -C $(CORE_DIR) dump $(CORE_BUILD_ARGS)

clean:
	@$(MAKE) -C $(CORE_DIR) clean
	@-rm -rf $(ROOT_BUILD_DIR)

mrproper:
	@$(MAKE) -C $(CORE_DIR) mrproper
	@-rm -rf $(ROOT_BUILD_DIR)
	@-rm -rf $(CACHE_DIR)

$(ROOT_UT_STAMP): | root_dirs
	@rm -f $(ROOT_BUILD_DIR)/.server_ut_*
	@touch $@

$(ROOT_OBJ_DIR)/%.o: $(ROOT_DIR)/%.c $(ROOT_UT_STAMP)
	@mkdir -p $(dir $@)
	@echo "CC	" $@
	@$(CC) $(CFLAGS) $(ROOT_COMMON_CFLAGS) $(ROOT_EXTRA_CFLAGS) \
		-MMD -MP -MF $(@:.o=.d) -c $< -o $@

-include $(ROOT_OBJECTS:.o=.d)
