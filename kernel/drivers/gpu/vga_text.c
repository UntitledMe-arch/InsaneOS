/*
 * VGA text mode driver.
 * Provides a classic 80x25 text mode console using the legacy VGA buffer
 * at 0xB8000. Works on real hardware without GOP/framebuffer.
 */
#include "kernel.h"

#define VGA_TEXT_MEM 0xB8000
#define VGA_WIDTH 80
#define VGA_HEIGHT 25

static uint16_t *vga_mem = (uint16_t *)VGA_TEXT_MEM;
static uint32_t vga_cursor_x = 0;
static uint32_t vga_cursor_y = 0;
static int vga_ready = 0;

static uint32_t vga_fg_color = 0x0F; /* light gray on black */
static uint32_t vga_bg_color = 0x00;

static inline uint16_t vga_entry(char c, uint8_t fg, uint8_t bg) {
    return (uint16_t)c | (uint16_t)((bg << 4 | fg) << 8);
}

static void vga_putc(char c) {
    if (c == '\n') {
        vga_cursor_x = 0;
        vga_cursor_y++;
    } else if (c == '\r') {
        vga_cursor_x = 0;
    } else if (c == '\b') {
        if (vga_cursor_x > 0) {
            vga_cursor_x--;
            vga_mem[vga_cursor_y * VGA_WIDTH + vga_cursor_x] = vga_entry(' ', vga_fg_color, vga_bg_color);
        }
    } else {
        vga_mem[vga_cursor_y * VGA_WIDTH + vga_cursor_x] = vga_entry(c, vga_fg_color, vga_bg_color);
        vga_cursor_x++;
        if (vga_cursor_x >= VGA_WIDTH) {
            vga_cursor_x = 0;
            vga_cursor_y++;
        }
    }
    if (vga_cursor_y >= VGA_HEIGHT) {
        for (uint32_t y = 0; y < VGA_HEIGHT - 1; y++) {
            for (uint32_t x = 0; x < VGA_WIDTH; x++) {
                vga_mem[y * VGA_WIDTH + x] = vga_mem[(y + 1) * VGA_WIDTH + x];
            }
        }
        for (uint32_t x = 0; x < VGA_WIDTH; x++) {
            vga_mem[(VGA_HEIGHT - 1) * VGA_WIDTH + x] = vga_entry(' ', vga_fg_color, vga_bg_color);
        }
        vga_cursor_y = VGA_HEIGHT - 1;
    }
}

void vga_init(void) {
    vga_mem = (uint16_t *)VGA_TEXT_MEM;
    vga_ready = 1;
}

int vga_available(void) { return vga_ready; }

void vga_set_color(uint8_t fg, uint8_t bg) {
    vga_fg_color = fg;
    vga_bg_color = bg;
}

void vga_clear(void) {
    for (uint32_t y = 0; y < VGA_HEIGHT; y++) {
        for (uint32_t x = 0; x < VGA_WIDTH; x++) {
            vga_mem[y * VGA_WIDTH + x] = vga_entry(' ', vga_fg_color, vga_bg_color);
        }
    }
    vga_cursor_x = 0;
    vga_cursor_y = 0;
}

void vga_puts(const char *s) {
    while (*s) vga_putc(*s++);
}
