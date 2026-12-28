#include "kernel.h"

static uint64_t *kernel_pml4 = NULL;
static uint64_t kernel_pml4_phys = 0;
uint64_t g_hhdm = 0;
uint64_t g_hhdm_size = 0;      /* configured HHDM size in bytes */
static uint64_t g_mmio_next = 0; /* next free virtual address for MMIO mappings */

/* Optional hook used while building a user address space so the process can
 * track every physical page (including page tables) it owns. */
static int (*alloc_hook)(uint64_t phys, void *ctx) = NULL;
static void *alloc_hook_ctx = NULL;

void vmm_set_alloc_hook(int (*hook)(uint64_t phys, void *ctx), void *ctx) {
    alloc_hook = hook;
    alloc_hook_ctx = ctx;
}

static uint64_t alloc_table_page(void) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) return 0;
    if (alloc_hook && alloc_hook(phys, alloc_hook_ctx) != 0) {
        pmm_free_page(phys);
        return 0;
    }
    return phys;
}

void *phys_to_hhdm(uint64_t phys) {
    return (void*)(uintptr_t)(g_hhdm + phys);
}

uint64_t hhdm_to_phys(void *ptr) {
    return (uint64_t)(uintptr_t)ptr - g_hhdm;
}

uint64_t vmm_hhdm_size(void) {
    return g_hhdm_size;
}

/* Forward declaration: map_in() is defined below. */
static int map_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);

/*
 * Map a physical MMIO range with uncached, device-memory attributes.
 * Returns the kernel virtual address of the mapping, or 0 on failure.
 *
 * MMIO mappings are intentionally NOT part of the HHDM: the HHDM maps physical
 * RAM as write-back cacheable memory, which is inappropriate for device
 * registers. MMIO mappings use PTE_PCD (cache disable) and PTE_NX so that
 * device register reads/writes are not buffered or speculatively executed.
 *
 * The virtual address is allocated from a dedicated MMIO region above the
 * HHDM via a simple bump allocator.
 */
uint64_t vmm_map_mmio(uint64_t phys, uint64_t size) {
    if (size == 0 || !kernel_pml4_phys) return 0;

    /* Align phys down and size up to page boundaries. */
    uint64_t phys_base = phys & ~0xFFFULL;
    uint64_t phys_end  = ALIGN_UP(phys + size, PAGE_SIZE);
    if (phys_end < phys_base) return 0; /* physical address overflow */
    uint64_t map_size = phys_end - phys_base;

    /* Allocate virtual address from the MMIO region (above HHDM). */
    uint64_t virt_start = g_mmio_next;
    uint64_t virt_end   = virt_start + map_size;
    if (virt_end < virt_start) return 0; /* virtual address overflow */

    for (uint64_t off = 0; off < map_size; off += PAGE_SIZE) {
        if (map_in(kernel_pml4_phys,
                   virt_start + off,
                   phys_base + off,
                   PTE_WRITABLE | PTE_PCD | PTE_NX) != 0) {
            return 0;
        }
    }
    g_mmio_next = virt_end;
    return virt_start;
}

uint64_t vmm_kernel_cr3(void) { return kernel_pml4_phys; }

static uint64_t *get_or_create(uint64_t *table, uint16_t index, uint64_t flags) {
    if (!table) return NULL;
    uint64_t entry = table[index];
    if (entry & PTE_PRESENT) {
        if (entry & PTE_PS) {
            /* Split an existing 2 MiB large page into 512 x 4 KiB entries
             * so we can map sub-ranges at 4 KiB granularity (e.g. MMIO).
             * Preserve the large page's cache/global/NX attributes. */
            uint64_t base = entry & 0x000FFFFFFFE00000ULL;
            uint64_t large_flags = (entry & (0xFFFULL | PTE_NX)) & ~PTE_PS;
            uint64_t pt_phys = alloc_table_page();
            if (!pt_phys) return NULL;
            uint64_t *pt = (uint64_t*)phys_to_hhdm(pt_phys);
            for (int i = 0; i < 512; i++) {
                pt[i] = (base + ((uint64_t)i << 12)) | large_flags | PTE_PRESENT;
            }
            table[index] = pt_phys | flags | PTE_PRESENT;
            return pt;
        }
        return (uint64_t*)phys_to_hhdm(entry & 0x000FFFFFFFFFF000ULL);
    }
    uint64_t new_phys = alloc_table_page();
    if (!new_phys) return NULL;
    table[index] = new_phys | flags | PTE_PRESENT;
    return (uint64_t*)phys_to_hhdm(new_phys);
}

