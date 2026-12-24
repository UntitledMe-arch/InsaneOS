/*
 * PC speaker driver.
 * Provides simple beep/tone output via the PC speaker (port 0x61).
 */
#include "kernel.h"

/* PC speaker control port */
#define SPEAKER_PORT 0x61
/* Timer 2 channel for tone generation */
#define TIMER2_PORT  0x42
#define TIMER_MODE   0x43

static int speaker_enabled = 0;

static void speaker_set(uint8_t val) {
    uint8_t tmp = inb(SPEAKER_PORT);
    if (val)
        outb(SPEAKER_PORT, tmp | 0x03);
    else
        outb(SPEAKER_PORT, tmp & 0xFC);
}

static void speaker_set_frequency(uint32_t hz) {
    uint16_t div = 1193182 / hz;
    outb(TIMER_MODE, 0xB6);
    outb(TIMER2_PORT, div & 0xFF);
    outb(TIMER2_PORT, (div >> 8) & 0xFF);
}

void speaker_init(void) {
    speaker_set(0);
    speaker_enabled = 1;
}

int speaker_available(void) { return speaker_enabled; }

void speaker_beep(uint32_t hz, uint32_t ms) {
    if (!speaker_enabled) return;
    speaker_set_frequency(hz);
    speaker_set(1);
    /* Simple busy wait - not ideal but works */
    for (volatile uint32_t i = 0; i < ms * 20000; i++) {}
    speaker_set(0);
}

void speaker_beep_default(void) {
    speaker_beep(1000, 100); /* 1kHz for 100ms */
}
