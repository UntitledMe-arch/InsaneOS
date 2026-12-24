#include "kernel.h"

extern void gdt_set_kernel_stack(uint64_t rsp0);

typedef struct {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip, cs, rflags, rsp, ss;
} __attribute__((packed)) interrupt_frame_t;

typedef enum {
    PROC_UNUSED = 0,
    PROC_READY = 1,
    PROC_RUNNING = 2,
    PROC_BLOCKED = 3,
    PROC_ZOMBIE = 4
} proc_state_t;

#ifdef CONFIG_MAX_PROCS
#define MAX_PROCS CONFIG_MAX_PROCS
#else
#define MAX_PROCS 16
#endif
#define KSTACK_SIZE 16384
#define USER_CS 0x23
#define USER_SS 0x1B

typedef struct process {
    int pid;
    int ppid;
    proc_state_t state;
    int exit_code;
    char name[32];
    uint8_t *kernel_stack;
    uint64_t kernel_stack_top;
    uint64_t rsp;              /* saved stack pointer into the interrupt frame */
    uint64_t cr3;
    uint64_t pml4;
    user_pages_t pages;        /* physical pages owned by this process */
    int is_user;
    struct process *next;
} process_t;

static process_t procs[MAX_PROCS];
static process_t *current = NULL;
static process_t *ready_queue = NULL;
static int next_pid = 0;
static int scheduler_ready = 0;

static process_t *alloc_proc(void) {
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].state == PROC_UNUSED) return &procs[i];
    return NULL;
}

void proc_init(void) {
    kmemset(procs, 0, sizeof(procs));
    current = NULL;
    ready_queue = NULL;
    next_pid = 0;
    scheduler_ready = 0;
}

static void rq_push(process_t *p) {
    p->next = NULL;
    if (!ready_queue) { ready_queue = p; return; }
    process_t *c = ready_queue;
    while (c->next) c = c->next;
    c->next = p;
}

static process_t *rq_pop(void) {
    if (!ready_queue) return NULL;
    process_t *p = ready_queue;
    ready_queue = p->next;
    p->next = NULL;
    return p;
}

int proc_getpid(void) { return current ? current->pid : -1; }

int proc_list(sys_procinfo_t *out, int max) {
    int n = 0;
    if (!out) return 0;
    for (int i = 0; i < MAX_PROCS && n < max; i++) {
        if (procs[i].state == PROC_UNUSED) continue;
        out[n].pid = procs[i].pid;
        out[n].ppid = procs[i].ppid;
        out[n].state = (int)procs[i].state;
        kstrncpy(out[n].name, procs[i].name, sizeof(out[n].name));
        n++;
    }
    return n;
}

static void free_process_resources(process_t *p) {
    if (!p) return;
    for (int i = 0; i < p->pages.count; i++) pmm_free_page(p->pages.phys[i]);
    p->pages.count = 0;
    if (p->pml4 && p->pml4 != vmm_kernel_cr3()) pmm_free_page(p->pml4);
    p->pml4 = 0;
    if (p->kernel_stack) kfree(p->kernel_stack);
    p->kernel_stack = NULL;
    p->kernel_stack_top = 0;
}

static interrupt_frame_t *make_frame(process_t *p, uint64_t entry,
                                     uint64_t user_rsp, int is_user) {
    uint8_t *sp = (uint8_t*)p->kernel_stack_top;
    sp -= sizeof(interrupt_frame_t);
    interrupt_frame_t *f = (interrupt_frame_t*)sp;
    kmemset(f, 0, sizeof(*f));
    f->rip = entry;
    f->cs = is_user ? USER_CS : 0x08;
    f->rflags = 0x202;
    f->rsp = is_user ? user_rsp : p->kernel_stack_top;
    f->ss = is_user ? USER_SS : 0x10;
    p->rsp = (uint64_t)(uintptr_t)f;
    return f;
}

extern void kernel_thread_entry(void);

int proc_spawn_kernel(const char *name, kthread_fn fn, void *arg) {
    process_t *p = alloc_proc();
    if (!p) return -1;
    p->pid = next_pid++;
    p->ppid = proc_getpid();
    p->state = PROC_READY;
    p->exit_code = 0;
    kstrncpy(p->name, name, sizeof(p->name));
    p->is_user = 0;
    p->cr3 = vmm_kernel_cr3();
    p->pml4 = 0;
    p->pages.count = 0;
    p->kernel_stack = (uint8_t*)kmalloc(KSTACK_SIZE);
    if (!p->kernel_stack) { p->state = PROC_UNUSED; return -1; }
    kmemset(p->kernel_stack, 0, KSTACK_SIZE);
    p->kernel_stack_top = (uint64_t)(uintptr_t)p->kernel_stack + KSTACK_SIZE;
    interrupt_frame_t *f = make_frame(p, (uint64_t)(uintptr_t)kernel_thread_entry, 0, 0);
    f->rdi = (uint64_t)(uintptr_t)fn;
    f->rsi = (uint64_t)(uintptr_t)arg;
    rq_push(p);
    return p->pid;
}

