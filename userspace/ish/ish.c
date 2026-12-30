/*
 * ISH - InsaneOS Shell (PID 2)
 * All filesystem access goes through CFS syscalls; no shell responses are
 * hardcoded except the command dispatch itself.
 */
#include <stdint.h>
#include "syscall.h"

#define MAX_HISTORY 16
#define LINE_MAX 512
#define MAX_STAGES 4 /* commands per pipeline */

static inline long sys3(long n, long a1, long a2, long a3) {
    long ret;
    __asm__ volatile ("int $0x80" : "=a"(ret)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}
static inline long sys4(long n, long a1, long a2, long a3, long a4) {
    /* The ABI passes the 4th argument in r10. */
    register long r10 __asm__("r10") = a4;
    long ret;
    __asm__ volatile ("int $0x80" : "=a"(ret)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                      : "rcx", "r11", "memory");
    return ret;
}
static inline long sys0(long n) { return sys3(n, 0, 0, 0); }
static inline long sys1(long n, long a1) { return sys3(n, a1, 0, 0); }
static inline long sys2(long n, long a1, long a2) { return sys3(n, a1, a2, 0); }

/* SYS_BLKINFO: fill buffer with sys_blkinfo_t entries, return count. */
static long sys_blkinfo(sys_blkinfo_t *buf, int max) {
    return sys2(SYS_BLKINFO, (long)buf, (long)(max * sizeof(sys_blkinfo_t)));
}

/*
 * Output sink. When capture_len >= 0, command output is buffered so it can be
 * redirected to a file with > or >> instead of being printed.
 */
#define CAPTURE_MAX 262144
static char capture[CAPTURE_MAX];
static int capture_len = -1;
static int capture_truncated = 0;

static void out_ch(char c) {
    if (capture_len >= 0) {
        if (capture_len < (int)sizeof(capture)) capture[capture_len++] = c;
        else capture_truncated = 1;
        return;
    }
    sys3(SYS_WRITE, STDOUT_FD, (long)&c, 1);
}
static void out(const char *s) {
    if (capture_len >= 0) { while (*s) out_ch(*s++); return; }
    long n = 0; while (s[n]) n++;
    sys3(SYS_WRITE, STDOUT_FD, (long)s, n);
}
static void err(const char *s) {
    long n = 0; while (s[n]) n++;
    sys3(SYS_WRITE, STDERR_FD, (long)s, n);
}
static void errnum(long v) {
    char tmp[24]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v > 0) { tmp[i++] = '0' + (v % 10); v /= 10; }
    while (i) { char c = tmp[--i]; sys3(SYS_WRITE, STDERR_FD, (long)&c, 1); }
}
static void outnum(long v) {
    char tmp[24]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v > 0) { tmp[i++] = '0' + (v % 10); v /= 10; }
    while (i) out_ch(tmp[--i]);
}
static void outoct(unsigned long v) {
    char tmp[24]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v) { tmp[i++] = '0' + (v & 7); v >>= 3; }
    while (i) out_ch(tmp[--i]);
}
static void outhex(unsigned long v, int digits) {
    const char *d = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--) out_ch(d[(v >> (i * 4)) & 0xF]);
}
static void pad2(long v) { if (v < 10) out_ch('0'); outnum(v); }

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
/* Joins a directory and an entry name with exactly one slash. */
static void join_path(const char *dir, const char *name, char *out, int cap) {
    scpy(out, dir, cap);
    int l = slen(out);
    if (l > 0 && out[l-1] != '/') { out[l++] = '/'; out[l] = 0; }
    scpy(out + l, name, cap - l);
}
static int atoi_(const char *s) {
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}
static int is_number(const char *s) {
    if (!s || !*s) return 0;
    if (*s == '-') s++;
    if (!*s) return 0;
    while (*s) { if (*s < '0' || *s > '9') return 0; s++; }
    return 1;
}
static int contains_n(const char *hay, long n, const char *needle) {
    long m = slen(needle);
    if (m == 0) return 1;
    for (long i = 0; i + m <= n; i++) {
        long j = 0;
        while (j < m && hay[i + j] == needle[j]) j++;
        if (j == m) return 1;
    }
    return 0;
}
/* Copies the next whitespace-separated token; returns NULL at end of input. */
static const char *next_tok(const char **pp, char *dst, int cap) {
    const char *p = *pp;
    while (*p == ' ') p++;
    if (!*p) { *pp = p; return 0; }
    int i = 0;
    while (*p && *p != ' ' && i < cap - 1) dst[i++] = *p++;
    dst[i] = 0;
    while (*p == ' ') p++;
    *pp = p;
    return dst;
}

static char cwd[SYS_PATH_MAX] = "/ram";
static char history[MAX_HISTORY][LINE_MAX];
static int history_count = 0, history_next = 0, hist_cursor = 0;
/* Per-depth directory listing space shared by tree/find/rm -r recursion. */
static char tree_entries[6][32 * sizeof(sys_dirent_t)];

static void save_history(const char *line) {
    if (line[0] == 0) return;
    if (history_count && streq(line, history[(history_next - 1 + MAX_HISTORY) % MAX_HISTORY])) {
        hist_cursor = 0;
        return; /* do not store consecutive duplicates */
    }
    scpy(history[history_next], line, LINE_MAX);
    history_next = (history_next + 1) % MAX_HISTORY;
    if (history_count < MAX_HISTORY) history_count++;
    hist_cursor = 0;
}

/* Resolve a path relative to CFS root (/ram) and normalise ., .. and
 * repeated/trailing slashes. ".." never climbs above the mount root. */
static int resolve(const char *in, char *out, int cap) {
    if (!out || cap <= 0) return -1;
    char work[LINE_MAX + SYS_PATH_MAX + 8];
    if (!in || !in[0]) {
        if (slen(cwd) >= cap) return -1;
        scpy(out, cwd, cap);
        return 0;
    }
    int inlen = slen(in);
    if (in[0] == '/') {
        if (inlen >= (int)sizeof(work)) return -1;
        for (int i = 0; i <= inlen; i++) work[i] = in[i];
    } else {
        int cl = slen(cwd);
        if (cl + 1 + inlen >= (int)sizeof(work)) return -1;
        for (int i = 0; i < cl; i++) work[i] = cwd[i];
        work[cl] = '/';
        for (int i = 0; i <= inlen; i++) work[cl + 1 + i] = in[i];
    }

    char norm[SYS_PATH_MAX];
    int n = 0;
    norm[n++] = '/';
    norm[n++] = 'r';
    norm[n++] = 'a';
    norm[n++] = 'm';
    norm[n] = 0;
    const int base = 4;

    const char *p = work;
    while (*p == '/') p++;
    if (p[0] == 'r' && p[1] == 'a' && p[2] == 'm' &&
        (p[3] == '\0' || p[3] == '/'))
        p += 3;

    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        int len = (int)(p - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (n > base) {
                while (n > base && norm[n - 1] != '/') n--;
                if (n > base) n--;
                norm[n] = 0;
            }
            continue;
        }
        if (n + 1 + len >= (int)sizeof(norm)) return -1;
        norm[n++] = '/';
        for (int i = 0; i < len; i++) norm[n++] = start[i];
        norm[n] = 0;
    }
    if (n >= cap) return -1;
    for (int i = 0; i <= n; i++) out[i] = norm[i];
    return 0;
}

static int resolve_or_err(const char *in, char *out, int cap, const char *who) {
    if (resolve(in, out, cap) == 0) return 0;
    err(who);
    err(": path too long\n");
    return -1;
}

/* ------------------------------------------------------- whole-file access */

#define FILEBUF_MAX 65536
static char filebuf[FILEBUF_MAX];

/*
 * Reads a whole file into filebuf in chunks. Returns the length, -1 if the
 * file is missing/unreadable, or -2 if it does not fit (never truncates
 * silently).
 */
