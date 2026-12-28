# InsaneOS 0.1 build system
# Builds: InBoot (UEFI), kernel.elf, cfs.img, bootable ISO
# Requires: gcc, binutils (ld/objcopy/ar), nasm,
#           xorriso, mtools, qemu-system-x86_64, OVMF

SHELL := /bin/sh
.POSIX:

ARCH := x86_64
BUILD := build
ISO_DIR := $(BUILD)/iso
EFI_DIR := $(ISO_DIR)/EFI/BOOT

# Toolchain: native host gcc/binutils (override on the command line, e.g.
# make CC=clang LD=ld.lld). No cross-toolchain is required.
CC := gcc
LD := ld
OBJCOPY := objcopy
AR := ar
NASM := nasm
MKCFS_HOST_CC := gcc

CFLAGS_KERNEL := -std=c17 -O2 -g -Wall -Wextra -Wpedantic \
	-ffreestanding -fno-stack-protector -fno-pic -fno-pie -mno-red-zone \
	-mcmodel=kernel -mno-mmx -mno-sse -mno-sse2 \
	-Wno-unused-function -Wno-unused-variable \
	-Iinclude -Ikernel -Ikernel/drivers -MMD -MP

LDFLAGS_KERNEL := -nostdlib -static -no-pie -z max-page-size=0x1000

CFLAGS_BOOT := -std=c17 -O2 -g -Wall -Wextra \
	-ffreestanding -fno-stack-protector -fPIC -fshort-wchar -mno-red-zone \
	-fno-builtin -Iinclude -Ibootloader/inboot -MMD -MP

LDFLAGS_BOOT := -nostdlib -shared -Bsymbolic -znocombreloc \
	-T bootloader/inboot/efi.lds -e efi_main

CFLAGS_USER := -std=c17 -O2 -g -Wall -Wextra \
	-ffreestanding -fno-stack-protector -Wno-unused -fno-pic -fno-pie -mno-red-zone \
	-mcmodel=large -Iinclude -MMD -MP
LDFLAGS_USER := -nostdlib -static -no-pie

# Helper: check if a config option is set to y in .config
config_set = $(shell grep -q '^CONFIG_$(1)=y$$' .config 2>/dev/null && echo y)

# Always-on kernel sources
KERNEL_SRCS_C := \
	kernel/main.c \
	kernel/lib/string.c \
	kernel/lib/log.c \
	kernel/lib/panic.c \
	kernel/arch/x86_64/gdt.c \
	kernel/arch/x86_64/idt.c \
	kernel/interrupts/isr.c \
	kernel/mm/pmm.c \
	kernel/mm/vmm.c \
	kernel/mm/heap.c \
	kernel/drivers/framebuffer.c \
	kernel/drivers/serial.c \
	kernel/drivers/keyboard.c \
	kernel/drivers/rtc.c \
	kernel/drivers/cpu.c \
	kernel/drivers/pci.c \
	kernel/drivers/acpi.c \
	kernel/drivers/interrupts_stub.c \
	kernel/drivers/gpu/bochs.c \
	kernel/drivers/misc/speaker.c \
	kernel/drivers/misc/mouse.c \
	kernel/drivers/net/e1000.c \
	kernel/drivers/block/blkdev.c \
	kernel/fs/cfs.c \
	kernel/process/proc.c \
	kernel/process/userelf.c \
	kernel/process/syscall.c \
	kernel/services.c

# Graphics drivers (conditional)
ifeq ($(call config_set,FB_GOP),y)
# FB_GOP is handled in framebuffer.c / bootloader, no separate .c
endif
ifeq ($(call config_set,FB_BOCHS),y)
KERNEL_SRCS_C += kernel/drivers/gpu/bochs.c
endif
ifeq ($(call config_set,FB_VGA_TEXT),y)
KERNEL_SRCS_C += kernel/drivers/gpu/vga_text.c
endif

