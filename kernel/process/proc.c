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
#define MAX_PROCS 64
#endif
#if MAX_PROCS < 4
#undef MAX_PROCS
#define MAX_PROCS 4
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
    int in_rq;                 /* currently linked into the ready queue */
    int zombie_ready;          /* fully switched out; safe to reap */
    uint32_t uid;
    uint32_t caps;
    int block_reason;          /* PROC_BLOCK_* while blocked */
    uint64_t deadline;         /* wake time (ms) for PROC_BLOCK_SLEEP */
    int wait_pid;              /* target pid (or -1) for PROC_BLOCK_WAIT */
    struct process *next;
} process_t;

static process_t *procs = NULL;
static int max_procs = 0;
static process_t *current = NULL;
static process_t *ready_queue = NULL;
static int next_pid = 0;
static int scheduler_ready = 0;

static process_t *alloc_proc(void) {
    if (!procs) return NULL;
    for (int i = 0; i < max_procs; i++) {
        if (procs[i].state == PROC_UNUSED) {
            kmemset(&procs[i], 0, sizeof(procs[i]));
            return &procs[i];
        }
    }
    return NULL;
}

void proc_init(void) {
    max_procs = MAX_PROCS;
    if (max_procs > 256) max_procs = 256;
    procs = (process_t*)kmalloc((size_t)max_procs * sizeof(process_t));
    if (!procs) kpanic("process", "Failed to allocate process table");
    kmemset(procs, 0, (size_t)max_procs * sizeof(process_t));
    current = NULL;
    ready_queue = NULL;
    next_pid = 0;
    scheduler_ready = 0;
}

static void rq_push(process_t *p) {
    if (!p || p->in_rq || p->state != PROC_READY) return;
    p->next = NULL;
    p->in_rq = 1;
    if (!ready_queue) { ready_queue = p; return; }
    process_t *c = ready_queue;
    while (c->next) c = c->next;
    c->next = p;
}

static process_t *rq_pop(void) {
    while (ready_queue) {
        process_t *p = ready_queue;
        ready_queue = p->next;
        p->next = NULL;
        p->in_rq = 0;
        if (p->state == PROC_READY) return p;
    }
    return NULL;
}

int proc_getpid(void) { return current ? current->pid : -1; }
uint32_t proc_getuid(void) { return current ? current->uid : 0; }
uint32_t proc_getcaps(void) { return current ? current->caps : 0; }

int proc_has_cap(uint32_t cap) {
    if (!current) return 0;
    if (current->uid != 0) return 0;
    return (current->caps & cap) == cap;
}

int proc_setuid(uint32_t uid) {
    if (!current) return -1;
    if (current->uid != 0) return uid == current->uid ? 0 : -1;
    if (uid == 0) return 0;
    if (!proc_has_cap(CAP_SYS_ADMIN)) return -1;
    current->uid = uid;
    current->caps = 0; /* leaving uid 0 drops every capability */
    return 0;
}

int proc_setcaps(uint32_t caps) {
    if (!current) return -1;
    if (caps & ~current->caps) return -1; /* only drop bits, never add */
    current->caps = caps;
    return 0;
}

