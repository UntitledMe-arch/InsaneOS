/*
 * ISH - InsaneOS Shell (PID 2)
 * All filesystem access goes through CFS syscalls; no shell responses are
 * hardcoded except the command dispatch itself.
 */
#include <stdint.h>
#include "syscall.h"

#define MAX_HISTORY 16
#define LINE_MAX 256

static inline long sys3(long n, long a1, long a2, long a3) {
    long ret;
    __asm__ volatile ("int $0x80" : "=a"(ret)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}
static inline long sys0(long n) { return sys3(n, 0, 0, 0); }
static inline long sys1(long n, long a1) { return sys3(n, a1, 0, 0); }
static inline long sys2(long n, long a1, long a2) { return sys3(n, a1, a2, 0); }

static void out(const char *s) {
    long n = 0; while (s[n]) n++;
    sys3(SYS_WRITE, STDOUT_FD, (long)s, n);
}
/* Echoes exactly one character; never relies on NUL termination. */
static void out_ch(char c) {
    sys3(SYS_WRITE, STDOUT_FD, (long)&c, 1);
}
static void err(const char *s) {
    long n = 0; while (s[n]) n++;
    sys3(SYS_WRITE, STDERR_FD, (long)s, n);
}
static void outnum(long v) {
    char tmp[24]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v > 0) { tmp[i++] = '0' + (v % 10); v /= 10; }
    while (i) { char c = tmp[--i]; sys3(SYS_WRITE, STDOUT_FD, (long)&c, 1); }
}

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int starts(const char *s, const char *p) {
    while (*p) { if (*s != *p) return 0; s++; p++; }
    return 1;
}
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void scpy(char *d, const char *s, int cap) {
    int i = 0; while (i < cap - 1 && s[i]) { d[i] = s[i]; i++; } d[i] = 0;
}

static char cwd[128] = "/ram";
static char history[MAX_HISTORY][LINE_MAX];
static int history_count = 0, history_next = 0, hist_cursor = 0;

static void save_history(const char *line) {
    if (line[0] == 0) return;
    scpy(history[history_next], line, LINE_MAX);
    history_next = (history_next + 1) % MAX_HISTORY;
    if (history_count < MAX_HISTORY) history_count++;
    hist_cursor = 0;
}

/* Resolve a path relative to CFS root (/ram) and normalise . / .. */
static void resolve(const char *in, char *out, int cap) {
    char raw[LINE_MAX];
    if (!in || !in[0]) { scpy(out, cwd, cap); return; }
    if (starts(in, "/ram")) scpy(raw, in, sizeof(raw));
    else if (in[0] == '/') { scpy(raw, "/ram", sizeof(raw)); int n = slen(raw); raw[n++] = '/'; raw[n] = 0; scpy(raw + n, in + 1, sizeof(raw) - n); }
    else { scpy(raw, cwd, sizeof(raw)); int n = slen(raw); if (raw[n-1] != '/') { raw[n++] = '/'; raw[n] = 0; } scpy(raw + n, in, sizeof(raw) - n); }

    char *parts[32]; int nparts = 0;
    char *p = raw + 4; /* skip "/ram" */
    while (*p && nparts < 32) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        int len = (int)(p - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (nparts > 0) nparts--;
            continue;
        }
        parts[nparts++] = start;
        if (*p) { *p = 0; p++; }
    }
    scpy(out, "/ram", cap);
    for (int i = 0; i < nparts; i++) {
        int n = slen(out);
        if (n + 1 + slen(parts[i]) + 1 >= cap) break;
        out[n++] = '/';
        int j = 0;
        while (parts[i][j] && n + 1 < cap) out[n++] = parts[i][j++];
        out[n] = 0;
    }
}

static char read_ch(void) {
    char cbuf[1];
    for (;;) {
        long r = sys3(SYS_READ, STDIN_FD, (long)cbuf, 1);
        if (r == 1) return cbuf[0];
    }
}

