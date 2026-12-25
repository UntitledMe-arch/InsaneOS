# Boot Flow

InsaneOS boots via UEFI using a custom bootloader called InBoot. The boot
process is divided into distinct stages from firmware handoff to userspace shell.

## Stage 0: UEFI Firmware → InBoot

1. UEFI firmware loads `EFI/BOOT/BOOTX64.EFI` (InBoot) from the boot volume.
2. InBoot disables the watchdog timer.
3. InBoot opens the boot volume via `LoadedImageProtocol` and
   `SimpleFileSystemProtocol`.
4. InBoot loads `/kernel.elf` and `/cfs.img` from the boot volume.
5. InBoot loads the kernel ELF64 into physical memory at its required load
   address (typically 1 MiB).
6. InBoot copies the CFS image to a stable physical location below 4 GiB.
7. InBoot allocates and initializes the `boot_info_t` structure below 4 GiB.
8. InBoot locates the GOP (Graphics Output Protocol) and initializes the
   framebuffer info.
9. InBoot locates the ACPI RSDP from UEFI configuration tables.
10. InBoot builds 4-level page tables:
    - Identity map first 4 GiB with 2 MiB large pages
    - Higher-half direct map (HHDM) for first 4 GiB
    - Explicit 4 KiB mappings for the kernel higher-half region
    - Framebuffer identity + HHDM mappings if present
11. InBoot gets the UEFI memory map and exits boot services.
12. InBoot loads CR3 with the new page tables.
13. InBoot jumps to the kernel entry point in higher-half space.

## Stage 1: Kernel Core Initialization

`kmain()` calls `stage1()` which brings up core subsystems in dependency order:

1. **GDT** — Global Descriptor Table initialization
2. **IDT** — Interrupt Descriptor Table initialization
3. **Syscalls** — `int 0x80` gate installation
4. **PCI** — PCI bus enumeration (`pci_init()`)
5. **NVMe detect** — NVMe controller scanning
6. **CPU detect** — CPU brand string and features
7. **PMM** — Physical memory manager initialization from boot info mmap
8. **PIC** — Programmable Interrupt Controller initialization
9. **PIT** — Programmable Interval Timer (100 Hz ticks)
10. **Keyboard** — PS/2 keyboard IRQ1 unmasking
11. **Interrupts enable** — `sti`
12. **VMM** — Virtual memory manager initialization
13. **Framebuffer** — GOP/BOCHS/VGA text console initialization
14. **ACPI** — ACPI table parsing (FACP, APIC, HPET, MCFG, etc.)
15. **Heap** — Kernel heap initialization (requires PMM + VMM)
16. **Driver initialization** — Storage, network, audio, USB, GPU, misc drivers

## Stage 2: Userspace Bringup

`stage2()` brings up userspace components:

1. **CFS mount** — Unpack and mount CFS image at `/ram`
2. **Integrity check** — Verify CFS checksum
3. **Module loading** — Load kernel modules/services
4. **PID 0** — Idle process spawn
5. **Scheduler** — Process scheduler initialization
6. **PID 1 (init)** — Spawn `/init` as PID 1
7. **Scheduler start** — Begin process scheduling

## Init (PID 1)

Init performs the following:

1. Verify running as PID 1
2. Create `/dev`, `/proc`, `/tmp` directories
3. Enumerate block devices and create `/dev` entries (`sda`, `vda`, `nvme0n1`, etc.)
4. Read `/etc/services/main.iserv` service configuration
5. Start enabled services
6. Spawn `/sh` as PID 2
7. Monitor and reap child processes

## ISH (PID 2)

The InsaneOS Shell:

1. Wait for init's `.init_done` marker
2. Present `ish-0.1#` prompt
3. Read commands via PS/2 keyboard or serial
4. Parse and execute built-in commands
5. Support output redirection (`>`, `>>`) and piping (`|`)

## Boot Information Structure

The `boot_info_t` structure is passed from InBoot to the kernel:

| Field | Description |
|-------|-------------|
| `magic` | `INBOOT_MAGIC` validation marker |
| `version` | Boot info structure version |
| `kernel_phys_base` | Kernel physical load address |
| `kernel_virt_base` | Kernel virtual execution address |
| `kernel_size` | Kernel image size |
| `kernel_entry` | Kernel entry point |
| `initrd_phys` | CFS image physical address |
| `initrd_size` | CFS image size |
| `hhdm_offset` | Higher-half direct map offset |
| `fb` | Framebuffer information |
| `acpi` | ACPI RSDP physical address |
| `mmap` | Memory map entries |
