#include "kernel.h"
#include "cfs.h"

/* Stage 1: bring up the core kernel subsystems in dependency order. */
static void stage1(const boot_info_t *bi) {
    kprintf("[InsaneOS] Entering the kernel stage\n");
    kprintf("[Kernel] Entering stage 1 of kernel.\n");
    kprintf("[Kernel] Loading kernel at LMA: 0x%lX, VMA: 0x%lX\n",
            (unsigned long)KERNEL_LMA, (unsigned long)KERNEL_VMA);

    kprintf("[Kernel] Initializing GDT...\n");
    gdt_init();

    kprintf("[Kernel] Initializing IDT...\n");
    idt_init();
    syscall_init();

    kprintf("[Kernel] Detecting disks...\n");
    pci_init();
    nvme_detect();

    kprintf("[Kernel] Detecting CPU...\n");
    cpu_detect();

    kprintf("[Kernel] Initializing physical memory...\n");
    pmm_init((boot_info_t*)bi);

    kprintf("[Kernel] Initializing interrupt management...\n");
    pic_init();
    pit_init(100);
    keyboard_init();
    interrupts_enable();

    kprintf("[Kernel] Initializing virtual memory...\n");
    vmm_init((boot_info_t*)bi);

    /* Framebuffer must be initialized AFTER vmm_init so that all framebuffer
     * accesses use the kernel's page tables (which map HHDM + fb.base → fb.base).
     * Doing it before vmm_init risks writing through InBoot's page tables and
     * then hitting unmapped addresses after the CR3 switch. */
    kprintf("[Kernel] Initializing framebuffer...\n");
    fb_init(bi);
#ifdef CONFIG_FB_BOCHS
    if (!fb_available()) bochs_init();
#endif
#ifdef CONFIG_FB_VESA
    if (!fb_available()) vesa_init();
#endif
    if (fb_available()) {
        /* Replays the retained boot log so earlier messages are visible. */
        klog_enable_fb_mirror(1);
    } else {
        kprintf("[Kernel] Warning: GOP framebuffer unavailable, continuing with serial console\n");
    }

    kprintf("[Kernel] Discovering ACPI...\n");
#ifdef CONFIG_DRV_ACPI
    acpi_init(bi->acpi.rsdp_phys);
#endif

    /* The heap needs both the physical allocator and higher-half paging. */
    heap_init();

#ifdef CONFIG_DRV_SPEAKER
    speaker_init();
#endif
#ifdef CONFIG_DRV_MOUSE
    mouse_init();
#endif
#ifdef CONFIG_DRV_KBD_USB
    usb_kbd_init();
#endif
#ifdef CONFIG_FB_VGA_TEXT
    vga_init();
#endif
#ifdef CONFIG_NET_NE2000
    ne_init();
#endif
#ifdef CONFIG_NET_RTL8139
    rtl_init(0x300);
#endif
#ifdef CONFIG_NET_VIRTIO
    virtio_net_init(0x3000);
#endif
#ifdef CONFIG_NET_E1000E
    {
        uint8_t bus, slot, func;
        uint16_t vendor, device;
        if (pci_find_by_class(0x02, 0x00, 0xFF, &bus, &slot, &func,
                              &vendor, &device)) {
            uint64_t mmio = pci_read_bar(bus, slot, func, 0);
            if (mmio)
                e1000e_init(mmio, vendor, device);
            else
                kprintf("[Kernel] e1000e: no valid BAR\n");
        } else {
            kprintf("[Kernel] e1000e: no Intel Gigabit device found\n");
        }
    }
#endif
#ifdef CONFIG_NET_RTL8111
    {
        uint8_t bus, slot, func;
        uint16_t vendor, device;
        if (pci_find_by_class(0x02, 0x00, 0xFF, &bus, &slot, &func,
                              &vendor, &device)) {
            uint64_t io = pci_read_bar(bus, slot, func, 0);
            if (io)
                rtl8111_init((uint16_t)io, vendor, device);
            else
                kprintf("[Kernel] rtl8111: no valid BAR\n");
        } else {
            kprintf("[Kernel] rtl8111: no Realtek Gigabit device found\n");
        }
    }
#endif
#ifdef CONFIG_STORAGE_ATA
    ata_init();
#endif
#ifdef CONFIG_STORAGE_AHCI
    {
        uint8_t bus, slot, func;
        uint16_t vendor, device;
        if (pci_find_by_class(0x01, 0x06, 0x01, &bus, &slot, &func,
                              &vendor, &device)) {
            uint64_t mmio = 0;
            /* AHCI controllers typically expose their MMIO BAR at index 5,
             * but some use index 0-4. Scan all BARs for a valid MMIO base. */
            for (int b = 5; b >= 0 && !mmio; b--) {
                uint64_t bar = pci_read_bar(bus, slot, func, b);
                if (bar)
                    mmio = bar;
            }
            kprintf("[Kernel] AHCI: controller bus=%u slot=%u func=%u vendor=0x%04x device=0x%04x MMIO=0x%lX\n",
                    bus, slot, func, vendor, device, (unsigned long)mmio);
            if (mmio)
                ahci_init(mmio);
            else
                kprintf("[Kernel] AHCI: no valid BAR\n");
        } else {
            kprintf("[Kernel] AHCI: no controller found\n");
        }
    }
#endif
#ifdef CONFIG_STORAGE_NVME
    nvme_init(0xF0000000);
    nvme_register_devices();
#endif
#ifdef CONFIG_STORAGE_VIRTIO_BLK
    virtio_blk_init(0x3000);
#endif
#ifdef CONFIG_STORAGE_SDMMC
    sdmmc_init();
#endif
#ifdef CONFIG_AUDIO_AC97
    ac97_init();
#endif
#ifdef CONFIG_AUDIO_HDA
    {
        uint8_t bus, slot, func;
        uint16_t vendor, device;
        if (pci_find_by_class(0x04, 0x03, 0x00, &bus, &slot, &func,
                              &vendor, &device)) {
            uint64_t mmio = pci_read_bar(bus, slot, func, 0);
            if (mmio)
                hda_init(mmio, vendor, device);
            else
                kprintf("[Kernel] HDA: no valid BAR\n");
        } else {
            kprintf("[Kernel] HDA: no controller found\n");
        }
    }
#endif
#ifdef CONFIG_USB_XHCI
    {
        uint8_t bus, slot, func;
        uint16_t vendor, device;
        if (pci_find_by_class(0x0C, 0x03, 0x30, &bus, &slot, &func,
                              &vendor, &device)) {
            uint64_t mmio = pci_read_bar(bus, slot, func, 0);
            if (mmio)
                xhci_init(mmio, vendor, device);
            else
                kprintf("[Kernel] xHCI: no valid BAR\n");
        } else {
            kprintf("[Kernel] xHCI: no controller found\n");
        }
    }
#endif
}