static void read_line(char *buf, int cap) {
    int len = 0;
    hist_cursor = 0; /* 0 = newest, 1 = one entry back, ... */
    for (;;) {
        char c = read_ch();
        /* Serial terminals send arrow keys as ESC [ A/B. */
        if (c == 27) {
            char a = read_ch();
            if (a != '[') continue;
            char b = read_ch();
            if (b == 'A') c = KEY_HISTORY_UP;
            else if (b == 'B') c = KEY_HISTORY_DOWN;
            else continue;
        }
        if (c == KEY_HISTORY_UP || c == KEY_HISTORY_DOWN) {
            if (!history_count) continue;
            /* hist_cursor: 0 = current line, 1 = newest entry, ... */
            if (c == KEY_HISTORY_UP) {
                if (hist_cursor < history_count) hist_cursor++;
            } else {
                if (hist_cursor > 0) hist_cursor--;
            }
            /* erase current line and redraw the recalled one */
            out("\r");
            for (int i = 0; i < len; i++) out(" ");
            out("\r");
            len = 0;
            if (hist_cursor > 0) {
                int idx = (history_next - hist_cursor + MAX_HISTORY) % MAX_HISTORY;
                const char *h = history[idx];
                while (h[len] && len + 1 < cap) {
                    buf[len] = h[len];
                    out_ch(buf[len]);
                    len++;
                }
            }
        } else if (c == '\b' || c == 127) {
            if (len > 0) { len--; out("\b \b"); }
        } else if (c == '\n' || c == '\r') {
            out("\n");
            buf[len] = 0;
            save_history(buf);
            return;
        } else if (c >= 32 && c < 127 && len + 1 < cap) {
            buf[len++] = c;
            hist_cursor = 0;
            out_ch(c);
        }
    }
}

static void cmd_help(void) {
    out("Commands:\n"
        "  help      - show this help\n"
        "  clear     - clear screen\n"
        "  echo      - print arguments\n"
        "  version   - show OS version\n"
        "  uname     - show system info\n"
        "  ls [dir]  - list directory\n"
        "  cd <dir>  - change directory\n"
        "  pwd       - print working directory\n"
        "  cat <f>   - show file contents\n"
        "  mkdir <d> - create directory\n"
        "  touch <f> - create empty file\n"
        "  rm <f>    - remove file or empty directory\n"
        "  ps        - list processes\n"
        "  free      - show memory usage\n"
        "  mount     - show mounts\n"
        "  reboot    - reboot the system\n"
        "  shutdown  - power off\n");
}

static void cmd_ls(const char *arg) {
    char path[160];
    resolve(arg, path, sizeof(path));
    static char entries[64 * sizeof(sys_dirent_t)];
    long n = sys3(SYS_LIST, (long)path, (long)entries, sizeof(entries));
    if (n < 0) { err("ls: cannot access "); err(arg ? arg : "."); err("\n"); return; }
    if (n == 0) return;
    sys_dirent_t *e = (sys_dirent_t*)entries;
    for (long i = 0; i < n; i++) {
        if (e[i].type == CFS_T_DIR) out("  <dir>  ");
        else { out("  "); outnum(e[i].size); out(" "); }
        out(e[i].name);
        out("\n");
    }
}

static void cmd_cd(const char *arg) {
    if (!arg || !arg[0]) { scpy(cwd, "/ram", sizeof(cwd)); return; }
    char path[160];
    resolve(arg, path, sizeof(path));
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) != 0 || st.type != CFS_T_DIR) {
        err("cd: no such directory: "); err(arg); err("\n");
        return;
    }
    scpy(cwd, path, sizeof(cwd));
}

static void cmd_cat(const char *arg) {
    if (!arg || !arg[0]) { err("cat: missing file name\n"); return; }
    char path[160];
    resolve(arg, path, sizeof(path));
    static char buf[3072];
    long n = sys3(SYS_READFILE, (long)path, (long)buf, sizeof(buf) - 1);
    if (n < 0) { err("cat: cannot read "); err(arg); err("\n"); return; }
    buf[n] = 0;
    out(buf);
    if (n > 0 && buf[n-1] != '\n') out("\n");
}

static void cmd_create(const char *arg, int dir) {
    if (!arg || !arg[0]) { err(dir ? "mkdir: missing name\n" : "touch: missing name\n"); return; }
    char path[160];
    resolve(arg, path, sizeof(path));
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) == 0) {
        err(dir ? "mkdir: already exists: " : "touch: already exists: ");
        err(arg); err("\n");
        return;
    }
    long r = sys1(dir ? SYS_MKDIR : SYS_CREATE, (long)path);
    if (r != 0) { err(dir ? "mkdir: failed: " : "touch: failed: "); err(arg); err("\n"); }
}