# Misc drivers (conditional)
ifeq ($(call config_set,DRV_SPEAKER),y)
KERNEL_SRCS_C += kernel/drivers/misc/speaker.c
endif
ifeq ($(call config_set,DRV_MOUSE),y)
KERNEL_SRCS_C += kernel/drivers/misc/mouse.c
endif

# Keyboard drivers (conditional)
ifeq ($(call config_set,DRV_KBD_USB),y)
KERNEL_SRCS_C += kernel/drivers/keyboard/usb_kbd.c
endif

# Network drivers (conditional)
ifeq ($(call config_set,NET_NE2000),y)
KERNEL_SRCS_C += kernel/drivers/net/ne2000.c
endif
ifeq ($(call config_set,NET_RTL8139),y)
KERNEL_SRCS_C += kernel/drivers/net/rtl8139.c
endif
ifeq ($(call config_set,NET_VIRTIO),y)
KERNEL_SRCS_C += kernel/drivers/net/virtio_net.c
endif
ifeq ($(call config_set,NET_E1000E),y)
KERNEL_SRCS_C += kernel/drivers/net/e1000e.c
endif
ifeq ($(call config_set,NET_RTL8111),y)
KERNEL_SRCS_C += kernel/drivers/net/rtl8111.c
endif

# Storage drivers (conditional)
ifeq ($(call config_set,STORAGE_ATA),y)
KERNEL_SRCS_C += kernel/drivers/block/ata.c
endif
ifeq ($(call config_set,STORAGE_AHCI),y)
KERNEL_SRCS_C += kernel/drivers/block/ahci.c
endif
ifeq ($(call config_set,STORAGE_NVME),y)
KERNEL_SRCS_C += kernel/drivers/block/nvme.c
endif
ifeq ($(call config_set,STORAGE_VIRTIO_BLK),y)
KERNEL_SRCS_C += kernel/drivers/block/virtio_blk.c
endif
ifeq ($(call config_set,STORAGE_SDMMC),y)
KERNEL_SRCS_C += kernel/drivers/block/sdmmc.c
endif

# Audio drivers (conditional)
ifeq ($(call config_set,AUDIO_AC97),y)
KERNEL_SRCS_C += kernel/drivers/audio/ac97.c
endif
ifeq ($(call config_set,AUDIO_HDA),y)
KERNEL_SRCS_C += kernel/drivers/audio/hda.c
endif

# USB drivers (conditional)
ifeq ($(call config_set,USB_XHCI),y)
KERNEL_SRCS_C += kernel/drivers/usb/xhci.c
endif

KERNEL_SRCS_ASM := \
	kernel/arch/x86_64/entry.asm \
	kernel/arch/x86_64/isr.asm

KERNEL_OBJS := $(patsubst %.c,$(BUILD)/%.o,$(KERNEL_SRCS_C)) \
               $(patsubst %.asm,$(BUILD)/%.o,$(KERNEL_SRCS_ASM))

BOOT_SRC := bootloader/inboot/inboot.c
BOOT_ASM := bootloader/inboot/entry.asm
BOOT_OBJ := $(BUILD)/bootloader/inboot/inboot.o
BOOT_ASM_OBJ := $(BUILD)/bootloader/inboot/entry.o
BOOT_EFI := $(BUILD)/BOOTX64.EFI

INIT_SRC := userspace/init/init.c
INIT_OBJ := $(BUILD)/userspace/init/init.o
INIT_ELF := $(BUILD)/init.elf

ISH_SRC := userspace/ish/ish.c
ISH_OBJ := $(BUILD)/userspace/ish/ish.o
ISH_ELF := $(BUILD)/sh.elf

MKCFS := $(BUILD)/mkcfs
CFS_IMG := $(BUILD)/cfs.img
KERNEL_ELF := $(BUILD)/kernel.elf
ISO := $(BUILD)/insaneos.iso
EFI_BOOT_IMG := $(ISO_DIR)/efiboot.img

