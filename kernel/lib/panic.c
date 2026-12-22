#include "kernel.h"
#include <stdarg.h>

/* local formatter that mirrors via klog_putc */
static void p_putn_uint(uint64_t val, unsigned base) {
    char buf[32]; const char *d="0123456789abcdef"; int i=0;
    if (val==0) buf[i++]='0';
    while (val && i<32){ buf[i++]=d[val%base]; val/=base; }
    while(i--) klog_putc(buf[i]);
}
static void p_putn_int(int64_t v){ if(v<0){klog_putc('-'); p_putn_uint((uint64_t)-v,10);} else p_putn_uint((uint64_t)v,10); }

static void p_vprintf(const char *fmt, va_list ap) {
    for (size_t i=0; fmt && fmt[i]; i++) {
        if (fmt[i] != '%') { klog_putc(fmt[i]); continue; }
        i++; if (!fmt[i]) break;
        int is_long=0; if (fmt[i]=='l'){is_long=1;i++; if(fmt[i]=='l') i++; }
        char s=fmt[i];
        switch(s){
            case 's': { const char *x=va_arg(ap,const char*); klog_puts(x?x:"(null)"); break; }
            case 'c': klog_putc((char)va_arg(ap,int)); break;
            case 'd': case 'i': if(is_long) p_putn_int(va_arg(ap,int64_t)); else p_putn_int(va_arg(ap,int)); break;
            case 'u': if(is_long) p_putn_uint(va_arg(ap,uint64_t),10); else p_putn_uint(va_arg(ap,unsigned),10); break;
            case 'x': if(is_long) p_putn_uint(va_arg(ap,uint64_t),16); else p_putn_uint(va_arg(ap,unsigned),16); break;
            case 'p': { uint64_t v=(uint64_t)va_arg(ap,void*); klog_puts("0x"); p_putn_uint(v,16); break; }
            case '%': klog_putc('%'); break;
            default: klog_putc('%'); klog_putc(s); break;
        }
    }
}

void halt_forever(void) {
    for (;;) { __asm__ volatile ("cli; hlt"); }
}

static void panic_begin(const char *subsystem) {
    __asm__ volatile ("cli");
    if (fb_available()) {
        fb_panic_screen();
        klog_enable_fb_mirror(1);
    }
    kprintf("\n[Kernel] PANIC (%s): ", subsystem ? subsystem : "unknown");
}

static void panic_end(void) {
    klog_putc('\n');
    kprintf("[Kernel] System halted.\n");
    halt_forever();
}

void kpanic(const char *subsystem, const char *fmt, ...) {
    panic_begin(subsystem);
    va_list ap; va_start(ap, fmt); p_vprintf(fmt, ap); va_end(ap);
    panic_end();
}

void kpanic_frame(const char *subsystem, uint64_t rip, uint64_t cr2, const char *fmt, ...) {
    panic_begin(subsystem);
    va_list ap; va_start(ap, fmt); p_vprintf(fmt, ap); va_end(ap);
    kprintf("\n[Kernel] RIP=%p CR2=%p", (void*)(uintptr_t)rip, (void*)(uintptr_t)cr2);
    panic_end();
}
