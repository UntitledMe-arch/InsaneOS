#ifndef INSANEOS_BOOT_INFO_H
#define INSANEOS_BOOT_INFO_H

#include <stdint.h>

#define INBOOT_MAGIC 0x304F53494E534E49ULL /* "INSNOS0" little-endian marker */
#define INBOOT_VERSION 1

#define INBOOT_MAX_MMAP_ENTRIES 256

#define INBOOT_MEM_USABLE           1
#define INBOOT_MEM_RESERVED         2
#define INBOOT_MEM_ACPI_RECLAIM     3
#define INBOOT_MEM_ACPI_NVS         4
#define INBOOT_MEM_BAD              5
#define INBOOT_MEM_BOOTLOADER       6
#define INBOOT_MEM_KERNEL           7
#define INBOOT_MEM_FRAMEBUFFER      8
#define INBOOT_MEM_INITRD           9

typedef struct {
    uint64_t phys_start;
    uint64_t virt_start; /* 0 if not mapped by bootloader */
    uint64_t num_pages;  /* 4KiB pages */
    uint32_t type;       /* INBOOT_MEM_* */
    uint32_t attr;
} __attribute__((packed)) boot_mmap_entry_t;

typedef struct {
    uint64_t base;
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t pixels_per_scanline;
    uint32_t bpp;        /* bits per pixel (32 expected) */
    uint32_t pixel_format; /* 0=RGBX,1=BGRX,2=BITMASK,3=BLT_ONLY */
    uint32_t red_mask_size;
    uint32_t red_mask_shift;
    uint32_t green_mask_size;
    uint32_t green_mask_shift;
    uint32_t blue_mask_size;
    uint32_t blue_mask_shift;
} __attribute__((packed)) boot_framebuffer_t;

typedef struct {
    uint64_t rsdp_phys; /* ACPI RSDP physical address, 0 if not found */
} __attribute__((packed)) boot_acpi_t;

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t size;

    uint64_t kernel_phys_base;
    uint64_t kernel_virt_base;
    uint64_t kernel_size;
    uint64_t kernel_entry;

    uint64_t initrd_phys;  /* CFS image physical address */
    uint64_t initrd_size;

    uint64_t hhdm_offset;  /* higher-half direct map offset */

    boot_framebuffer_t fb;
    boot_acpi_t acpi;

    uint32_t mmap_entry_count;
    uint32_t mmap_entry_size;
    uint32_t mmap_entry_version;
    uint32_t reserved0;
    boot_mmap_entry_t mmap[INBOOT_MAX_MMAP_ENTRIES];
} __attribute__((packed)) boot_info_t;

#endif
