#include "kernel.h"

static uint64_t *kernel_pml4 = NULL;
static uint64_t kernel_pml4_phys = 0;
static uint64_t g_hhdm = 0;

/* Optional hook used while building a user address space so the process can
 * track every physical page (including page tables) it owns. */
static void (*alloc_hook)(uint64_t phys, void *ctx) = NULL;
static void *alloc_hook_ctx = NULL;

void vmm_set_alloc_hook(void (*hook)(uint64_t phys, void *ctx), void *ctx) {
    alloc_hook = hook;
    alloc_hook_ctx = ctx;
}

static uint64_t alloc_table_page(void) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) kpanic("vmm", "Out of physical memory allocating page table");
    if (alloc_hook) alloc_hook(phys, alloc_hook_ctx);
    return phys;
}

void *phys_to_hhdm(uint64_t phys) {
    return (void*)(uintptr_t)(g_hhdm + phys);
}

uint64_t hhdm_to_phys(void *ptr) {
    return (uint64_t)(uintptr_t)ptr - g_hhdm;
}

uint64_t vmm_kernel_cr3(void) { return kernel_pml4_phys; }

static uint64_t *get_or_create(uint64_t *table, uint16_t index, uint64_t flags) {
    uint64_t entry = table[index];
    if (entry & PTE_PRESENT) {
        if (entry & PTE_PS) kpanic("vmm", "Unexpected large page in page table");
        return (uint64_t*)phys_to_hhdm(entry & 0x000FFFFFFFFFF000ULL);
    }
    uint64_t new_phys = alloc_table_page();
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
    uint64_t *pd  = get_or_create(pdp, pdpi, mid);
    uint64_t *pt  = get_or_create(pd, pdi, mid);
    pt[pti] = (phys & 0x000FFFFFFFFFF000ULL) | flags | PTE_PRESENT;
    invlpg(virt);
    return 0;
}

int vmm_map_page_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    return map_in(pml4_phys, virt, phys, flags);
}

void vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags) {
    map_in(kernel_pml4_phys, virt, phys, flags);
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
        uint64_t *pd  = get_or_create(pdp, pdpi, PTE_WRITABLE);
        pd[pdi] = phys | flags | PTE_PRESENT | PTE_WRITABLE | PTE_PS;
    }
}

void vmm_init(boot_info_t *bi) {
    g_hhdm = bi->hhdm_offset;

    kernel_pml4_phys = pmm_alloc_page();
    if (!kernel_pml4_phys) kpanic("vmm", "Failed to allocate PML4");
    kernel_pml4 = (uint64_t*)phys_to_hhdm(kernel_pml4_phys);
    kmemset(kernel_pml4, 0, PAGE_SIZE);

    /* HHDM and identity mappings for the first 4 GiB (framebuffer included). */
    map_2mib_range(g_hhdm, 0x100000000ULL, PTE_NX);
    map_2mib_range(0, 0x100000000ULL, PTE_NX);

    /* A framebuffer BAR can live above 4 GiB (64-bit BARs, common on real
     * hardware at high resolutions). Map the part the HHDM does not cover. */
    if (bi->fb.base && bi->fb.size) {
        uint64_t start = bi->fb.base + bi->hhdm_offset;
        uint64_t end = start + bi->fb.size;
        uint64_t hhdm_end = bi->hhdm_offset + 0x100000000ULL;
        if (end > hhdm_end) {
            uint64_t virt = start > hhdm_end ? start : hhdm_end;
            virt &= ~0xFFFULL;
            for (; virt < end; virt += PAGE_SIZE)
                map_in(kernel_pml4_phys, virt, virt - bi->hhdm_offset, PTE_WRITABLE | PTE_NX);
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
    uint64_t phys = pmm_alloc_page();
    if (!phys) return 0;
    uint64_t *pml4 = (uint64_t*)phys_to_hhdm(phys);
    kmemcpy(pml4, kernel_pml4, PAGE_SIZE);
    return phys;
}

void vmm_destroy_user_pml4(uint64_t pml4_phys) {
    if (!pml4_phys || pml4_phys == kernel_pml4_phys) return;
    pmm_free_page(pml4_phys);
}