# Kconfig / .config
KCONFIG := config/kconfig.in
CONFIG := .config
CONFIG_H := include/config/auto.conf.h
CONF := scripts/menuconfig/src/conf      # pechenkin/conf: non-interactive config tool
MCONF := scripts/menuconfig/src/mconf   # pechenkin/mconf: interactive ncurses UI
# Ovmf stuff! -CEO
OVMF_CODE ?= $(shell for p in /usr/share/edk2/x64/OVMF_CODE.4m.fd /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/ovmf/OVMF_CODE.fd /usr/share/qemu/OVMF.fd; do [ -f "$$p" ] && echo "$$p" && break; done)
OVMF_VARS ?= $(shell for p in /usr/share/edk2/x64/OVMF_VARS.4m.fd /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd /usr/share/edk2/ovmf/OVMF_VARS.fd; do [ -f "$$p" ] && echo "$$p" && break; done)

# Makefiles makefile start
.PHONY: all clean iso run debug dirs check-tools

all: $(KERNEL_ELF) $(BOOT_EFI) $(CFS_IMG) $(INIT_ELF) $(ISH_ELF)
	@echo "Built InsaneOS artifacts:"
	@echo "  $(BOOT_EFI)"
	@echo "  $(KERNEL_ELF)"
	@echo "  $(CFS_IMG)"

dirs:
	@mkdir -p $(BUILD)/kernel/arch/x86_64 $(BUILD)/kernel/lib $(BUILD)/kernel/interrupts \
		$(BUILD)/kernel/mm $(BUILD)/kernel/drivers $(BUILD)/kernel/fs $(BUILD)/kernel/process \
		$(BUILD)/bootloader/inboot $(BUILD)/userspace/init $(BUILD)/userspace/ish $(EFI_DIR) \
		include/config

check-tools:
	@missing=""; \
	for t in $(CC) $(LD) $(OBJCOPY) $(NASM) $(MKCFS_HOST_CC); do \
		command -v $$t >/dev/null 2>&1 || missing="$$missing $$t"; \
	done; \
	if [ -n "$$missing" ]; then \
		echo "Missing required build tools:$$missing" >&2; \
		echo "Install gcc, binutils (ld/objcopy/ar) and nasm." >&2; \
		exit 1; \
	fi

# Build the pechenkin/menuconfig tools from source (autotools-based).
# scripts/menuconfig is a git submodule; it must be initialized with
#   git submodule update --init
# before these targets can work.
# because it does.
# and thats what it does.
MENUCONFIG_DIR := scripts/menuconfig
MENUCONFIG_BUILT := $(MENUCONFIG_DIR)/.built

define MENUCONFIG_BUILD_RECIPE
	@if [ ! -f "$(MENUCONFIG_DIR)/configure.ac" ]; then \
		echo ""; \
		echo "Initializing InsaneOS menuconfig submodule..."; \
		git submodule update --init $(MENUCONFIG_DIR) 2>/dev/null || true; \
	fi
	@if [ ! -f "$(MENUCONFIG_DIR)/configure.ac" ]; then \
		echo ""; \
		echo "Error: InsaneOS menuconfig submodule is not initialized."; \
		echo ""; \
		echo "  Run:  git submodule update --init"; \
		echo ""; \
		exit 1; \
	fi
	cd $(MENUCONFIG_DIR) && autoreconf -i && ./configure && $(MAKE)
	@touch $(MENUCONFIG_BUILT)
endef

$(MENUCONFIG_BUILT):
	$(MENUCONFIG_BUILD_RECIPE)

$(CONF) $(MCONF): $(MENUCONFIG_BUILT)
	@test -f $@

# Generate a default .config and include/config/auto.conf.h from config/kconfig.in.
defconfig: $(CONF) scripts/gen_config_header.sh | dirs
	@$(CONF) --alldefconfig $(KCONFIG)
	@scripts/gen_config_header.sh $(CONFIG) $(CONFIG_H)