/* Stage 2: bring up CFS, process management, and PID 1. */
static void stage2(const boot_info_t *bi) {
    kprintf("[Kernel] Entering stage 2 of kernel.\n");

    kprintf("[Kernel] Unpacking CFS...\n");
    if (!bi->initrd_phys || !bi->initrd_size ||
        bi->initrd_size < sizeof(cfs_super_t)) {
        kpanic("cfs", "No valid CFS image provided by InBoot");
    }
    const uint8_t *image = (const uint8_t*)phys_to_hhdm(bi->initrd_phys);
    const cfs_super_t *sb = (const cfs_super_t*)image;
    if (sb->magic != CFS_MAGIC || sb->version != CFS_VERSION ||
        sb->total_size > bi->initrd_size) {
        kpanic("cfs", "CFS superblock invalid");
    }

    kprintf("[Kernel] Mounting CFS at /ram...\n");
    if (cfs_mount(image, (size_t)bi->initrd_size, "/ram") != 0) {
        kpanic("cfs", "Failed to mount CFS at /ram");
    }

    kprintf("[Kernel] Loading modules...\n");
    services_init();

    kprintf("[Kernel] Staying in CFS.\n");

    kprintf("[Kernel] Checking /init...\n");
    if (!cfs_exists("/init") || cfs_is_dir("/init"))
        kpanic("init", "/init missing from CFS");

    kprintf("[Kernel] Checking /sh...\n");
    if (!cfs_exists("/sh") || cfs_is_dir("/sh"))
        kpanic("init", "/sh missing from CFS");

    kprintf("[Kernel] Checking filesystem integrity...\n");
    int integrity = cfs_verify_integrity();
    if (integrity != 0)
        kpanic("cfs", "CFS integrity check failed (error %d)", integrity);

    kprintf("[Kernel] Spawning PID 0...\n");
    proc_init();
    scheduler_init();

    kprintf("[Kernel] Starting init as PID 1...\n");
    uint32_t init_size = cfs_file_size("/init");
    if (!init_size) kpanic("init", "/init is empty");
    uint8_t *init_elf = (uint8_t*)kmalloc(init_size);
    if (!init_elf) kpanic("init", "Out of memory loading /init");
    if (cfs_read_file("/init", init_elf, init_size) != (int)init_size)
        kpanic("init", "Failed to read /init from CFS");
    int pid = proc_spawn_user_elf("init", init_elf, init_size);
    kfree(init_elf);
    if (pid != 1) kpanic("init", "init spawned with PID %d (expected 1)", pid);

    scheduler_start();
    /* PID 0 idle context: the scheduler switches away on the next timer tick. */
    for (;;) __asm__ volatile("hlt");
}

void kmain(boot_info_t *bi) {
    klog_init_serial();

    if (!bi || bi->magic != INBOOT_MAGIC)
        kpanic("boot", "Invalid boot information from InBoot");

    stage1(bi);
    stage2(bi);

    /* Unreachable. */
    halt_forever();
}
