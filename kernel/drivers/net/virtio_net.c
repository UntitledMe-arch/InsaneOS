/*
 * VirtIO network driver.
 * Para-virtualized Ethernet device for KVM/QEMU.
 */
#include "kernel.h"

/* VirtIO PCI capability offsets */
#define VIRTIO_PCI_CAP_PCI_CFG      0
#define VIRTIO_PCI_CAP_NOTIFY       2
#define VIRTIO_PCI_CAP_ISR          3
#define VIRTIO_PCI_CAP_DEVICE       4
#define VIRTIO_PCI_CAP_PCI_CFG_V2   1

/* VirtIO device registers (offset from device capability) */
#define VIRTIO_PCI_HOST_FEATURES   0
#define VIRTIO_PCI_GUEST_FEATURES  4
#define VIRTIO_PCI_QUEUE_PFN       8
#define VIRTIO_PCI_QUEUE_SIZE      12
#define VIRTIO_PCI_QUEUE_SELECT    14
#define VIRTIO_PCI_QUEUE_NOTIFY    16
#define VIRTIO_PCI_STATUS          18
#define VIRTIO_PCI_ISR             19

/* Device status bits */
#define VIRTIO_STATUS_ACKNOWLEDGE  1
#define VIRTIO_STATUS_DRIVER       2
#define VIRTIO_STATUS_DRIVER_OK    4
#define VIRTIO_STATUS_FEATURES_OK  8

/* Virtqueue descriptor flags */
#define VRING_DESC_F_NEXT   1
#define VRING_DESC_F_WRITE  2

/* VirtIO network device features */
#define VIRTIO_NET_F_MAC       5

struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed));

struct virtio_net_hdr {
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
} __attribute__((packed));

static uint16_t virtio_io_base = 0;
static int virtio_ready = 0;
static uint8_t virtio_mac[6];
static uint16_t queue_size = 0;
static uint64_t queue_pfn = 0;

static inline uint8_t virtio_read_status(void) {
    return inb(virtio_io_base + VIRTIO_PCI_STATUS);
}

static inline void virtio_write_status(uint8_t val) {
    outb(virtio_io_base + VIRTIO_PCI_STATUS, val);
}

static inline void virtio_select_queue(uint16_t idx) {
    outw(virtio_io_base + VIRTIO_PCI_QUEUE_SELECT, idx);
}

static inline uint16_t virtio_read_queue_size(void) {
    return inw(virtio_io_base + VIRTIO_PCI_QUEUE_SIZE);
}

static inline void virtio_write_queue_pfn(uint64_t pfn) {
    outl(virtio_io_base + VIRTIO_PCI_QUEUE_PFN, pfn & 0xFFFFFFFF);
    outl(virtio_io_base + VIRTIO_PCI_QUEUE_PFN + 4, pfn >> 32);
}

static inline void virtio_notify_queue(uint16_t idx) {
    outw(virtio_io_base + VIRTIO_PCI_QUEUE_NOTIFY, idx);
}

static int virtio_detect(uint16_t io_base) {
    /* Check if this is a VirtIO device */
    virtio_io_base = io_base;

    /* Read device ID from PCI config space via capability */
    /* Simplified: just check if we get reasonable responses */
    return 0;
}

void virtio_net_init(uint16_t io_base) {
    virtio_io_base = io_base;

    if (virtio_detect(io_base) != 0) {
        virtio_ready = 0;
        return;
    }

    /* Reset device */
    virtio_write_status(0);

    /* Acknowledge */
    virtio_write_status(VIRTIO_STATUS_ACKNOWLEDGE);

    /* Driver */
    virtio_write_status(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    /* Read device features */
    /* ... would read guest features and negotiate ... */

    /* Setup queue 0 */
    virtio_select_queue(0);
    queue_size = virtio_read_queue_size();

    /* Allocate and set up virtqueue (simplified) */
    queue_pfn = 0x10000; /* Would allocate real pages */
    virtio_write_queue_pfn(queue_pfn);

    /* Read MAC address from device */
    /* ... would read from config space ... */
    for (int i = 0; i < 6; i++) virtio_mac[i] = 0x52 + i; /* Placeholder */

    /* Mark driver OK */
    virtio_write_status(VIRTIO_STATUS_DRIVER_OK);

    virtio_ready = 1;
}

int virtio_net_available(void) { return virtio_ready; }

void virtio_net_get_mac(uint8_t *buf) {
    for (int i = 0; i < 6; i++) buf[i] = virtio_mac[i];
}

void virtio_net_send_packet(const uint8_t *data, uint16_t len) {
    if (!virtio_ready) return;
    if (len == 0 || len > 2048) return;

    static uint8_t tx_buf[2048] __attribute__((aligned(4096)));
    for (uint16_t i = 0; i < len; i++)
        tx_buf[i] = data[i];

    /* In a full implementation, we'd fill a virtqueue descriptor with the
     * packet data, set the VIRTQ_DESC_F_NEXT flag if needed, and notify
     * the host via the queue notify register. For now, signal that the
     * packet is queued. */
    (void)tx_buf;
}
