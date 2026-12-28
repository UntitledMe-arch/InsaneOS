#include "kernel.h"

/* Bitmap allocator over usable physical pages reported by InBoot. */
#define PMM_MAX_PAGES (1024 * 1024) /* up to 4 GiB in 4 KiB pages */
static uint8_t bitmap[PMM_MAX_PAGES / 8];
static uint64_t total_pages_count = 0;
static uint64_t free_pages_count = 0;
static uint64_t highest_page = 0;

static inline void bm_set(uint64_t i) { bitmap[i / 8] |= (uint8_t)(1u << (i % 8)); }
static inline void bm_clear(uint64_t i) { bitmap[i / 8] &= (uint8_t)~(1u << (i % 8)); }
static inline int bm_test(uint64_t i) { return (bitmap[i / 8] >> (i % 8)) & 1u; }

/* Mark a physical range as allocated; usable pages start out free. */
static void reserve_range(uint64_t base, uint64_t length) {
    if (!length) return;
    uint64_t start = ALIGN_DOWN(base, PAGE_SIZE) / PAGE_SIZE;
    uint64_t end = ALIGN_UP(base + length, PAGE_SIZE) / PAGE_SIZE;
    if (start >= PMM_MAX_PAGES) return;
    if (end > PMM_MAX_PAGES) end = PMM_MAX_PAGES;
    for (uint64_t p = start; p < end; p++) {
        if (!bm_test(p)) {
            bm_set(p);
            if (free_pages_count) free_pages_count--;
        }
    }
}

void pmm_init(boot_info_t *bi) {
    /* Everything is reserved until UEFI reports it as conventional memory. */
    kmemset(bitmap, 0xFF, sizeof(bitmap));
    total_pages_count = 0;
    free_pages_count = 0;
    highest_page = 0;

    for (uint32_t i = 0; i < bi->mmap_entry_count; i++) {
        boot_mmap_entry_t *e = &bi->mmap[i];
        if (e->type != INBOOT_MEM_USABLE || !e->num_pages) continue;
        uint64_t start = ALIGN_UP(e->phys_start, PAGE_SIZE) / PAGE_SIZE;
        uint64_t end = e->phys_start + e->num_pages * PAGE_SIZE;
        end = ALIGN_DOWN(end, PAGE_SIZE) / PAGE_SIZE;
        if (end > PMM_MAX_PAGES) end = PMM_MAX_PAGES;
        for (uint64_t p = start; p < end; p++) {
            if (bm_test(p)) {
                bm_clear(p);
                free_pages_count++;
                total_pages_count++;
                if (p > highest_page) highest_page = p;
            }
        }
    }

    /* Firmware, bootloader, kernel, initrd and framebuffer are never RAM. */
    reserve_range(0, 0x100000);
    reserve_range(bi->kernel_phys_base, bi->kernel_size);
    reserve_range(bi->initrd_phys, bi->initrd_size);
    if (bi->fb.base && bi->fb.size) reserve_range(bi->fb.base, bi->fb.size);

    /* boot_info is passed in the higher-half direct map. */
    uint64_t bi_phys = (uint64_t)(uintptr_t)bi - bi->hhdm_offset;
    reserve_range(bi_phys, PAGE_SIZE);

    /* Bootloader page tables live below 1 MiB; already reserved above. */
}

uint64_t pmm_alloc_page(void) {
    for (uint64_t i = 0; i <= highest_page && i < PMM_MAX_PAGES; i++) {
        if (!bm_test(i)) {
            bm_set(i);
            if (free_pages_count) free_pages_count--;
            uint64_t phys = i * PAGE_SIZE;
            kmemset(phys_to_hhdm(phys), 0, PAGE_SIZE);
            return phys;
        }
    }
    return 0;
}

/* Allocate `count` physically-contiguous pages. Returns the base physical
 * address, or 0 if `count` contiguous free pages are not available. */
uint64_t pmm_alloc_pages_contig(uint64_t count) {
    if (count == 0) return 0;
    uint64_t run = 0, start = 0;
    for (uint64_t i = 0; i <= highest_page && i < PMM_MAX_PAGES; i++) {
        if (!bm_test(i)) {
            if (run == 0) start = i;
            run++;
            if (run == count) {
                for (uint64_t j = start; j < start + count; j++) bm_set(j);
                free_pages_count -= count;
                uint64_t phys = start * PAGE_SIZE;
                for (uint64_t j = 0; j < count; j++)
                    kmemset(phys_to_hhdm(phys + j * PAGE_SIZE), 0, PAGE_SIZE);
                return phys;
            }
        } else {
            run = 0;
        }
    }
    return 0;
}

void pmm_free_page(uint64_t phys) {
    uint64_t i = phys / PAGE_SIZE;
    if (phys & (PAGE_SIZE - 1) || i >= PMM_MAX_PAGES) return;
    if (bm_test(i)) {
        bm_clear(i);
        free_pages_count++;
        if (i > highest_page) highest_page = i;
    }
}

/* Free `count` physically-contiguous pages previously allocated with
 * pmm_alloc_pages_contig(). */
void pmm_free_pages_contig(uint64_t phys, uint64_t count) {
    for (uint64_t i = 0; i < count; i++)
        pmm_free_page(phys + i * PAGE_SIZE);
}

uint64_t pmm_free_pages(void) { return free_pages_count; }
uint64_t pmm_total_pages(void) { return total_pages_count; }