int proc_spawn_user_elf(const char *name, const uint8_t *elf, size_t size) {
    process_t *p = alloc_proc();
    if (!p) return -1;
    p->pid = next_pid++;
    p->ppid = proc_getpid();
    p->state = PROC_READY;
    p->exit_code = 0;
    kstrncpy(p->name, name, sizeof(p->name));
    p->is_user = 1;
    p->pages.count = 0;

    p->pml4 = vmm_create_user_pml4();
    if (!p->pml4) { p->state = PROC_UNUSED; p->pid = --next_pid; return -2; }
    p->cr3 = p->pml4;

    uint64_t entry = 0, stack = 0;
    int r = elf64_load_user(elf, size, p->pml4, &p->pages, &entry, &stack);
    if (r != 0) {
        free_process_resources(p);
        p->state = PROC_UNUSED;
        p->pid = --next_pid;
        return -3;
    }

    p->kernel_stack = (uint8_t*)kmalloc(KSTACK_SIZE);
    if (!p->kernel_stack) {
        free_process_resources(p);
        p->state = PROC_UNUSED;
        p->pid = --next_pid;
        return -4;
    }
    kmemset(p->kernel_stack, 0, KSTACK_SIZE);
    p->kernel_stack_top = (uint64_t)(uintptr_t)p->kernel_stack + KSTACK_SIZE;
    make_frame(p, entry, stack, 1);
    rq_push(p);
    return p->pid;
}

static void idle_loop(void) {
    for (;;) __asm__ volatile("hlt");
}

/* PID 0 is the kernel idle context. Build a real kernel interrupt frame so
 * the scheduler can resume it after any other process is preempted. */
void scheduler_init(void) {
    process_t *idle = alloc_proc();
    if (!idle) kpanic("scheduler", "No process slot for idle task");
    idle->pid = 0;
    idle->ppid = 0;
    idle->state = PROC_RUNNING;
    idle->exit_code = 0;
    kstrncpy(idle->name, "idle", sizeof(idle->name));
    idle->is_user = 0;
    idle->cr3 = vmm_kernel_cr3();
    idle->pml4 = 0;
    idle->pages.count = 0;
    idle->kernel_stack = NULL;

    /* Leave 4 KiB of headroom so the rest of stage 2 cannot overwrite the
     * frame we build for the idle task. */
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    idle->kernel_stack_top = ALIGN_DOWN(rsp - 4096, 16);
    interrupt_frame_t *f = make_frame(idle, (uint64_t)(uintptr_t)idle_loop, 0, 0);
    f->rip = (uint64_t)(uintptr_t)idle_loop;
    f->rsp = idle->kernel_stack_top;

    current = idle;
    next_pid = 1;
    gdt_set_kernel_stack(idle->kernel_stack_top);
    scheduler_ready = 1;
}

void scheduler_start(void) { /* timer interrupts drive the scheduler */ }

void yield(void) { __asm__ volatile("int $0x20"); }

void proc_exit(int code) {
    if (!current || current->pid == 0) return;
    current->exit_code = code;
    current->state = PROC_ZOMBIE;
}

int proc_waitpid(int pid, int *status) {
    if (!current) return -1;
    for (int i = 0; i < MAX_PROCS; i++) {
        process_t *p = &procs[i];
        if (p->state != PROC_ZOMBIE || p->ppid != current->pid) continue;
        if (pid >= 0 && p->pid != pid) continue;
        int ret = p->pid;
        if (status) *status = p->exit_code;
        free_process_resources(p);
        kmemset(p, 0, sizeof(*p));
        return ret;
    }
    return -1;
}

uint64_t scheduler_tick(void *void_frame) {
    interrupt_frame_t *frame = (interrupt_frame_t*)void_frame;
    if (!scheduler_ready || !current) return (uint64_t)(uintptr_t)frame;

    current->rsp = (uint64_t)(uintptr_t)frame;
    if (current->state == PROC_RUNNING) current->state = PROC_READY;
    if (current->state == PROC_READY && current->pid != 0) rq_push(current);

    process_t *next = rq_pop();
    while (next && next->state == PROC_ZOMBIE) next = rq_pop();
    if (!next) {
        for (int i = 0; i < MAX_PROCS; i++) {
            if (procs[i].pid == 0 && procs[i].state != PROC_UNUSED) { next = &procs[i]; break; }
        }
    }
    if (!next) next = current;

    current = next;
    current->state = PROC_RUNNING;
    if (current->cr3 && current->cr3 != read_cr3()) write_cr3(current->cr3);
    if (current->kernel_stack_top) gdt_set_kernel_stack(current->kernel_stack_top);
    return current->rsp ? current->rsp : (uint64_t)(uintptr_t)frame;
}

uint64_t proc_handle_user_fault(uint64_t void_frame, uint64_t vector) {
    interrupt_frame_t *f = (interrupt_frame_t*)(uintptr_t)void_frame;
    if (current && current->is_user) {
        kprintf("[Kernel] User process '%s' faulted (vector %u, RIP %p)\n",
                current->name, (unsigned)vector, (void*)(uintptr_t)f->rip);
        proc_exit(-1);
        return scheduler_tick(f);
    }
    return void_frame;
}
