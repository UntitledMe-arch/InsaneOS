#ifndef INSANEOS_KERNEL_H
#define INSANEOS_KERNEL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>

#include "block.h"
#include "boot_info.h"
#include "syscall.h"
#include "config/auto.conf.h"

#define KERNEL_NAME    "InsaneOS"
#define KERNEL_VERSION "0.1"
#define KERNEL_ARCH    "x86_64"
#define KERNEL_FULL_ID "InsaneOS 0.1 x86_64"

#define KERNEL_LMA 0x100000ULL
#define KERNEL_VMA 0xFFFFFFFF80000000ULL
#define KERNEL_HHDM 0xFFFF800000000000ULL

#define PAGE_SIZE 4096ULL
#define ALIGN_UP(x,a)   (((uint64_t)(x) + ((uint64_t)(a)-1)) & ~((uint64_t)(a)-1))
#define ALIGN_DOWN(x,a) ((uint64_t)(x) & ~((uint64_t)(a)-1))

/* logging */
void klog_init_serial(void);
void klog_enable_fb_mirror(int on);
void klog_putc(char c);
void klog_puts(const char *s);
void kprintf(const char *fmt, ...);
void kprintf_serial(const char *fmt, ...); /* serial + log only */
void kpanic(const char *subsystem, const char *fmt, ...);
size_t klog_boot_length(void);
int klog_boot_read(size_t offset, char *buf, size_t len);
void kpanic_frame(const char *subsystem, uint64_t rip, uint64_t cr2, const char *fmt, ...);

/* serial console */
void serial_init(void);
void serial_putc(char c);
int serial_getchar_nonblock(void); /* -1 if none */
int serial_has_input(void);
int serial_tx_ready(void);

/* console/framebuffer */
void fb_init(const boot_info_t *bi);
void fb_putc(char c);
void fb_puts(const char *s);
void fb_clear(uint32_t rgb);
void fb_set_color(uint32_t fg, uint32_t bg);
void fb_panic_screen(void);
bool fb_available(void);
bool keyboard_irq_enabled(void);

/* arch */
void gdt_init(void);
void idt_init(void);
void idt_set_gate(int n, uint64_t handler, uint8_t type_attr, uint8_t ist);
void interrupts_enable(void);
void interrupts_disable(void);
void cpu_detect(void);
const char *cpu_brand_string(void);
void halt_forever(void);

/* memory */
void pmm_init(boot_info_t *bi);
uint64_t pmm_alloc_page(void);
uint64_t pmm_alloc_pages_contig(uint64_t count);
void pmm_free_page(uint64_t phys);
void pmm_free_pages_contig(uint64_t phys, uint64_t count);
uint64_t pmm_free_pages(void);
uint64_t pmm_total_pages(void);

extern uint64_t g_hhdm;

void vmm_init(boot_info_t *bi);
int vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags);
int vmm_map_page_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);
int vmm_check_user_range(uint64_t pml4_phys, uint64_t addr, uint64_t len, int write);
void vmm_unmap_page(uint64_t virt);
uint64_t vmm_virt_to_phys(uint64_t virt);
uint64_t vmm_kernel_cr3(void);
void vmm_set_alloc_hook(int (*hook)(uint64_t phys, void *ctx), void *ctx);
uint64_t vmm_create_user_pml4(void);
void vmm_destroy_user_pml4(uint64_t pml4_phys);
void *phys_to_hhdm(uint64_t phys);
uint64_t hhdm_to_phys(void *ptr);

/* Return the configured HHDM size in bytes. */
uint64_t vmm_hhdm_size(void);

/*
 * Map a physical MMIO range with uncached, device-memory attributes.
 * Returns the kernel virtual address of the mapping, or 0 on failure.
 *
 * The mapping is intentionally NOT part of the HHDM: the HHDM maps physical
 * RAM as write-back cacheable memory, which is inappropriate for device
 * registers. MMIO mappings use PTE_PCD (cache disable) and PTE_NX so that
 * device register reads/writes are not buffered or speculatively executed.
 *
 * The returned virtual address is allocated from a dedicated MMIO region
 * above the HHDM. Multiple calls may return contiguous or separate virtual
 * ranges depending on alignment and size.
 */
uint64_t vmm_map_mmio(uint64_t phys, uint64_t size);

#define PTE_PRESENT  (1ULL<<0)
#define PTE_WRITABLE (1ULL<<1)
#define PTE_USER     (1ULL<<2)
#define PTE_PCD      (1ULL<<4)  /* Page-level cache disable (uncached, for MMIO) */
#define PTE_PS       (1ULL<<7)
#define PTE_NX       (1ULL<<63)

void heap_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void kfree(void *ptr);
void heap_stats(size_t *used, size_t *total);

