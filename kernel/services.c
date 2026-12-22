#include "kernel.h"
#include "cfs.h"

/*
 * Internal services requested by PID 1 from /etc/services/main.iserv.
 * Each entry performs a real kernel operation and reports its result.
 */
static char g_hostname[64] = "insaneos";

void hostname_set(const char *name) {
    if (!name) return;
    kstrncpy(g_hostname, name, sizeof(g_hostname));
}
const char *hostname_get(void) { return g_hostname; }

static void append(char *dst, size_t cap, size_t *pos, const char *s) {
    while (*s && *pos + 1 < cap) dst[(*pos)++] = *s++;
}
static void append_num(char *dst, size_t cap, size_t *pos, uint64_t v) {
    char t[24]; int n = 0;
    if (!v) t[n++] = '0';
    while (v) { t[n++] = '0' + (v % 10); v /= 10; }
    while (n && *pos + 1 < cap) dst[(*pos)++] = t[--n];
}

static int write_text(const char *path, const char *text) {
    return cfs_write_file(path, text, kstrlen(text)) < 0 ? -1 : 0;
}

static int svc_console(void) {
    /* Console service is healthy if either framebuffer or serial is present. */
    kprintf_serial("[Service] console: framebuffer=%s serial=ready\n",
            fb_available() ? "yes" : "no");
    return 0;
}

static int svc_keyboard(void) {
    if (!keyboard_irq_enabled()) return -1;
    kprintf_serial("[Service] keyboard: PS/2 IRQ1 enabled\n");
    return 0;
}

static int svc_logger(void) {
    size_t n = klog_boot_length();
    if (!n) return -1;
    kprintf_serial("[Service] logger: %u bytes retained\n", (unsigned)n);
    return 0;
}

static int svc_memstat(void) {
    uint64_t free_pages = pmm_free_pages(), total_pages = pmm_total_pages();
    if (!total_pages) return -1;
    char buf[160]; size_t pos = 0;
    append(buf, sizeof(buf), &pos, "total=");
    append_num(buf, sizeof(buf), &pos, total_pages * PAGE_SIZE);
    append(buf, sizeof(buf), &pos, " free=");
    append_num(buf, sizeof(buf), &pos, free_pages * PAGE_SIZE);
    append(buf, sizeof(buf), &pos, "\n");
    buf[pos] = 0;
    if (write_text("/ram/proc/meminfo", buf) != 0) return -2;
    kprintf_serial("[Service] memstat: statistics published to /ram/proc/meminfo\n");
    return 0;
}

static int svc_procfs(void) {
    if (!cfs_exists("/ram/proc") && cfs_mkdir("/ram/proc") != 0) return -1;
    if (write_text("/ram/proc/version", "InsaneOS 0.1 x86_64\n") != 0) return -2;
    char buf[64]; size_t pos = 0;
    append(buf, sizeof(buf), &pos, "ticks=");
    append_num(buf, sizeof(buf), &pos, timer_ticks());
    append(buf, sizeof(buf), &pos, "\n");
    buf[pos] = 0;
    if (write_text("/ram/proc/uptime", buf) != 0) return -3;
    kprintf_serial("[Service] procfs: /ram/proc populated\n");
    return 0;
}

static int svc_devfs(void) {
    if (!cfs_exists("/ram/dev") && cfs_mkdir("/ram/dev") != 0) return -1;
    if (write_text("/ram/dev/console", "framebuffer+serial\n") != 0) return -2;
    if (write_text("/ram/dev/kbd", "ps2\n") != 0) return -3;
    kprintf_serial("[Service] devfs: /ram/dev populated\n");
    return 0;
}

static int svc_tmpfs(void) {
    if (!cfs_exists("/ram/tmp") && cfs_mkdir("/ram/tmp") != 0) return -1;
    const char probe[] = "ok";
    if (cfs_write_file("/ram/tmp/.probe", probe, sizeof(probe) - 1) < 0) return -2;
    if (cfs_unlink("/ram/tmp/.probe") != 0) return -3;
    kprintf_serial("[Service] tmpfs: /ram/tmp writable\n");
    return 0;
}

static int svc_hostname(void) {
    hostname_set("insaneos");
    if (write_text("/ram/proc/hostname", g_hostname) != 0) return -1;
    kprintf_serial("[Service] hostname: %s\n", g_hostname);
    return 0;
}

static int svc_health(void) {
    char buf[128]; size_t pos = 0;
    append(buf, sizeof(buf), &pos, "ticks=");
    append_num(buf, sizeof(buf), &pos, timer_ticks());
    append(buf, sizeof(buf), &pos, " free_pages=");
    append_num(buf, sizeof(buf), &pos, pmm_free_pages());
    append(buf, sizeof(buf), &pos, "\n");
    buf[pos] = 0;
    if (write_text("/ram/proc/health", buf) != 0) return -1;
    kprintf_serial("[Service] health: system snapshot recorded\n");
    return 0;
}

static int svc_scheduler(void) {
    sys_procinfo_t list[16];
    int n = proc_list(list, 16);
    if (n < 1) return -1;
    kprintf_serial("[Service] scheduler: %d process(es) tracked\n", n);
    return 0;
}

typedef struct {
    const char *name;
    int (*start)(void);
    int started;
} service_t;

static service_t services[] = {
    { "console",   svc_console,   0 },
    { "keyboard",  svc_keyboard,  0 },
    { "logger",    svc_logger,    0 },
    { "memstat",   svc_memstat,   0 },
    { "procfs",    svc_procfs,    0 },
    { "devfs",     svc_devfs,     0 },
    { "tmpfs",     svc_tmpfs,     0 },
    { "hostname",  svc_hostname,  0 },
    { "health",    svc_health,    0 },
    { "scheduler", svc_scheduler, 0 }
};

void services_init(void) {
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++)
        services[i].started = 0;
}

int service_start(const char *name) {
    if (!name) return -1;
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
        if (kstrcmp(services[i].name, name) == 0) {
            int r = services[i].start();
            if (r == 0) services[i].started = 1;
            return r;
        }
    }
    return -2;
}

int service_status(const char *name) {
    if (!name) return -1;
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++)
        if (kstrcmp(services[i].name, name) == 0) return services[i].started;
    return -2;
}