static long read_file(const char *path) {
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) != 0) return -1;
    if (st.type != CFS_T_FILE) return -1;
    if (st.size > FILEBUF_MAX) return -2;
    long total = 0;
    while (total < (long)st.size) {
        long want = (long)st.size - total;
        if (want > FILEBUF_MAX - total) want = FILEBUF_MAX - total;
        long n = sys4(SYS_READFILE, (long)path, (long)(filebuf + total), want, total);
        if (n <= 0) break;
        total += n;
    }
    return total;
}

/* Reports a read_file() failure; returns 1 when the read succeeded. */
static int read_ok(const char *arg, const char *who, long n) {
    if (n >= 0) return 1;
    err(who); err(": ");
    if (n == -2) { err("file too large: "); err(arg); }
    else { err("cannot read "); err(arg); }
    err("\n");
    return 0;
}

/* Output of the previous pipeline stage, used as stdin (see run()). */
static char pipe_buf[65536];
static long stdin_len = -1;

/*
 * Loads a file into filebuf, or the previous pipeline stage when the file
 * argument is empty or "-". Returns bytes read, a read_file() error, or -3
 * when there is no file name and no piped input.
 */
static long load_input(const char *file) {
    if ((!file || !file[0] || streq(file, "-")) && stdin_len >= 0) {
        long n = stdin_len > FILEBUF_MAX ? FILEBUF_MAX : stdin_len;
        for (long i = 0; i < n; i++) filebuf[i] = pipe_buf[i];
        return n;
    }
    if (!file || !file[0]) return -3;
    char path[SYS_PATH_MAX];
    if (resolve(file, path, sizeof(path)) != 0) return -1;
    return read_file(path);
}

static const char *input_name(const char *file) {
    return (file && file[0] && !streq(file, "-")) ? file : "(stdin)";
}

static void input_err(const char *who, const char *file, long n) {
    if (n == -3) { err(who); err(": missing file name\n"); return; }
    err(who); err(": ");
    if (n == -2) { err("file too large: "); err(file); }
    else { err("cannot read "); err(file); }
    err("\n");
}

/* Text tools refuse to spew raw binary into the terminal. */
static int looks_binary(const char *buf, long n) {
    for (long i = 0; i < n && i < 4096; i++)
        if (buf[i] == 0) return 1;
    return 0;
}

static void binary_note(const char *who, const char *arg) {
    err(who); err(": "); err(arg); err(": binary file (use hexdump)\n");
}

/* ---------------------------------------------------------------- line edit */

#define K_UP    -1
#define K_DOWN  -2
#define K_LEFT  -3
#define K_RIGHT -4
#define K_HOME  -5
#define K_END   -6
#define K_DEL   -7

static char read_ch(void) {
    char cbuf[1];
    for (;;) {
        long r = sys3(SYS_READ, STDIN_FD, (long)cbuf, 1);
        if (r == 1) return cbuf[0];
    }
}

static void redraw(const char *prompt, const char *buf, int len, int pos);

static const char *command_names[] = {
    "help", "clear", "echo", "version", "uname", "ls", "cd", "pwd", "cat",
    "head", "tail", "grep", "wc", "hexdump", "stat", "tree", "cp", "mv",
    "mkdir", "touch", "rm", "history", "ps", "free", "mount", "uptime",
    "date", "sleep", "reboot", "shutdown", "dmesg", "hostname", "lspci",
    "find", "seq", "which", "time", "more", "sort", "lsblk", "blkread",
    "blkwrite", "blkflush", "mkfs.cfs", "id", "run", 0
};

/* Tab completion for the command name at the start of the line. */
static void complete_cmd(const char *prompt, char *buf, int *lenp, int *posp, int cap) {
    int len = *lenp, pos = *posp;
    if (pos != len || len == 0) return;
    for (int i = 0; i < len; i++) if (buf[i] == ' ') return;

    const char *first = 0;
    int matches = 0, common = 0;
    for (int i = 0; command_names[i]; i++) {
        const char *name = command_names[i];
        int j = 0;
        while (j < len && name[j] == buf[j]) j++;
        if (j < len) continue;
        if (!matches) { first = name; common = slen(name); }
        else { int k = 0; while (k < common && first[k] == name[k]) k++; common = k; }
        matches++;
    }
    if (!matches) return;

    if (matches == 1) {
        while (len < slen(first) && len + 1 < cap) { buf[len] = first[len]; len++; }
        if (len + 1 < cap) buf[len++] = ' ';
        buf[len] = 0;
        *lenp = len; *posp = len;
        redraw(prompt, buf, len, len);
        return;
    }
    if (common > len) {
        while (len < common && len + 1 < cap) { buf[len] = first[len]; len++; }
        buf[len] = 0;
        *lenp = len; *posp = len;
        redraw(prompt, buf, len, len);
        return;
    }
    /* Ambiguous: show all candidates, then redraw the input line. */
    out("\n");
    for (int i = 0; command_names[i]; i++) {
        const char *name = command_names[i];
        int j = 0;
        while (j < len && name[j] == buf[j]) j++;
        if (j < len) continue;
        out(name); out("  ");
    }
    out("\n");
    redraw(prompt, buf, len, pos);
}

static void redraw(const char *prompt, const char *buf, int len, int pos) {
    out("\r");
    out(prompt);
    for (int i = 0; i < len; i++) out_ch(buf[i]);
    out("\x1b[J"); /* erase leftovers from a previously longer line */
    for (int i = len; i > pos; i--) out_ch('\b');
}

static void read_line(const char *prompt, char *buf, int cap) {
    int len = 0, pos = 0;
    hist_cursor = 0;
    buf[0] = 0;
    out(prompt);
    for (;;) {
        int k = (unsigned char)read_ch();
        if (k == 27) { /* ESC: decode terminal key sequences */
            int a = (unsigned char)read_ch();
            if (a == '[') {
                int b = (unsigned char)read_ch();
                if (b >= '0' && b <= '9') {
                    int num = b - '0', d;
                    do {
                        d = (unsigned char)read_ch();
                        if (d >= '0' && d <= '9') num = num * 10 + (d - '0');
                    } while (d >= '0' && d <= '9');
                    if (d != '~') continue;
                    if (num == 1) k = K_HOME;
                    else if (num == 3) k = K_DEL;
                    else if (num == 4) k = K_END;
                    else continue;
                } else if (b == 'A') k = K_UP;
                else if (b == 'B') k = K_DOWN;
                else if (b == 'C') k = K_RIGHT;
                else if (b == 'D') k = K_LEFT;
                else if (b == 'H') k = K_HOME;
                else if (b == 'F') k = K_END;
                else continue;
            } else if (a == 'O') {
                int b = (unsigned char)read_ch();
                if (b == 'H') k = K_HOME;
                else if (b == 'F') k = K_END;
                else continue;
            } else continue;
        }
        if (k == KEY_HISTORY_UP) k = K_UP;
        else if (k == KEY_HISTORY_DOWN) k = K_DOWN;

        if (k == K_UP || k == K_DOWN) {
            if (!history_count) continue;
            if (k == K_UP) { if (hist_cursor < history_count) hist_cursor++; }
            else { if (hist_cursor > 0) hist_cursor--; }
            len = 0;
            if (hist_cursor > 0) {
                int idx = (history_next - hist_cursor + MAX_HISTORY) % MAX_HISTORY;
                const char *h = history[idx];
                while (h[len] && len + 1 < cap) { buf[len] = h[len]; len++; }
            }
            buf[len] = 0;
            pos = len;
            redraw(prompt, buf, len, pos);
        } else if (k == K_LEFT) {
            if (pos > 0) { pos--; out_ch('\b'); }
        } else if (k == K_RIGHT) {
            if (pos < len) { out_ch(buf[pos]); pos++; }
        } else if (k == K_HOME) {
            while (pos > 0) { out_ch('\b'); pos--; }
        } else if (k == K_END) {
            while (pos < len) { out_ch(buf[pos]); pos++; }
        } else if (k == K_DEL) {
            if (pos < len) {
                for (int i = pos; i < len - 1; i++) buf[i] = buf[i + 1];
                len--;
                redraw(prompt, buf, len, pos);
            }
        } else if (k == '\t') {
            complete_cmd(prompt, buf, &len, &pos, cap);
        } else if (k == '\b' || k == 127) {
            if (pos > 0) {
                for (int i = pos - 1; i < len - 1; i++) buf[i] = buf[i + 1];
                len--; pos--;
                redraw(prompt, buf, len, pos);
            }
        } else if (k == 3) { /* Ctrl+C: cancel the line */
            out("^C\n");
            buf[0] = 0;
            return;
        } else if (k == 12) { /* Ctrl+L: clear and redraw */
            sys0(SYS_CLEAR);
            redraw(prompt, buf, len, pos);
        } else if (k == 21) { /* Ctrl+U: kill before cursor */
            for (int i = pos; i < len; i++) buf[i - pos] = buf[i];
            len -= pos; pos = 0;
            redraw(prompt, buf, len, pos);
        } else if (k == 11) { /* Ctrl+K: kill after cursor */
            len = pos;
            redraw(prompt, buf, len, pos);
        } else if (k == 23) { /* Ctrl+W: kill previous word */
            int i = pos;
            while (i > 0 && buf[i - 1] == ' ') i--;
            while (i > 0 && buf[i - 1] != ' ') i--;
            int n = pos - i;
            for (int j = i; j + n < len; j++) buf[j] = buf[j + n];
            len -= n; pos = i;
            redraw(prompt, buf, len, pos);
        } else if (k == 1) { /* Ctrl+A */
            while (pos > 0) { out_ch('\b'); pos--; }
        } else if (k == 5) { /* Ctrl+E */
            while (pos < len) { out_ch(buf[pos]); pos++; }
        } else if (k == '\n' || k == '\r') {
            out("\n");
            buf[len] = 0;
            save_history(buf);
            return;
        } else if (k >= 32 && k < 127 && len + 1 < cap) {
            for (int i = len; i > pos; i--) buf[i] = buf[i - 1];
            buf[pos++] = (char)k;
            len++;
            redraw(prompt, buf, len, pos);
        }
    }
}