int proc_list(sys_procinfo_t *out, int max) {
    if (!procs) return 0;
    int n = 0;
    for (int i = 0; i < max_procs; i++) {
        if (procs[i].state == PROC_UNUSED) continue;
        if (!out) { n++; continue; }
        if (n >= max) break;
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

static void inherit_credentials(process_t *p) {
    if (current) {
        p->uid = current->uid;
        p->caps = current->caps;
    } else {
        p->uid = 0;
        p->caps = CAP_ALL;
    }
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
    p->ppid = proc_getpid();
    p->exit_code = 0;
    kstrncpy(p->name, name, sizeof(p->name));
    p->is_user = 0;
    p->cr3 = vmm_kernel_cr3();
    p->pml4 = 0;
    p->pages.count = 0;
    inherit_credentials(p);
    p->kernel_stack = (uint8_t*)kmalloc(KSTACK_SIZE);
    if (!p->kernel_stack) { kmemset(p, 0, sizeof(*p)); return -1; }
    kmemset(p->kernel_stack, 0, KSTACK_SIZE);
    p->kernel_stack_top = (uint64_t)(uintptr_t)p->kernel_stack + KSTACK_SIZE;
    interrupt_frame_t *f = make_frame(p, (uint64_t)(uintptr_t)kernel_thread_entry, 0, 0);
    f->rdi = (uint64_t)(uintptr_t)fn;
    f->rsi = (uint64_t)(uintptr_t)arg;
    p->pid = next_pid++;
    p->state = PROC_READY;
    rq_push(p);
    return p->pid;
}

int proc_spawn_user_elf(const char *name, const uint8_t *elf, size_t size,
                        uint32_t uid, uint32_t caps) {
    process_t *p = alloc_proc();
    if (!p) return -1;
    p->ppid = proc_getpid();
    p->exit_code = 0;
    kstrncpy(p->name, name, sizeof(p->name));
    p->is_user = 1;
    p->pages.count = 0;
    p->uid = uid;
    p->caps = caps;

    p->pml4 = vmm_create_user_pml4();
    if (!p->pml4) { kmemset(p, 0, sizeof(*p)); return -2; }
    p->cr3 = p->pml4;

    uint64_t entry = 0, stack = 0;
    int r = elf64_load_user(elf, size, p->pml4, &p->pages, &entry, &stack);
    if (r != 0) {
        free_process_resources(p);
        kmemset(p, 0, sizeof(*p));
        return -3;
    }

    p->kernel_stack = (uint8_t*)kmalloc(KSTACK_SIZE);
    if (!p->kernel_stack) {
        free_process_resources(p);
        kmemset(p, 0, sizeof(*p));
        return -4;
    }
    kmemset(p->kernel_stack, 0, KSTACK_SIZE);
    p->kernel_stack_top = (uint64_t)(uintptr_t)p->kernel_stack + KSTACK_SIZE;
    make_frame(p, entry, stack, 1);
    p->pid = next_pid++;
    p->state = PROC_READY;
    rq_push(p);
    return p->pid;
}

static void idle_loop(void) {
    for (;;) __asm__ volatile("hlt");
}

/* PID 0 is the kernel idle context. Give it its own kernel stack and a real
 * saved interrupt frame so the scheduler can enter and resume it normally. */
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
    idle->uid = 0;
    idle->caps = CAP_ALL;
    idle->kernel_stack = (uint8_t*)kmalloc(KSTACK_SIZE);
    if (!idle->kernel_stack) kpanic("scheduler", "Failed to allocate idle stack");
    kmemset(idle->kernel_stack, 0, KSTACK_SIZE);
    idle->kernel_stack_top = (uint64_t)(uintptr_t)idle->kernel_stack + KSTACK_SIZE;

    interrupt_frame_t *f = make_frame(idle, (uint64_t)(uintptr_t)idle_loop, 0, 0);
    f->rsp = idle->kernel_stack_top - 8; /* SysV entry alignment for C code */

    current = idle;
    next_pid = 1;
    gdt_set_kernel_stack(idle->kernel_stack_top);
    scheduler_ready = 0;
}

void scheduler_start(void) {
    if (!current) return;
    __asm__ volatile("cli");
    scheduler_ready = 1;
    current->state = PROC_RUNNING;
    isr_restore_frame(current->rsp);
    for (;;) __asm__ volatile("cli; hlt");
}

void yield(void) {
    __asm__ volatile("int $0x81" ::: "memory");
}

void proc_exit(int code) {
    if (!current || current->pid == 0) return;
    if (current->pid == 1) {
        kpanic("init", "PID 1 exited with status %d", code);
    }
    current->exit_code = code;
    current->state = PROC_ZOMBIE;
    current->zombie_ready = 0;

    /* Orphaned children are reparented to PID 1. */
    for (int i = 0; i < max_procs; i++) {
        if (procs[i].state == PROC_UNUSED) continue;
        if (procs[i].ppid == current->pid) procs[i].ppid = 1;
    }
}

int proc_has_child(int pid) {
    if (!current || !procs) return 0;
    for (int i = 0; i < max_procs; i++) {
        process_t *p = &procs[i];
        if (p->state == PROC_UNUSED || p->pid == 0) continue;
        if (p->ppid != current->pid) continue;
        if (pid == -1 || p->pid == pid) return 1;
    }
    return 0;
}

int proc_waitpid(int pid, int *status) {
    if (!current || !procs) return -1;
    if (pid < -1 || pid == 0) return -1;
    for (int i = 0; i < max_procs; i++) {
        process_t *p = &procs[i];
        if (p->state != PROC_ZOMBIE || !p->zombie_ready ||
            p->ppid != current->pid) continue;
        if (pid > 0 && p->pid != pid) continue;
        int ret = p->pid;
        if (status) *status = p->exit_code;
        free_process_resources(p);
        kmemset(p, 0, sizeof(*p));
        return ret;
    }
    return -1;
}

void proc_block(int reason, uint64_t deadline, int wait_pid) {
    if (!current) return;
    current->state = PROC_BLOCKED;
    current->block_reason = reason;
    current->deadline = deadline;
    current->wait_pid = wait_pid;
}

static int wait_ready_for(process_t *p) {
    if (!procs) return 0;
    for (int i = 0; i < max_procs; i++) {
        process_t *c = &procs[i];
        if (c->state != PROC_ZOMBIE || !c->zombie_ready) continue;
        if (c->ppid != p->pid) continue;
        if (p->wait_pid > 0 && c->pid != p->wait_pid) continue;
        return 1;
    }
    return 0;
}

static void wake_blocked(void) {
    if (!procs) return;
    for (int i = 0; i < max_procs; i++) {
        process_t *p = &procs[i];
        if (p->state != PROC_BLOCKED) continue;
        int wake = 0;
        switch (p->block_reason) {
        case PROC_BLOCK_SLEEP:
            if (timer_ms() >= p->deadline) wake = 1;
            break;
        case PROC_BLOCK_INPUT:
            if (serial_has_input() || keyboard_has_input()) wake = 1;
            break;
        case PROC_BLOCK_WAIT:
            if (wait_ready_for(p)) wake = 1;
            break;
        default:
            wake = 1;
            break;
        }
        if (!wake) continue;
        p->state = PROC_READY;
        p->block_reason = PROC_BLOCK_NONE;
        p->deadline = 0;
        p->wait_pid = 0;
        rq_push(p);
    }
}

uint64_t scheduler_switch(void *void_frame) {
    interrupt_frame_t *frame = (interrupt_frame_t*)void_frame;
    if (!scheduler_ready || !current) return (uint64_t)(uintptr_t)frame;

    process_t *prev = current;
    prev->rsp = (uint64_t)(uintptr_t)frame;
    if (prev->state == PROC_RUNNING) prev->state = PROC_READY;
    if (prev->state == PROC_READY && prev->pid != 0) rq_push(prev);

    process_t *next = rq_pop();
    if (!next) {
        for (int i = 0; i < max_procs; i++) {
            if (procs[i].pid == 0 && procs[i].state != PROC_UNUSED) {
                next = &procs[i];
                break;
            }
        }
    }
    if (!next) next = prev;

    if (prev->state == PROC_ZOMBIE) prev->zombie_ready = 1;

    current = next;
    next->state = PROC_RUNNING;
    next->in_rq = 0;
    if (next->cr3 && next->cr3 != read_cr3()) write_cr3(next->cr3);
    if (next->kernel_stack_top) gdt_set_kernel_stack(next->kernel_stack_top);
    return next->rsp ? next->rsp : (uint64_t)(uintptr_t)frame;
}

uint64_t scheduler_tick(void *void_frame) {
    interrupt_frame_t *frame = (interrupt_frame_t*)void_frame;
    if (!scheduler_ready || !current) return (uint64_t)(uintptr_t)frame;
    wake_blocked();
    return scheduler_switch(void_frame);
}

uint64_t proc_handle_user_fault(uint64_t void_frame, uint64_t vector) {
    interrupt_frame_t *f = (interrupt_frame_t*)(uintptr_t)void_frame;
    if (current && current->is_user) {
        kprintf("[Kernel] User process '%s' faulted (vector %u, RIP %p)\n",
                current->name, (unsigned)vector, (void*)(uintptr_t)f->rip);
        proc_exit(-1);
        return scheduler_switch(f);
    }
    return void_frame;
}
