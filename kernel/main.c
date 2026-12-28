#include "kernel.h"
#include "cfs.h"

/* Callback wrappers for pci_for_each_bar - C compatible (no lambdas). */

#ifdef CONFIG_STORAGE_AHCI
static int ahci_init_cb(uint8_t bus, uint8_t slot, uint8_t func,
                        uint64_t bar, uint16_t vendor, uint16_t device,
                        void *ctx) {
    (void)vendor; (void)device; (void)ctx;
    /* AHCI is a bus-master DMA device: enable memory-space and bus-master
     * in the PCI command register so the controller can DMA to RAM. */
    uint32_t cmd32 = pci_read32(bus, slot, func, 0x04);
    pci_write32(bus, slot, func, 0x04, cmd32 | 0x0006u);
    ahci_init(bus, slot, func, bar);
    return ahci_available() ? 1 : 0;
}
#endif

#ifdef CONFIG_STORAGE_NVME
static int nvme_init_cb(uint8_t bus, uint8_t slot, uint8_t func,
                        uint64_t bar, uint16_t vendor, uint16_t device,
                        void *ctx) {
    (void)bus; (void)slot; (void)func; (void)vendor;
    (void)device; (void)ctx;
    /* Skip BAR 0 (likely I/O port BAR) */
    if (bar == 0)
        return 0;
    kprintf("[Kernel] NVMe: BAR=0x%lX\n", (unsigned long)bar);
    nvme_init(bar);
    nvme_register_devices();
    return nvme_available() ? 1 : 0;
}
#endif

#ifdef CONFIG_STORAGE_VIRTIO_BLK
static int virtio_blk_init_cb(uint8_t bus, uint8_t slot, uint8_t func,
                              uint64_t bar, uint16_t vendor, uint16_t device,
                              void *ctx) {
    (void)bus; (void)slot; (void)func; (void)vendor;
    (void)device; (void)ctx;
    virtio_blk_init((uint16_t)bar);
    return 1;
}
#endif

#ifdef CONFIG_AUDIO_HDA
static int hda_init_cb(uint8_t bus, uint8_t slot, uint8_t func,
                       uint64_t bar, uint16_t vendor, uint16_t device,
                       void *ctx) {
    (void)bus; (void)slot; (void)func; (void)vendor;
    (void)device; (void)ctx;
    hda_init(bar, vendor, device);
    return 1;
}
#endif

#ifdef CONFIG_USB_XHCI
static int xhci_init_cb(uint8_t bus, uint8_t slot, uint8_t func,
                        uint64_t bar, uint16_t vendor, uint16_t device,
                        void *ctx) {
    (void)bus; (void)slot; (void)func; (void)vendor;
    (void)device; (void)ctx;
    xhci_init(bar, vendor, device);
    return 1;
}
#endif

#ifdef CONFIG_NET_E1000E
static int e1000e_init_cb(uint8_t bus, uint8_t slot, uint8_t func,
                          uint64_t bar, uint16_t vendor, uint16_t device,
                          void *ctx) {
    (void)bus; (void)slot; (void)func; (void)vendor;
    (void)device; (void)ctx;
    /* e1000e uses I/O port access, skip MMIO BARs (> 0xFFFF) */
    if (bar > 0xFFFF)
        return 0;
    e1000e_init(bar, vendor, device);
    return e1000e_available() ? 1 : 0;
}
#endif

#ifdef CONFIG_NET_RTL8111
static int rtl8111_init_cb(uint8_t bus, uint8_t slot, uint8_t func,
                           uint64_t bar, uint16_t vendor, uint16_t device,
                           void *ctx) {
    (void)bus; (void)slot; (void)func; (void)vendor;
    (void)device; (void)ctx;
    /* rtl8111 uses I/O port access, skip MMIO BARs (> 0xFFFF) and port 0 */
    if (bar > 0xFFFF || bar == 0)
        return 0;
    rtl8111_init((uint16_t)bar, vendor, device);
    return rtl8111_available() ? 1 : 0;
}
#endif

/* Stage 1: bring up the core kernel subsystems in dependency order. */
static void stage1(const boot_info_t *bi) {
    kprintf("[InsaneOS] Entering the kernel stage\n");
    kprintf("[Kernel] Entering stage 1 of kernel.\n");
    kprintf("[Kernel] Loading kernel at LMA: 0x%lX, VMA: 0x%lX\n",
            (unsigned long)KERNEL_LMA, (unsigned long)KERNEL_VMA);

    kprintf("[Kernel] Initializing GDT and IDT...\n");
    gdt_init();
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
/* Oh no... */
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
    pci_for_each_bar(0x02, 0x00, 0xFF, e1000e_init_cb, NULL);
#endif
#ifdef CONFIG_NET_RTL8111
    pci_for_each_bar(0x02, 0x00, 0xFF, rtl8111_init_cb, NULL);
#endif
#ifdef CONFIG_STORAGE_ATA
    ata_init();
#endif
#ifdef CONFIG_STORAGE_AHCI
    pci_for_each_bar(0x01, 0x06, 0x01, ahci_init_cb, NULL);
#endif
#ifdef CONFIG_STORAGE_NVME
    pci_for_each_bar(0x01, 0x08, 0xFF, nvme_init_cb, NULL);
#endif
#ifdef CONFIG_STORAGE_VIRTIO_BLK
    pci_for_each_vendor(0x1AF4, virtio_blk_init_cb, NULL);
#endif
#ifdef CONFIG_STORAGE_SDMMC
    sdmmc_init();
#endif

    /* Scan whole-disk devices for MBR/GPT partitions and register them. */
    for (int i = 0; i < blk_count(); i++) {
        blk_device_t *bd = blk_get(i);
        if (bd && !bd->is_partition)
            blk_scan_partitions(bd);
    }
#ifdef CONFIG_AUDIO_AC97
    ac97_init();
#endif
#ifdef CONFIG_AUDIO_HDA
    pci_for_each_bar(0x04, 0x03, 0xFF, hda_init_cb, NULL);
#endif
#ifdef CONFIG_USB_XHCI
    pci_for_each_bar(0x0C, 0x03, 0xFF, xhci_init_cb, NULL);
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
