/*
 * VirtIO block device driver.
 * Para-virtualized block device for KVM/QEMU.
 */
#include "kernel.h"

/* Shared VirtIO definitions */
#define VIRTIO_PCI_CAP_PCI_CFG      0
#define VIRTIO_PCI_CAP_NOTIFY       2
#define VIRTIO_PCI_CAP_ISR          3
#define VIRTIO_PCI_CAP_DEVICE       4

#define VIRTIO_PCI_HOST_FEATURES   0
#define VIRTIO_PCI_GUEST_FEATURES  4
#define VIRTIO_PCI_QUEUE_PFN       8
#define VIRTIO_PCI_QUEUE_SIZE      12
#define VIRTIO_PCI_QUEUE_SELECT    14
#define VIRTIO_PCI_QUEUE_NOTIFY    16
#define VIRTIO_PCI_STATUS          18

#define VIRTIO_STATUS_ACKNOWLEDGE  1
#define VIRTIO_STATUS_DRIVER       2
#define VIRTIO_STATUS_DRIVER_OK    4

/* VirtIO block registers */
#define VIRTIO_BLK_CFG_CAPACITY  0
#define VIRTIO_BLK_CFG_SIZE_MAX  8
#define VIRTIO_BLK_CFG_SEG_MAX   12
#define VIRTIO_BLK_CFG_GEOMETRY  16

#define VIRTIO_BLK_T_IN   0
#define VIRTIO_BLK_T_OUT  1
#define VIRTIO_BLK_T_FLUSH 4

struct virtio_blk_hdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
} __attribute__((packed));

static uint16_t virtio_blk_io_base = 0;
static int virtio_blk_ready = 0;
static uint64_t virtio_blk_capacity = 0;
static uint32_t virtio_blk_queue_size = 0;

static inline uint32_t virtio_blk_read_cfg(uint8_t offset) {
    return inl(virtio_blk_io_base + offset);
}

static inline void virtio_blk_write_cfg(uint8_t offset, uint32_t val) {
    outl(virtio_blk_io_base + offset, val);
}

static inline uint8_t virtio_blk_read_status(void) {
    return inb(virtio_blk_io_base + VIRTIO_PCI_STATUS);
}

static inline void virtio_blk_write_status(uint8_t val) {
    outb(virtio_blk_io_base + VIRTIO_PCI_STATUS, val);
}

static inline void virtio_select_queue(uint16_t idx) {
    outw(virtio_blk_io_base + VIRTIO_PCI_QUEUE_SELECT, idx);
}

static inline uint16_t virtio_read_queue_size(void) {
    return inw(virtio_blk_io_base + VIRTIO_PCI_QUEUE_SIZE);
}

static inline void virtio_write_queue_pfn(uint64_t pfn) {
    outl(virtio_blk_io_base + VIRTIO_PCI_QUEUE_PFN, pfn & 0xFFFFFFFF);
    outl(virtio_blk_io_base + VIRTIO_PCI_QUEUE_PFN + 4, pfn >> 32);
}

int virtio_blk_detect(uint16_t io_base) {
    virtio_blk_io_base = io_base;
    /* Simple detection */
    return 0;
}

void virtio_blk_init(uint16_t io_base) {
    virtio_blk_io_base = io_base;

    if (virtio_blk_detect(io_base) != 0) {
        virtio_blk_ready = 0;
        return;
    }

    /* Reset */
    virtio_blk_write_status(0);

    /* Acknowledge + Driver */
    virtio_blk_write_status(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    /* Read capacity (64-bit, little-endian) */
    uint32_t cap_lo = virtio_blk_read_cfg(VIRTIO_BLK_CFG_CAPACITY);
    uint32_t cap_hi = virtio_blk_read_cfg(VIRTIO_BLK_CFG_CAPACITY + 4);
    virtio_blk_capacity = ((uint64_t)cap_hi << 32) | cap_lo;

    /* Setup queues */
    virtio_select_queue(0);
    virtio_blk_queue_size = virtio_read_queue_size();

    virtio_write_queue_pfn(0x20000);

    virtio_blk_write_status(VIRTIO_STATUS_DRIVER_OK);

    virtio_blk_ready = 1;
}

int virtio_blk_available(void) { return virtio_blk_ready; }

uint64_t virtio_blk_get_capacity(void) { return virtio_blk_capacity; }
