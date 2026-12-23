#include "kernel.h"
#include <stdarg.h>

/*
 * Kernel logging: serial console, framebuffer mirror, and a retained boot
 * log. When the framebuffer becomes available the retained log is replayed
 * once so early boot messages are visible without printing twice on serial.
 */
#define LOG_BUF_SIZE 16384
static char log_buf[LOG_BUF_SIZE];
static size_t log_len = 0;
static size_t fb_flushed = 0;
static int serial_ready = 0;
static int fb_mirror = 0;

void klog_init_serial(void) {
    serial_init();
    serial_ready = 1;
}

void klog_enable_fb_mirror(int on) {
    if (on) {
        if (fb_available()) {
            fb_mirror = 1;
            size_t n = fb_flushed;
            while (n < log_len) fb_putc(log_buf[n++]);
            fb_flushed = n;
        }
    } else {
        fb_mirror = 0;
    }
}

size_t klog_boot_length(void) { return log_len; }

int klog_boot_read(size_t offset, char *buf, size_t len) {
    if (!buf) return -1;
    if (offset >= log_len) return 0;
    size_t avail = log_len - offset;
    if (len > avail) len = avail;
    kmemcpy(buf, log_buf + offset, len);
    return (int)len;
}

void klog_putc(char c) {
    if (log_len < LOG_BUF_SIZE) log_buf[log_len++] = c;
    if (serial_ready) serial_putc(c);
    if (fb_mirror && fb_available()) { fb_putc(c); fb_flushed = log_len; }
}

void klog_puts(const char *s) {
    if (!s) return;
    while (*s) klog_putc(*s++);
}

/* Retained + serial, but never mirrored to the framebuffer. */
static void klog_putc_serial(char c) {
    if (log_len < LOG_BUF_SIZE) log_buf[log_len++] = c;
    if (serial_ready) serial_putc(c);
}

typedef void (*emit_fn)(char);

static void putn_uint(emit_fn emit, uint64_t val, unsigned base, int upper, int width, char pad) {
    char buf[32];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int i = 0;
    if (val == 0) buf[i++] = '0';
    else {
        while (val && i < (int)sizeof(buf)) {
            buf[i++] = digits[val % base];
            val /= base;
        }
    }
    while (i < width && i < (int)sizeof(buf)) buf[i++] = pad;
    while (i--) emit(buf[i]);
}

static void putn_int(emit_fn emit, int64_t v) {
    if (v < 0) { emit('-'); putn_uint(emit, (uint64_t)(-v), 10, 0, 0, ' '); }
    else putn_uint(emit, (uint64_t)v, 10, 0, 0, ' ');
}

static void put_str(emit_fn emit, const char *s) {
    if (!s) s = "(null)";
    while (*s) emit(*s++);
}

static void kvprintf_ex(emit_fn emit, const char *fmt, va_list ap) {
    for (size_t i = 0; fmt[i]; i++) {
        if (fmt[i] != '%') { emit(fmt[i]); continue; }
        i++;
        if (!fmt[i]) break;
        int width = 0; char pad = ' ';
        if (fmt[i] == '0') { pad = '0'; i++; }
        while (fmt[i] >= '0' && fmt[i] <= '9') { width = width*10 + (fmt[i]-'0'); i++; }
        int is_long = 0;
        if (fmt[i] == 'l') { is_long = 1; i++; if (fmt[i] == 'l') i++; }
        char spec = fmt[i];
        switch (spec) {
            case 's': put_str(emit, va_arg(ap, const char*)); break;
            case 'c': emit((char)va_arg(ap, int)); break;
            case 'd': case 'i':
                if (is_long) putn_int(emit, va_arg(ap, int64_t));
                else putn_int(emit, va_arg(ap, int));
                break;
            case 'u':
                if (is_long) putn_uint(emit, va_arg(ap, uint64_t), 10, 0, width, pad);
                else putn_uint(emit, va_arg(ap, unsigned int), 10, 0, width, pad);
                break;
            case 'x':
                if (is_long) putn_uint(emit, va_arg(ap, uint64_t), 16, 0, width, pad);
                else putn_uint(emit, va_arg(ap, unsigned int), 16, 0, width, pad);
                break;
            case 'X':
                if (is_long) putn_uint(emit, va_arg(ap, uint64_t), 16, 1, width, pad);
                else putn_uint(emit, va_arg(ap, unsigned int), 16, 1, width, pad);
                break;
            case 'p': {
                uint64_t v = (uint64_t)va_arg(ap, void*);
                put_str(emit, "0x");
                putn_uint(emit, v, 16, 0, 16, '0');
                break;
            }
            case '%': emit('%'); break;
            default: emit('%'); emit(spec); break;
        }
    }
}

void kprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kvprintf_ex(klog_putc, fmt, ap);
    va_end(ap);
}

void kprintf_serial(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kvprintf_ex(klog_putc_serial, fmt, ap);
    va_end(ap);
}
