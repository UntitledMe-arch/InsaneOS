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

static uint64_t current_user_pml4(void) {
    return read_cr3() & 0x000FFFFFFFFFF000ULL;
}

/* Validate a user range using the current page tables. write=1 requires
 * writable mappings at every level. */
static int user_range_ok(uint64_t addr, uint64_t len, int write) {
    if (len == 0) return 1;
    if (!addr) return 0;
    return vmm_check_user_range(current_user_pml4(), addr, len, write);
}

/* Copy a NUL-terminated string from user memory, validating every byte before
 * reading it. Fails if the string is not mapped or exceeds cap (including
 * its terminator). */
static int copy_user_string(uint64_t addr, char *dst, size_t cap) {
    if (!dst || cap == 0) return -1;
    uint64_t pml4 = current_user_pml4();
    for (size_t i = 0; i < cap; i++) {
        uint64_t p = addr + i;
        if (p < addr || !vmm_check_user_range(pml4, p, 1, 0)) {
            dst[0] = 0;
            return -1;
        }
        char c = *(const volatile char*)(uintptr_t)p;
        dst[i] = c;
        if (c == '\0') return 0;
    }
    dst[cap - 1] = 0;
    return -1; /* overlong / unterminated */
}

static int get_path(uint64_t addr, char *dst, size_t cap) {
    if (copy_user_string(addr, dst, cap) != 0) return -1;
    return dst[0] ? 0 : -1;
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

static void list_cb(const char *name, int is_dir, uint32_t size,
                    uint16_t perms, void *opaque) {
    list_ctx_t *ctx = (list_ctx_t*)opaque;
    if (ctx->pos + sizeof(sys_dirent_t) > ctx->cap) return;
    sys_dirent_t *e = (sys_dirent_t*)(ctx->buf + ctx->pos);
    kmemset(e, 0, sizeof(*e));
    kstrncpy(e->name, name, sizeof(e->name));
    e->type = is_dir ? CFS_T_DIR : CFS_T_FILE;
    e->perms = perms;
    e->size = size;
    ctx->pos += sizeof(sys_dirent_t);
    ctx->count++;
}

static int blk_user_io(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                       int write) {
    if (!proc_has_cap(CAP_SYS_RAWIO)) return -1;
    char devname[32];
    if (copy_user_string(a1, devname, sizeof(devname)) != 0 || !devname[0])
        return -1;
    const char *dname = devname;
    if (kstrncmp(dname, "/dev/", 5) == 0) dname += 5;
    if (!dname[0]) return -1;
    int idx = blk_find(dname);
    if (idx < 0) return -1;
    blk_device_t *dev = blk_get(idx);
    if (!dev) return -1;
    if (a3 == 0 || a3 > 0xFFFF) return -1;
    uint16_t count = (uint16_t)a3;
    uint64_t sector_size = dev->sector_size;
    if (!sector_size && dev->sector_size_shift > 0 &&
        dev->sector_size_shift < 32)
        sector_size = 1ULL << dev->sector_size_shift;
    if (!sector_size || count > (uint64_t)-1 / sector_size) return -1;
    uint64_t bytes = (uint64_t)count * sector_size;
    /* BLKREAD fills the user buffer (needs write access); BLKWRITE only
     * reads from it. */
    if (!user_range_ok(a2, bytes, write ? 0 : 1)) return -1;
    if (write)
        return blk_write(devname, a4, (const uint8_t*)(uintptr_t)a2, count);
    return blk_read(devname, a4, (uint8_t*)(uintptr_t)a2, count);
}

/* Block the current process on a condition. With retry=1, the saved RIP is
 * rewound over `int 0x80` so the syscall runs again when woken; otherwise
 * the syscall returns its already-set f->rax when resumed. Returns the new
 * RSP for the interrupt return path. */
static uint64_t block_current(interrupt_frame_t *f, int reason,
                              uint64_t deadline, int wait_pid, int retry) {
    if (retry) f->rip -= 2;
    proc_block(reason, deadline, wait_pid);
    return scheduler_switch(f);
}

/* Returns 0 to continue on the current frame, or a new RSP for a switch. */
uint64_t syscall_dispatch(void *void_frame) {
    interrupt_frame_t *f = (interrupt_frame_t*)void_frame;
    uint64_t num = f->rax;
    uint64_t a1 = f->rdi, a2 = f->rsi, a3 = f->rdx, a4 = f->r10;
    char path[SYS_PATH_MAX];

    switch (num) {
    case SYS_EXIT:
        proc_exit((int)a1);
        return scheduler_switch(f);

    case SYS_WRITE: {
        if (a3 && !user_range_ok(a2, a3, 0)) { f->rax = (uint64_t)-1; break; }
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
        if (a3 && !user_range_ok(a2, a3, 1)) { f->rax = (uint64_t)-1; break; }
        if (a3 == 0) { f->rax = 0; break; }
        char *buf = (char*)(uintptr_t)a2;
        uint64_t n = 0;
        while (n < a3) {
            int c = keyboard_getchar_nonblock();
            if (c < 0) c = serial_getchar_nonblock();
            if (c < 0) break;
            buf[n++] = (char)c;
            if (c == '\n' || c == '\r') break;
        }
        if (n == 0) {
            return block_current(f, PROC_BLOCK_INPUT, 0, 0, 1);
        }
        f->rax = n;
        break;
    }

    case SYS_GETPID:
        f->rax = (uint64_t)proc_getpid();
        break;

    case SYS_SPAWN: {
        if (get_path(a1, path, sizeof(path)) != 0) { f->rax = (uint64_t)-1; break; }
        uint64_t flags = a2;
        if (flags & ~(uint64_t)SPAWN_INHERIT_CREDS) { f->rax = (uint64_t)-1; break; }
        if ((flags & SPAWN_INHERIT_CREDS) && !proc_has_cap(CAP_SYS_ADMIN)) {
            f->rax = (uint64_t)-1;
            break;
        }
        int ar = cfs_access(path, 1); /* execute */
        if (ar == -1) { f->rax = (uint64_t)-2; break; }
        if (ar != 0) { f->rax = (uint64_t)-5; break; }
        if (cfs_is_dir(path)) { f->rax = (uint64_t)-2; break; }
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
        uint32_t cuid = proc_getuid();
        uint32_t ccaps = 0;
        if (flags & SPAWN_INHERIT_CREDS) {
            ccaps = proc_getcaps();
        } else if (cuid == 0) {
            cuid = 65534u; /* nobody */
        }
        int pid = proc_spawn_user_elf(base, elf, sz, cuid, ccaps);
        kfree(elf);
        if (pid == -1) f->rax = (uint64_t)-6;      /* process table full */
        else if (pid == -3) f->rax = (uint64_t)-4; /* invalid executable */
        else if (pid < 0) f->rax = (uint64_t)-3;   /* out of memory */
        else f->rax = (uint64_t)pid;
        break;
    }

    case SYS_WAITPID: {
        if (a2 && !user_range_ok(a2, sizeof(int), 1)) {
            f->rax = (uint64_t)-1; break;
        }
        int wpid = (int)a1;
        int status = 0;
        int r = proc_waitpid(wpid, &status);
        if (r > 0) {
            if (a2) *(int*)(uintptr_t)a2 = status;
            f->rax = (uint64_t)r;
            break;
        }
        if (wpid == -1 || (wpid > 0 && proc_has_child(wpid))) {
            return block_current(f, PROC_BLOCK_WAIT, 0, wpid, 1);
        }
        f->rax = (uint64_t)-1;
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
        if (get_path(a1, path, sizeof(path)) != 0 ||
            (a3 && !user_range_ok(a2, a3, 1))) {
            f->rax = (uint64_t)-1; break;
        }
        int ar = cfs_access(path, 4);
        if (ar != 0) { f->rax = ar == -2 ? (uint64_t)-5 : (uint64_t)-1; break; }
        cfs_node_t *node = cfs_open(path);
        if (!node) { f->rax = (uint64_t)-1; break; }
        f->rax = cfs_read(node, (void*)(uintptr_t)a2, (size_t)a3, (size_t)a4);
        break;
    }

    case SYS_WRITEFILE: {
        if (get_path(a1, path, sizeof(path)) != 0 ||
            (a3 && !user_range_ok(a2, a3, 0))) {
            f->rax = (uint64_t)-1; break;
        }
        f->rax = cfs_write_file(path, (const void*)(uintptr_t)a2, (size_t)a3);
        break;
    }

    case SYS_STAT: {
        if (get_path(a1, path, sizeof(path)) != 0 ||
            !user_range_ok(a2, sizeof(sys_dirent_t), 1)) {
            f->rax = (uint64_t)-1; break;
        }
        int ar = cfs_access_parent(path, 1);
        if (ar == -2) { f->rax = (uint64_t)-5; break; }
        if (ar != 0 || !cfs_exists(path)) { f->rax = (uint64_t)-2; break; }
        sys_dirent_t *out = (sys_dirent_t*)(uintptr_t)a2;
        kmemset(out, 0, sizeof(*out));
        const char *base = path;
        for (const char *p = path; *p; p++) if (*p == '/') base = p + 1;
        kstrncpy(out->name, base, sizeof(out->name));
        out->size = cfs_file_size(path);
        out->type = cfs_is_dir(path) ? CFS_T_DIR : CFS_T_FILE;
        out->perms = cfs_perms(path);
        f->rax = 0;
        break;
    }

    case SYS_LIST: {
        if (get_path(a1, path, sizeof(path)) != 0 ||
            (a3 && !user_range_ok(a2, a3, 1))) {
            f->rax = (uint64_t)-1; break;
        }
        list_ctx_t ctx = { (char*)(uintptr_t)a2, (size_t)a3, 0, 0 };
        int r = cfs_list_dir(path, list_cb, &ctx);
        if (r < 0) f->rax = r == -2 ? (uint64_t)-5 : (uint64_t)-2;
        else f->rax = (uint64_t)ctx.count;
        break;
    }

    case SYS_PS: {
        if (a2 && !user_range_ok(a1, a2, 1)) { f->rax = (uint64_t)-1; break; }
        int n = proc_list((sys_procinfo_t*)(uintptr_t)a1,
                          (int)(a2 / sizeof(sys_procinfo_t)));
        f->rax = n;
        break;
    }

    case SYS_MEMINFO: {
        if (a2 == 0) { f->rax = 0; break; }
        if (!user_range_ok(a1, a2, 1)) { f->rax = (uint64_t)-1; break; }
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
        if (a2 == 0) { f->rax = 0; break; }
        if (!user_range_ok(a1, a2, 1)) { f->rax = (uint64_t)-1; break; }
        char info[1024];
        int r = cfs_mountinfo(info, sizeof(info));
        if (r < 0) { f->rax = (uint64_t)-1; break; }
        size_t n = (size_t)r;
        if (n >= sizeof(info)) n = sizeof(info) - 1;
        size_t max = (size_t)a2 - 1;
        if (n > max) n = max;
        kmemcpy((void*)(uintptr_t)a1, info, n);
        ((char*)(uintptr_t)a1)[n] = 0;
        f->rax = n;
        break;
    }

    case SYS_FSCHECK:
        f->rax = cfs_verify_integrity();
        break;

    case SYS_SERVICE:
        if (!proc_has_cap(CAP_SYS_ADMIN)) { f->rax = (uint64_t)-1; break; }
        if (a2 != SYS_SERVICE_START && a2 != SYS_SERVICE_STATUS) {
            f->rax = (uint64_t)-1; break;
        }
        if (get_path(a1, path, sizeof(path)) != 0) { f->rax = (uint64_t)-1; break; }
        f->rax = a2 == SYS_SERVICE_START ? service_start(path) : service_status(path);
        break;

    case SYS_YIELD:
        f->rax = 0;
        return scheduler_switch(f);

    case SYS_HOSTNAME: {
        char newname[64];
        int setting = (a1 != 0);
        if (setting) {
            if (!proc_has_cap(CAP_SYS_ADMIN)) { f->rax = (uint64_t)-1; break; }
            if (copy_user_string(a1, newname, sizeof(newname)) != 0) {
                f->rax = (uint64_t)-1; break;
            }
        }
        int have_out = (a2 != 0 && a3 != 0);
        if (have_out && !user_range_ok(a2, a3, 1)) {
            f->rax = (uint64_t)-1; break;
        }
        if (setting) hostname_set(newname);
        const char *host = hostname_get();
        size_t hlen = kstrlen(host);
        if (have_out) {
            size_t max = (size_t)a3 - 1;
            size_t n = hlen > max ? max : hlen;
            kmemcpy((void*)(uintptr_t)a2, host, n);
            ((char*)(uintptr_t)a2)[n] = 0;
            f->rax = n;
        } else {
            f->rax = hlen;
        }
        break;
    }

    case SYS_LOGREAD: {
        if (a2 == 0) { f->rax = 0; break; }
        if (!user_range_ok(a1, a2, 1)) { f->rax = (uint64_t)-1; break; }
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
        if (a1 == 0) { f->rax = 0; break; }
        uint64_t now = timer_ms();
        uint64_t deadline = now + a1;
        if (deadline < now) deadline = ~0ULL;
        f->rax = 0;
        return block_current(f, PROC_BLOCK_SLEEP, deadline, 0, 0);
    }

    case SYS_TIME: {
        if (!user_range_ok(a1, sizeof(sys_time_t), 1)) {
            f->rax = (uint64_t)-1; break;
        }
        int y, mo, d, h, mi, s;
        if (rtc_read(&y, &mo, &d, &h, &mi, &s) != 0) { f->rax = (uint64_t)-1; break; }
        sys_time_t *t = (sys_time_t*)(uintptr_t)a1;
        t->year = y; t->month = mo; t->day = d;
        t->hour = h; t->minute = mi; t->second = s;
        f->rax = 0;
        break;
    }

    case SYS_PCI: {
        if (a2 && !user_range_ok(a1, a2, 1)) { f->rax = (uint64_t)-1; break; }
        f->rax = pci_list((sys_pciinfo_t*)(uintptr_t)a1, (int)(a2 / sizeof(sys_pciinfo_t)));
        break;
    }

    case SYS_BLKINFO: {
        if (a2 && !user_range_ok(a1, a2, 1)) { f->rax = (uint64_t)-1; break; }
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
            out[n].is_partition = dev->is_partition ? 1 : 0;
            out[n].part_start_lba = dev->is_partition
                                    ? dev->part_start_lba : 0;
            n++;
        }
        f->rax = n;
        break;
    }

    case SYS_BLKREAD:
        f->rax = blk_user_io(a1, a2, a3, a4, 0);
        break;

    case SYS_BLKWRITE:
        f->rax = blk_user_io(a1, a2, a3, a4, 1);
        break;

    case SYS_BLKFLUSH: {
        if (!proc_has_cap(CAP_SYS_RAWIO)) { f->rax = (uint64_t)-1; break; }
        char devname[32];
        if (copy_user_string(a1, devname, sizeof(devname)) != 0 ||
            !devname[0]) {
            f->rax = (uint64_t)-1;
            break;
        }
        f->rax = (uint64_t)(long)blk_flush(devname);
        break;
    }

    case SYS_MKFS: {
        if (!proc_has_cap(CAP_SYS_RAWIO)) {
            f->rax = (uint64_t)(long)SYS_MKFS_EINVAL;
            break;
        }
        char devname[32];
        if (copy_user_string(a1, devname, sizeof(devname)) != 0 ||
            !devname[0]) {
            f->rax = (uint64_t)(long)SYS_MKFS_EINVAL;
            break;
        }
        f->rax = (uint64_t)(long)cfs_format_device(devname);
        break;
    }

    case SYS_MOUNT: {
        if (!proc_has_cap(CAP_SYS_ADMIN)) {
            f->rax = (uint64_t)(long)SYS_MOUNT_EINVAL;
            break;
        }
        char devname[64];
        if (copy_user_string(a1, devname, sizeof(devname)) != 0 ||
            !devname[0]) {
            f->rax = (uint64_t)(long)SYS_MOUNT_EINVAL;
            break;
        }
        if (get_path(a2, path, sizeof(path)) != 0) {
            f->rax = (uint64_t)(long)SYS_MOUNT_EINVAL;
            break;
        }
        int r = cfs_mount_device(devname, path);
        f->rax = (uint64_t)(long)r;
        break;
    }

    case SYS_RENAME: {
        char path2[SYS_PATH_MAX];
        if (get_path(a1, path, sizeof(path)) != 0 ||
            get_path(a2, path2, sizeof(path2)) != 0) { f->rax = (uint64_t)-1; break; }
        f->rax = cfs_rename(path, path2);
        break;
    }

    case SYS_SETUID:
        f->rax = (uint64_t)proc_setuid((uint32_t)a1);
        break;

    case SYS_CAPSET:
        f->rax = (uint64_t)proc_setcaps((uint32_t)a1);
        break;

    case SYS_GETUID:
        f->rax = proc_getuid();
        break;

    case SYS_GETCAPS:
        f->rax = proc_getcaps();
        break;

    case SYS_REBOOT:
        if (!proc_has_cap(CAP_SYS_BOOT)) { f->rax = (uint64_t)-1; break; }
        kprintf("[Kernel] Reboot requested\n");
        outb(0x64, 0xFE);
        { struct { uint16_t limit; uint64_t base; } __attribute__((packed)) nullidt = {0, 0};
          __asm__ volatile("lidt %0; int $0x03" : : "m"(nullidt)); }
        for (;;) __asm__ volatile("hlt");

    case SYS_SHUTDOWN:
        if (!proc_has_cap(CAP_SYS_BOOT)) { f->rax = (uint64_t)-1; break; }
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

void syscall_init(void) {
    idt_set_gate(0x80, (uint64_t)(uintptr_t)isr_stub_table[0x80], 0xEE, 0);
}
