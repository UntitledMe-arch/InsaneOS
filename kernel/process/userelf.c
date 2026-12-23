#include "kernel.h"
#include "elf64.h"

/*
 * Load a static ELF64 executable into a fresh user address space.
 * Every physical page used (including page tables) is recorded so the
 * process can release all of its resources on exit.
 */
#define USER_STACK_PAGES 16

static void track_page(uint64_t phys, void *ctx) {
    user_pages_t *pages = (user_pages_t*)ctx;
    if (!pages || !phys) return;
    if (pages->count < USER_MAX_PAGES) pages->phys[pages->count++] = phys;
}

static int map_user_page(uint64_t pml4, uint64_t vaddr, uint64_t flags,
                         user_pages_t *pages) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) return -1;
    track_page(phys, pages);
    vmm_set_alloc_hook(track_page, pages);
    int r = vmm_map_page_in(pml4, vaddr, phys, flags);
    vmm_set_alloc_hook(NULL, NULL);
    return r;
}

int elf64_load_user(const uint8_t *elf, size_t size, uint64_t pml4,
                    user_pages_t *pages, uint64_t *out_entry, uint64_t *out_stack) {
    if (!elf || !pages || !out_entry || !out_stack || !pml4) return -1;
    if (size < sizeof(elf64_ehdr_t)) return -2;

    const elf64_ehdr_t *eh = (const elf64_ehdr_t*)elf;
    if (kmemcmp(eh->e_ident, "\x7f" "ELF", 4) != 0) return -3;
    if (eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB) return -4;
    if (eh->e_machine != EM_X86_64 || eh->e_version != EV_CURRENT) return -5;
    if (eh->e_phnum == 0 || eh->e_phentsize != sizeof(elf64_phdr_t)) return -6;
    if (eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(elf64_phdr_t) > size) return -7;

    const elf64_phdr_t *ph = (const elf64_phdr_t*)(elf + eh->e_phoff);
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const elf64_phdr_t *seg = &ph[i];
        if (seg->p_type != PT_LOAD) continue;
        if (seg->p_filesz > seg->p_memsz || seg->p_memsz == 0) return -8;
        if (seg->p_vaddr < USER_ELF_BASE ||
            seg->p_vaddr + seg->p_memsz >= USER_STACK_TOP) return -9;
        if (seg->p_offset + seg->p_filesz > size) return -10;

        uint64_t start = ALIGN_DOWN(seg->p_vaddr, PAGE_SIZE);
        uint64_t end = ALIGN_UP(seg->p_vaddr + seg->p_memsz, PAGE_SIZE);
        uint64_t flags = PTE_PRESENT | PTE_WRITABLE | PTE_USER;
        if (!(seg->p_flags & PF_X)) flags |= PTE_NX;

        for (uint64_t page = start; page < end; page += PAGE_SIZE) {
            uint64_t phys = pmm_alloc_page();
            if (!phys) return -11;
            track_page(phys, pages);
            vmm_set_alloc_hook(track_page, pages);
            int r = vmm_map_page_in(pml4, page, phys, flags);
            vmm_set_alloc_hook(NULL, NULL);
            if (r != 0) return -12;

            uint64_t seg_off = page > seg->p_vaddr ? page - seg->p_vaddr : 0;
            uint64_t dst_off = page > seg->p_vaddr ? 0 : seg->p_vaddr - page;
            uint64_t remaining = seg->p_filesz > seg_off ? seg->p_filesz - seg_off : 0;
            uint64_t n = PAGE_SIZE - dst_off;
            if (n > remaining) n = remaining;
            if (n) {
                uint8_t *dst = (uint8_t*)phys_to_hhdm(phys) + dst_off;
                kmemcpy(dst, elf + seg->p_offset + seg_off, (size_t)n);
            }
        }
    }

    /* User stack grows down; map a fixed number of pages below the top. */
    uint64_t stack_low = USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE;
    for (uint64_t page = stack_low; page < USER_STACK_TOP; page += PAGE_SIZE) {
        if (map_user_page(pml4, page, PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX, pages) != 0)
            return -13;
    }

    *out_entry = eh->e_entry;
    /*
     * The SysV ABI expects rsp % 16 == 8 at function entry (as if a return
     * address had been pushed). _start is entered by iretq, so leave that
     * slot: otherwise aligned SSE spills (movaps) fault with #GP.
     */
    *out_stack = ALIGN_DOWN(USER_STACK_TOP - 16, 16) - 8;
    return 0;
}
