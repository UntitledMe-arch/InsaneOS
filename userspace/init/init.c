/*
 * InsaneOS init - PID 1.
 * Runs entirely in user mode and talks to the kernel through int 0x80.
 */
#include <stdint.h>
#include "syscall.h"

static inline long sys3(long n, long a1, long a2, long a3) {
    long ret = 0;
    __asm__ volatile ("int $0x80" : "=a"(ret)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}
static inline long sys0(long n) { return sys3(n, 0, 0, 0); }
static inline long sys2(long n, long a1, long a2) { return sys3(n, a1, a2, 0); }

static inline long sys1(long n, long a1) { return sys3(n, a1, 0, 0); }

static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void scpy(char *d, const char *s, int cap) {
    int i = 0; while (i < cap - 1 && s[i]) { d[i] = s[i]; i++; } d[i] = 0;
}

static void out(const char *s) {
    long n = 0; while (s[n]) n++;
    sys3(SYS_WRITE, STDOUT_FD, (long)s, n);
}
static void errout(const char *s) {
    long n = 0; while (s[n]) n++;
    sys3(SYS_WRITE, STDERR_FD, (long)s, n);
}
static void errout_num(int v) {
    char tmp[16]; int i = 0;
    if (!v) tmp[i++] = '0';
    while (v && i < 15) { tmp[i++] = '0' + (v % 10); v /= 10; }
    while (i) { char one[2] = { tmp[--i], 0 }; errout(one); }
}

static int starts(const char *s, const char *p) {
    while (*p) { if (*s != *p) return 0; s++; p++; }
    return 1;
}
static int equals_n(const char *s, int len, const char *p) {
    int i = 0;
    while (p[i]) { if (i >= len || s[i] != p[i]) return 0; i++; }
    return i == len;
}

static int start_services(const char *text) {
    char name[64];
    int have_section = 0, enabled = 0, started = 0, failed = 0;
    name[0] = 0;

    const char *p = text;
    while (*p) {
        const char *line = p;
        while (*p && *p != '\n') p++;
        int len = (int)(p - line);
        if (*p == '\n') p++;
        if (len > 0 && line[len - 1] == '\r') len--;
        while (len > 0 && (line[0] == ' ' || line[0] == '\t')) { line++; len--; }
        if (len == 0 || line[0] == '#') continue;

        if (line[0] == '[') {
            /* A new section starts: launch the previous one first. */
            if (have_section && enabled && name[0]) {
                int r = (int)sys2(SYS_SERVICE, (long)name, SYS_SERVICE_START);
                if (r == 0) {
                    started++;
                } else {
                    failed++;
                    errout("Warning: service failed: ");
                    errout(name);
                    errout("\n");
                }
            }
            have_section = 1;
            enabled = 0;
            name[0] = 0;
            const char *s = line + 1;
            int n = 0;
            while (n < len - 1 && s[n] != ']') n++;
            if (starts(s, "service.")) { s += 8; n -= 8; }
            if (n > 0) { int k = 0; while (k < n && k < 63) { name[k] = s[k]; k++; } name[k] = 0; }
            continue;
        }

        const char *eq = line;
        while (eq < line + len && *eq != '=') eq++;
        if (eq >= line + len) continue;
        const char *key = line;
        const char *val = eq + 1;
        int keylen = (int)(eq - key);
        while (keylen > 0 && (key[keylen-1] == ' ' || key[keylen-1] == '\t')) keylen--;
        while (*val == ' ' || *val == '\t') val++;
        int vallen = (int)(line + len - val);
        while (vallen > 0 && (val[vallen-1] == ' ' || val[vallen-1] == '\t')) vallen--;
        if (keylen == 7 && key[0] == 'e' && key[1] == 'n' && key[2] == 'a' &&
            key[3] == 'b' && key[4] == 'l' && key[5] == 'e' && key[6] == 'd') {
            enabled = (equals_n(val, vallen, "true") || equals_n(val, vallen, "1")) ? 1 : 0;
        }
    }

    if (have_section && enabled && name[0]) {
        int r = (int)sys2(SYS_SERVICE, (long)name, SYS_SERVICE_START);
        if (r == 0) started++;
        else {
            failed++;
            errout("Warning: service failed: ");
            errout(name);
            errout("\n");
        }
    }
    errout("[Init] Services started: ");
    errout_num(started);
    errout(", failed: ");
    errout_num(failed);
    errout("\n");
    return failed;
}

void _start(void) {
    out("[InsaneOS] Entering init stage\n");

    out("[Init] Checking PID...\n");
    long pid = sys0(SYS_GETPID);
    if (pid != 1) {
        errout("[Init] Error: init is not running as PID 1\n");
        sys1(SYS_EXIT, 1);
    }
    out("[Init] PID verified.\n");

    out("[Init] Mounting devices...\n");
    sys3(SYS_MKDIR, (long)"/dev", 0, 0);
    sys3(SYS_MKDIR, (long)"/proc", 0, 0);
    sys3(SYS_MKDIR, (long)"/tmp", 0, 0);

    /* Create /dev entries for block devices */
    {
        static sys_blkinfo_t info[16];
        long ni = sys2(SYS_BLKINFO, (long)info, sizeof(info));
        for (long i = 0; i < ni; i++) {
            char devpath[64];
            scpy(devpath, "/dev/", sizeof(devpath));
            int l = slen(devpath);
            scpy(devpath + l, info[i].name, sizeof(devpath) - l);
            /* Create an empty file representing the block device */
            sys1(SYS_CREATE, (long)devpath);
        }
    }

    out("[Init] Checking for errors...\n");
    if (sys0(SYS_FSCHECK) != 0) {
        errout("[Init] Error: CFS integrity check failed\n");
        sys1(SYS_EXIT, 1);
    }

    out("[Init] Loading /etc/services/main.iserv...\n");
    static char config[4096];
    long n = sys3(SYS_READFILE, (long)"/etc/services/main.iserv", (long)config, sizeof(config) - 1);
    if (n <= 0) {
        errout("[Init] Error: cannot read /etc/services/main.iserv\n");
        sys1(SYS_EXIT, 1);
    }
    config[n] = 0;

    out("[Init] Starting services...\n");
    start_services(config);

    out("[Init] Starting /sh...\n");
    long shell_pid = sys2(SYS_SPAWN, (long)"/sh", SPAWN_INHERIT_CREDS);
    if (shell_pid < 0) {
        errout("[Init] Error: failed to start /sh\n");
        sys1(SYS_EXIT, 1);
    }
    if (shell_pid != 2) {
        errout("[Init] Error: shell started as unexpected PID\n");
        sys1(SYS_EXIT, 1);
    }
    out("[Init] Shell started as PID 2.\n");
    /* Gate the shell's first prompt so it always renders after the last
     * init message instead of racing it. */
    sys3(SYS_CREATE, (long)"/ram/tmp/.init_done", 0, 0);

    /* Block in waitpid and reap children as they exit. */
    for (;;) {
        int status = 0;
        sys3(SYS_WAITPID, -1, (long)&status, 0);
    }
}
