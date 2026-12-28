#include "kernel.h"

size_t kstrlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

int kstrcmp(const char *a, const char *b) {
    while (*a && (*a == *b)) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int kstrncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i] || a[i] == '\0' || b[i] == '\0')
            return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}

void *kmemcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t*)dst;
    const uint8_t *s = (const uint8_t*)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void *kmemset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t*)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)c;
    return dst;
}

int kmemcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t*)a;
    const uint8_t *y = (const uint8_t*)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

char *kstrcpy(char *dst, const char *src) {
    char *r = dst;
    while ((*dst++ = *src++));
    return r;
}

char *kstrncpy(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = '\0';
    return dst;
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    if (!size) return 0;
    va_list ap;
    va_start(ap, fmt);
    size_t pos = 0;
    for (const char *s = fmt; *s && pos + 1 < size; s++) {
        if (*s != '%') { buf[pos++] = *s; continue; }
        s++; /* consume '%' */
        bool is64 = false;
        while (*s == 'l') { is64 = true; s++; }
        char c = *s;
        if (!c) break;
        if (c == 'c') {
            if (pos + 1 < size) buf[pos++] = (char)va_arg(ap, int);
        } else if (c == 's') {
            const char *str = va_arg(ap, const char *);
            while (*str && pos + 1 < size) buf[pos++] = *str++;
        } else if (c == 'u' || c == 'd' || c == 'x') {
            unsigned long long uval;
            bool negd = false;
            if (c == 'd') {
                long long sv;
                if (is64) sv = (long long)va_arg(ap, long long);
                else      sv = (long)va_arg(ap, long);
                if (sv < 0) { negd = true; uval = (unsigned long long)(-(sv + 1)) + 1ULL; }
                else          uval = (unsigned long long)sv;
            } else {
                if (is64) uval = va_arg(ap, unsigned long long);
                else      uval = (unsigned long)va_arg(ap, unsigned long);
            }
            char t[32];
            int tn = 0;
            unsigned int base = (c == 'x') ? 16u : 10u;
            if (uval == 0) t[tn++] = '0';
            while (uval) {
                unsigned int d = (unsigned int)(uval % base);
                t[tn++] = (d < 10) ? (char)('0' + d) : (char)('a' + d - 10);
                uval /= base;
            }
            if (negd && pos + 1 < size) buf[pos++] = '-';
            while (tn && pos + 1 < size) buf[pos++] = t[--tn];
        } else if (c == 'p') {
            void *ptr = va_arg(ap, void *);
            unsigned long long v = (unsigned long long)(uintptr_t)ptr;
            if (pos + 2 < size) { buf[pos++] = '0'; buf[pos++] = 'x'; }
            char t[18];
            int tn = 0;
            if (v == 0) t[tn++] = '0';
            while (v) {
                unsigned int d = (unsigned int)(v % 16);
                t[tn++] = (d < 10) ? (char)('0' + d) : (char)('a' + d - 10);
                v /= 16;
            }
            while (tn && pos + 1 < size) buf[pos++] = t[--tn];
        } else {
            buf[pos++] = '%';
            if (pos + 1 < size) buf[pos++] = c;
        }
    }
    buf[pos] = '\0';
    va_end(ap);
    return (int)pos;
}