static int map_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    if (!pml4_phys) return -1;
    uint64_t *pml4 = (uint64_t*)phys_to_hhdm(pml4_phys);
    uint16_t pml4i = (virt >> 39) & 0x1FF;
    uint16_t pdpi  = (virt >> 30) & 0x1FF;
    uint16_t pdi   = (virt >> 21) & 0x1FF;
    uint16_t pti   = (virt >> 12) & 0x1FF;

    uint64_t mid = PTE_WRITABLE | (flags & PTE_USER);
    uint64_t *pdp = get_or_create(pml4, pml4i, mid);
    if (!pdp) return -1;
    uint64_t *pd  = get_or_create(pdp, pdpi, mid);
    if (!pd) return -1;
    uint64_t *pt  = get_or_create(pd, pdi, mid);
    if (!pt) return -1;
    pt[pti] = (phys & 0x000FFFFFFFFFF000ULL) | flags | PTE_PRESENT;
    invlpg(virt);
    return 0;
}

int vmm_map_page_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    return map_in(pml4_phys, virt, phys, flags);
}

int vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags) {
    return map_in(kernel_pml4_phys, virt, phys, flags);
}

/* Verify that [addr, addr+len) is mapped user-accessible memory in pml4_phys
 * (and writable as well when write is non-zero). */
int vmm_check_user_range(uint64_t pml4_phys, uint64_t addr, uint64_t len, int write) {
    if (len == 0) return 1;
    if (!pml4_phys || !kernel_pml4) return 0;
    if (addr < USER_ELF_BASE || addr >= USER_STACK_TOP) return 0;
    if (len > USER_STACK_TOP - addr) return 0;

    const uint64_t entry_flags = PTE_PRESENT | PTE_USER |
                                 (write ? PTE_WRITABLE : 0);
    uint64_t last = ALIGN_DOWN(addr + len - 1, PAGE_SIZE);
    uint64_t *pml4 = (uint64_t*)phys_to_hhdm(pml4_phys);

    for (uint64_t page = ALIGN_DOWN(addr, PAGE_SIZE); ; page += PAGE_SIZE) {
        uint64_t pml4e = pml4[(page >> 39) & 0x1FF];
        if ((pml4e & entry_flags) != entry_flags) return 0;

        uint64_t *pdp = (uint64_t*)phys_to_hhdm(pml4e & 0x000FFFFFFFFFF000ULL);
        uint64_t pdpe = pdp[(page >> 30) & 0x1FF];
        if ((pdpe & entry_flags) != entry_flags) return 0;
        if (pdpe & PTE_PS) {
            if (page == last) break;
            continue;
        }

        uint64_t *pd = (uint64_t*)phys_to_hhdm(pdpe & 0x000FFFFFFFFFF000ULL);
        uint64_t pde = pd[(page >> 21) & 0x1FF];
        if ((pde & entry_flags) != entry_flags) return 0;
        if (pde & PTE_PS) {
            if (page == last) break;
            continue;
        }

        uint64_t *pt = (uint64_t*)phys_to_hhdm(pde & 0x000FFFFFFFFFF000ULL);
        uint64_t pte = pt[(page >> 12) & 0x1FF];
        if ((pte & entry_flags) != entry_flags) return 0;

        if (page == last) break;
    }
    return 1;
}

void vmm_unmap_page(uint64_t virt) {
    uint16_t pml4i = (virt >> 39) & 0x1FF;
    uint16_t pdpi  = (virt >> 30) & 0x1FF;
    uint16_t pdi   = (virt >> 21) & 0x1FF;
    uint16_t pti   = (virt >> 12) & 0x1FF;

    if (!(kernel_pml4[pml4i] & PTE_PRESENT)) return;
    uint64_t *pdp = (uint64_t*)phys_to_hhdm(kernel_pml4[pml4i] & 0x000FFFFFFFFFF000ULL);
    if (!(pdp[pdpi] & PTE_PRESENT) || (pdp[pdpi] & PTE_PS)) return;
    uint64_t *pd = (uint64_t*)phys_to_hhdm(pdp[pdpi] & 0x000FFFFFFFFFF000ULL);
    if (!(pd[pdi] & PTE_PRESENT) || (pd[pdi] & PTE_PS)) return;
    uint64_t *pt = (uint64_t*)phys_to_hhdm(pd[pdi] & 0x000FFFFFFFFFF000ULL);
    pt[pti] = 0;
    invlpg(virt);
}

uint64_t vmm_virt_to_phys(uint64_t virt) {
    uint16_t pml4i = (virt >> 39) & 0x1FF;
    uint16_t pdpi  = (virt >> 30) & 0x1FF;
    uint16_t pdi   = (virt >> 21) & 0x1FF;
    uint16_t pti   = (virt >> 12) & 0x1FF;
    uint64_t offset = virt & 0xFFF;

    if (!(kernel_pml4[pml4i] & PTE_PRESENT)) return 0;
    uint64_t *pdp = (uint64_t*)phys_to_hhdm(kernel_pml4[pml4i] & 0x000FFFFFFFFFF000ULL);
    if (!(pdp[pdpi] & PTE_PRESENT)) return 0;
    if (pdp[pdpi] & PTE_PS) return (pdp[pdpi] & 0x000FFFFFC0000000ULL) + (virt & 0x3FFFFFFF);
    uint64_t *pd = (uint64_t*)phys_to_hhdm(pdp[pdpi] & 0x000FFFFFFFFFF000ULL);
    if (!(pd[pdi] & PTE_PRESENT)) return 0;
    if (pd[pdi] & PTE_PS) return (pd[pdi] & 0x000FFFFFFFE00000ULL) + (virt & 0x1FFFFF);
    uint64_t *pt = (uint64_t*)phys_to_hhdm(pd[pdi] & 0x000FFFFFFFFFF000ULL);
    if (!(pt[pti] & PTE_PRESENT)) return 0;
    return (pt[pti] & 0x000FFFFFFFFFF000ULL) + offset;
}

