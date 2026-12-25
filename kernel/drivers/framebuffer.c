// Do not modify this file if it works
#include "kernel.h"

#include "font8x16.h"

static uint32_t *fb_ptr = NULL;
static uint32_t fb_width = 0;
static uint32_t fb_height = 0;
static uint32_t fb_pitch = 0;
static uint32_t fb_bpp = 32;
static int fb_fmt_bgr = 0;
static int fb_ready = 0;
static const boot_info_t *fb_boot_info = NULL;

#if defined(CONFIG_CONSOLE_FG_COLOR)
static uint32_t fg_color = CONFIG_CONSOLE_FG_COLOR;
#else
static uint32_t fg_color = 0xE6E6E6;
#endif

#if defined(CONFIG_CONSOLE_BG_COLOR)
static uint32_t bg_color = CONFIG_CONSOLE_BG_COLOR;
#else
static uint32_t bg_color = 0x000000;
#endif

static uint32_t cursor_x = 0;
static uint32_t cursor_y = 0;
static uint32_t cols = 0;
static uint32_t rows = 0;
static int wrap_pending = 0;

#define FONT_W 8
#define FONT_H 16

static uint32_t bottom_margin_rows(uint32_t all_rows) {
    uint32_t m = all_rows / 16;
    return m ? m : 1;
}

static inline uint32_t pack_color(uint32_t rgb) {
    uint8_t r = (rgb >> 16) & 0xFF;
    uint8_t g = (rgb >> 8) & 0xFF;
    uint8_t b = rgb & 0xFF;
    if (fb_fmt_bgr) return ((uint32_t)b) | ((uint32_t)g << 8) | ((uint32_t)r << 16);
    return ((uint32_t)r) | ((uint32_t)g << 8) | ((uint32_t)b << 16);
}

/* Write a pixel at (x, y) supporting any BPP (8, 15, 16, 24, 32). */
static void fb_put_pixel_any(uint32_t x, uint32_t y, uint32_t rgb) {
    if (x >= fb_width || y >= fb_height) return;
    uint8_t r = (rgb >> 16) & 0xFF;
    uint8_t g = (rgb >> 8) & 0xFF;
    uint8_t b = rgb & 0xFF;
    uint8_t *base = (uint8_t*)fb_ptr + (size_t)y * fb_pitch * (fb_bpp / 8) + x * (fb_bpp / 8);

    if (fb_bpp == 32) {
        uint32_t *p = (uint32_t*)base;
        *p = pack_color(rgb);
    } else if (fb_bpp == 24) {
        if (fb_fmt_bgr) {
            base[0] = b; base[1] = g; base[2] = r;
        } else {
            base[0] = r; base[1] = g; base[2] = b;
        }
    } else if (fb_bpp == 16) {
        uint16_t *p = (uint16_t*)base;
        if (fb_fmt_bgr) {
            *p = ((b >> 3) << 11) | ((g >> 2) << 5) | (r >> 3);
        } else {
            *p = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
        }
    }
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
    fb_put_pixel_any(x, y, rgb);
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
    if (fb_bpp == 32) {
        for (uint32_t y = y0; y < y1; y++) {
            uint32_t *line = (uint32_t*)((uint8_t*)fb_ptr + (size_t)y * fb_pitch * 4);
            for (uint32_t x = 0; x < fb_width; x++) line[x] = v;
        }
    } else {
        for (uint32_t y = y0; y < y1; y++) {
            for (uint32_t x = 0; x < fb_width; x++) {
                fb_put_pixel(x, y, rgba);
            }
        }
    }
}

void fb_clear(uint32_t rgb) {
    if (!fb_ready) return;
    uint32_t v = pack_color(rgb);
    if (fb_bpp == 32) {
        for (uint32_t y = 0; y < fb_height; y++) {
            uint32_t *line = (uint32_t*)((uint8_t*)fb_ptr + (size_t)y * fb_pitch * 4);
            for (uint32_t x = 0; x < fb_width; x++) line[x] = v;
        }
    } else {
        for (uint32_t y = 0; y < fb_height; y++) {
            uint8_t *line = (uint8_t*)fb_ptr + (size_t)y * fb_pitch * (fb_bpp / 8);
            for (uint32_t x = 0; x < fb_width; x++) {
                fb_put_pixel(x, y, rgb);
            }
        }
    }
    cursor_x = 0; cursor_y = 0;
    wrap_pending = 0;
}

static uint32_t text_height(void) { return rows * FONT_H; }

static void fb_scroll(void) {
    if (!fb_ready) return;
    uint32_t area = text_height();
    if (area < FONT_H) {
        fill_rows(0, area, bg_color);
        cursor_y = 0;
        return;
    }
    uint32_t bytes_per_row = fb_pitch * (fb_bpp / 8);
    uint32_t bytes_per_font_row = FONT_H * bytes_per_row;
    for (uint32_t y = 0; y + FONT_H < area; y++) {
        uint8_t *dst = (uint8_t*)fb_ptr + (size_t)y * bytes_per_row;
        uint8_t *src = (uint8_t*)fb_ptr + (size_t)(y + FONT_H) * bytes_per_row;
        for (uint32_t i = 0; i < bytes_per_row; i++) dst[i] = src[i];
    }
    fill_rows(area - FONT_H, area, bg_color);
    if (cursor_y > 0) cursor_y--;
    wrap_pending = 0;
}

static int erase_cells(uint32_t row, uint32_t start, uint32_t end) {
    if (row >= rows) return 0;
    if (start > cols) start = cols;
    if (end > cols) end = cols;
    for (uint32_t cx = start; cx < end; cx++)
        draw_char_cell(cx, row, ' ', bg_color, bg_color);
    return 1;
}

static int ansi_state = 0;
static int ansi_param = 0;
static int ansi_has_param = 0;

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
            case 'J':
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
            case 'K':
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
            default: break;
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
    while (cursor_y >= rows) fb_scroll();
}

void fb_puts(const char *s) {
    if (!s) return;
    while (*s) fb_putc(*s++);
}

void fb_init(const boot_info_t *bi) {
#if 0
    fb_ready = 0;
    return;
#endif
    fb_boot_info = bi;

    if (!fb_boot_info || !fb_boot_info->fb.base || !fb_boot_info->fb.width || !fb_boot_info->fb.height) {
        fb_ready = 0;
        return;
    }

    fb_ptr = (uint32_t*)(uintptr_t)(fb_boot_info->hhdm_offset + fb_boot_info->fb.base);
    fb_width = fb_boot_info->fb.width;
    fb_height = fb_boot_info->fb.height;
    fb_pitch = fb_boot_info->fb.pixels_per_scanline;
    if (fb_pitch < fb_width) fb_pitch = fb_width;
    fb_bpp = fb_boot_info->fb.bpp;
    fb_fmt_bgr = (fb_boot_info->fb.pixel_format == 1);

    cols = fb_width / FONT_W;
    uint32_t all_rows = fb_height / FONT_H;
    uint32_t margin = bottom_margin_rows(all_rows);
    rows = all_rows > margin ? all_rows - margin : all_rows;
    if (cols == 0 || rows == 0) { fb_ready = 0; return; }

    fb_ready = 1;
    fb_clear(bg_color);
}
