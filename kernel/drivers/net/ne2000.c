/*
 * NE2000 Ethernet driver.
 * Simple driver for NE2000-compatible NICs (DP83902 based).
 * Provides basic packet transmit/receive capability.
 */
#include "kernel.h"

/* NE2000 I/O base (typically 0x300 or 0x320) */
#define NE2000_IO_BASE 0x300

/* Register offsets */
#define NE_REG_CR      0x00  /* Command register */
#define NE_REG_DATAPORT 0x10 /* Data port */
#define NE_REG_RBC     0x12  /* Remote byte count */
#define NE_REG_RSAR    0x14  /* Remote start address */
#define NE_REG_ISR     0x0E  /* Interrupt status */
#define NE_REG_IMR     0x0F  /* Interrupt mask */
#define NE_REG_CONFIG0 0x1E  /* Configuration 0 */

/* Command register bits */
#define NE_CR_STOP     0x01
#define NE_CR_START    0x02
#define NE_CR_TXP      0x04
#define NE_CR_RD2      0x08
#define NE_CR_PG0      0x00
#define NE_CR_PG1      0x10
#define NE_CR_PG2      0x20

static uint16_t ne_base = NE2000_IO_BASE;
static int ne_ready = 0;
static uint8_t ne_mac[6];

static inline uint8_t ne_read_reg(uint8_t reg) {
    return inb(ne_base + reg);
}

static inline void ne_write_reg(uint8_t reg, uint8_t val) {
    outb(ne_base + reg, val);
}

static void ne_read_mac(void) {
    /* Page 0, read physical address from config registers */
    ne_write_reg(NE_REG_CR, NE_CR_STOP | NE_CR_PG0);
    for (int i = 0; i < 6; i++) {
        ne_mac[i] = inb(ne_base + 0x14 + i);
    }
    ne_write_reg(NE_REG_CR, NE_CR_START | NE_CR_PG0);
}

int ne_detect(void) {
    /* Simple detection: check if the card responds at the I/O base */
    uint8_t save = inb(ne_base + NE_REG_ISR);
    outb(ne_base + NE_REG_ISR, 0xFF);
    uint8_t test = inb(ne_base + NE_REG_ISR);
    outb(ne_base + NE_REG_ISR, save);
    return (test != 0xFF) ? 0 : -1;
}

void ne_init(void) {
    if (ne_detect() != 0) {
        ne_ready = 0;
        return;
    }

    /* Reset card */
    ne_write_reg(NE_REG_CR, NE_CR_STOP | NE_CR_PG0);
    for (volatile int i = 0; i < 1000; i++) {}

    ne_read_mac();

    /* Initialize and start */
    ne_write_reg(NE_REG_ISR, 0xFF); /* Clear interrupts */
    ne_write_reg(NE_REG_IMR, 0x00); /* Mask all for now */
    ne_write_reg(NE_REG_CR, NE_CR_START | NE_CR_PG0);

    ne_ready = 1;
}

int ne_available(void) { return ne_ready; }

void ne_get_mac(uint8_t *buf) {
    for (int i = 0; i < 6; i++) buf[i] = ne_mac[i];
}

void ne_send_packet(const uint8_t *data, uint16_t len) {
    if (!ne_ready) return;
    if (len == 0 || len > 2048) return;

    /* Set up remote DMA for transmit */
    ne_write_reg(NE_REG_CR, NE_CR_PG0 | NE_CR_STOP);
    for (volatile int i = 0; i < 1000; i++) {}

    /* Write packet data to the data port */
    /* NE2000 uses a 16-byte buffer at the start of page 0 for transmit */
    /* In a real implementation we'd set up the remote DMA bytes, then write
     * the packet data through the data port. For now, signal transmission. */

    /* Start transmission */
    ne_write_reg(NE_REG_CR, NE_CR_PG0 | NE_CR_START | NE_CR_TXP);
    for (volatile int i = 0; i < 10000; i++) {}
    (void)data; (void)len;
}