/* ---------------------------------------------------------------- commands */

static void cmd_help(void) {
    out("Commands:\n"
        "  help        - show this help\n"
        "  clear       - clear screen\n"
        "  echo <text> - print arguments\n"
        "  version     - show OS version\n"
        "  uname       - show system info\n"
        "  ls [dir]    - list directory\n"
        "  cd <dir>    - change directory\n"
        "  pwd         - print working directory\n"
        "  cat <f>     - show file contents\n"
        "  head <f>    - first 10 lines (-n N for count)\n"
        "  tail <f>    - last 10 lines (-n N for count)\n"
        "  grep <p> <f> - print lines matching pattern\n"
        "  wc <f>      - count lines, words, bytes\n"
        "  hexdump <f> - hex + ASCII dump\n"
        "  stat <f>    - show file metadata\n"
        "  tree [dir]  - recursive directory tree\n"
        "  find <d> [n] - list paths under a directory\n"
        "  cp <src> <dst> - copy file\n"
        "  mv <src> <dst> - rename or move\n"
        "  mkdir <d>   - create directory\n"
        "  touch <f>   - create empty file\n"
        "  rm <f>      - remove file or empty directory\n"
        "  rm -r <d>   - remove directory recursively\n"
        "  history     - show command history\n"
        "  ps          - list processes\n"
        "  free        - show memory usage\n"
        "  mount       - show mounted filesystems\n"
        "  mount <dev> <dir> - mount a CFS filesystem from a block device\n"
        "  uptime      - time since boot\n"
        "  date        - show RTC date and time\n"
        "  sleep <s>   - wait for seconds\n"
        "  more <f>    - page through a file\n"
        "  sort [-u] <f> - sort lines (-u removes duplicates)\n"
        "  seq <n>     - print numbers 1..n\n"
        "  which <c>   - check whether a command exists\n"
        "  time <cmd>  - measure how long a command takes\n"
        "  cmd > file  - write output to a file (>> appends)\n"
        "  cmd1 | cmd2 - pipe output into the next command\n"
        "  dmesg       - show the kernel boot log\n"
        "  hostname    - show the system hostname\n"
        "  lspci       - list PCI devices\n"
        "  lsblk       - list block devices\n"
        "  blkread <dev> <lba> [n] - dump block device sectors\n"
        "  blkwrite <dev> <lba> <hex> - write hex bytes to one sector\n"
        "  blkflush <dev> - flush block device caches\n"
        "  mkfs.cfs <dev> - format a block device as empty CFS\n"
        "  id          - show uid and capabilities\n"
        "  run <file>  - spawn an ELF and wait for it\n"
        "  reboot      - reboot the system\n"
        "  shutdown    - power off\n");
}

static void cmd_ls(const char *arg) {
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg, path, sizeof(path), "ls") != 0) return;
    static char entries[256 * sizeof(sys_dirent_t)];
    long n = sys3(SYS_LIST, (long)path, (long)entries, sizeof(entries));
    if (n < 0) { err("ls: cannot access "); err(arg && arg[0] ? arg : "."); err("\n"); return; }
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
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg, path, sizeof(path), "cd") != 0) return;
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) != 0 || st.type != CFS_T_DIR) {
        err("cd: no such directory: "); err(arg); err("\n");
        return;
    }
    scpy(cwd, path, sizeof(cwd));
}

#define STREAM_MAX 1024
static char stream[STREAM_MAX];

/* Streams a whole file through out_ch in chunks (no size limit). */
static void cmd_cat(const char *arg) {
    if (!arg || !arg[0] || streq(arg, "-")) {
        if (stdin_len < 0) { err("cat: missing file name\n"); return; }
        if (capture_len < 0 && looks_binary(pipe_buf, stdin_len)) { binary_note("cat", "(stdin)"); return; }
        for (long i = 0; i < stdin_len; i++) out_ch(pipe_buf[i]);
        return;
    }
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg, path, sizeof(path), "cat") != 0) return;
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) != 0 || st.type != CFS_T_FILE) {
        err("cat: cannot read "); err(arg); err("\n");
        return;
    }
    long off = 0;
    char last = '\n';
    for (;;) {
        long n = sys4(SYS_READFILE, (long)path, (long)stream, STREAM_MAX, off);
        if (n <= 0) break;
        if (off == 0 && capture_len < 0 && looks_binary(stream, n)) { binary_note("cat", arg); return; }
        for (long i = 0; i < n; i++) out_ch(stream[i]);
        last = stream[n-1];
        off += n;
    }
    if (capture_len < 0 && off > 0 && last != '\n') out("\n");
}

static void cmd_create(const char *arg, int dir) {
    if (!arg || !arg[0]) { err(dir ? "mkdir: missing name\n" : "touch: missing name\n"); return; }
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg, path, sizeof(path), dir ? "mkdir" : "touch") != 0) return;
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) == 0) {
        err(dir ? "mkdir: already exists: " : "touch: already exists: ");
        err(arg); err("\n");
        return;
    }
    long r = sys1(dir ? SYS_MKDIR : SYS_CREATE, (long)path);
    if (r != 0) {
        if (r == -3) err(dir ? "mkdir: already exists: " : "touch: already exists: ");
        else if (r == -2) err(dir ? "mkdir: no such parent directory: " : "touch: no such parent directory: ");
        else if (r == -5) err(dir ? "mkdir: permission denied: " : "touch: permission denied: ");
        else err(dir ? "mkdir: failed: " : "touch: failed: ");
        err(arg); err("\n");
    }
}

