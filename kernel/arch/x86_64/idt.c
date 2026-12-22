#include "kernel.h"

typedef struct {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed)) idt_entry_t;

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) idt_ptr_t;

static idt_entry_t idt[256];
static idt_ptr_t idt_ptr;

extern void *isr_stub_table[];

static void idt_set_gate(int n, uint64_t handler, uint8_t type_attr, uint8_t ist) {
    idt[n].offset_low = handler & 0xFFFF;
    idt[n].selector = 0x08;
    idt[n].ist = ist;
    idt[n].type_attr = type_attr;
    idt[n].offset_mid = (handler >> 16) & 0xFFFF;
    idt[n].offset_high = (uint32_t)(handler >> 32);
    idt[n].zero = 0;
}

void idt_load(void) {
    __asm__ volatile ("lidt %0" : : "m"(idt_ptr));
}

void idt_init(void) {
    kmemset(&idt, 0, sizeof(idt));
    for (int i = 0; i < 256; i++) {
        uint64_t h = (uint64_t)(uintptr_t)isr_stub_table[i];
        if (h) {
            uint8_t ist = (i == 8 || i == 18) ? 1 : 0; /* DF, MC use IST1 */
            idt_set_gate(i, h, 0x8E, ist); /* present, ring0, interrupt gate */
        }
    }
    /* syscall int 0x80 (DPL=3) */
    if (isr_stub_table[0x80]) {
        idt_set_gate(0x80, (uint64_t)(uintptr_t)isr_stub_table[0x80], 0xEE, 0);
    }

    idt_ptr.limit = sizeof(idt) - 1;
    idt_ptr.base = (uint64_t)(uintptr_t)&idt;
    idt_load();
}
