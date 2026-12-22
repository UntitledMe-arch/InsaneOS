#include "kernel.h"

static char g_brand[64] = "Unknown x86_64 CPU";

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}

void cpu_detect(void) {
    uint32_t a,b,c,d;
    cpuid(0x80000000,0,&a,&b,&c,&d);
    if (a >= 0x80000004) {
        uint32_t *p = (uint32_t*)g_brand;
        for (uint32_t leaf = 0x80000002; leaf <= 0x80000004; leaf++) {
            cpuid(leaf,0,&p[0],&p[1],&p[2],&p[3]);
            p += 4;
        }
        g_brand[48] = 0;
        /* trim leading spaces */
        char *s = g_brand;
        while (*s == ' ') s++;
        if (s != g_brand) {
            char *dst = g_brand;
            while (*s) *dst++ = *s++;
            *dst = 0;
        }
    } else {
        cpuid(0,0,&a,&b,&c,&d);
        char vendor[13];
        ((uint32_t*)vendor)[0]=b; ((uint32_t*)vendor)[1]=d; ((uint32_t*)vendor)[2]=c; vendor[12]=0;
        kstrcpy(g_brand, vendor);
    }

    kprintf("[Kernel] CPU: %s\n", g_brand);
}

const char *cpu_brand_string(void) { return g_brand; }