static void rm_rec(const char *path, int depth) {
    if (depth > 5) return;
    long n = sys3(SYS_LIST, (long)path, (long)tree_entries[depth], sizeof(tree_entries[depth]));
    if (n >= 0) {
        sys_dirent_t *e = (sys_dirent_t*)tree_entries[depth];
        for (long i = 0; i < n; i++) {
            char child[SYS_PATH_MAX];
            join_path(path, e[i].name, child, sizeof(child));
            if (e[i].type == CFS_T_DIR) rm_rec(child, depth + 1);
            sys1(SYS_UNLINK, (long)child);
        }
    }
    sys1(SYS_UNLINK, (long)path);
}

static void cmd_rm(const char *arg) {
    if (!arg || !arg[0]) { err("rm: missing name\n"); return; }
    int recursive = 0;
    if (starts(arg, "-r ")) {
        recursive = 1;
        arg += 3;
        while (*arg == ' ') arg++;
    } else if (streq(arg, "-r")) { err("rm: missing name\n"); return; }
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg, path, sizeof(path), "rm") != 0) return;
    if (recursive) {
        if (streq(path, "/ram") || streq(path, "/ram/")) {
            err("rm: refusing to remove the root filesystem\n");
            return;
        }
        rm_rec(path, 0);
        return;
    }
    long r = sys1(SYS_UNLINK, (long)path);
    if (r == -1) { err("rm: not found: "); err(arg); err("\n"); }
    else if (r == -2) { err("rm: directory not empty: "); err(arg); err("\n"); }
    else if (r == -5) { err("rm: permission denied: "); err(arg); err("\n"); }
}

static void cmd_stat(const char *arg) {
    if (!arg || !arg[0]) { err("stat: missing file name\n"); return; }
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg, path, sizeof(path), "stat") != 0) return;
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) != 0) {
        err("stat: cannot stat "); err(arg); err("\n");
        return;
    }
    out("  file: "); out(path); out("\n");
    out("  type: "); out(st.type == CFS_T_DIR ? "directory" : "file"); out("\n");
    out("  size: "); outnum(st.size); out("\n");
    out("  mode: "); outoct(st.perms); out("\n");
}

static void cmd_cp(const char *arg, int move) {
    char tok[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, tok, sizeof(tok))) {
        err(move ? "mv: missing source\n" : "cp: missing source\n");
        return;
    }
    char src[SYS_PATH_MAX], srcname[LINE_MAX];
    scpy(srcname, tok, sizeof(srcname));
    if (resolve_or_err(tok, src, sizeof(src), move ? "mv" : "cp") != 0) return;
    if (!next_tok(&p, tok, sizeof(tok))) {
        err(move ? "mv: missing destination\n" : "cp: missing destination\n");
        return;
    }
    char dst[SYS_PATH_MAX];
    if (resolve_or_err(tok, dst, sizeof(dst), move ? "mv" : "cp") != 0) return;

    if (move) {
        long r = sys2(SYS_RENAME, (long)src, (long)dst);
        if (r == 0) return;
        if (r == -1) { err("mv: not found: "); err(srcname); err("\n"); }
        else if (r == -2) { err("mv: destination exists: "); err(tok); err("\n"); }
        else if (r == -5) { err("mv: permission denied\n"); }
        else { err("mv: failed\n"); }
        return;
    }

    long n = read_file(src);
    if (!read_ok(srcname, "cp", n)) return;
    if (sys3(SYS_WRITEFILE, (long)dst, (long)filebuf, n) < 0)
        err("cp: cannot write destination\n");
}

static void wc_count(const char *b, long n, long *lines, long *words, int *inword) {
    for (long i = 0; i < n; i++) {
        char c = b[i];
        if (c == '\n') (*lines)++;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') *inword = 0;
        else if (!*inword) { *inword = 1; (*words)++; }
    }
}

static void cmd_wc(const char *arg) {
    long lines = 0, words = 0, total = 0;
    int inword = 0;
    if (!arg || !arg[0] || streq(arg, "-")) {
        if (stdin_len < 0) { err("wc: missing file name\n"); return; }
        wc_count(pipe_buf, stdin_len, &lines, &words, &inword);
        total = stdin_len;
    } else {
        char path[SYS_PATH_MAX];
        if (resolve_or_err(arg, path, sizeof(path), "wc") != 0) return;
        static sys_dirent_t st;
        if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) != 0 || st.type != CFS_T_FILE) {
            err("wc: cannot read "); err(arg); err("\n");
            return;
        }
        for (;;) {
            long n = sys4(SYS_READFILE, (long)path, (long)stream, STREAM_MAX, total);
            if (n <= 0) break;
            wc_count(stream, n, &lines, &words, &inword);
            total += n;
        }
    }
    outnum(lines); out(" "); outnum(words); out(" "); outnum(total);
    if (arg && arg[0] && !streq(arg, "-")) { out(" "); out(arg); }
    out("\n");
}

static void cmd_headtail(const char *arg, int tail) {
    char toks[3][LINE_MAX];
    int nt = 0;
    const char *p = arg;
    while (nt < 3 && next_tok(&p, toks[nt], LINE_MAX)) nt++;
    const char *who = tail ? "tail" : "head";
    int count = 10;
    const char *file = "";
    if (nt >= 1 && streq(toks[0], "-n")) {
        if (nt < 2 || !is_number(toks[1])) { err(who); err(": invalid line count\n"); return; }
        count = atoi_(toks[1]);
        if (nt >= 3) file = toks[2];
    } else if (nt >= 1 && toks[0][0] == '-' && is_number(toks[0] + 1)) {
        count = atoi_(toks[0] + 1);
        if (nt >= 2) file = toks[1];
    } else if (nt >= 1) {
        file = toks[0];
    }
    if (count < 0) count = 0;

    long n = load_input(file);
    if (n < 0) { input_err(who, file, n); return; }
    if (capture_len < 0 && looks_binary(filebuf, n)) { binary_note(who, input_name(file)); return; }

    if (!tail) {
        long i = 0; int printed = 0;
        while (i < n && printed < count) {
            char c = filebuf[i++];
            out_ch(c);
            if (c == '\n') printed++;
        }
        if (capture_len < 0 && i > 0 && filebuf[i-1] != '\n') out("\n");
    } else {
        long total = 0;
        for (long i = 0; i < n; i++) if (filebuf[i] == '\n') total++;
        if (n > 0 && filebuf[n-1] != '\n') total++;
        long skip = total > count ? total - count : 0;
        long i = 0, line = 0;
        while (i < n && line < skip) { if (filebuf[i] == '\n') line++; i++; }
        for (long j = i; j < n; j++) out_ch(filebuf[j]);
        if (capture_len < 0 && n > 0 && filebuf[n-1] != '\n') out("\n");
    }
}

static void cmd_grep(const char *arg) {
    char pat[LINE_MAX], file[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, pat, sizeof(pat))) {
        err("usage: grep <pattern> [file]\n");
        return;
    }
    file[0] = 0;
    next_tok(&p, file, sizeof(file));
    long n = load_input(file);
    if (n < 0) { input_err("grep", file, n); return; }
    if (looks_binary(filebuf, n)) {
        if (contains_n(filebuf, n, pat)) { err("Binary file "); err(input_name(file)); err(" matches\n"); }
        return;
    }
    long i = 0, lineno = 1;
    while (i < n) {
        long start = i;
        while (i < n && filebuf[i] != '\n') i++;
        long endline = i;
        if (i < n) i++;
        if (contains_n(filebuf + start, endline - start, pat)) {
            outnum(lineno); out(": ");
            for (long j = start; j < endline; j++) out_ch(filebuf[j]);
            out("\n");
        }
        lineno++;
    }
}