# Interactive menu-driven configurator (requires libncurses).
menuconfig: $(MCONF) | dirs check-tools
	@$(MCONF) $(KCONFIG)
	@scripts/gen_config_header.sh $(CONFIG) $(CONFIG_H)

# .config is required to build; generate a default one if missing.
$(CONFIG): $(CONF) scripts/gen_config_header.sh | dirs
	@$(CONF) --alldefconfig $(KCONFIG)
	@scripts/gen_config_header.sh $(CONFIG) $(CONFIG_H)

# Regenerate the config header whenever .config changes, preserving
# any values the user set by hand or in menuconfig.
$(CONFIG_H): $(CONFIG) scripts/gen_config_header.sh | dirs
	@scripts/gen_config_header.sh $(CONFIG) $(CONFIG_H)

# Host tool
$(MKCFS): filesystem/cfs/mkcfs.c include/cfs.h | dirs
	$(MKCFS_HOST_CC) -std=c11 -O2 -Wall -Wextra -Iinclude -o $@ filesystem/cfs/mkcfs.c

# Kernel
$(BUILD)/%.o: %.c $(CONFIG_H) | dirs check-tools
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_KERNEL) -c $< -o $@

$(BUILD)/%.o: %.asm | dirs check-tools
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) config/kernel.ld | dirs
	$(LD) $(LDFLAGS_KERNEL) -T config/kernel.ld -o $@ $(KERNEL_OBJS)

# Bootloader (UEFI PE/COFF)
$(BOOT_OBJ): $(BOOT_SRC) bootloader/inboot/efi.h include/boot_info.h | dirs check-tools
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_BOOT) -c $< -o $@

$(BOOT_ASM_OBJ): $(BOOT_ASM) | dirs check-tools
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 $< -o $@

$(BUILD)/bootloader/inboot/BOOTX64.so: $(BOOT_ASM_OBJ) $(BOOT_OBJ) bootloader/inboot/efi.lds | dirs
	$(LD) $(LDFLAGS_BOOT) -o $@ $(BOOT_ASM_OBJ) $(BOOT_OBJ)

# Convert to a minimal PE/COFF EFI application accepted by EDK2/OVMF.
$(BOOT_EFI): $(BUILD)/bootloader/inboot/BOOTX64.so | dirs
	$(OBJCOPY) -O pei-x86-64 --subsystem=10 \
		-j .text -j .rodata -j .data -j .reloc $< $@

# Userspace
$(INIT_OBJ): $(INIT_SRC) | dirs check-tools
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_USER) -c $< -o $@

$(INIT_ELF): $(INIT_OBJ) config/user.ld | dirs
	$(LD) $(LDFLAGS_USER) -T config/user.ld -o $@ $<

$(ISH_OBJ): $(ISH_SRC) | dirs check-tools
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_USER) -c $< -o $@

$(ISH_ELF): $(ISH_OBJ) config/user.ld | dirs
	$(LD) $(LDFLAGS_USER) -T config/user.ld -o $@ $<

# CFS image (includes init/sh binaries)
$(CFS_IMG): $(MKCFS) $(INIT_ELF) $(ISH_ELF) ramfs_template/etc/services/main.iserv | dirs
	@rm -rf $(BUILD)/cfsroot
	@cp -r ramfs_template $(BUILD)/cfsroot
	@cp $(INIT_ELF) $(BUILD)/cfsroot/init
	@cp $(ISH_ELF) $(BUILD)/cfsroot/sh
	@mkdir -p $(BUILD)/cfsroot/bin $(BUILD)/cfsroot/lib $(BUILD)/cfsroot/dev $(BUILD)/cfsroot/proc $(BUILD)/cfsroot/tmp
	$(MKCFS) $@ $(BUILD)/cfsroot

