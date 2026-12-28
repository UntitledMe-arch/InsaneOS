#include "kernel.h"

/*
 * Kernel heap backed by pages mapped at the top of the HHDM virtual range.
 *
 * Blocks live in a doubly-linked physical list (prev/next) and a segregated
 * free list (fprev/fnext).  Freeing a block coalesces with its immediate
 * physical neighbours in O(1) time; allocations search size-class bins
 * instead of walking every block in the heap.
 */
#define HEAP_ALIGN        16u
#define HEAP_MIN_PAYLOAD  16u
#define HEAP_BLOCK_MAGIC  0x48454150u /* "HEAP" */
#define HEAP_STATE_FREE   0u
#define HEAP_STATE_USED   1u
#define HEAP_INITIAL_PAGES 256  /* 1 MiB */
#define HEAP_MAX_PAGES     4096 /* 16 MiB */

typedef struct heap_block {
    uint32_t magic;
    uint32_t state;
    size_t size;                 /* usable payload bytes */
    struct heap_block *prev;     /* physically previous block */
    struct heap_block *next;     /* physically next block */
    struct heap_block *fprev;    /* previous block in free bin */
    struct heap_block *fnext;    /* next block in free bin */
} __attribute__((aligned(HEAP_ALIGN))) heap_block_t;

_Static_assert(sizeof(heap_block_t) % HEAP_ALIGN == 0,
               "heap header must preserve payload alignment");

#define HEAP_NBINS 48
static heap_block_t *free_bins[HEAP_NBINS];

static heap_block_t *head = NULL;
static heap_block_t *tail = NULL;
static size_t heap_total = 0;
static size_t heap_used = 0;
static uint8_t *heap_end = NULL;

static int heap_ready = 0;
static uint64_t heap_virt_base = 0;
static uint64_t heap_virt_limit = 0;

static inline unsigned heap_msb(uint64_t v) {
    unsigned n = 0;
    while (v >>= 1) n++;
    return n;
}

/* Map a payload size to a monotonically increasing size class. */
static unsigned heap_bin_index(size_t size) {
    if (size <= 256) {
        if (size < HEAP_MIN_PAYLOAD) size = HEAP_MIN_PAYLOAD;
        return (unsigned)((size - 1) / HEAP_ALIGN); /* 0..15 */
    }
    /* Two bins per power of two: 257..384, 385..512, ..., up to 16 MiB. */
    uint64_t v = (uint64_t)size - 1;
    unsigned bits = heap_msb(v) + 1; /* ceil(log2(size)) */
    if (bits < 9 || bits > 24) return HEAP_NBINS;
    uint64_t half = 1ULL << (bits - 2);
    uint64_t split = (1ULL << (bits - 1)) + half;
    unsigned sub = ((uint64_t)size > split) ? 1u : 0u;
    return 16u + (bits - 9u) * 2u + sub;
}

static void free_list_insert(heap_block_t *b) {
    unsigned idx = heap_bin_index(b->size);
    if (idx >= HEAP_NBINS) return;
    b->fprev = NULL;
    b->fnext = free_bins[idx];
    if (b->fnext) b->fnext->fprev = b;
    free_bins[idx] = b;
}

static void free_list_remove(heap_block_t *b, unsigned idx) {
    if (idx >= HEAP_NBINS) return;
    if (b->fprev) b->fprev->fnext = b->fnext;
    else if (free_bins[idx] == b) free_bins[idx] = b->fnext;
    if (b->fnext) b->fnext->fprev = b->fprev;
    b->fprev = NULL;
    b->fnext = NULL;
}

static heap_block_t *find_fit(size_t size, unsigned *out_bin) {
    unsigned idx = heap_bin_index(size);
    if (idx >= HEAP_NBINS) return NULL;
    for (unsigned i = idx; i < HEAP_NBINS; i++) {
        for (heap_block_t *b = free_bins[i]; b; b = b->fnext) {
            if (b->size >= size) {
                if (out_bin) *out_bin = i;
                return b;
            }
        }
    }
    return NULL;
}

static void invalidate_block(heap_block_t *b) {
    b->magic = 0;
    b->state = 0;
    b->size = 0;
    b->prev = NULL;
    b->next = NULL;
    b->fprev = NULL;
    b->fnext = NULL;
}

