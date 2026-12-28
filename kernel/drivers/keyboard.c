#include "kernel.h"

#define KBD_BUF_SIZE 256
static char kbd_buf[KBD_BUF_SIZE];
static volatile uint32_t kbd_head = 0;
static volatile uint32_t kbd_tail = 0;

static const char scancode_map[128] = {
    0,  27,'1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0,'\\',
    'z','x','c','v','b','n','m',',','.','/', 0,'*', 0,' ', 0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0
};
static const char scancode_map_shift[128] = {
    0,  27,'!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n', 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0,'|',
    'Z','X','C','V','B','N','M','<','>','?', 0,'*', 0,' ', 0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0
};

static int shift = 0;
static int caps = 0;
static int extended = 0;
static int irq_enabled = 0;

static void kbd_push(char c) {
    uint32_t next = (kbd_head + 1) % KBD_BUF_SIZE;
    if (next != kbd_tail) {
        kbd_buf[kbd_head] = c;
        kbd_head = next;
    }
}

void keyboard_irq_handler(void) {
    uint8_t sc = inb(0x60);
    if (sc == 0xE0) { extended = 1; return; }
    if (extended) {
        extended = 0;
        if (sc == 0x48) kbd_push(KEY_HISTORY_UP);     /* cursor up */
        else if (sc == 0x50) kbd_push(KEY_HISTORY_DOWN); /* cursor down */
        return;
    }
    if (sc & 0x80) {
        uint8_t r = sc & 0x7F;
        if (r == 42 || r == 54) shift = 0;
        return;
    }
    if (sc == 42 || sc == 54) { shift = 1; return; }
    if (sc == 58) { caps = !caps; return; } /* caps lock */

    char c = 0;
    if (sc < 128) c = shift ? scancode_map_shift[sc] : scancode_map[sc];
    if (c >= 'a' && c <= 'z' && caps) c = c - 'a' + 'A';
    else if (c >= 'A' && c <= 'Z' && caps && !shift) c = c - 'A' + 'a';

    if (c) kbd_push(c);
}

int keyboard_has_input(void) {
    return kbd_head != kbd_tail;
}

int keyboard_getchar_nonblock(void) {
    if (kbd_head == kbd_tail) return -1;
    char c = kbd_buf[kbd_tail];
    kbd_tail = (kbd_tail + 1) % KBD_BUF_SIZE;
    return (unsigned char)c;
}

int keyboard_getchar(void) {
    int c;
    while ((c = keyboard_getchar_nonblock()) < 0) {
        __asm__ volatile("hlt");
    }
    return c;
}

void keyboard_init(void) {
    /* unmask IRQ1 */
    uint8_t mask = inb(0x21);
    mask &= ~(1 << 1);
    outb(0x21, mask);
    irq_enabled = 1;
    /* flush buffer */
    while (inb(0x64) & 1) inb(0x60);
}

bool keyboard_irq_enabled(void) { return irq_enabled != 0; }