static int tree_budget;
static void tree_rec(const char *path, int depth) {
    if (depth >= 6 || tree_budget <= 0) return;
    long n = sys3(SYS_LIST, (long)path, (long)tree_entries[depth], sizeof(tree_entries[depth]));
    if (n < 0) return;
    sys_dirent_t *e = (sys_dirent_t*)tree_entries[depth];
    for (long i = 0; i < n && tree_budget > 0; i++) {
        for (int k = 0; k < depth; k++) out("  ");
        out(e[i].name);
        if (e[i].type == CFS_T_DIR) {
            out("/\n");
            tree_budget--;
            char child[SYS_PATH_MAX];
            join_path(path, e[i].name, child, sizeof(child));
            tree_rec(child, depth + 1);
        } else {
            out("  "); outnum(e[i].size); out("\n");
            tree_budget--;
        }
    }
}
static void cmd_tree(const char *arg) {
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg && arg[0] ? arg : ".", path, sizeof(path), "tree") != 0) return;
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)path, (long)&st, sizeof(st)) != 0) {
        err("tree: cannot access "); err(arg && arg[0] ? arg : "."); err("\n");
        return;
    }
    out(path); out("\n");
    if (st.type != CFS_T_DIR) return;
    tree_budget = 200;
    tree_rec(path, 1);
    if (tree_budget <= 0) out("... (truncated)\n");
}

static void find_rec(const char *path, const char *needle, int depth, int maxdepth) {
    if (depth > maxdepth) return;
    long n = sys3(SYS_LIST, (long)path, (long)tree_entries[depth], sizeof(tree_entries[depth]));
    if (n < 0) return;
    sys_dirent_t *e = (sys_dirent_t*)tree_entries[depth];
    for (long i = 0; i < n; i++) {
        char child[SYS_PATH_MAX];
        join_path(path, e[i].name, child, sizeof(child));
        if (!needle[0] || contains_n(child, slen(child), needle)) { out(child); out("\n"); }
        if (e[i].type == CFS_T_DIR) find_rec(child, needle, depth + 1, maxdepth);
    }
}

/* find <dir> [name|maxdepth] [maxdepth] */
static void cmd_find(const char *arg) {
    char tok[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, tok, sizeof(tok))) { err("usage: find <dir> [name] [maxdepth]\n"); return; }
    char root[SYS_PATH_MAX];
    if (resolve_or_err(tok, root, sizeof(root), "find") != 0) return;
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)root, (long)&st, sizeof(st)) != 0) {
        err("find: cannot access "); err(tok); err("\n");
        return;
    }
    if (st.type != CFS_T_DIR) { out(root); out("\n"); return; }

    char needle[LINE_MAX] = "";
    int maxdepth = 5;
    char second[LINE_MAX];
    if (next_tok(&p, second, sizeof(second))) {
        if (is_number(second)) {
            maxdepth = atoi_(second);
        } else {
            scpy(needle, second, sizeof(needle));
            if (next_tok(&p, second, sizeof(second)) && is_number(second)) maxdepth = atoi_(second);
        }
    }
    if (maxdepth < 0) maxdepth = 0;
    if (maxdepth > 5) maxdepth = 5;
    out(root); out("\n");
    find_rec(root, needle, 1, maxdepth);
}

static void cmd_more(const char *arg) {
    long n = load_input(arg);
    if (n < 0) { input_err("more", arg, n); return; }
    if (capture_len < 0 && looks_binary(filebuf, n)) { binary_note("more", input_name(arg)); return; }
    long i = 0;
    int lines = 0;
    while (i < n) {
        char c = filebuf[i++];
        out_ch(c);
        if (c != '\n') continue;
        if (++lines >= 22 && i < n) {
            out("-- more --");
            char k;
            do { k = read_ch(); } while (k == 0);
            out("\r          \r");
            if (k == 'q' || k == 3) return;
            lines = 0;
        }
    }
}

static int line_cmp(const char *a, int la, const char *b, int lb) {
    int i = 0;
    while (i < la && i < lb) {
        if (a[i] != b[i]) return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
        i++;
    }
    return la - lb;
}

/* sort [-u] <file>: sorts lines, -u also removes duplicates. */
static void cmd_sort(const char *arg) {
    int unique = 0;
    const char *file = arg;
    if (starts(arg, "-u")) { unique = 1; file = arg + 2; while (*file == ' ') file++; }
    long n = load_input(file);
    if (n < 0) { input_err("sort", file, n); return; }

    #define SORT_MAX_LINES 16384
    static int offs[SORT_MAX_LINES], lens[SORT_MAX_LINES];
    int count = 0;
    long i = 0;
    while (i < n) {
        long s0 = i;
        while (i < n && filebuf[i] != '\n') i++;
        if (count >= SORT_MAX_LINES) { err("sort: too many lines\n"); return; }
        offs[count] = (int)s0;
        lens[count] = (int)(i - s0);
        count++;
        if (i < n) i++;
    }
    /* heapsort by line content */
    for (int start = count / 2 - 1; start >= 0; start--) {
        int root = start;
        for (;;) {
            int child = root * 2 + 1;
            if (child >= count) break;
            if (child + 1 < count &&
                line_cmp(filebuf + offs[child], lens[child],
                         filebuf + offs[child + 1], lens[child + 1]) < 0)
                child++;
            if (line_cmp(filebuf + offs[root], lens[root],
                         filebuf + offs[child], lens[child]) < 0) {
                int to = offs[root], tl = lens[root];
                offs[root] = offs[child]; lens[root] = lens[child];
                offs[child] = to; lens[child] = tl;
                root = child;
            } else break;
        }
    }
    for (int end = count - 1; end > 0; end--) {
        int to = offs[0], tl = lens[0];
        offs[0] = offs[end]; lens[0] = lens[end];
        offs[end] = to; lens[end] = tl;
        int root = 0;
        for (;;) {
            int child = root * 2 + 1;
            if (child >= end) break;
            if (child + 1 < end &&
                line_cmp(filebuf + offs[child], lens[child],
                         filebuf + offs[child + 1], lens[child + 1]) < 0)
                child++;
            if (line_cmp(filebuf + offs[root], lens[root],
                         filebuf + offs[child], lens[child]) < 0) {
                int o = offs[root], l = lens[root];
                offs[root] = offs[child]; lens[root] = lens[child];
                offs[child] = o; lens[child] = l;
                root = child;
            } else break;
        }
    }
    for (int a = 0; a < count; a++) {
        if (unique && a > 0 &&
            line_cmp(filebuf + offs[a], lens[a], filebuf + offs[a - 1], lens[a - 1]) == 0) continue;
        for (int j = 0; j < lens[a]; j++) out_ch(filebuf[offs[a] + j]);
        out("\n");
    }
}

static void cmd_seq(const char *arg) {
    if (!arg || !arg[0]) { err("seq: missing number\n"); return; }
    if (!is_number(arg)) { err("seq: invalid number: "); err(arg); err("\n"); return; }
    long n = atoi_(arg);
    if (n > 10000) { err("seq: capped at 10000\n"); n = 10000; }
    for (long i = 1; i <= n; i++) { outnum(i); out("\n"); }
}

static int known_command(const char *name) {
    for (int i = 0; command_names[i]; i++)
        if (streq(command_names[i], name)) return 1;
    return 0;
}

static void cmd_hexdump(const char *arg) {
    long n = load_input(arg);
    if (n < 0) { input_err("hexdump", arg, n); return; }
    const unsigned char *buf = (const unsigned char*)filebuf;
    for (long off = 0; off < n; off += 16) {
        outhex((unsigned long)off, 8); out("  ");
        for (int i = 0; i < 16; i++) {
            if (off + i < n) outhex(buf[off + i], 2); else out("  ");
            out_ch(' ');
        }
        out(" |");
        for (int i = 0; i < 16 && off + i < n; i++) {
            unsigned char c = buf[off + i];
            out_ch(c >= 32 && c < 127 ? (char)c : '.');
        }
        out("|\n");
    }
}

static void cmd_history(void) {
    int start = history_count < MAX_HISTORY ? 0 : history_next;
    for (int i = 0; i < history_count; i++) {
        int idx = (start + i) % MAX_HISTORY;
        out("  "); outnum(i + 1); out("  "); out(history[idx]); out("\n");
    }
}