/* interrupts/timer */
void pic_init(void);
void pit_init(uint32_t hz);
uint64_t timer_ticks(void);
uint64_t timer_ms(void);
void timer_sleep_ms(uint64_t ms);

/* IRQ handler registration (for device drivers) */
#define IRQ_MAX_HANDLERS 4
typedef int (*irq_handler_t)(void *ctx);

/* Register a handler for IRQ 0-15. Returns 0 on success, <0 on failure. */
int irq_register_handler(int irq, irq_handler_t handler, void *ctx, const char *name);
/* Remove all handlers for an IRQ. */
void irq_unregister_handler(int irq);
/* Unmask / mask a PIC IRQ. */
void irq_enable(int irq);
void irq_disable(int irq);
/* Unmask all PIC IRQs. */
void irq_enable_all(void);

/* drivers */
void keyboard_init(void);
int keyboard_getchar_nonblock(void); /* -1 if none */
int keyboard_has_input(void);
int keyboard_getchar(void);          /* blocking */

void pci_init(void);
int pci_list(sys_pciinfo_t *out, int max);
void acpi_init(uint64_t rsdp_phys);
void nvme_detect(void);

/* PCI helpers for NVMe discovery. Finds the first NVMe controller
 * (class 0x01 subclass 0x08) and returns its first MMIO BAR in *bar0. */
int pci_find_nvme(uint8_t *bus, uint8_t *slot, uint8_t *func, uint64_t *bar0);

/* Set memory-space and bus-master enable bits in the PCI command register. */
void pci_enable_bus_master(uint8_t bus, uint8_t slot, uint8_t func);

/* PCI helpers for driver discovery */
int pci_find_by_class(uint8_t classc, uint8_t subclass, uint8_t prog,
                      uint8_t *bus, uint8_t *slot, uint8_t *func,
                      uint16_t *vendor, uint16_t *device);
int pci_find_by_vendor(uint16_t vendor,
                       uint8_t *bus, uint8_t *slot, uint8_t *func,
                       uint16_t *device);
uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
uint64_t pci_read_bar(uint8_t bus, uint8_t slot, uint8_t func, int bar_index);
void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val);

/* Robust PCI iteration: calls cb for each valid BAR of each matching device.
 * Returns non-zero to stop iteration early. */
typedef int (*pci_bar_cb)(uint8_t bus, uint8_t slot, uint8_t func,
                          uint64_t bar, uint16_t vendor, uint16_t device,
                          void *ctx);
void pci_for_each_bar(uint8_t classc, uint8_t subclass, uint8_t prog,
                      pci_bar_cb cb, void *ctx);
void pci_for_each_vendor(uint16_t vendor, pci_bar_cb cb, void *ctx);
int rtc_read(int *year, int *month, int *day, int *hour, int *minute, int *second);

#ifdef CONFIG_FB_GOP
void gop_fb_init(const boot_info_t *bi);
#endif

#ifdef CONFIG_FB_VESA
void vesa_init(void);
int vesa_available(void);
#endif

#ifdef CONFIG_FB_BOCHS
void bochs_init(void);
int bochs_available(void);
uint32_t bochs_fb_get_base(void);
uint32_t bochs_fb_get_width(void);
uint32_t bochs_fb_get_height(void);
uint32_t bochs_fb_get_pitch(void);
#endif

#ifdef CONFIG_FB_VGA_TEXT
void vga_init(void);
int vga_available(void);
void vga_set_color(uint8_t fg, uint8_t bg);
void vga_clear(void);
void vga_puts(const char *s);
#endif

#ifdef CONFIG_DRV_SPEAKER
void speaker_init(void);
int speaker_available(void);
void speaker_beep(uint32_t hz, uint32_t ms);
void speaker_beep_default(void);
#endif

#ifdef CONFIG_DRV_MOUSE
void mouse_init(void);
int mouse_available(void);
int8_t mouse_get_x(void);
int8_t mouse_get_y(void);
uint8_t mouse_get_buttons(void);
void mouse_irq_handler(void);
#endif

#ifdef CONFIG_DRV_KBD_USB
void usb_kbd_init(void);
int usb_kbd_available(void);
#endif

#ifdef CONFIG_AUDIO_AC97
int ac97_detect(void);
void ac97_init(void);
int ac97_available(void);
void ac97_play_tone(uint32_t hz, uint32_t ms);
#endif

#ifdef CONFIG_AUDIO_HDA
void hda_init(uint64_t mmio_base, uint16_t vendor, uint16_t device);
int hda_available(void);
uint16_t hda_get_vendor(void);
uint16_t hda_get_device(void);
uint32_t hda_get_output_conversions(void);
uint32_t hda_get_input_conversions(void);
#endif

#ifdef CONFIG_NET_NE2000
void ne_init(void);
int ne_available(void);
void ne_get_mac(uint8_t *buf);
void ne_send_packet(const uint8_t *data, uint16_t len);
#endif

