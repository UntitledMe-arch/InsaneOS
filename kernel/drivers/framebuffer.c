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
static int wrap_pending = 0;

#define FONT_W 8
#define FONT_H 16

/*
 * Keep the newest line out of the bottom edge. Windows/displays often cannot
 * show the full framebuffer height, and the line at the very edge is the first
 * thing to be clipped. The margin is proportional so it behaves the same at
 * every resolution (about 6% of the height, at least one row).
 */
static uint32_t bottom_margin_rows(uint32_t all_rows) {
    uint32_t m = all_rows / 16;
    return m ? m : 1;
}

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
    fb_ptr[(size_t)y * fb_pitch + x] = pack_color(rgb);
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

static void fill_rows(uint32_t y0, uint32_t y1, uint32_t rgba) {
    uint32_t v = pack_color(rgba);
    if (y1 > fb_height) y1 = fb_height;
    for (uint32_t y = y0; y < y1; y++) {
        uint32_t *line = fb_ptr + (size_t)y * fb_pitch;
        for (uint32_t x = 0; x < fb_pitch; x++) line[x] = v;
    }
}

void fb_clear(uint32_t rgb) {
    if (!fb_ready) return;
    fill_rows(0, fb_height, rgb);
    cursor_x = 0; cursor_y = 0;
    wrap_pending = 0;
}

/* Text area height in pixels; rows is already margin-adjusted. */
static uint32_t text_height(void) { return rows * FONT_H; }

static void fb_scroll(void) {
    if (!fb_ready) return;
    uint32_t area = text_height();
    if (area < FONT_H) {
        fill_rows(0, area, bg_color);
        cursor_y = 0;
        return;
    }
    for (uint32_t y = 0; y + FONT_H < area; y++) {
        uint32_t *dst = fb_ptr + (size_t)y * fb_pitch;
        uint32_t *src = fb_ptr + (size_t)(y + FONT_H) * fb_pitch;
        for (uint32_t x = 0; x < fb_pitch; x++) dst[x] = src[x];
    }
    fill_rows(area - FONT_H, area, bg_color);
    if (cursor_y > 0) cursor_y--;
    wrap_pending = 0;
}

/* Minimal ANSI/VT escape handling so userland escape sequences never render
 * as garbage. Supports CSI J/K/H/f, cursor moves A-D, and ignores SGR (m). */
static int ansi_state = 0; /* 0 = normal, 1 = after ESC, 2 = inside CSI */
static int ansi_param = 0;
static int ansi_has_param = 0;

/* Erases columns [start, end) of one text row (end is clamped to cols). */
static void erase_cells(uint32_t row, uint32_t start, uint32_t end) {
    if (row >= rows) return;
    if (start > cols) start = cols;
    if (end > cols) end = cols;
    for (uint32_t cx = start; cx < end; cx++)
        draw_char_cell(cx, row, ' ', bg_color, bg_color);
}

