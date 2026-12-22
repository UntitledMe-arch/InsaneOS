#include "kernel.h"

/* 8x16 bitmap font (ASCII 32-126), public-domain style minimal font */
#include "font8x16.h"

static uint32_t *fb_ptr = NULL;
static uint32_t fb_width = 0;
static uint32_t fb_height = 0;
static uint32_t fb_pitch = 0; /* pixels per scanline */
static uint32_t fb_bpp = 32;
static int fb_fmt_bgr = 0;
static int fb_ready = 0;

static uint32_t fg_color = 0xE6E6E6;
static uint32_t bg_color = 0x000000;

static uint32_t cursor_x = 0;
static uint32_t cursor_y = 0;
static uint32_t cols = 0;
static uint32_t rows = 0;

#define FONT_W 8
#define FONT_H 16

static inline uint32_t pack_color(uint32_t rgb) {
    uint8_t r = (rgb >> 16) & 0xFF;
    uint8_t g = (rgb >> 8) & 0xFF;
    uint8_t b = rgb & 0xFF;
    /* Little-endian UINT32: RGBX => bytes R,G,B,X; BGRX => bytes B,G,R,X. */
    if (fb_fmt_bgr) return ((uint32_t)b) | ((uint32_t)g << 8) | ((uint32_t)r << 16);
    return ((uint32_t)r) | ((uint32_t)g << 8) | ((uint32_t)b << 16);
}

bool fb_available(void) { return fb_ready != 0; }

void fb_set_color(uint32_t fg, uint32_t bg) { fg_color = fg; bg_color = bg; }

void fb_panic_screen(void) {
    if (!fb_ready) return;
    bg_color = 0x000000;
    fg_color = 0xFF6B6B;
    fb_clear(0x180000);
}

static void fb_put_pixel(uint32_t x, uint32_t y, uint32_t rgb) {
    if (x >= fb_width || y >= fb_height) return;
    fb_ptr[y * fb_pitch + x] = pack_color(rgb);
}

static void draw_char_cell(uint32_t cx, uint32_t cy, char c, uint32_t fg, uint32_t bg) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *glyph = font8x16[uc - 32];
    uint32_t px = cx * FONT_W;
    uint32_t py = cy * FONT_H;
    for (uint32_t row = 0; row < FONT_H; row++) {
        uint8_t bits = glyph[row];
        for (uint32_t col = 0; col < FONT_W; col++) {
            uint32_t color = (bits & (0x80 >> col)) ? fg : bg;
            fb_put_pixel(px + col, py + row, color);
        }
    }
}

void fb_clear(uint32_t rgb) {
    if (!fb_ready) return;
    uint32_t v = pack_color(rgb);
    for (uint32_t y = 0; y < fb_height; y++) {
        for (uint32_t x = 0; x < fb_width; x++) {
            fb_ptr[y * fb_pitch + x] = v;
        }
    }
    cursor_x = 0; cursor_y = 0;
}

static void fb_scroll(void) {
    if (!fb_ready) return;
    uint32_t total_rows_pixels = rows * FONT_H;
    /* move up by one text row */
    for (uint32_t y = 0; y < (total_rows_pixels - FONT_H); y++) {
        uint32_t *dst = &fb_ptr[y * fb_pitch];
        uint32_t *src = &fb_ptr[(y + FONT_H) * fb_pitch];
        for (uint32_t x = 0; x < fb_width; x++) dst[x] = src[x];
    }
    /* clear last row */
    uint32_t bg = pack_color(bg_color);
    for (uint32_t y = total_rows_pixels - FONT_H; y < total_rows_pixels && y < fb_height; y++) {
        for (uint32_t x = 0; x < fb_width; x++) fb_ptr[y * fb_pitch + x] = bg;
    }
    if (cursor_y > 0) cursor_y--;
}

void fb_putc(char c) {
    if (!fb_ready) return;
    if (c == '\n') {
        cursor_x = 0;
        cursor_y++;
    } else if (c == '\r') {
        cursor_x = 0;
    } else if (c == '\b') {
        if (cursor_x > 0) {
            cursor_x--;
            draw_char_cell(cursor_x, cursor_y, ' ', fg_color, bg_color);
        }
    } else if (c == '\t') {
        uint32_t next = (cursor_x + 4) & ~3u;
        while (cursor_x < next && cursor_x < cols) {
            draw_char_cell(cursor_x, cursor_y, ' ', fg_color, bg_color);
            cursor_x++;
        }
    } else {
        draw_char_cell(cursor_x, cursor_y, c, fg_color, bg_color);
        cursor_x++;
    }
    if (cursor_x >= cols) { cursor_x = 0; cursor_y++; }
    while (cursor_y >= rows) fb_scroll();
}

void fb_puts(const char *s) {
    if (!s) return;
    while (*s) fb_putc(*s++);
}

void fb_init(const boot_info_t *bi) {
    if (!bi || !bi->fb.base || !bi->fb.width || !bi->fb.height) {
        fb_ready = 0;
        return;
    }
    /* Use HHDM mapping */
    fb_ptr = (uint32_t*)(uintptr_t)(bi->hhdm_offset + bi->fb.base);
    fb_width = bi->fb.width;
    fb_height = bi->fb.height;
    fb_pitch = bi->fb.pixels_per_scanline;
    fb_bpp = bi->fb.bpp;
    fb_fmt_bgr = (bi->fb.pixel_format == 1);

    cols = fb_width / FONT_W;
    rows = fb_height / FONT_H;
    if (cols == 0 || rows == 0) { fb_ready = 0; return; }

    fb_ready = 1;
    fb_clear(bg_color);
}
