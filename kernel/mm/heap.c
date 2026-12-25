#include "kernel.h"

/* Simple linked-list heap over a virtual region in HHDM-mapped space.
 * We allocate physical pages and use their HHDM addresses for the heap.
 */
typedef struct block_hdr {
    size_t size;
    int free;
    struct block_hdr *next;
} block_hdr_t;

static block_hdr_t *head = NULL;
static size_t heap_total = 0;
static size_t heap_used = 0;
static uint8_t *heap_cur = NULL;
static uint8_t *heap_end = NULL;

#define HEAP_INITIAL_PAGES 256 /* 1 MiB */
#define HEAP_MAX_PAGES     4096 /* 16 MiB */

static int heap_ready = 0;
static uint64_t heap_virt_base = 0;
static uint64_t heap_virt_cur = 0;
static uint64_t heap_virt_limit = 0;

void heap_init(void) {
    /* Use a higher-half heap region within the HHDM-mapped area.
     * vmm_init maps HHDM [g_hhdm, g_hhdm + 4 GiB). Use the top of that
     * range so we don't collide with the kernel's own mappings. */
    heap_virt_base = 0xFFFF800FF0000000ULL; /* ~16 MiB below the 4 GiB HHDM limit */
    heap_virt_cur = heap_virt_base;
    heap_virt_limit = heap_virt_base + (uint64_t)HEAP_MAX_PAGES * PAGE_SIZE;

    if (heap_virt_limit > g_hhdm + 0x100000000ULL) {
        heap_virt_limit = g_hhdm + 0x100000000ULL;
    }

    /* Map initial pages */
    for (size_t i = 0; i < HEAP_INITIAL_PAGES; i++) {
        uint64_t phys = pmm_alloc_page();
        if (!phys) kpanic("heap", "Out of physical memory during heap_init");
        vmm_map_page(heap_virt_cur + i * PAGE_SIZE, phys, PTE_WRITABLE);
    }
    heap_total = HEAP_INITIAL_PAGES * PAGE_SIZE;
    heap_cur = (uint8_t*)heap_virt_base;
    heap_end = heap_cur + heap_total;

    head = (block_hdr_t*)heap_cur;
    head->size = heap_total - sizeof(block_hdr_t);
    head->free = 1;
    head->next = NULL;
    heap_ready = 1;
}

static void heap_expand(size_t need) {
    size_t pages = (need + sizeof(block_hdr_t) + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages < 16) pages = 16;
    uint64_t mapped = heap_virt_base + heap_total;
    for (size_t i = 0; i < pages; i++) {
        if (mapped + PAGE_SIZE > heap_virt_limit) kpanic("heap", "Heap virtual limit reached");
        uint64_t phys = pmm_alloc_page();
        if (!phys) kpanic("heap", "Out of physical memory during heap_expand");
        vmm_map_page(mapped, phys, PTE_WRITABLE);
        mapped += PAGE_SIZE;
        heap_total += PAGE_SIZE;
    }
    /* add new block */
    block_hdr_t *n = (block_hdr_t*)heap_end;
    n->size = (size_t)(mapped - (uint64_t)heap_end) - sizeof(block_hdr_t);
    n->free = 1;
    n->next = NULL;
    /* append */
    block_hdr_t *c = head;
    while (c->next) c = c->next;
    /* merge with previous if free */
    if (c->free) {
        c->size += sizeof(block_hdr_t) + n->size;
    } else {
        c->next = n;
    }
    heap_end = (uint8_t*)mapped;
}

static void split(block_hdr_t *b, size_t size) {
    if (b->size >= size + sizeof(block_hdr_t) + 16) {
        block_hdr_t *n = (block_hdr_t*)((uint8_t*)b + sizeof(block_hdr_t) + size);
        n->size = b->size - size - sizeof(block_hdr_t);
        n->free = 1;
        n->next = b->next;
        b->size = size;
        b->next = n;
    }
}

void *kmalloc(size_t size) {
    if (!heap_ready || size == 0) return NULL;
    size = (size + 7) & ~((size_t)7);
    block_hdr_t *c = head;
    while (c) {
        if (c->free && c->size >= size) {
            split(c, size);
            c->free = 0;
            heap_used += c->size;
            return (void*)((uint8_t*)c + sizeof(block_hdr_t));
        }
        c = c->next;
    }
    heap_expand(size);
    /* retry */
    c = head;
    while (c) {
        if (c->free && c->size >= size) {
            split(c, size);
            c->free = 0;
            heap_used += c->size;
            return (void*)((uint8_t*)c + sizeof(block_hdr_t));
        }
        c = c->next;
    }
    return NULL;
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) kmemset(p, 0, size);
    return p;
}

void kfree(void *ptr) {
    if (!ptr) return;
    block_hdr_t *b = (block_hdr_t*)((uint8_t*)ptr - sizeof(block_hdr_t));
    b->free = 1;
    if (heap_used >= b->size) heap_used -= b->size;
    /* coalesce */
    block_hdr_t *c = head;
    while (c && c->next) {
        if (c->free && c->next->free) {
            c->size += sizeof(block_hdr_t) + c->next->size;
            c->next = c->next->next;
        } else {
            c = c->next;
        }
    }
}

void heap_stats(size_t *used, size_t *total) {
    if (used) *used = heap_used;
    if (total) *total = heap_total;
}