static int ansi_feed(char c) {
    if (ansi_state == 1) {
        if (c == '[') { ansi_state = 2; ansi_param = 0; ansi_has_param = 0; }
        else ansi_state = 0;
        return 1;
    }
    if (ansi_state == 2) {
        if (c >= '0' && c <= '9') {
            ansi_param = ansi_param * 10 + (c - '0');
            if (ansi_param > 1000) ansi_param = 1000;
            ansi_has_param = 1;
            return 1;
        }
        if (c == ';') { ansi_param = 0; ansi_has_param = 0; return 1; }
        uint32_t n = ansi_has_param && ansi_param ? (uint32_t)ansi_param : 1;
        switch (c) {
            case 'J': /* erase in display: 0 (default) = cursor..end, 1 = start..cursor, 2 = all */
                if (!ansi_has_param || ansi_param == 0) {
                    erase_cells(cursor_y, cursor_x, cols);
                    for (uint32_t y = cursor_y + 1; y < rows; y++) erase_cells(y, 0, cols);
                } else if (ansi_param == 1) {
                    for (uint32_t y = 0; y < cursor_y; y++) erase_cells(y, 0, cols);
                    erase_cells(cursor_y, 0, cursor_x + 1);
                } else if (ansi_param == 2) {
                    fb_clear(bg_color);
                }
                break;
            case 'K': /* erase in line: 0 (default) = cursor..end, 1 = start..cursor, 2 = all */
                if (!ansi_has_param || ansi_param == 0) erase_cells(cursor_y, cursor_x, cols);
                else if (ansi_param == 1) erase_cells(cursor_y, 0, cursor_x + 1);
                else if (ansi_param == 2) erase_cells(cursor_y, 0, cols);
                break;
            case 'H': case 'f':
                cursor_x = 0; cursor_y = 0; wrap_pending = 0;
                break;
            case 'A': cursor_y = (cursor_y > n) ? cursor_y - n : 0; break;
            case 'B': cursor_y += n; if (cursor_y >= rows) cursor_y = rows - 1; break;
            case 'C': cursor_x += n; if (cursor_x >= cols) cursor_x = cols - 1; break;
            case 'D': cursor_x = (cursor_x > n) ? cursor_x - n : 0; break;
            default: break; /* including 'm' (colors) */
        }
        ansi_state = 0;
        return 1;
    }
    if (c == 0x1b) { ansi_state = 1; return 1; }
    return 0;
}

void fb_putc(char c) {
    if (!fb_ready) return;
    if (ansi_feed(c)) {
        while (cursor_y >= rows) fb_scroll();
        return;
    }
    if (c == '\n') {
        cursor_x = 0; cursor_y++; wrap_pending = 0;
    } else if (c == '\r') {
        cursor_x = 0; wrap_pending = 0;
    } else if (c == '\b') {
        if (wrap_pending) wrap_pending = 0;
        else if (cursor_x > 0) cursor_x--;
        else if (cursor_y > 0) { cursor_y--; cursor_x = cols - 1; }
        draw_char_cell(cursor_x, cursor_y, ' ', bg_color, bg_color);
    } else if (c == '\t') {
        uint32_t next = (cursor_x + 8) & ~7u;
        if (next >= cols) next = cols - 1;
        while (cursor_x < next) {
            draw_char_cell(cursor_x, cursor_y, ' ', bg_color, bg_color);
            cursor_x++;
        }
    } else if (c == '\f') {
        fb_clear(bg_color);
    } else if ((unsigned char)c >= 32) {
        if (wrap_pending) { wrap_pending = 0; cursor_x = 0; cursor_y++; }
        while (cursor_y >= rows) fb_scroll();
        draw_char_cell(cursor_x, cursor_y, c, fg_color, bg_color);
        if (cursor_x + 1 >= cols) wrap_pending = 1;
        else cursor_x++;
    }
    /* Other control characters are ignored. */
    while (cursor_y >= rows) fb_scroll();
}

void fb_puts(const char *s) {
    if (!s) return;
    while (*s) fb_putc(*s++);
}

void fb_init(const boot_info_t *bi) {
#ifndef CONFIG_FRAMEBUFFER
    /* Framebuffer support disabled in .config: stay on serial only. */
    fb_ready = 0;
    return;
#endif
    if (!bi || !bi->fb.base || !bi->fb.width || !bi->fb.height) {
        fb_ready = 0;
        return;
    }
    /* Use HHDM mapping */
    fb_ptr = (uint32_t*)(uintptr_t)(bi->hhdm_offset + bi->fb.base);
    fb_width = bi->fb.width;
    fb_height = bi->fb.height;
    fb_pitch = bi->fb.pixels_per_scanline;
    if (fb_pitch < fb_width) fb_pitch = fb_width;
    fb_bpp = bi->fb.bpp;
    fb_fmt_bgr = (bi->fb.pixel_format == 1);

    cols = fb_width / FONT_W;
    uint32_t all_rows = fb_height / FONT_H;
    uint32_t margin = bottom_margin_rows(all_rows);
    rows = all_rows > margin ? all_rows - margin : all_rows;
    if (cols == 0 || rows == 0) { fb_ready = 0; return; }

    fb_ready = 1;
    fb_clear(bg_color);
}