#ifdef CONFIG_NET_RTL8139
void rtl_init(uint16_t io_base);
int rtl_available(void);
void rtl_get_mac(uint8_t *buf);
void rtl_send_packet(const uint8_t *data, uint16_t len);
#endif

#ifdef CONFIG_NET_VIRTIO
void virtio_net_init(uint16_t io_base);
int virtio_net_available(void);
void virtio_net_get_mac(uint8_t *buf);
void virtio_net_send_packet(const uint8_t *data, uint16_t len);
#endif

#ifdef CONFIG_NET_E1000E
void e1000e_init(uint64_t mmio_base, uint16_t vendor, uint16_t device);
int e1000e_available(void);
void e1000e_get_mac(uint8_t *buf);
void e1000e_send_packet(const uint8_t *data, uint16_t len);
uint16_t e1000e_get_device_id(void);
int e1000e_detect(uint64_t mmio_base, uint16_t device_id);
#endif

#ifdef CONFIG_NET_RTL8111
void rtl8111_init(uint16_t io_base, uint16_t vendor, uint16_t device);
int rtl8111_available(void);
void rtl8111_get_mac(uint8_t *buf);
void rtl8111_send_packet(const uint8_t *data, uint16_t len);
uint16_t rtl8111_get_device_id(void);
int rtl8111_detect(uint16_t io_base, uint16_t device_id);
#endif

#ifdef CONFIG_STORAGE_ATA
void ata_init(void);
int ata_available(void);
uint32_t ata_get_sector_count(void);
uint64_t ata_get_sector_count64(void);
int ata_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int ata_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int ata_flush_cache(blk_device_t *dev);
#endif

#ifdef CONFIG_STORAGE_NVME
void nvme_init(uint64_t mmio_base);
int nvme_available(void);
uint32_t nvme_get_ns_count(void);
uint64_t nvme_get_ns_size(uint32_t nsid);
uint32_t nvme_get_ns_sector_size(uint32_t nsid);
int nvme_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int nvme_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int nvme_flush_cache(blk_device_t *dev);
void nvme_register_devices(void);
#endif

#ifdef CONFIG_STORAGE_VIRTIO_BLK
void virtio_blk_init(uint16_t io_base);
int virtio_blk_available(void);
uint64_t virtio_blk_get_capacity(void);
int virtio_blk_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int virtio_blk_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int virtio_blk_flush(blk_device_t *dev);
#endif

#ifdef CONFIG_STORAGE_AHCI
void ahci_init(uint8_t bus, uint8_t slot, uint8_t func, uint64_t mmio_base);
int ahci_available(void);
uint32_t ahci_get_port_count(void);
uint8_t ahci_port_type(uint32_t port);
int ahci_detect(uint16_t io_base);
int ahci_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int ahci_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int ahci_flush_cache(blk_device_t *dev);
#endif

#ifdef CONFIG_STORAGE_SDMMC
void sdmmc_init(void);
int sdmmc_available(void);
uint32_t sdmmc_get_capacity_sectors(void);
int sdmmc_detect(void);
int sdmmc_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int sdmmc_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int sdmmc_flush(blk_device_t *dev);
#endif

/* fs - CFS */
typedef struct cfs_node cfs_node_t;
int cfs_mount(const uint8_t *image, size_t size, const char *mountpoint);
cfs_node_t *cfs_open(const char *path);
int cfs_read(cfs_node_t *node, void *buf, size_t size, size_t offset);
int cfs_read_file(const char *path, void *buf, size_t max_size);
int cfs_write_file(const char *path, const void *buf, size_t size); /* ramfs overlay */
int cfs_create_file(const char *path);
int cfs_mkdir(const char *path);
int cfs_unlink(const char *path);
int cfs_rename(const char *old_path, const char *new_path);
typedef void (*cfs_list_cb)(const char *name, int is_dir, uint32_t size,
                            uint16_t perms, void *ctx);
int cfs_list_dir(const char *path, cfs_list_cb cb, void *ctx);
int cfs_exists(const char *path);
int cfs_is_dir(const char *path);
uint32_t cfs_file_size(const char *path);
uint16_t cfs_perms(const char *path);
int cfs_access(const char *path, int mode);
int cfs_access_parent(const char *path, int mode);
int cfs_verify_integrity(void);
/* Format a registered block device as an empty CFS filesystem. `device` may
 * be "vda" or "/dev/vda". Returns SYS_MKFS_OK or a negative SYS_MKFS_E* code. */
int cfs_format_device(const char *device);

/* Mount the CFS filesystem stored on a registered block device at an existing
 * directory in the CFS namespace. `device` may be "vda" or "/dev/vda";
 * `mountpoint` may be "/mnt" or "/ram/mnt". Files/directories created or
 * written under the mount point are persisted to the block device. Returns
 * SYS_MOUNT_OK or a negative SYS_MOUNT_E* code. */