# EFI system partition image used as the El Torito UEFI boot image:
# InBoot loads /kernel.elf and /cfs.img from the same volume it was loaded from.
$(EFI_BOOT_IMG): $(BOOT_EFI) $(KERNEL_ELF) $(CFS_IMG) | dirs
	@command -v mformat >/dev/null 2>&1 && command -v mcopy >/dev/null 2>&1 || \
		{ echo "Missing mtools (mformat/mcopy, required for make iso)"; exit 1; }
	@rm -f $@
	@dd if=/dev/zero of=$@ bs=1K count=2880 2>/dev/null
	@mformat -i $@ -f 2880 ::
	@mmd -i $@ ::/EFI
	@mmd -i $@ ::/EFI/BOOT
	@mcopy -i $@ $(BOOT_EFI) ::/EFI/BOOT/BOOTX64.EFI
	@mcopy -i $@ $(KERNEL_ELF) ::/kernel.elf
	@mcopy -i $@ $(CFS_IMG) ::/cfs.img

# ISO
$(ISO): $(EFI_BOOT_IMG) | dirs
	@echo "InsaneOS 0.1 x86_64" > $(ISO_DIR)/README.TXT
	@command -v xorriso >/dev/null 2>&1 || { echo "Missing xorriso (required for make iso)"; exit 1; }
	xorriso -as mkisofs \
		-R -f -e efiboot.img -no-emul-boot -isohybrid-gpt-basdat \
		-o $@ $(ISO_DIR)
	@echo "ISO created: $@"

iso: $(ISO)

# Serial console is wired to the terminal's stdin/stdout, so the boot log and
# the ISH prompt are interactive: type commands and press Enter.
QEMU := qemu-system-x86_64
# zoom-to-fit scales the guest to the window, so the whole screen (including the
# last line) stays visible at every resolution instead of the bottom being
# clipped when the window does not fit the physical display.
ifeq ($(strip $(or $(DISPLAY),$(WAYLAND_DISPLAY))),)
QEMU_DISPLAY ?= none
else
QEMU_DISPLAY ?= gtk,zoom-to-fit=on
endif
QEMUFLAGS := -machine q35 -m 512M -vga std -display $(QEMU_DISPLAY) -monitor none -serial stdio -no-reboot -net none

run: $(ISO)
	@command -v $(QEMU) >/dev/null 2>&1 || { echo "Missing qemu-system-x86_64"; exit 1; }
	@test -n "$(OVMF_CODE)" || { echo "Missing OVMF_CODE.fd (set OVMF_CODE=...)"; exit 1; }
	@if [ -n "$(OVMF_VARS)" ]; then cp -f "$(OVMF_VARS)" $(BUILD)/OVMF_VARS.fd; \
		$(QEMU) $(QEMUFLAGS) \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD)/OVMF_VARS.fd \
		-cdrom $(ISO) ; \
	else \
		$(QEMU) $(QEMUFLAGS) \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-cdrom $(ISO) ; \
	fi

debug: $(ISO)
	@command -v $(QEMU) >/dev/null 2>&1 || { echo "Missing qemu-system-x86_64"; exit 1; }
	@test -n "$(OVMF_CODE)" || { echo "Missing OVMF_CODE.fd (set OVMF_CODE=...)"; exit 1; }
	@if [ -n "$(OVMF_VARS)" ]; then cp -f "$(OVMF_VARS)" $(BUILD)/OVMF_VARS.fd; \
		$(QEMU) $(QEMUFLAGS) -s -S \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD)/OVMF_VARS.fd \
		-cdrom $(ISO) ; \
	else \
		$(QEMU) $(QEMUFLAGS) -s -S \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-cdrom $(ISO) ; \
	fi

clean:
	rm -rf $(BUILD)

DEPS := $(shell find $(BUILD) -name '*.d' 2>/dev/null)
-include $(DEPS)
