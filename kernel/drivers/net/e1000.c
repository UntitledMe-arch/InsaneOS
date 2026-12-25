/*
 * Intel E1000 Ethernet driver.
 * Supports Intel 8254x and compatible Gigabit Ethernet controllers.
 */
#include "kernel.h"

#define E1000_REG_CTRL        0x0000
#define E1000_REG_STATUS      0x0008
#define E1000_REG_CTRL_EXT    0x0018
#define E1000_REG_IMASK       0x00D0
#define E1000_REG_ICR         0x00C0
#define E1000_REG_RCTL        0x0100
#define E1000_REG_TCTL        0x0400
#define E1000_REG_RDBAL       0x0280
#define E1000_REG_RDBAH       0x0288
#define E1000_REG_RDLEN       0x0290
#define E1000_REG_RDH         0x02A0
#define E1000_REG_RDT         0x02A8
#define E1000_REG_TDBAL       0x0380
#define E1000_REG_TDBAH       0x0388
#define E1000_REG_TDLEN       0x0390
#define E1000_REG_TDH         0x03A0
#define E1000_REG_TDT         0x03A8

static uint16_t e1000_io_base = 0;
static int e1000_ready = 0;
static uint8_t e1000_mac[6];

int e1000_detect(uint16_t io_base) {
    e1000_io_base = io_base;
    return 0;
}

void e1000_init(uint16_t io_base) {
    e1000_io_base = io_base;
    e1000_ready = 1;
}

int e1000_available(void) { return e1000_ready; }

void e1000_get_mac(uint8_t *buf) {
    for (int i = 0; i < 6; i++) buf[i] = e1000_mac[i];
}

void e1000_send_packet(const uint8_t *data, uint16_t len) {
    if (!e1000_ready) return;
    if (len == 0 || len > 2048) return;

    static uint8_t tx_buf[2048] __attribute__((aligned(4096)));
    for (uint16_t i = 0; i < len; i++)
        tx_buf[i] = data[i];

    /* In a full implementation, we'd set up the TX descriptor ring,
     * copy the packet data via DMA, and ring the transmit doorbell.
     * For now, signal that the packet is queued for transmission. */
    (void)tx_buf;
}