static void cmd_rm(const char *arg) {
    if (!arg || !arg[0]) { err("rm: missing name\n"); return; }
    char path[160];
    resolve(arg, path, sizeof(path));
    long r = sys1(SYS_UNLINK, (long)path);
    if (r == -1) { err("rm: not found: "); err(arg); err("\n"); }
    else if (r == -2) { err("rm: directory not empty: "); err(arg); err("\n"); }
}

static void cmd_ps(void) {
    static sys_procinfo_t list[16];
    long n = sys2(SYS_PS, (long)list, sizeof(list));
    if (n < 0) { err("ps: failed\n"); return; }
    out("  PID  PPID STATE NAME\n");
    for (long i = 0; i < n; i++) {
        const char *state = "unknown";
        switch (list[i].state) {
            case 0: state = "idle"; break;
            case 1: state = "ready"; break;
            case 2: state = "running"; break;
            case 3: state = "blocked"; break;
            case 4: state = "zombie"; break;
        }
        out("  "); outnum(list[i].pid); out("   ");
        outnum(list[i].ppid); out(" ");
        out(state);
        for (int k = slen(state); k < 8; k++) out(" ");
        out(list[i].name); out("\n");
    }
}

static void cmd_free(void) {
    static char buf[512];
    long n = sys2(SYS_MEMINFO, (long)buf, sizeof(buf) - 1);
    if (n > 0) { buf[n] = 0; out(buf); }
}
static void cmd_mount(void) {
    static char buf[512];
    long n = sys2(SYS_MOUNTINFO, (long)buf, sizeof(buf) - 1);
    if (n > 0) { buf[n] = 0; out(buf); }
}

static void run(const char *line) {
    char cmd[LINE_MAX];
    const char *p = line;
    while (*p == ' ') p++;
    int i = 0;
    while (*p && *p != ' ' && i < (int)sizeof(cmd) - 1) cmd[i++] = *p++;
    cmd[i] = 0;
    while (*p == ' ') p++;
    const char *arg = *p ? p : "";

    if (streq(cmd, "help")) cmd_help();
    else if (streq(cmd, "clear")) sys0(SYS_CLEAR);
    else if (streq(cmd, "echo")) { out(arg); out("\n"); }
    else if (streq(cmd, "version")) out("InsaneOS 0.1 x86_64\n");
    else if (streq(cmd, "uname")) out("InsaneOS 0.1 x86_64\n");
    else if (streq(cmd, "ls")) cmd_ls(arg);
    else if (streq(cmd, "cd")) cmd_cd(arg);
    else if (streq(cmd, "pwd")) { out(cwd); out("\n"); }
    else if (streq(cmd, "cat")) cmd_cat(arg);
    else if (streq(cmd, "mkdir")) cmd_create(arg, 1);
    else if (streq(cmd, "touch")) cmd_create(arg, 0);
    else if (streq(cmd, "rm")) cmd_rm(arg);
    else if (streq(cmd, "ps")) cmd_ps();
    else if (streq(cmd, "free")) cmd_free();
    else if (streq(cmd, "mount")) cmd_mount();
    else if (streq(cmd, "reboot")) { out("rebooting...\n"); sys0(SYS_REBOOT); }
    else if (streq(cmd, "shutdown")) { out("shutting down...\n"); sys0(SYS_SHUTDOWN); }
    else if (cmd[0]) { err("ish: command not found: "); err(cmd); err("\n"); }
}

void _start(void) {
    static char line[LINE_MAX];
    /* PID 1 writes this marker after its final startup message; waiting for
     * it keeps the prompt from rendering on top of that message. The bound
     * avoids hanging forever if init failed to create it. */
    {
        char probe[1];
        for (int i = 0; i < 2000; i++) {
            /* An existing (empty) file reads as 0; a missing one as -1. */
            if (sys3(SYS_READFILE, (long)"/ram/tmp/.init_done", (long)probe, 1) >= 0) break;
            sys0(SYS_YIELD);
        }
        sys1(SYS_UNLINK, (long)"/ram/tmp/.init_done");
    }
    for (;;) {
        out("ish-0.1# ");
        read_line(line, sizeof(line));
        run(line);
    }
}
