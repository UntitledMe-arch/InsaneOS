#include "kernel.h"
#include "cfs.h"
#include "block.h"
#include "syscall.h"

typedef struct {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip, cs, rflags, rsp, ss;
} __attribute__((packed)) interrupt_frame_t;

extern uint64_t scheduler_tick(void *frame);

static int user_range_ok(uint64_t addr, uint64_t len) {
    if (!addr) return 0;
    if (addr < USER_ELF_BASE || addr + len < addr) return 0;
    if (addr + len > USER_STACK_TOP) return 0;
    return 1;
}

static int get_path(uint64_t addr, char *dst, size_t cap) {
    if (!user_range_ok(addr, 1)) return -1;
    const char *s = (const char*)(uintptr_t)addr;
    size_t n = 0;
    while (n + 1 < cap && s[n]) {
        if (!user_range_ok(addr + n, 1)) return -1;
        dst[n] = s[n];
        n++;
    }
    dst[n] = 0;
    return n == 0 ? -1 : 0;
}

static int append_str(char *dst, size_t cap, size_t *pos, const char *s) {
    while (*s) {
        if (*pos + 1 >= cap) return -1;
        dst[(*pos)++] = *s++;
    }
    return 0;
}

static int append_uint(char *dst, size_t cap, size_t *pos, uint64_t v) {
    char tmp[24]; int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = '0' + (v % 10); v /= 10; }
    while (n) {
        if (*pos + 1 >= cap) return -1;
        dst[(*pos)++] = tmp[--n];
    }
    return 0;
}

typedef struct {
    char *buf;
    size_t cap;
    size_t pos;
    int count;
} list_ctx_t;

static void list_cb(const char *name, int is_dir, uint32_t size, void *opaque) {
    list_ctx_t *ctx = (list_ctx_t*)opaque;
    if (ctx->pos + sizeof(sys_dirent_t) > ctx->cap) return;
    sys_dirent_t *e = (sys_dirent_t*)(ctx->buf + ctx->pos);
    kmemset(e, 0, sizeof(*e));
    kstrncpy(e->name, name, sizeof(e->name));
    e->type = is_dir ? CFS_T_DIR : CFS_T_FILE;
    e->perms = is_dir ? 0755 : 0644;
    e->size = size;
    ctx->pos += sizeof(sys_dirent_t);
    ctx->count++;
}

