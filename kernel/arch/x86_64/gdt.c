#include "kernel.h"

typedef struct {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  gran;
    uint8_t  base_high;
} __attribute__((packed)) gdt_entry_t;

typedef struct {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  gran;
    uint8_t  base_high;
    uint32_t base_upper;
    uint32_t reserved;
} __attribute__((packed)) tss_entry_t;

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) gdt_ptr_t;

typedef struct {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed)) tss_t;

static struct {
    gdt_entry_t null;
    gdt_entry_t kernel_code;
    gdt_entry_t kernel_data;
    gdt_entry_t user_data;
    gdt_entry_t user_code;
    tss_entry_t tss;
} __attribute__((packed)) gdt;

static tss_t tss;
static uint8_t ist1_stack[16384] __attribute__((aligned(16)));

static void set_gdt_entry(gdt_entry_t *e, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran) {
    e->base_low = base & 0xFFFF;
    e->base_mid = (base >> 16) & 0xFF;
    e->base_high = (base >> 24) & 0xFF;
    e->limit_low = limit & 0xFFFF;
    e->gran = ((limit >> 16) & 0x0F) | (gran & 0xF0);
    e->access = access;
}

static void set_tss_entry(tss_entry_t *e, uint64_t base, uint32_t limit) {
    e->limit_low = limit & 0xFFFF;
    e->base_low = base & 0xFFFF;
    e->base_mid = (base >> 16) & 0xFF;
    e->access = 0x89; /* present, type=available 64-bit TSS */
    e->gran = ((limit >> 16) & 0x0F);
    e->base_high = (base >> 24) & 0xFF;
    e->base_upper = (uint32_t)(base >> 32);
    e->reserved = 0;
}

void gdt_set_kernel_stack(uint64_t rsp0) {
    tss.rsp0 = rsp0;
}

void gdt_init(void) {
    kmemset(&gdt, 0, sizeof(gdt));
    kmemset(&tss, 0, sizeof(tss));

    set_gdt_entry(&gdt.null, 0, 0, 0, 0);
    set_gdt_entry(&gdt.kernel_code, 0, 0xFFFFF, 0x9A, 0xA0); /* 64-bit code */
    set_gdt_entry(&gdt.kernel_data, 0, 0xFFFFF, 0x92, 0xC0);
    set_gdt_entry(&gdt.user_data,   0, 0xFFFFF, 0xF2, 0xC0);
    set_gdt_entry(&gdt.user_code,   0, 0xFFFFF, 0xFA, 0xA0);

    tss.rsp0 = 0; /* set later */
    tss.ist1 = (uint64_t)(uintptr_t)&ist1_stack[sizeof(ist1_stack)];
    tss.iomap_base = sizeof(tss);

    uint64_t tss_base = (uint64_t)(uintptr_t)&tss;
    set_tss_entry(&gdt.tss, tss_base, sizeof(tss) - 1);

    gdt_ptr_t ptr;
    ptr.limit = sizeof(gdt) - 1;
    ptr.base = (uint64_t)(uintptr_t)&gdt;

    __asm__ volatile (
        "lgdt %0\n"
        "pushq $0x08\n"
        "lea 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "mov $0x10, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%ss\n"
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"
        : : "m"(ptr) : "rax", "memory");

    /* load TSS */
    __asm__ volatile ("ltr %0" : : "r"((uint16_t)0x28));
}
