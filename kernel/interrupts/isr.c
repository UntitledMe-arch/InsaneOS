#include "kernel.h"

typedef struct {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip, cs, rflags, rsp, ss;
} __attribute__((packed)) interrupt_frame_t;

static const char *exc_names[32] = {
    "Divide-by-zero","Debug","NMI","Breakpoint","Overflow","Bound Range","Invalid Opcode",
    "Device Not Available","Double Fault","Coprocessor Segment Overrun","Invalid TSS",
    "Segment Not Present","Stack-Segment Fault","General Protection Fault","Page Fault",
    "Reserved","x87 FP Exception","Alignment Check","Machine Check","SIMD FP Exception",
    "Virtualization","Control Protection","Reserved","Reserved","Reserved","Reserved",
    "Reserved","Reserved","Hypervisor Injection","VMM Communication","Security","Reserved"
};

extern uint64_t scheduler_tick(void *frame);
extern uint64_t scheduler_switch(void *frame);
extern void keyboard_irq_handler(void);
extern uint64_t syscall_dispatch(void *frame);

static volatile uint64_t g_ticks = 0;
static uint32_t g_timer_hz = 100;
uint64_t timer_ticks(void) { return g_ticks; }
uint64_t timer_ms(void) { return g_timer_hz ? g_ticks * 1000 / g_timer_hz : g_ticks; }

static void pic_eoi(int irq) {
    if (irq >= 8) outb(0xA0, 0x20);
    outb(0x20, 0x20);
}

/* ---- IRQ handler registration ---- */

typedef struct {
    irq_handler_t handler;
    void *ctx;
    const char *name;
    bool registered;
} irq_handler_slot_t;

static irq_handler_slot_t irq_handlers[16][IRQ_MAX_HANDLERS];

int irq_register_handler(int irq, irq_handler_t handler, void *ctx, const char *name) {
    if (irq < 0 || irq > 15 || !handler) return -1;
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
        if (!irq_handlers[irq][i].registered) {
            irq_handlers[irq][i].handler = handler;
            irq_handlers[irq][i].ctx = ctx;
            irq_handlers[irq][i].name = name;
            irq_handlers[irq][i].registered = true;
            return 0;
        }
    }
    return -2; /* no free slot */
}

void irq_unregister_handler(int irq) {
    if (irq < 0 || irq > 15) return;
    for (int i = 0; i < IRQ_MAX_HANDLERS; i++)
        irq_handlers[irq][i].registered = false;
}

void irq_enable(int irq) {
    if (irq < 0 || irq > 15) return;
    uint16_t port = (irq < 8) ? 0x21 : 0xA1;
    uint8_t bit = 1 << (irq & 7);
    uint8_t mask = inb(port);
    mask &= ~bit;
    outb(port, mask);
}

void irq_disable(int irq) {
    if (irq < 0 || irq > 15) return;
    uint16_t port = (irq < 8) ? 0x21 : 0xA1;
    uint8_t bit = 1 << (irq & 7);
    uint8_t mask = inb(port);
    mask |= bit;
    outb(port, mask);
}

void irq_enable_all(void) {
    outb(0x21, 0x00);
    outb(0xA1, 0x00);
}

void pic_init(void) {
    /* remap PIC to 32..47 */
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20); /* master offset 32 */
    outb(0xA1, 0x28); /* slave offset 40 */
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    outb(0x21, 0x01);
    outb(0xA1, 0x01);
    /* mask all, unmask as needed */
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
}

void pit_init(uint32_t hz) {
    if (hz == 0) hz = 100;
    g_timer_hz = hz;
    uint32_t divisor = 1193182 / hz;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));
    /* unmask IRQ0 */
    uint8_t mask = inb(0x21);
    mask &= ~(1 << 0);
    outb(0x21, mask);
}

void timer_sleep_ms(uint64_t ms) {
    uint64_t target = g_ticks + (ms / 10) + 1;
    while (g_ticks < target) {
        __asm__ volatile("hlt");
    }
}

static void dump_frame(interrupt_frame_t *f) {
    kprintf("  RIP=%p CS=%p RFLAGS=%p\n", (void*)f->rip, (void*)f->cs, (void*)f->rflags);
    kprintf("  RSP=%p SS=%p ERR=%p\n", (void*)f->rsp, (void*)f->ss, (void*)f->error_code);
    kprintf("  RAX=%p RBX=%p RCX=%p RDX=%p\n", (void*)f->rax,(void*)f->rbx,(void*)f->rcx,(void*)f->rdx);
    kprintf("  RSI=%p RDI=%p RBP=%p\n", (void*)f->rsi,(void*)f->rdi,(void*)f->rbp);
    kprintf("  R8=%p R9=%p R10=%p R11=%p\n",(void*)f->r8,(void*)f->r9,(void*)f->r10,(void*)f->r11);
    if (f->vector == 14) {
        kprintf("  CR2=%p\n", (void*)read_cr2());
    }
}

interrupt_frame_t *isr_dispatch(interrupt_frame_t *frame) {
    uint64_t vec = frame->vector;

    if (vec < 32) {
        /* User-mode faults terminate the offending process; kernel faults halt. */
        if ((frame->cs & 3) == 3) {
            return (interrupt_frame_t*)proc_handle_user_fault((uint64_t)(uintptr_t)frame, vec);
        }
        kprintf("\n[Kernel] EXCEPTION: %s (#%u)\n", exc_names[vec], (unsigned)vec);
        dump_frame(frame);
        kpanic_frame("exception", frame->rip, vec == 14 ? read_cr2() : 0,
                     "%s (#%u)", exc_names[vec], (unsigned)vec);
        return frame;
    }

    if (vec == 32) {
        g_ticks++;
        pic_eoi(0);
        return (interrupt_frame_t*)scheduler_tick(frame);
    }
    if (vec == 33) {
        keyboard_irq_handler();
        pic_eoi(1);
        return frame;
    }

    if (vec >= 32 && vec < 48) {
        int irq = (int)vec - 32;
        /* Call any registered handler(s) for this IRQ. */
        for (int i = 0; i < IRQ_MAX_HANDLERS; i++) {
            if (irq_handlers[irq][i].registered && irq_handlers[irq][i].handler)
                irq_handlers[irq][i].handler(irq_handlers[irq][i].ctx);
        }
        pic_eoi(irq);
        return frame;
    }

    if (vec == 0x80) {
        uint64_t new_rsp = syscall_dispatch(frame);
        return (interrupt_frame_t*)(new_rsp ? new_rsp : (uint64_t)(uintptr_t)frame);
    }
    if (vec == 0x81) {
        return (interrupt_frame_t*)scheduler_switch(frame);
    }

    return frame;
}