static void cmd_ps(void) {
    static sys_procinfo_t list[256];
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
static void cmd_mount(const char *arg) {
    char dev[LINE_MAX], target[LINE_MAX], extra[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, dev, sizeof(dev))) {
        /* No arguments: show current mounts */
        static char buf[512];
        long n = sys2(SYS_MOUNTINFO, (long)buf, sizeof(buf) - 1);
        if (n > 0) { buf[n] = 0; out(buf); }
        return;
    }
    if (!next_tok(&p, target, sizeof(target))) {
        err("mount: usage: mount <dev> <dir>\n");
        return;
    }
    if (next_tok(&p, extra, sizeof(extra))) {
        err("mount: usage: mount <dev> <dir>\n");
        return;
    }

    /* Resolve device path: allow /dev/vda or just vda */
    const char *devpath = dev;
    if (starts(dev, "/dev/")) devpath = dev + 5;
    else if (streq(dev, "/dev")) devpath = "";
    if (!devpath[0]) { err("mount: invalid device name\n"); return; }

    sys_blkinfo_t info[16];
    long ni = sys_blkinfo(info, 16);
    if (ni < 0) { err("mount: cannot enumerate block devices\n"); return; }
    int found = 0;
    for (long i = 0; i < ni; i++) {
        if (streq(info[i].name, devpath)) { found = 1; break; }
    }
    if (!found) { err("mount: unknown device "); err(dev); err("\n"); return; }

    char mntpath[SYS_PATH_MAX];
    if (resolve_or_err(target, mntpath, sizeof(mntpath), "mount") != 0) return;
    static sys_dirent_t st;
    if (sys3(SYS_STAT, (long)mntpath, (long)&st, sizeof(st)) != 0) {
        err("mount: mount point does not exist: "); err(target); err("\n");
        return;
    }
    if (st.type != CFS_T_DIR) {
        err("mount: not a directory: "); err(target); err("\n");
        return;
    }

    long r = sys2(SYS_MOUNT, (long)devpath, (long)mntpath);
    if (r == SYS_MOUNT_OK) {
        out("mounted /dev/"); out(devpath); out(" at "); out(mntpath); out("\n");
        return;
    }
    err("mount: ");
    switch (r) {
        case SYS_MOUNT_EINVAL:
            err("invalid or unsupported filesystem");
            break;
        case SYS_MOUNT_ENODEV:
            err("unknown device: "); err(dev);
            break;
        case SYS_MOUNT_EIO:
            err("I/O error or invalid CFS filesystem on /dev/"); err(devpath);
            break;
        case SYS_MOUNT_ENOENT:
            err("mount point does not exist: "); err(target);
            break;
        case SYS_MOUNT_ENOTDIR:
            err("not a directory: "); err(target);
            break;
        case SYS_MOUNT_EEXIST:
            err("already mounted: "); err(target);
            break;
        case SYS_MOUNT_ENOMEM:
            err("out of memory or mount table full");
            break;
        case SYS_MOUNT_EBUSY:
            err("mount point not empty or nested mount: "); err(target);
            break;
        default:
            err("failed (code "); errnum(r < 0 ? -r : r); err(")");
            break;
    }
    err("\n");
}

static void cmd_uptime(void) {
    long s = (long)(sys0(SYS_UPTIME) / 1000);
    long m = s / 60, h = m / 60, d = h / 24;
    out("up "); outnum(d); out("d ");
    pad2(h % 24); out(":"); pad2(m % 60); out(":"); pad2(s % 60); out("\n");
}

static void cmd_date(void) {
    static sys_time_t t;
    if (sys1(SYS_TIME, (long)&t) != 0) { err("date: RTC unavailable\n"); return; }
    outnum(t.year); out("-"); pad2(t.month); out("-"); pad2(t.day); out(" ");
    pad2(t.hour); out(":"); pad2(t.minute); out(":"); pad2(t.second); out("\n");
}

static void cmd_sleep(const char *arg) {
    if (!arg || !arg[0]) { err("sleep: missing seconds\n"); return; }
    if (!is_number(arg)) { err("sleep: invalid number: "); err(arg); err("\n"); return; }
    long secs = atoi_(arg);
    if (secs > 0) sys1(SYS_SLEEP, secs * 1000);
}

static void cmd_dmesg(void) {
    static char buf[512];
    long off = 0;
    for (;;) {
        long n = sys3(SYS_LOGREAD, (long)buf, sizeof(buf), off);
        if (n <= 0) break;
        for (long i = 0; i < n; i++) out_ch(buf[i]);
        off += n;
    }
}

static void cmd_hostname(void) {
    static char name[64];
    long n = sys3(SYS_HOSTNAME, 0, (long)name, sizeof(name) - 1);
    if (n < 0) { err("hostname: failed\n"); return; }
    name[n] = 0;
    out(name); out("\n");
}

static void cmd_lspci(void) {
    static sys_pciinfo_t list[64];
    long n = sys2(SYS_PCI, (long)list, sizeof(list));
    if (n < 0) { err("lspci: failed\n"); return; }
    for (long i = 0; i < n; i++) {
        outhex(list[i].bus, 2); out(":"); outhex(list[i].slot, 2);
        out("."); outnum(list[i].func); out("  ");
        outhex(list[i].vendor, 4); out(":"); outhex(list[i].device, 4);
        out("  class "); outhex(list[i].classc, 2); out(":");
        outhex(list[i].subclass, 2);
        if (list[i].prog) { out(":"); outhex(list[i].prog, 2); }
        out("\n");
    }
}

static void cmd_lsblk(void) {
    static sys_blkinfo_t list[64];
    long n = sys_blkinfo(list, 64);
    if (n < 0) { err("lsblk: failed\n"); return; }
    if (n == 0) { out("no block devices found\n"); return; }
    out("NAME              TYPE    KIND  SECTORS      SIZE      OFFSET\n");
    const char *typenames[] = { "", "ATA", "AHCI", "NVMe", "VirtIO", "SD/MMC" };
    for (long i = 0; i < n; i++) {
        int is_part = list[i].is_partition ? 1 : 0;
        if (is_part) out("    /dev/"); else out("  /dev/");
        out(list[i].name);
        int used = (is_part ? 9 : 7) + slen(list[i].name);
        int pad = 18 - used;
        if (pad < 1) pad = 1;
        for (int k = 0; k < pad; k++) out(" ");
        const char *t = (list[i].type >= 1 && list[i].type <= 5)
                        ? typenames[list[i].type] : "?";
        out(t);
        pad = 8 - slen(t);
        if (pad < 1) pad = 1;
        for (int k = 0; k < pad; k++) out(" ");
        const char *kind = is_part ? "part" : "disk";
        out(kind);
        pad = 6 - slen(kind);
        if (pad < 1) pad = 1;
        for (int k = 0; k < pad; k++) out(" ");
        outnum((long)list[i].sector_count);
        out("  ");
        uint8_t shift = list[i].sector_size_shift;
        if (shift > 20) shift = 9;
        uint64_t sector_size = 1ULL << shift;
        uint64_t mb = (list[i].sector_count * sector_size) / (1024 * 1024);
        outnum((long)mb);
        out(" MiB  ");
        uint64_t offset = is_part ? list[i].part_start_lba : 0;
        outnum((long)offset);
        out("\n");
    }
}

static char blk_io_buf[4096];

static int parse_u64_(const char *s, uint64_t *out) {
    if (!s || !*s || !out) return 0;
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        unsigned d = (unsigned)(*s - '0');
        if (v > (0xFFFFFFFFFFFFFFFFULL - d) / 10ULL) return 0;
        v = v * 10ULL + d;
    }
    *out = v;
    return 1;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int find_blk_info(const char *dev, sys_blkinfo_t *out) {
    if (!dev || !dev[0]) return 0;
    const char *name = dev;
    if (starts(name, "/dev/")) name += 5;
    if (!name[0]) return 0;
    static sys_blkinfo_t list[64];
    long n = sys_blkinfo(list, 64);
    if (n < 0) return 0;
    for (long i = 0; i < n; i++) {
        if (streq(list[i].name, name)) {
            if (out) *out = list[i];
            return 1;
        }
    }
    return 0;
}

