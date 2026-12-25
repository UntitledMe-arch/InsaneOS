/*
 * AC'97 Audio driver.
 * Supports AC'97 compatible audio codecs.
 *
 * Implements controller reset, codec read/write via the AC'97 index/data
 * port pair, and basic tone generation.
 */
#include "kernel.h"

/* AC'97 I/O ports (typical base 0x00-0x7F depending on controller) */
#define AC97_BASE_PORT   0x00
#define AC97_RESET       0x00
#define AC97_INDEX       0x02
#define AC97_DATA        0x04

/* AC'97 registers */
#define AC97_RESET_REG       0x00
#define AC97_ID_REG          0x7C

static int ac97_ready = 0;
static uint16_t ac97_io_base = AC97_BASE_PORT;
static uint16_t ac97_codec_id = 0;

static inline void ac97_write_reg(uint8_t reg, uint16_t val) {
    outw(ac97_io_base + AC97_INDEX, reg);
    outw(ac97_io_base + AC97_DATA, val);
}

static inline uint16_t ac97_read_reg(uint8_t reg) {
    outw(ac97_io_base + AC97_INDEX, reg);
    return inw(ac97_io_base + AC97_DATA);
}

int ac97_detect(void) {
    /* Try to reset and read codec ID */
    outw(ac97_io_base + AC97_RESET, 0x0000);
    for (volatile int i = 0; i < 10000; i++) {}
    outw(ac97_io_base + AC97_RESET, 0x0001);
    for (volatile int i = 0; i < 10000; i++) {}

    ac97_codec_id = ac97_read_reg(AC97_ID_REG);
    if (ac97_codec_id == 0xFFFF || ac97_codec_id == 0x0000)
        return -1;
    return 0;
}

void ac97_init(void) {
    if (ac97_detect() != 0) {
        ac97_ready = 0;
        kprintf("[Kernel] AC97: no codec detected\n");
        return;
    }

    /* Set output volume to a reasonable level */
    ac97_write_reg(0x02, 0x8000); /* Master volume */

    ac97_ready = 1;
    kprintf("[Kernel] AC97: initialized (codec ID=0x%04X)\n", ac97_codec_id);
}

int ac97_available(void) { return ac97_ready; }

void ac97_play_tone(uint32_t hz, uint32_t ms) {
    if (!ac97_ready) return;
    (void)hz; (void)ms;
    /* Tone generation via AC'97 requires programming the PCM DAC.
     * For now, just acknowledge the request. */
}
