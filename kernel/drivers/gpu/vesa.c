/*
 * VESA VBE (Video BIOS Extensions) framebuffer driver.
 * Provides a fallback framebuffer when UEFI GOP is unavailable.
 */
#include "kernel.h"

/* VBE mode info block (256 bytes) */
typedef struct {
    uint16_t attributes;
    uint8_t  win_a, win_b;
    uint16_t win_granularity;
    uint16_t win_size;
    uint16_t win_a_segment, win_b_segment;
    void     *win_func_ptr;
    uint16_t pitch;
    uint16_t width, height;
    uint8_t  w_char, y_char, planes, bpp, banks;
    uint8_t  memory_model, bank_size, image_pages;
    uint8_t  reserved0;
    uint8_t  red_mask_size, red_mask_position;
    uint8_t  green_mask_size, green_mask_position;
    uint8_t  blue_mask_size, blue_mask_position;
    uint8_t  rsv_mask_size, rsv_mask_position;
    uint8_t  direct_color_attributes;
    uint32_t phys_base;
    uint32_t reserved1;
    uint16_t reserved2;
} __attribute__((packed)) vbe_mode_info_t;

static uint32_t vesa_fb_base = 0;
static uint32_t vesa_width = 0, vesa_height = 0, vesa_pitch = 0;
static int vesa_bgr = 0;
static int vesa_ready = 0;

static uint16_t vesa_read_mode(uint16_t mode) {
    /* VBE function 0x01 - Return VBE Mode Information */
    /* We use real-mode via BIOS, but since we're already in protected mode,
     * we can read the VBE data structure directly if it was mapped by the
     * bootloader. For simplicity, we probe common VBE modes. */
    (void)mode;
    return 0;
}

static int vesa_detect(void) {
    /*
     * VESA detection requires real-mode BIOS calls (INT 0x10 AX=0x4F00),
     * which we cannot make from protected mode without trampoline code.
     * This is a stub that reports no VESA support available.
     * A full implementation would need a real-mode thunk or the bootloader
     * to pass a VBE info block.
     */
    return -1;
}

void vesa_init(void) {
    if (vesa_detect() != 0) {
        vesa_ready = 0;
        return;
    }
    vesa_ready = 1;
}

int vesa_available(void) { return vesa_ready; }