int cfs_mount_device(const char *device, const char *mountpoint);

/* Render mounted filesystems as newline-terminated text ("cfs on ...") into
 * `buf`, NUL-terminated. Returns the number of bytes written excluding the NUL
 * (clamped to cap), or -1 on error. */
int cfs_mountinfo(char *buf, size_t cap);

/* process capabilities */
#define CAP_SYS_ADMIN (1u << 0)
#define CAP_SYS_BOOT  (1u << 1)
#define CAP_SYS_RAWIO (1u << 2)
#define CAP_ALL       (CAP_SYS_ADMIN | CAP_SYS_BOOT | CAP_SYS_RAWIO)

/* process */
typedef int (*kthread_fn)(void *arg);
void proc_init(void);
void scheduler_init(void);
void scheduler_start(void);
void yield(void);
void proc_exit(int code);
int proc_spawn_kernel(const char *name, kthread_fn fn, void *arg);
int proc_spawn_user_elf(const char *name, const uint8_t *elf, size_t size,
                        uint32_t uid, uint32_t caps);
int proc_getpid(void);
int proc_list(sys_procinfo_t *out, int max);
int proc_waitpid(int pid, int *status);
int proc_has_child(int pid);
int proc_has_cap(uint32_t cap);
uint32_t proc_getuid(void);
uint32_t proc_getcaps(void);
int proc_setuid(uint32_t uid);
int proc_setcaps(uint32_t caps);

/* Blocking reasons for PROC_BLOCKED; the scheduler wakes each on its event. */
#define PROC_BLOCK_NONE   0
#define PROC_BLOCK_SLEEP  1
#define PROC_BLOCK_INPUT  2
#define PROC_BLOCK_WAIT   3
void proc_block(int reason, uint64_t deadline, int wait_pid);

uint64_t scheduler_tick(void *frame);
uint64_t scheduler_switch(void *frame);
uint64_t proc_handle_user_fault(uint64_t frame, uint64_t vector);
extern void isr_restore_frame(uint64_t rsp);
extern void *isr_stub_table[];

/* userspace ELF64 loader */
#define USER_ELF_BASE  0x0000008000000000ULL
#define USER_STACK_TOP 0x0000008001000000ULL
#define USER_MAX_PAGES 512
typedef struct {
    uint64_t phys[USER_MAX_PAGES];
    int count;
} user_pages_t;
int elf64_load_user(const uint8_t *elf, size_t size, uint64_t pml4_phys,
                    user_pages_t *pages, uint64_t *out_entry, uint64_t *out_stack);

/* syscall / user entry */
uint64_t syscall_dispatch(void *frame);
void syscall_init(void);
void enter_usermode(uint64_t entry, uint64_t user_stack);

/* services */
void services_init(void);
int service_start(const char *name);
int service_status(const char *name);
void hostname_set(const char *name);
const char *hostname_get(void);

#ifdef CONFIG_USB_XHCI
void xhci_init(uint64_t mmio_base, uint16_t vendor, uint16_t device);
int xhci_available(void);
uint8_t xhci_get_max_ports(void);
uint8_t xhci_get_max_slots(void);
uint16_t xhci_get_device_id(void);
#endif

/* utility */
size_t kstrlen(const char *s);
int kstrcmp(const char *a, const char *b);
int kstrncmp(const char *a, const char *b, size_t n);
void *kmemcpy(void *dst, const void *src, size_t n);
void *kmemset(void *dst, int c, size_t n);
int kmemcmp(const void *a, const void *b, size_t n);
char *kstrcpy(char *dst, const char *src);
char *kstrncpy(char *dst, const char *src, size_t n);
/* Bounded printf: supports %c %s %u %d %x %llu %p. Returns chars written. */
int ksnprintf(char *buf, size_t size, const char *fmt, ...);

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint16_t inw(uint16_t port) {
    uint16_t ret;
    __asm__ volatile ("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint32_t inl(uint16_t port) {
    uint32_t ret;
    __asm__ volatile ("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void io_wait(void) { outb(0x80, 0); }
static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)val, hi = (uint32_t)(val >> 32);
    __asm__ volatile ("wrmsr" : : "a"(lo), "d"(hi), "c"(msr));
}
static inline uint64_t read_cr2(void) { uint64_t v; __asm__ volatile("mov %%cr2,%0":"=r"(v)); return v; }
static inline uint64_t read_cr3(void) { uint64_t v; __asm__ volatile("mov %%cr3,%0":"=r"(v)); return v; }
static inline void write_cr3(uint64_t v) { __asm__ volatile("mov %0,%%cr3"::"r"(v):"memory"); }
static inline void invlpg(uint64_t addr) { __asm__ volatile("invlpg (%0)"::"r"(addr):"memory"); }

#endif