static void heap_unmap_rollback(uint64_t start, size_t pages) {
    while (pages) {
        pages--;
        uint64_t virt = start + (uint64_t)pages * PAGE_SIZE;
        uint64_t phys = vmm_virt_to_phys(virt);
        vmm_unmap_page(virt);
        if (phys) pmm_free_page(phys);
    }
}

void heap_init(void) {
    uint64_t hhdm_size = vmm_hhdm_size();
    const uint64_t max_bytes = (uint64_t)HEAP_MAX_PAGES * PAGE_SIZE;
    if (hhdm_size < max_bytes || g_hhdm + hhdm_size < g_hhdm)
        kpanic("heap", "HHDM region too small for heap");

    uint64_t hhdm_end = g_hhdm + hhdm_size;
    heap_virt_base = hhdm_end - max_bytes;
    heap_virt_limit = hhdm_end;
    heap_ready = 0;
    heap_total = 0;
    heap_used = 0;
    head = tail = NULL;
    heap_end = NULL;
    kmemset(free_bins, 0, sizeof(free_bins));

    size_t mapped = 0;
    for (size_t i = 0; i < HEAP_INITIAL_PAGES; i++) {
        uint64_t virt = heap_virt_base + (uint64_t)i * PAGE_SIZE;
        uint64_t phys = pmm_alloc_page();
        if (!phys) {
            heap_unmap_rollback(heap_virt_base, mapped);
            kpanic("heap", "Out of physical memory during heap_init");
        }
        if (vmm_map_page(virt, phys, PTE_WRITABLE) != 0) {
            pmm_free_page(phys);
            heap_unmap_rollback(heap_virt_base, mapped);
            kpanic("heap", "Failed to map heap pages");
        }
        mapped++;
    }

    heap_total = (size_t)HEAP_INITIAL_PAGES * PAGE_SIZE;
    heap_end = (uint8_t*)heap_virt_base + heap_total;

    head = (heap_block_t*)heap_virt_base;
    head->magic = HEAP_BLOCK_MAGIC;
    head->state = HEAP_STATE_FREE;
    head->size = heap_total - sizeof(heap_block_t);
    head->prev = NULL;
    head->next = NULL;
    head->fprev = NULL;
    head->fnext = NULL;
    tail = head;
    free_list_insert(head);
    heap_ready = 1;
}

static int heap_expand(size_t need) {
    if (!heap_ready) return -1;
    if (need > (size_t)HEAP_MAX_PAGES * PAGE_SIZE - sizeof(heap_block_t))
        return -1;

    size_t bytes = need + sizeof(heap_block_t);
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages < 16) pages = 16;

    uint64_t mapped_start = heap_virt_base + heap_total;
    uint64_t max_mapped = (uint64_t)heap_virt_limit - mapped_start;
    if ((uint64_t)pages * PAGE_SIZE > max_mapped) return -1;

    size_t done = 0;
    for (; done < pages; done++) {
        uint64_t virt = mapped_start + (uint64_t)done * PAGE_SIZE;
        uint64_t phys = pmm_alloc_page();
        if (!phys) goto fail;
        if (vmm_map_page(virt, phys, PTE_WRITABLE) != 0) {
            pmm_free_page(phys);
            goto fail;
        }
    }

    size_t added = pages * PAGE_SIZE;
    heap_block_t *n = (heap_block_t*)heap_end;
    n->magic = HEAP_BLOCK_MAGIC;
    n->state = HEAP_STATE_FREE;
    n->size = added - sizeof(heap_block_t);
    n->prev = tail;
    n->next = NULL;
    n->fprev = NULL;
    n->fnext = NULL;

    if (tail && tail->state == HEAP_STATE_FREE) {
        free_list_remove(tail, heap_bin_index(tail->size));
        tail->size += sizeof(heap_block_t) + n->size;
        tail->next = NULL;
        invalidate_block(n);
        free_list_insert(tail);
    } else {
        if (tail) tail->next = n;
        else head = n;
        tail = n;
        free_list_insert(n);
    }

    heap_total += added;
    heap_end += added;
    return 0;

fail:
    heap_unmap_rollback(mapped_start, done);
    return -1;
}