static uint32_t blk_sector_size(const sys_blkinfo_t *info) {
    uint8_t shift = info->sector_size_shift;
    if (shift > 12) shift = 12;
    return (uint32_t)(1U << shift);
}

static void cmd_blkread(const char *arg) {
    char dev[LINE_MAX], tok[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, dev, sizeof(dev)) ||
        !next_tok(&p, tok, sizeof(tok))) {
        err("blkread: usage: blkread <dev> <lba> [count]\n");
        return;
    }
    uint64_t lba = 0;
    if (!parse_u64_(tok, &lba)) {
        err("blkread: invalid lba: "); err(tok); err("\n");
        return;
    }
    int count = 1;
    if (next_tok(&p, tok, sizeof(tok))) {
        uint64_t c = 0;
        if (!parse_u64_(tok, &c) || c < 1 || c > 64) {
            err("blkread: invalid count: "); err(tok); err("\n");
            return;
        }
        count = (int)c;
    }
    if (lba > 0xFFFFFFFFFFFFFFFFULL - (uint64_t)(count - 1)) {
        err("blkread: invalid lba\n");
        return;
    }
    sys_blkinfo_t info;
    if (!find_blk_info(dev, &info)) {
        err("blkread: unknown device: "); err(dev); err("\n");
        return;
    }
    uint32_t ssize = blk_sector_size(&info);
    if (ssize == 0 || ssize > (uint32_t)sizeof(blk_io_buf)) {
        err("blkread: unsupported sector size\n");
        return;
    }
    for (int i = 0; i < count; i++) {
        for (uint32_t k = 0; k < ssize; k++) blk_io_buf[k] = 0;
        long r = sys4(SYS_BLKREAD, (long)dev, (long)blk_io_buf, 1,
                      (long)(lba + (uint64_t)i));
        if (r != 0) {
            err("blkread: I/O error\n");
            return;
        }
        out("sector "); outnum(i); out(" lba ");
        outnum((long)(lba + (uint64_t)i)); out(":\n");
        for (uint32_t off = 0; off < ssize; off += 16) {
            outhex((unsigned long)off, 8); out("  ");
            for (int j = 0; j < 16; j++) {
                if (off + (uint32_t)j < ssize)
                    outhex((unsigned char)blk_io_buf[off + (uint32_t)j], 2);
                else
                    out("  ");
                out_ch(' ');
            }
            out(" |");
            for (int j = 0; j < 16 && off + (uint32_t)j < ssize; j++) {
                unsigned char c = (unsigned char)blk_io_buf[off + (uint32_t)j];
                out_ch(c >= 32 && c < 127 ? (char)c : '.');
            }
            out("|\n");
        }
    }
}

static void cmd_blkwrite(const char *arg) {
    char dev[LINE_MAX], lba_tok[LINE_MAX], hex[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, dev, sizeof(dev)) ||
        !next_tok(&p, lba_tok, sizeof(lba_tok)) ||
        !next_tok(&p, hex, sizeof(hex))) {
        err("blkwrite: usage: blkwrite <dev> <lba> <hexbytes>\n");
        return;
    }
    uint64_t lba = 0;
    if (!parse_u64_(lba_tok, &lba)) {
        err("blkwrite: invalid lba: "); err(lba_tok); err("\n");
        return;
    }
    const char *h = hex;
    if (h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h += 2;
    int hlen = slen(h);
    if (hlen == 0 || (hlen & 1) || hlen > (int)(sizeof(blk_io_buf) * 2)) {
        err("blkwrite: invalid hex data\n");
        return;
    }
    sys_blkinfo_t info;
    if (!find_blk_info(dev, &info)) {
        err("blkwrite: unknown device: "); err(dev); err("\n");
        return;
    }
    uint32_t ssize = blk_sector_size(&info);
    if (ssize == 0 || ssize > (uint32_t)sizeof(blk_io_buf)) {
        err("blkwrite: unsupported sector size\n");
        return;
    }
    int nbytes = hlen / 2;
    if ((uint32_t)nbytes > ssize) {
        err("blkwrite: data exceeds sector size\n");
        return;
    }
    for (int i = 0; i < (int)sizeof(blk_io_buf); i++) blk_io_buf[i] = 0;
    for (int i = 0; i < nbytes; i++) {
        int hi = hex_nibble(h[i * 2]);
        int lo = hex_nibble(h[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            err("blkwrite: invalid hex data\n");
            return;
        }
        blk_io_buf[i] = (char)((hi << 4) | lo);
    }
    long r = sys4(SYS_BLKWRITE, (long)dev, (long)blk_io_buf, 1, (long)lba);
    if (r != 0) {
        err("blkwrite: I/O error\n");
        return;
    }
    out("wrote "); outnum(nbytes); out(" bytes to ");
    out(dev); out(" @ "); outnum((long)lba); out("\n");
}

static void cmd_blkflush(const char *arg) {
    char dev[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, dev, sizeof(dev))) {
        err("blkflush: usage: blkflush <dev>\n");
        return;
    }
    long r = sys3(SYS_BLKFLUSH, (long)dev, 0, 0);
    if (r != 0) {
        err("blkflush: flush failed\n");
        return;
    }
    out("flushed "); out(dev); out("\n");
}

static void cmd_mkfs(const char *arg) {
    char dev[LINE_MAX], extra[LINE_MAX];
    const char *p = arg;
    if (!next_tok(&p, dev, sizeof(dev)) || !dev[0]) {
        err("mkfs.cfs: usage: mkfs.cfs <device>\n");
        return;
    }
    if (next_tok(&p, extra, sizeof(extra))) {
        err("mkfs.cfs: usage: mkfs.cfs <device>\n");
        return;
    }

    const char *devname = dev;
    if (starts(devname, "/dev/")) devname += 5;
    if (!devname[0]) {
        err("mkfs.cfs: invalid device name: "); err(dev); err("\n");
        return;
    }

    sys_blkinfo_t info;
    if (!find_blk_info(devname, &info)) {
        err("mkfs.cfs: unknown device: "); err(dev); err("\n");
        return;
    }

    long r = sys1(SYS_MKFS, (long)devname);
    if (r == SYS_MKFS_OK) {
        out("formatted /dev/"); out(devname); out(" as CFS (");
        outnum((long)info.sector_count); out(" sectors, ");
        outnum((long)blk_sector_size(&info)); out(" bytes/sector)\n");
    } else if (r == SYS_MKFS_EINVAL) {
        err("mkfs.cfs: invalid device or unsupported geometry: "); err(dev); err("\n");
    } else if (r == SYS_MKFS_ENODEV) {
        err("mkfs.cfs: no such device: "); err(dev); err("\n");
    } else if (r == SYS_MKFS_ENOSPC) {
        err("mkfs.cfs: device too small for CFS: "); err(dev); err("\n");
    } else if (r == SYS_MKFS_EIO) {
        err("mkfs.cfs: I/O error: "); err(dev); err("\n");
    } else if (r == SYS_MKFS_ENOMEM) {
        err("mkfs.cfs: out of memory\n");
    } else {
        err("mkfs.cfs: format failed: "); err(dev);
        err(" (code "); errnum(r < 0 ? -r : r); err(")\n");
    }
}

static void cmd_id(void) {
    long uid = sys0(SYS_GETUID);
    long caps = sys0(SYS_GETCAPS);
    out("uid="); outnum(uid); out(" caps="); outnum(caps); out(" (");
    int any = 0;
    if (caps & 1) { out("SYS_ADMIN"); any = 1; }
    if (caps & 2) { if (any) out(","); out("SYS_BOOT"); any = 1; }
    if (caps & 4) { if (any) out(","); out("SYS_RAWIO"); any = 1; }
    if (!any) out("none");
    out(")\n");
}

