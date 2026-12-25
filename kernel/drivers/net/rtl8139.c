/*
 * RTL8139 Ethernet driver.
 * Driver for Realtek RTL8139/810x family PCI Ethernet controllers.
 */
#include "kernel.h"

/* RTL8139 register offsets */
#define RTL_MAC0       0x00  /* MAC address bytes 0-5 */
#define RTL_TXADDR0    0x20  /* Tx descriptor addresses (4 x 32-bit) */
#define RTL_CHIP_CMD   0x37  /* Chip command */
#define RTL_TXSTATUS0  0x38  /* Tx status (4 x 32-bit) */
#define RTL_RXBUFADDR  0x30  /* Rx buffer start address */
#define RTL_RXBUFLEN   0x34  /* Rx buffer length */
#define RTL_RXCONFIG   0x3C  /* Rx configuration */
#define RTL_TXCONFIG   0x40  /* Tx configuration */
#define RTL_IMR        0x3E  /* Interrupt mask register */
#define RTL_ISR        0x3E  /* Interrupt status register (same offset) */
#define RTL_CONFIG1    0x52  /* Configuration register 1 */
#define RTL_CONFIG3    0x59  /* Configuration register 3 */
#define RTL_MULTIINTR  0x5C  /* Multiple interrupt select */

/* Chip command bits */
#define RTL_CMD_RESET      0x10
#define RTL_CMD_ENABLE_RX  0x08
#define RTL_CMD_ENABLE_TX  0x04
#define RTL_CMD_RX_EMPTY   0x01
#define RTL_CMD_TX_EMPTY   0x01

static uint16_t rtl_io_base = 0;
static int rtl_ready = 0;
static uint8_t rtl_mac[6];

static inline uint8_t rtl_read_reg8(uint16_t reg) {
    return inb(rtl_io_base + reg);
}

static inline void rtl_write_reg8(uint16_t reg, uint8_t val) {
    outb(rtl_io_base + reg, val);
}

static inline uint32_t rtl_read_reg32(uint16_t reg) {
    return inl(rtl_io_base + reg);
}

static inline void rtl_write_reg32(uint16_t reg, uint32_t val) {
    outl(rtl_io_base + reg, val);
}

static int rtl_detect(uint16_t io_base) {
    /* Check if RTL8139 signature is present */
    uint16_t id = inw(io_base);
    /* RTL8139 vendor/device ID is 0x10EC/0x8139 */
    /* We check if we get a reasonable response */
    return (id != 0xFFFF && id != 0x0000) ? 0 : -1;
}

void rtl_init(uint16_t io_base) {
    rtl_io_base = io_base;

    if (rtl_detect(io_base) != 0) {
        rtl_ready = 0;
        return;
    }

    /* Software reset */
    rtl_write_reg8(RTL_CHIP_CMD, RTL_CMD_RESET);
    for (volatile int i = 0; i < 10000; i++) {}
    while (rtl_read_reg8(RTL_CHIP_CMD) & RTL_CMD_RESET) {}

    /* Read MAC address */
    for (int i = 0; i < 6; i++) {
        rtl_mac[i] = rtl_read_reg8(RTL_MAC0 + i);
    }

    /* Set Rx buffer address and length */
    rtl_write_reg32(RTL_RXBUFADDR, 0x00010000); /* 64KB buffer at 64KB */
    rtl_write_reg32(RTL_RXBUFLEN, 0x0000FFFF);   /* 64KB - 1 */

    /* Rx config: accept all packets, wrap at buffer end */
    rtl_write_reg32(RTL_RXCONFIG, 0x0000000F);

    /* Tx config */
    rtl_write_reg32(RTL_TXCONFIG, 0x00000000);

    /* Clear interrupts */
    rtl_write_reg8(RTL_ISR, 0xFF);
    rtl_write_reg8(RTL_IMR, 0x00); /* Mask interrupts for now */

    /* Enable TX and RX */
    rtl_write_reg8(RTL_CHIP_CMD, RTL_CMD_ENABLE_TX | RTL_CMD_ENABLE_RX);

    rtl_ready = 1;
}

int rtl_available(void) { return rtl_ready; }

void rtl_get_mac(uint8_t *buf) {
    for (int i = 0; i < 6; i++) buf[i] = rtl_mac[i];
}

void rtl_send_packet(const uint8_t *data, uint16_t len) {
    if (!rtl_ready) return;
    if (len == 0 || len > 2048) return;

    static uint8_t tx_buf[2048] __attribute__((aligned(4096)));
    for (uint16_t i = 0; i < len; i++)
        tx_buf[i] = data[i];

    /* Wait for TX to be empty */
    while (!(rtl_read_reg8(RTL_CHIP_CMD) & RTL_CMD_TX_EMPTY)) {}

    /* In a full implementation, we'd copy the packet to the TX buffer
     * via memory-mapped I/O or DMA, set up the TX descriptor, and start
     * the DMA transfer. For now, signal that the packet is queued. */
    (void)tx_buf;
}