static void split_block(heap_block_t *b, size_t size) {
    if (b->size < size + sizeof(heap_block_t) + HEAP_MIN_PAYLOAD) return;

    heap_block_t *n = (heap_block_t*)((uint8_t*)b + sizeof(heap_block_t) + size);
    n->magic = HEAP_BLOCK_MAGIC;
    n->state = HEAP_STATE_FREE;
    n->size = b->size - size - sizeof(heap_block_t);
    n->prev = b;
    n->next = b->next;
    n->fprev = NULL;
    n->fnext = NULL;
    if (b->next) b->next->prev = n;
    else tail = n;
    b->next = n;
    b->size = size;
    free_list_insert(n);
}

void *kmalloc(size_t size) {
    if (!heap_ready || size == 0) return NULL;
    if (size > (size_t)-1 - (HEAP_ALIGN - 1)) return NULL;
    size = (size + (HEAP_ALIGN - 1)) & ~(size_t)(HEAP_ALIGN - 1);
    if (size < HEAP_MIN_PAYLOAD) size = HEAP_MIN_PAYLOAD;
    if (size > (size_t)HEAP_MAX_PAGES * PAGE_SIZE - sizeof(heap_block_t))
        return NULL;

    unsigned idx = 0;
    heap_block_t *b = find_fit(size, &idx);
    if (!b) {
        if (heap_expand(size) != 0) return NULL;
        b = find_fit(size, &idx);
        if (!b) return NULL;
    }

    free_list_remove(b, idx);
    split_block(b, size);
    b->state = HEAP_STATE_USED;
    b->magic = HEAP_BLOCK_MAGIC;
    b->fprev = NULL;
    b->fnext = NULL;
    heap_used += b->size;
    return (void*)((uint8_t*)b + sizeof(heap_block_t));
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) kmemset(p, 0, size);
    return p;
}

void kfree(void *ptr) {
    if (!heap_ready || !ptr) return;

    uintptr_t base = (uintptr_t)heap_virt_base;
    uintptr_t end = base + heap_total;
    uintptr_t payload = (uintptr_t)ptr;
    if ((payload & (HEAP_ALIGN - 1)) != 0) return;
    if (payload < base + sizeof(heap_block_t) || payload >= end) return;

    heap_block_t *b = (heap_block_t*)(payload - sizeof(heap_block_t));
    uintptr_t bp = (uintptr_t)b;
    if (bp < base || (uintptr_t)sizeof(heap_block_t) > end - bp) return;
    if (b->magic != HEAP_BLOCK_MAGIC || b->state != HEAP_STATE_USED) return;
    if (b->size < HEAP_MIN_PAYLOAD || b->size > end - payload) return;
    if ((b->size & (HEAP_ALIGN - 1)) != 0) return;
    if (b->fprev || b->fnext) return;

    if (b->prev) {
        uintptr_t pp = (uintptr_t)b->prev;
        if (pp < base || pp >= bp || (pp & (HEAP_ALIGN - 1)) != 0) return;
        if (b->prev->magic != HEAP_BLOCK_MAGIC) return;
        if (b->prev->next != b) return;
        if (b->prev->size > bp - pp - sizeof(heap_block_t)) return;
        if (pp + sizeof(heap_block_t) + b->prev->size != bp) return;
    }
    if (b->next) {
        uintptr_t np = (uintptr_t)b->next;
        if (np <= bp || np >= end || (np & (HEAP_ALIGN - 1)) != 0) return;
        if (np != payload + b->size) return;
        if (b->next->magic != HEAP_BLOCK_MAGIC) return;
        if (b->next->prev != b) return;
    }

    b->state = HEAP_STATE_FREE;
    if (heap_used >= b->size) heap_used -= b->size;
    else heap_used = 0;

    /* Coalesce with physical neighbours in O(1). */
    if (b->prev && b->prev->state == HEAP_STATE_FREE) {
        heap_block_t *p = b->prev;
        free_list_remove(p, heap_bin_index(p->size));
        p->size += sizeof(heap_block_t) + b->size;
        p->next = b->next;
        if (p->next) p->next->prev = p;
        else tail = p;
        invalidate_block(b);
        b = p;
    }
    if (b->next && b->next->state == HEAP_STATE_FREE) {
        heap_block_t *n = b->next;
        free_list_remove(n, heap_bin_index(n->size));
        b->size += sizeof(heap_block_t) + n->size;
        b->next = n->next;
        if (b->next) b->next->prev = b;
        else tail = b;
        invalidate_block(n);
    }
    free_list_insert(b);
}

void heap_stats(size_t *used, size_t *total) {
    if (used) *used = heap_used;
    if (total) *total = heap_total;
}
