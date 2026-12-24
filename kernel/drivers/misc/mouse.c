/*
 * PS/2 mouse driver.
 * Reads mouse data from the PS/2 auxiliary device (IRQ 12).
 */
#include "kernel.h"

/* PS/2 controller ports */
#define KB_DATA_PORT 0x60
#define KB_STAT_PORT 0x64
#define KB_CMD_PORT  0x64

/* Mouse state */
static int8_t  mouse_x = 0, mouse_y = 0;
static uint8_t mouse_buttons = 0;
static int mouse_irq = 12;
static int mouse_ready = 0;

static int kbd_wait_input(void) {
    for (int i = 0; i < 10000; i++) {
        if (!(inb(KB_STAT_PORT) & 0x02)) return 0;
    }
    return -1;
}

static int kbd_wait_output(void) {
    for (int i = 0; i < 10000; i++) {
        if (inb(KB_STAT_PORT) & 0x01) return 0;
    }
    return -1;
}

static uint8_t kbd_read(void) {
    kbd_wait_output();
    return inb(KB_DATA_PORT);
}

static void kbd_write(uint8_t val) {
    kbd_wait_input();
    outb(KB_DATA_PORT, val);
}

static void mouse_write(uint8_t val) {
    kbd_wait_input();
    outb(KB_CMD_PORT, 0xD4); /* Write to mouse */
    kbd_wait_input();
    outb(KB_DATA_PORT, val);
}

static uint8_t mouse_read(void) {
    kbd_wait_output();
    return inb(KB_DATA_PORT);
}

void mouse_init(void) {
    /* Enable auxiliary device (mouse) */
    kbd_wait_input();
    outb(KB_CMD_PORT, 0xA8); /* Enable auxiliary device */

    /* Reset mouse */
    mouse_write(0xFF);
    mouse_read(); /* ACK */
    mouse_read(); /* Self-test result */
    mouse_read(); /* Device ID */

    /* Set sample rate to 100 */
    mouse_write(0xF3);
    mouse_read();
    mouse_write(100);
    mouse_read();

    /* Enable data reporting */
    mouse_write(0xF4);
    mouse_read();

    /* Unmask IRQ12 */
    uint8_t mask = inb(0xA1);
    mask &= ~(1 << (mouse_irq - 8));
    outb(0xA1, mask);

    mouse_ready = 1;
}

int mouse_available(void) { return mouse_ready; }

int8_t mouse_get_x(void)  { return mouse_x; }
int8_t mouse_get_y(void)  { return mouse_y; }
uint8_t mouse_get_buttons(void) { return mouse_buttons; }

/* Called from PS/2 IRQ12 handler */
void mouse_irq_handler(void) {
    static int phase = 0;
    static int8_t data[3];

    uint8_t byte = inb(KB_DATA_PORT);

    if (phase == 0) {
        if (!(byte & 0x08)) return; /* Not first byte */
        data[0] = byte;
        phase = 1;
    } else if (phase == 1) {
        data[1] = byte;
        phase = 2;
    } else {
        data[2] = byte;
        phase = 0;

        /* Parse mouse packet */
        uint8_t buttons = data[0] & 0x07;
        int8_t  x = data[1];
        int8_t  y = -data[2]; /* Y is inverted */

        /* Handle sign extension */
        if (data[0] & 0x10) x |= 0xFFFFFF00;
        if (data[0] & 0x20) y |= 0xFFFFFF00;

        mouse_buttons = buttons;
        mouse_x += x;
        mouse_y += y;

        /* Clamp to screen bounds (simple 80x25 char grid) */
        if (mouse_x < 0) mouse_x = 0;
        if (mouse_x > 79) mouse_x = 79;
        if (mouse_y < 0) mouse_y = 0;
        if (mouse_y > 24) mouse_y = 24;
    }
}