static void map_2mib_range(uint64_t virt_base, uint64_t size, uint64_t flags) {
    for (uint64_t off = 0; off < size; off += 0x200000ULL) {
        uint64_t virt = virt_base + off;
        uint64_t phys = off;
        uint16_t pml4i = (virt >> 39) & 0x1FF;
        uint16_t pdpi  = (virt >> 30) & 0x1FF;
        uint16_t pdi   = (virt >> 21) & 0x1FF;
        uint64_t *pdp = get_or_create(kernel_pml4, pml4i, PTE_WRITABLE);
        if (!pdp) kpanic("vmm", "Out of memory building HHDM page tables");
        uint64_t *pd  = get_or_create(pdp, pdpi, PTE_WRITABLE);
        if (!pd) kpanic("vmm", "Out of memory building HHDM page tables");
        pd[pdi] = phys | flags | PTE_PRESENT | PTE_WRITABLE | PTE_PS;
    }
}

void vmm_init(boot_info_t *bi) {
    g_hhdm = bi->hhdm_offset;
    g_hhdm_size = CONFIG_HHDM_SIZE;

    /* Overflow check: HHDM virtual range must not wrap around. */
    if (g_hhdm + g_hhdm_size < g_hhdm) {
        kpanic("vmm", "HHDM size overflows virtual address space");
    }

    kernel_pml4_phys = pmm_alloc_page();
    if (!kernel_pml4_phys) kpanic("vmm", "Failed to allocate PML4");
    kernel_pml4 = (uint64_t*)phys_to_hhdm(kernel_pml4_phys);
    kmemset(kernel_pml4, 0, PAGE_SIZE);

    /* HHDM: map physical RAM [0, g_hhdm_size) to [g_hhdm, g_hhdm + g_hhdm_size).
     * Uses write-back cacheable attributes (suitable for RAM, not MMIO). */
    map_2mib_range(g_hhdm, g_hhdm_size, PTE_NX);

    /* Identity map first 4 GiB for bootloader/runtime transition safety. */
    map_2mib_range(0, 0x100000000ULL, PTE_NX);

    /* MMIO mappings start immediately after the HHDM region.
     * MMIO uses uncached device attributes (PTE_PCD), separate from HHDM RAM. */
    g_mmio_next = g_hhdm + g_hhdm_size;

    /* A framebuffer BAR can live anywhere. If it falls outside the HHDM
     * range, map it separately with uncached device attributes. The HHDM
     * already covers [0, g_hhdm_size), so framebuffers below that are
     * already accessible through fb_ptr at hhdm_offset + fb_base. */
    if (bi->fb.base && bi->fb.size) {
        uint64_t fb_base = bi->fb.base & ~0xFFFULL;
        uint64_t fb_size = (bi->fb.size + (bi->fb.base - fb_base) + 0xFFF) & ~0xFFFULL;
        if (fb_base >= g_hhdm_size) {
            for (uint64_t off = 0; off < fb_size; off += PAGE_SIZE) {
                uint64_t virt = vmm_map_mmio(fb_base + off, PAGE_SIZE);
                if (!virt) kpanic("vmm", "Failed to map framebuffer MMIO");
            }
        }
    }

    /* Kernel higher-half mapping is executable; everything else above is NX. */
    uint64_t kstart = ALIGN_DOWN(bi->kernel_phys_base, PAGE_SIZE);
    uint64_t kend = ALIGN_UP(bi->kernel_phys_base + bi->kernel_size, PAGE_SIZE);
    for (uint64_t p = kstart; p < kend; p += PAGE_SIZE) {
        uint64_t virt = bi->kernel_virt_base + (p - bi->kernel_phys_base);
        map_in(kernel_pml4_phys, virt, p, PTE_WRITABLE);
    }

    write_cr3(kernel_pml4_phys);
}

uint64_t vmm_create_user_pml4(void) {
    if (!kernel_pml4) return 0;
    uint64_t phys = pmm_alloc_page();
    if (!phys) return 0;
    uint64_t *pml4 = (uint64_t*)phys_to_hhdm(phys);
    kmemset(pml4, 0, PAGE_SIZE);
    /* Share only the kernel higher-half mappings (PML4 entries 256..511);
     * the lower half belongs exclusively to the user address space. */
    kmemcpy(&pml4[256], &kernel_pml4[256], 256 * sizeof(uint64_t));
    return phys;
}

void vmm_destroy_user_pml4(uint64_t pml4_phys) {
    if (!pml4_phys || pml4_phys == kernel_pml4_phys) return;
    pmm_free_page(pml4_phys);
}