/* Returns 0 to continue on the current frame, or a new RSP for a switch. */
uint64_t syscall_dispatch(void *void_frame) {
    interrupt_frame_t *f = (interrupt_frame_t*)void_frame;
    uint64_t num = f->rax;
    uint64_t a1 = f->rdi, a2 = f->rsi, a3 = f->rdx, a4 = f->r10;
    char path[CFS_MAX_PATH];

    switch (num) {
    case SYS_EXIT:
        proc_exit((int)a1);
        return scheduler_tick(f);

    case SYS_WRITE: {
        if (!user_range_ok(a2, a3)) { f->rax = (uint64_t)-1; break; }
        const char *s = (const char*)(uintptr_t)a2;
        for (uint64_t i = 0; i < a3; i++) {
            if (a1 == STDERR_FD) {
                /* Errors are not part of the retained boot log, but they must
                 * still be visible on both consoles. */
                serial_putc(s[i]);
                if (fb_available()) fb_putc(s[i]);
            } else {
                klog_putc(s[i]);
            }
        }
        f->rax = (int64_t)a3;
        break;
    }

    case SYS_READ: {
        if (!user_range_ok(a2, a3)) { f->rax = (uint64_t)-1; break; }
        char *buf = (char*)(uintptr_t)a2;
        uint64_t n = 0;
        while (n < a3) {
            int c = keyboard_getchar_nonblock();
            if (c < 0) c = serial_getchar_nonblock();
            if (c < 0) {
                /*
                 * The syscall gate runs with interrupts masked, so a plain
                 * hlt would never be woken. Enable interrupts, then halt.
                 * Note: STI has a one-instruction delay on x86, so we place
                 * a NOP between STI and HLT to ensure interrupts are
                 * actually enabled before the CPU halts.
                 */
                __asm__ volatile("sti; nop; hlt; cli");
                continue;
            }
            buf[n++] = (char)c;
            if (c == '\n' || c == '\r') break;
        }
        f->rax = (int64_t)n;
        break;
    }

    case SYS_GETPID:
        f->rax = (uint64_t)proc_getpid();
        break;

    case SYS_SPAWN: {
        if (get_path(a1, path, sizeof(path)) != 0) { f->rax = (uint64_t)-1; break; }
        uint32_t sz = cfs_file_size(path);
        if (!sz) { f->rax = (uint64_t)-2; break; }
        uint8_t *elf = (uint8_t*)kmalloc(sz);
        if (!elf) { f->rax = (uint64_t)-3; break; }
        if (cfs_read_file(path, elf, sz) != (int)sz) {
            kfree(elf);
            f->rax = (uint64_t)-4;
            break;
        }
        const char *base = path;
        for (const char *p = path; *p; p++) if (*p == '/') base = p + 1;
        int pid = proc_spawn_user_elf(base, elf, sz);
        kfree(elf);
        f->rax = pid;
        break;
    }

    case SYS_WAITPID: {
        int status = 0;
        f->rax = proc_waitpid((int)a1, &status);
        break;
    }

    case SYS_MKDIR:
    case SYS_CREATE:
        if (get_path(a1, path, sizeof(path)) != 0) { f->rax = (uint64_t)-1; break; }
        f->rax = num == SYS_MKDIR ? cfs_mkdir(path) : cfs_create_file(path);
        break;

    case SYS_UNLINK:
        if (get_path(a1, path, sizeof(path)) != 0) { f->rax = (uint64_t)-1; break; }
        f->rax = cfs_unlink(path);
        break;

    case SYS_READFILE: {
        /* a4 (r10) is an optional byte offset for reading large files in
         * chunks; older callers pass 0. */
        if (get_path(a1, path, sizeof(path)) != 0 || !user_range_ok(a2, a3)) {
            f->rax = (uint64_t)-1; break;
        }
        cfs_node_t *node = cfs_open(path);
        if (!node) { f->rax = (uint64_t)-1; break; }
        f->rax = cfs_read(node, (void*)(uintptr_t)a2, (size_t)a3, (size_t)a4);
        break;
    }

    case SYS_WRITEFILE: {
        if (get_path(a1, path, sizeof(path)) != 0 || !user_range_ok(a2, a3)) {
            f->rax = (uint64_t)-1; break;
        }
        f->rax = cfs_write_file(path, (const void*)(uintptr_t)a2, (size_t)a3);
        break;
    }

    case SYS_STAT: {
        if (get_path(a1, path, sizeof(path)) != 0 || !user_range_ok(a2, sizeof(sys_dirent_t))) {
            f->rax = (uint64_t)-1; break;
        }
        if (!cfs_exists(path)) { f->rax = (uint64_t)-2; break; }
        sys_dirent_t *out = (sys_dirent_t*)(uintptr_t)a2;
        kmemset(out, 0, sizeof(*out));
        const char *base = path;
        for (const char *p = path; *p; p++) if (*p == '/') base = p + 1;
        kstrncpy(out->name, base, sizeof(out->name));
        out->size = cfs_file_size(path);
        out->type = cfs_is_dir(path) ? CFS_T_DIR : CFS_T_FILE;
        out->perms = out->type == CFS_T_DIR ? 0755 : 0644;
        f->rax = 0;
        break;
    }

    case SYS_LIST: {
        if (get_path(a1, path, sizeof(path)) != 0 || !user_range_ok(a2, a3)) {
            f->rax = (uint64_t)-1; break;
        }
        list_ctx_t ctx = { (char*)(uintptr_t)a2, (size_t)a3, 0, 0 };
        if (cfs_list_dir(path, list_cb, &ctx) < 0) f->rax = (uint64_t)-2;
        else f->rax = ctx.count;
        break;
    }

    case SYS_PS: {
        if (!user_range_ok(a1, a2)) { f->rax = (uint64_t)-1; break; }
        int n = proc_list((sys_procinfo_t*)(uintptr_t)a1, (int)(a2 / sizeof(sys_procinfo_t)));
        f->rax = n;
        break;
    }

    case SYS_MEMINFO: {
        if (!user_range_ok(a1, a2)) { f->rax = (uint64_t)-1; break; }
        char *out = (char*)(uintptr_t)a1;
        size_t pos = 0;
        uint64_t free_mb = (pmm_free_pages() * PAGE_SIZE) / (1024*1024);
        uint64_t total_mb = (pmm_total_pages() * PAGE_SIZE) / (1024*1024);
        size_t used = 0, heap_total = 0;
        heap_stats(&used, &heap_total);
        append_str(out, a2, &pos, "Memory (MiB): total=");
        append_uint(out, a2, &pos, total_mb);
        append_str(out, a2, &pos, " used=");
        append_uint(out, a2, &pos, total_mb > free_mb ? total_mb - free_mb : 0);
        append_str(out, a2, &pos, " free=");
        append_uint(out, a2, &pos, free_mb);
        append_str(out, a2, &pos, "\nHeap (KiB): total=");
        append_uint(out, a2, &pos, heap_total / 1024);
        append_str(out, a2, &pos, " used=");
        append_uint(out, a2, &pos, used / 1024);
        append_str(out, a2, &pos, "\n");
        out[pos] = 0;
        f->rax = pos;
        break;
    }

    case SYS_MOUNTINFO: {
        if (!user_range_ok(a1, a2)) { f->rax = (uint64_t)-1; break; }
        const char text[] = "cfs on /ram type cfs (rw)\n"
                            "dev on /ram/dev type devfs (rw)\n"
                            "proc on /ram/proc type procfs (rw)\n";
        size_t n = sizeof(text) - 1;
        if (n > a2) n = a2;
        kmemcpy((void*)(uintptr_t)a1, text, n);
        ((char*)(uintptr_t)a1)[n] = 0;
        f->rax = n;
        break;
    }

    case SYS_FSCHECK:
        f->rax = cfs_verify_integrity();
        break;

    case SYS_SERVICE:
        if (get_path(a1, path, sizeof(path)) != 0) { f->rax = (uint64_t)-1; break; }
        f->rax = a2 == SYS_SERVICE_START ? service_start(path) : service_status(path);
        break;

    case SYS_YIELD:
        return scheduler_tick(f);

    case SYS_HOSTNAME: {
        if (a2 && a3 && user_range_ok(a1, a3)) {
            char tmp[64];
            size_t n = a3 < sizeof(tmp) - 1 ? (size_t)a3 : sizeof(tmp) - 1;
            kmemcpy(tmp, (const void*)(uintptr_t)a1, n);
            tmp[n] = 0;
            hostname_set(tmp);
        }
        const char *host = hostname_get();
        size_t n = kstrlen(host);
        if (a2 && a3 && user_range_ok(a2, a3)) {
            if (n > a3) n = a3;
            kmemcpy((void*)(uintptr_t)a2, host, n);
            ((char*)(uintptr_t)a2)[n] = 0;
        }
        f->rax = n;
        break;
    }

    case SYS_LOGREAD: {
        if (!user_range_ok(a1, a2)) { f->rax = (uint64_t)-1; break; }
        f->rax = klog_boot_read((size_t)a3, (char*)(uintptr_t)a1, (size_t)a2);
        break;
    }

    case SYS_CLEAR: {
        /* Both consoles may be active; clear each one that is. */
        if (fb_available()) fb_clear(0x000000);
        static const char clr[] = "\x1b[2J\x1b[H";
        for (const char *p = clr; *p; p++) serial_putc(*p);
        break;
    }

    case SYS_UPTIME:
        f->rax = timer_ms();
        break;

    case SYS_SLEEP: {
        uint64_t target = timer_ticks() + (a1 / 10) + (a1 % 10 ? 1 : 0);
        while (timer_ticks() < target) __asm__ volatile("sti; hlt; cli");
        f->rax = 0;
        break;
    }

    case SYS_TIME: {
        if (!user_range_ok(a1, sizeof(sys_time_t))) { f->rax = (uint64_t)-1; break; }
        int y, mo, d, h, mi, s;
        if (rtc_read(&y, &mo, &d, &h, &mi, &s) != 0) { f->rax = (uint64_t)-1; break; }
        sys_time_t *t = (sys_time_t*)(uintptr_t)a1;
        t->year = y; t->month = mo; t->day = d;
        t->hour = h; t->minute = mi; t->second = s;
        f->rax = 0;
        break;
    }

    case SYS_PCI: {
        if (!user_range_ok(a1, a2)) { f->rax = (uint64_t)-1; break; }
        f->rax = pci_list((sys_pciinfo_t*)(uintptr_t)a1, (int)(a2 / sizeof(sys_pciinfo_t)));
        break;
    }

    case SYS_BLKINFO: {
        if (!user_range_ok(a1, a2)) { f->rax = (uint64_t)-1; break; }
        sys_blkinfo_t *out = (sys_blkinfo_t*)(uintptr_t)a1;
        int max = (int)(a2 / sizeof(sys_blkinfo_t));
        int n = 0;
        for (int i = 0; i < blk_count() && n < max; i++) {
            blk_device_t *dev = blk_get(i);
            if (!dev) continue;
            kmemset(&out[n], 0, sizeof(out[n]));
            kstrncpy(out[n].name, dev->name, sizeof(out[n].name));
            out[n].type = dev->type;
            out[n].port = dev->port;
            out[n].sector_size_shift = dev->sector_size_shift;
            out[n].sector_count = dev->sector_count;
            n++;
        }
        f->rax = n;
        break;
    }

    case SYS_BLKREAD: {
        if (!user_range_ok(a2, a3)) { f->rax = (uint64_t)-1; break; }
        /* a1: device name, a2: buffer, a3: sector count, a4: start sector */
        char devname[32];
        if (!user_range_ok(a1, 1)) { f->rax = (uint64_t)-1; break; }
        const char *s = (const char*)(uintptr_t)a1;
        size_t n = 0;
        while (n + 1 < sizeof(devname) && s[n]) { devname[n] = s[n]; n++; }
        devname[n] = 0;
        uint64_t lba = a4;
        uint16_t count = (uint16_t)a3;
        f->rax = blk_read(devname, lba, (uint8_t*)(uintptr_t)a2, count);
        break;
    }

    case SYS_BLKWRITE: {
        if (!user_range_ok(a2, a3)) { f->rax = (uint64_t)-1; break; }
        char devname[32];
        if (!user_range_ok(a1, 1)) { f->rax = (uint64_t)-1; break; }
        const char *s = (const char*)(uintptr_t)a1;
        size_t n = 0;
        while (n + 1 < sizeof(devname) && s[n]) { devname[n] = s[n]; n++; }
        devname[n] = 0;
        uint64_t lba = a4;
        uint16_t count = (uint16_t)a3;
        f->rax = blk_write(devname, lba, (const uint8_t*)(uintptr_t)a2, count);
        break;
    }

    case SYS_RENAME: {
        char path2[CFS_MAX_PATH];
        if (get_path(a1, path, sizeof(path)) != 0 ||
            get_path(a2, path2, sizeof(path2)) != 0) { f->rax = (uint64_t)-1; break; }
        f->rax = cfs_rename(path, path2);
        break;
    }

    case SYS_REBOOT:
        kprintf("[Kernel] Reboot requested\n");
        outb(0x64, 0xFE);
        { struct { uint16_t limit; uint64_t base; } __attribute__((packed)) nullidt = {0, 0};
          __asm__ volatile("lidt %0; int $0x03" : : "m"(nullidt)); }
        for (;;) __asm__ volatile("hlt");

    case SYS_SHUTDOWN:
        kprintf("[Kernel] Shutdown requested\n");
        outw(0x604, 0x2000);
        outw(0xB004, 0x2000);
        outw(0x4004, 0x3400);
        for (;;) __asm__ volatile("cli; hlt");

    default:
        f->rax = (uint64_t)-38; /* ENOSYS */
        break;
    }
    return 0;
}

void syscall_init(void) { /* int 0x80 gate is installed by idt_init() */ }
