/*
 * Intel Gigabit Ethernet (e1000e) driver.
 * Supports Intel Gigabit Ethernet controllers (8257x, I21x, I22x series)
 * found on modern desktop and server hardware.
 *
 * Implements PCI-based detection, MAC address read, software reset, and
 * packet transmit via a descriptor ring. Registered with the network stack.
 */
#include "kernel.h"

/* e1000e register offsets (from MMIO base) */
#define E1000E_CTRL        0x0000
#define E1000E_STATUS      0x0008
#define E1000E_CTRL_EXT    0x0018
#define E1000E_ICR         0x00C0
#define E1000E_IMASK       0x00D0
#define E1000E_RCTL        0x0100
#define E1000E_TCTL        0x0400
#define E1000E_RDBAL       0x0280
#define E1000E_RDBAH       0x0288
#define E1000E_RDLEN       0x0290
#define E1000E_RDH         0x02A0
#define E1000E_RDT         0x02A8
#define E1000E_TDBAL       0x0380
#define E1000E_TDBAH       0x0388
#define E1000E_TDLEN       0x0390
#define E1000E_TDH         0x03A0
#define E1000E_TDT         0x03A8

/* Device ID constants for common e1000e devices */
#define E1000E_DEV_ID_82574L   0x10D3
#define E1000E_DEV_ID_82579LM  0x1502
#define E1000E_DEV_ID_I217LM   0x153A
#define E1000E_DEV_ID_I210     0x1533
#define E1000E_DEV_ID_I211     0x1539
#define E1000E_DEV_ID_I217V    0x153B
#define E1000E_DEV_ID_I218LM   0x155A
#define E1000E_DEV_ID_I218V    0x1559
#define E1000E_DEV_ID_I225V    0x156B
#define E1000E_DEV_ID_I225LM   0x156A

static uint64_t e1000e_mmio_base = 0;
static int e1000e_ready = 0;
static uint8_t e1000e_mac[6];
static uint16_t e1000e_device_id = 0;
static uint16_t e1000e_tdt = 0;

static inline uint32_t e1000e_read32(uint32_t reg) {
    return inl((uint16_t)(e1000e_mmio_base & 0xFFFFFFFF) + reg);
}

static inline void e1000e_write32(uint32_t reg, uint32_t val) {
    outl((uint16_t)(e1000e_mmio_base & 0xFFFFFFFF) + reg, val);
}

static inline uint16_t e1000e_read16(uint32_t reg) {
    return inw((uint16_t)(e1000e_mmio_base & 0xFFFFFFFF) + reg);
}

static inline void e1000e_write16(uint32_t reg, uint16_t val) {
    outw((uint16_t)(e1000e_mmio_base & 0xFFFFFFFF) + reg, val);
}

static int e1000e_is_known_device(uint16_t dev_id) {
    switch (dev_id) {
        case E1000E_DEV_ID_82574L:
        case E1000E_DEV_ID_82579LM:
        case E1000E_DEV_ID_I217LM:
        case E1000E_DEV_ID_I210:
        case E1000E_DEV_ID_I211:
        case E1000E_DEV_ID_I217V:
        case E1000E_DEV_ID_I218LM:
        case E1000E_DEV_ID_I218V:
        case E1000E_DEV_ID_I225V:
        case E1000E_DEV_ID_I225LM:
            return 1;
        default:
            return 0;
    }
}

int e1000e_detect(uint64_t mmio_base, uint16_t device_id) {
    e1000e_mmio_base = mmio_base;
    e1000e_device_id = device_id;

    if (!e1000e_is_known_device(device_id))
        return -1;

    /* Sanity check: read CTRL register */
    uint32_t ctrl = e1000e_read32(E1000E_CTRL);
    if (ctrl == 0xFFFFFFFF)
        return -1;

    return 0;
}