static void cmd_run(const char *arg) {
    if (!arg || !arg[0]) { err("run: missing program\n"); return; }
    char path[SYS_PATH_MAX];
    if (resolve_or_err(arg, path, sizeof(path), "run") != 0) return;
    long pid = sys2(SYS_SPAWN, (long)path, 0);
    if (pid < 0) {
        err("run: ");
        if (pid == -2) err("not found or not executable: ");
        else if (pid == -5) err("permission denied: ");
        else if (pid == -3) err("out of memory: ");
        else if (pid == -4) err("invalid executable: ");
        else if (pid == -6) err("process limit reached: ");
        else err("failed: ");
        err(arg); err("\n");
        return;
    }
    int status = 0;
    long r = sys2(SYS_WAITPID, pid, (long)&status);
    if (r != pid) { err("run: wait failed\n"); return; }
    if (status != 0) {
        out("[pid "); outnum(pid); out("] exited with status ");
        if (status < 0) { out("-"); outnum(-status); } else outnum(status);
        out("\n");
    }
}

static void run(const char *line);

static void run_cmd(const char *line) {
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
    else if (streq(cmd, "head")) cmd_headtail(arg, 0);
    else if (streq(cmd, "tail")) cmd_headtail(arg, 1);
    else if (streq(cmd, "grep")) cmd_grep(arg);
    else if (streq(cmd, "wc")) cmd_wc(arg);
    else if (streq(cmd, "hexdump")) cmd_hexdump(arg);
    else if (streq(cmd, "stat")) cmd_stat(arg);
    else if (streq(cmd, "tree")) cmd_tree(arg);
    else if (streq(cmd, "find")) cmd_find(arg);
    else if (streq(cmd, "more")) cmd_more(arg);
    else if (streq(cmd, "sort")) cmd_sort(arg);
    else if (streq(cmd, "seq")) cmd_seq(arg);
    else if (streq(cmd, "which")) {
        if (!arg[0]) err("which: missing command\n");
        else if (known_command(arg)) { out(arg); out(": shell built-in\n"); }
        else { err(arg); err(": not found\n"); }
    }
    else if (streq(cmd, "time")) {
        long t0 = (long)sys0(SYS_UPTIME);
        run_cmd(arg);
        long t1 = (long)sys0(SYS_UPTIME);
        out("real "); outnum(t1 - t0); out(" ms\n");
    }
    else if (streq(cmd, "cp")) cmd_cp(arg, 0);
    else if (streq(cmd, "mv")) cmd_cp(arg, 1);
    else if (streq(cmd, "mkdir")) cmd_create(arg, 1);
    else if (streq(cmd, "touch")) cmd_create(arg, 0);
    else if (streq(cmd, "rm")) cmd_rm(arg);
    else if (streq(cmd, "history")) cmd_history();
    else if (streq(cmd, "ps")) cmd_ps();
    else if (streq(cmd, "free")) cmd_free();
    else if (streq(cmd, "mount")) cmd_mount(arg);
    else if (streq(cmd, "uptime")) cmd_uptime();
    else if (streq(cmd, "date")) cmd_date();
    else if (streq(cmd, "sleep")) cmd_sleep(arg);
    else if (streq(cmd, "dmesg")) cmd_dmesg();
    else if (streq(cmd, "hostname")) cmd_hostname();
    else if (streq(cmd, "lspci")) cmd_lspci();
    else if (streq(cmd, "lsblk")) cmd_lsblk();
    else if (streq(cmd, "blkread")) cmd_blkread(arg);
    else if (streq(cmd, "blkwrite")) cmd_blkwrite(arg);
    else if (streq(cmd, "blkflush")) cmd_blkflush(arg);
    else if (streq(cmd, "mkfs.cfs")) cmd_mkfs(arg);
    else if (streq(cmd, "id")) cmd_id();
    else if (streq(cmd, "run")) cmd_run(arg);
    else if (streq(cmd, "reboot")) { out("rebooting...\n"); sys0(SYS_REBOOT); }
    else if (streq(cmd, "shutdown")) { out("shutting down...\n"); sys0(SYS_SHUTDOWN); }
    else if (cmd[0]) {
        err("ish: command not found: "); err(cmd);
        err(" (type 'help' for a list of commands)\n");
    }
}

/* Runs a line, honouring > and >> output redirection. */
static void run(const char *line) {
    char cmdline[LINE_MAX];
    scpy(cmdline, line, sizeof(cmdline));

    /* Output redirection applies to the last stage. */
    char *redir = 0;
    int append = 0;
    for (char *q = cmdline; *q; q++) {
        if (*q == '>') { redir = q; append = (q[1] == '>'); break; }
    }
    char *target = 0;
    if (redir) {
        *redir = 0;
        int l = slen(cmdline);
        while (l > 0 && cmdline[l-1] == ' ') cmdline[--l] = 0;
        target = redir + 1 + append;
        while (*target == ' ') target++;
        l = slen(target);
        while (l > 0 && target[l-1] == ' ') target[--l] = 0;
        if (!*target) { err("ish: missing redirection target\n"); return; }
    }

    /* Split into pipeline stages. */
    char *stages[MAX_STAGES];
    int nstages = 0;
    char *q = cmdline;
    for (;;) {
        while (*q == ' ') q++;
        if (nstages >= MAX_STAGES) { err("ish: too many pipes (max 4)\n"); return; }
        stages[nstages++] = q;
        while (*q && *q != '|') q++;
        if (!*q) break;
        *q++ = 0;
        int l = slen(stages[nstages-1]);
        while (l > 0 && stages[nstages-1][l-1] == ' ') stages[nstages-1][--l] = 0;
    }
    for (int i = 0; i < nstages; i++) {
        if (!stages[i][0]) { err("ish: syntax error near '|'\n"); return; }
    }

    stdin_len = -1;
    for (int i = 0; i < nstages; i++) {
        int last = (i == nstages - 1);
        if (!last || target) { capture_len = 0; capture_truncated = 0; }
        else capture_len = -1;

        run_cmd(stages[i]);

        if (!last) {
            /* Feed this stage's output to the next one. */
            long n = capture_len;
            if (capture_truncated) err("ish: pipeline output truncated\n");
            if (n > (long)sizeof(pipe_buf)) n = (long)sizeof(pipe_buf);
            for (long j = 0; j < n; j++) pipe_buf[j] = capture[j];
            stdin_len = n;
        } else if (target) {
            int n = capture_len;
            int was_truncated = capture_truncated;
            capture_len = -1;
            char path[SYS_PATH_MAX];
            if (resolve(target, path, sizeof(path)) != 0) {
                capture_len = -1;
                stdin_len = -1;
                err("ish: path too long\n");
                return;
            }
            if (append) {
                /* filebuf is free once the command has finished; reuse it. */
                long m = read_file(path);
                if (m == -2) { err("ish: append target too large\n"); return; }
                if (m > 0) {
                    if ((long)n + m > FILEBUF_MAX) { err("ish: append result too large\n"); return; }
                    for (int k = 0; k < n; k++) filebuf[m + k] = capture[k];
                    sys3(SYS_WRITEFILE, (long)path, (long)filebuf, m + n);
                } else {
                    sys3(SYS_WRITEFILE, (long)path, (long)capture, n);
                }
            } else {
                sys3(SYS_WRITEFILE, (long)path, (long)capture, n);
            }
            if (was_truncated) { err("ish: output truncated at "); errnum(CAPTURE_MAX); err(" bytes\n"); }
        }
    }
    stdin_len = -1;
    capture_len = -1;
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
        read_line("ish-0.1# ", line, sizeof(line));
        run(line);
    }
}
