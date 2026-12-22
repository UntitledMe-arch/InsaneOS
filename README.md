# InsaneOS 0.1 (x86_64)

InsaneOS is a custom, independently bootable x86_64 operating system built from scratch.

- Firmware: UEFI only (no legacy BIOS)
- Bootloader: **InBoot** (custom UEFI application)
- Kernel: custom monolithic x86_64 kernel (higher-half)
- Filesystem: **CFS** (custom, RAM-backed initial filesystem mounted at `/ram`)
- Init: custom InsaneOS init (PID 1)
- Shell: **ISH** (PID 2)
- Languages: C17 + x86_64 assembly
- Toolchain: GCC cross-compiler + GNU binutils (+ `nasm` for a few stubs if needed)

## Boot identity

The OS identifies itself as:

`InsaneOS 0.1 x86_64`

## Project layout

```
bootloader/inboot/   - InBoot UEFI bootloader (EFI application)
kernel/              - monolithic kernel
  arch/x86_64/       - arch-specific entry, GDT/IDT/ISR, context switch
  mm/                - PMM, VMM/paging, heap
  interrupts/        - IRQ/PIC/APIC timer routing
  drivers/           - framebuffer, serial, keyboard, PCI, ACPI, timer, nvme detect
  fs/                - VFS + CFS integration
  process/           - process management, scheduler hooks, syscalls
  lib/               - kernel libc utilities, logging, panic
userspace/init/      - PID 1 init
userspace/ish/       - PID 2 shell
filesystem/cfs/      - CFS image builder and definitions
include/             - shared headers
scripts/             - build/run helpers
config/              - linker scripts, service config templates
legacy/              - previous 32-bit BIOS prototype (preserved, not used)
```

## Build (on a host with the proper toolchain)

Required tools:
- `x86_64-elf-gcc` (or `x86_64-linux-gnu-gcc`) and matching `x86_64-elf-ld`/`objcopy`
- `nasm`
- `xorriso` and `mtools` (for ISO creation)
- `qemu-system-x86_64` and OVMF firmware (for testing)

Targets:

```sh
make            # build bootloader, kernel, cfs image, userspace
make iso        # build bootable UEFI ISO
make run        # run in QEMU + OVMF
make debug      # run in QEMU with serial debug + GDB stub
make clean      # remove build artifacts
```

The build checks for missing dependencies and fails loudly with a clear message.

## Boot flow (design)

1. UEFI firmware loads `EFI/BOOT/BOOTX64.EFI` (InBoot).
2. InBoot quietly loads the kernel ELF64, sets up paging mappings, collects boot info
   (memory map, GOP framebuffer, ACPI RSDP, etc.), exits boot services, jumps to kernel.
3. Kernel Stage 1: GDT, IDT, CPU detect, framebuffer, PMM, interrupts, VMM.
4. Kernel Stage 2: unpack/mount CFS at `/ram`, load modules, verify `/init` and `/sh`,
   verify filesystem integrity, spawn PID 0, start init as PID 1.
5. Init (PID 1) mounts devices, reads `/ram/etc/services/main.iserv`, starts services, starts ISH.
6. ISH (PID 2) presents `ish-0.1#`.

## Notes

- InBoot is silent on success; it only prints on warnings/errors.
- The system stays in CFS (`/ram`) as the root runtime filesystem.
- This repository contains the full source and build system. Building/boot-testing requires
  an x86_64 cross-toolchain and QEMU+OVMF on the host (not bundled in this workspace).

# License
This project is licensed under the GNU General Public License v3.0 (GPL 3.0)

See the [LICENSE](LICENSE) file for more details.