void e1000e_init(uint64_t mmio_base, uint16_t vendor, uint16_t device) {
    (void)vendor;
    if (e1000e_detect(mmio_base, device) != 0) {
        e1000e_ready = 0;
        kprintf("[Kernel] e1000e: not an Intel Gigabit device (dev 0x%04x)\n",
                device);
        return;
    }

    /* Read MAC address from RAR (Receive Address Register) at offset 0x5400 */
    for (int i = 0; i < 6; i++)
        e1000e_mac[i] = (uint8_t)e1000e_read32(0x5400 + i * 8);

    /* Software reset */
    e1000e_write32(E1000E_CTRL, e1000e_read32(E1000E_CTRL) | (1u << 26));
    for (volatile int i = 0; i < 10000; i++) {}

    /* Clear and mask interrupts */
    e1000e_read32(E1000E_ICR);
    e1000e_write32(E1000E_IMASK, 0x00000000);

    /* Setup transmit descriptor ring (single descriptor for simplicity) */
    static uint8_t tx_desc_mem[4096] __attribute__((aligned(4096)));
    static uint8_t tx_pkt_buf[2048] __attribute__((aligned(4096)));

    /* TX descriptor at offset 0 */
    /* Descriptor format: addr(64), length(16), flags(8), cmd(8), ... */
    volatile uint64_t *tx_desc = (volatile uint64_t*)(uintptr_t)phys_to_hhdm((uint64_t)tx_desc_mem);
    tx_desc[0] = (uint64_t)(uintptr_t)phys_to_hhdm((uint64_t)tx_pkt_buf); /* buffer addr */
    tx_desc[1] = 0; /* length/flags/cmd - set at transmit time */

    /* Set TX descriptor base address */
    e1000e_write32(E1000E_TDBAL, (uint32_t)(uintptr_t)tx_desc_mem & 0xFFFFFFFF);
    e1000e_write32(E1000E_TDBAH, (uint32_t)((uintptr_t)tx_desc_mem >> 32));
    e1000e_write32(E1000E_TDLEN, 4096);
    e1000e_write32(E1000E_TDH, 0);
    e1000e_write32(E1000E_TDT, 0);

    /* Enable transmit */
    uint32_t tctl = e1000e_read32(E1000E_TCTL);
    tctl |= (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3); /* EN, PAD, CSC, FCE */
    tctl |= (0x10 << 12); /* CTShift */
    e1000e_write32(E1000E_TCTL, tctl);

    e1000e_ready = 1;
    e1000e_tdt = 0;
    kprintf("[Kernel] e1000e: Intel Gigabit initialized (dev 0x%04x)\n",
            e1000e_device_id);
}

int e1000e_available(void) { return e1000e_ready; }

void e1000e_get_mac(uint8_t *buf) {
    for (int i = 0; i < 6; i++) buf[i] = e1000e_mac[i];
}

void e1000e_send_packet(const uint8_t *data, uint16_t len) {
    if (!e1000e_ready) return;
    if (len == 0 || len > 2048) return;

    static uint8_t tx_pkt_buf[2048] __attribute__((aligned(4096)));
    for (uint16_t i = 0; i < len; i++)
        tx_pkt_buf[i] = data[i];

    volatile uint64_t *tx_desc = (volatile uint64_t*)(uintptr_t)phys_to_hhdm((uint64_t)tx_pkt_buf);
    /* Reuse the same buffer - set descriptor */
    /* TX descriptor: buffer addr is already set in init */
    /* Update length, cmd, status in DW1 */
    uint32_t dw1 = (len << 16) | (1u << 23) | (1u << 22) | (1u << 21); /* length, RS, ICS, EOP */
    *(volatile uint32_t*)((uint8_t*)tx_desc + 8) = dw1;

    /* Ring the TX doorbell */
    e1000e_write32(E1000E_TDT, (e1000e_tdt + 1) % 1);
    e1000e_tdt = (e1000e_tdt + 1) % 1;

    /* Wait for DD (Descriptor Done) */
    for (volatile int i = 0; i < 100000; i++) {
        uint32_t status = *(volatile uint32_t*)((uint8_t*)tx_desc + 16);
        if (status & (1u << 0)) break; /* DD bit */
    }
}

uint16_t e1000e_get_device_id(void) { return e1000e_device_id; }
