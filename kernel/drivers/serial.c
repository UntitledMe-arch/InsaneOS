#include "kernel.h"

/* 16550A UART on the legacy COM1 port; QEMU routes it to -serial. */
#define COM1 0x3F8

void serial_init(void) {
    outb(COM1 + 1, 0x00);  /* disable interrupts */
    outb(COM1 + 3, 0x80);  /* DLAB: set baud rate */
    outb(COM1 + 0, 0x03);  /* 115200 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);  /* 8N1 */
    outb(COM1 + 2, 0xC7);  /* FIFO enabled */
    outb(COM1 + 4, 0x0B);  /* DTR/RTS, out2 */
}

int serial_tx_ready(void) { return (inb(COM1 + 5) & 0x20) != 0; }

static void serial_raw_putc(char c) {
    if (c == '\n') {
        for (volatile int i = 0; i < 2000000; i++)
            if (serial_tx_ready()) { outb(COM1, '\r'); break; }
    }
    for (volatile int i = 0; i < 2000000; i++)
        if (serial_tx_ready()) { outb(COM1, (uint8_t)c); break; }
}

void serial_putc(char c) { serial_raw_putc(c); }

int serial_has_input(void) {
    return (inb(COM1 + 5) & 0x01) != 0;
}

int serial_getchar_nonblock(void) {
    if (!(inb(COM1 + 5) & 0x01)) return -1;
    return (unsigned char)inb(COM1);
}
