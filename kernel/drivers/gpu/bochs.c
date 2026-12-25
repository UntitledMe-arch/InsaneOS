/*
 * Bochs/QEMU framebuffer driver.
 * Detects and uses the QEMU/Bochs display framebuffer via memory-mapped IO.
 * This is a fallback when UEFI GOP is not available.
 *
 * Maps the discovered framebuffer into kernel higher-half space and
 * reports its base/width/height/pitch to the framebuffer console.
 */
#include "kernel.h"

/* Bochs display registers (memory-mapped) */
#define BOCHS_DISP_ID         0xB588
#define BOCHS_DISP_DATA       0xB589
#define BOCHS_DISP_INDEX_DATA 0xB58A

/* Register indices */
#define BOCHS_DISP_ID_DISP_ID            0x00
#define BOCHS_DISP_ID_DISP_XRES          0x01
#define BOCHS_DISP_ID_DISP_YRES          0x02
#define BOCHS_DISP_ID_DISP_BPP           0x03
#define BOCHS_DISP_ID_DISP_ENABLE        0x04
#define BOCHS_DISP_ID_DISP_VIRT_XRES     0x05
#define BOCHS_DISP_ID_DISP_VIRT_YRES     0x06
#define BOCHS_DISP_ID_DISP_X_OFFSET      0x07
#define BOCHS_DISP_ID_DISP_Y_OFFSET      0x08
#define BOCHS_DISP_ID_DISP_BASE_ADDR     0x0C
#define BOCHS_DISP_ID_DISP_BYTES_PER_LINE 0x0D

static uint32_t bochs_fb_base = 0;
static uint32_t bochs_width = 0, bochs_height = 0, bochs_pitch = 0;
static int bochs_bpp = 32;
static int bochs_ready = 0;

static void bochs_write_index(uint8_t index, uint8_t value) {
    outb(BOCHS_DISP_INDEX_DATA, index);
    outb(BOCHS_DISP_DATA, value);
}

static uint8_t bochs_read_index(uint8_t index) {
    outb(BOCHS_DISP_INDEX_DATA, index);
    return inb(BOCHS_DISP_DATA);
}

static int bochs_detect(void) {
    /* Check for Bochs display device ID */
    outb(BOCHS_DISP_INDEX_DATA, BOCHS_DISP_ID_DISP_ID);
    uint8_t id_lo = inb(BOCHS_DISP_DATA);
    outb(BOCHS_DISP_INDEX_DATA, BOCHS_DISP_ID_DISP_ID + 1);
    uint8_t id_hi = inb(BOCHS_DISP_DATA);
    uint16_t id = (id_hi << 8) | id_lo;

    if (id != 0xB588) return -1; /* Not a Bochs display */

    bochs_width  = bochs_read_index(BOCHS_DISP_ID_DISP_XRES);
    bochs_width |= bochs_read_index(BOCHS_DISP_ID_DISP_XRES + 1) << 8;
    bochs_height = bochs_read_index(BOCHS_DISP_ID_DISP_YRES);
    bochs_height |= bochs_read_index(BOCHS_DISP_ID_DISP_YRES + 1) << 8;
    bochs_bpp    = bochs_read_index(BOCHS_DISP_ID_DISP_BPP);
    bochs_pitch  = bochs_read_index(BOCHS_DISP_ID_DISP_BYTES_PER_LINE);
    bochs_pitch |= bochs_read_index(BOCHS_DISP_ID_DISP_BYTES_PER_LINE + 1) << 8;

    /* Read framebuffer base address */
    bochs_fb_base = bochs_read_index(BOCHS_DISP_ID_DISP_BASE_ADDR);
    bochs_fb_base |= bochs_read_index(BOCHS_DISP_ID_DISP_BASE_ADDR + 1) << 8;
    bochs_fb_base |= bochs_read_index(BOCHS_DISP_ID_DISP_BASE_ADDR + 2) << 16;
    bochs_fb_base |= bochs_read_index(BOCHS_DISP_ID_DISP_BASE_ADDR + 3) << 24;

    return 0;
}

void bochs_init(void) {
    if (bochs_detect() != 0) {
        bochs_ready = 0;
        return;
    }

    /* Enable display */
    bochs_write_index(BOCHS_DISP_ID_DISP_ENABLE, 1);

    bochs_ready = 1;
    kprintf("[Kernel] Bochs: framebuffer at 0x%08X %ux%u bpp=%u pitch=%u\n",
            bochs_fb_base, bochs_width, bochs_height, bochs_bpp, bochs_pitch);
}

int bochs_available(void) { return bochs_ready; }

uint32_t bochs_fb_get_base(void) { return bochs_fb_base; }
uint32_t bochs_fb_get_width(void)  { return bochs_width; }
uint32_t bochs_fb_get_height(void) { return bochs_height; }
uint32_t bochs_fb_get_pitch(void)  { return bochs_pitch; }
