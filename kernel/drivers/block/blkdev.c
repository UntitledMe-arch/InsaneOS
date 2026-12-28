/*
 * Block device registry + DMA pool + partition scanning.
 * Common interface for all block drivers (ATA, AHCI, NVMe, VirtIO, SD/MMC).
 */
#include "kernel.h"
#include "block.h"

static struct blk_device *blk_devices[BLK_MAX_DEVICES];
static int blk_device_count = 0;

/* ------------------------------------------------------------------ */
/* DMA-safe buffer allocator                                          */
/* ------------------------------------------------------------------ */

/* Allocate physically-contiguous, page-aligned DMA memory.
 * The virtual address is the HHDM mapping of the physical address so the
 * CPU can read/write it while the device DMA's to the physical address.
 * NOTE: assumes the device can reach the allocated physical address
 * (true for QEMU and for 64-bit DMA-capable controllers on real hardware).
 */
int blk_dma_alloc(size_t bytes, blk_dma_t *out) {
    if (!out || bytes == 0) return -1;
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t phys = pmm_alloc_pages_contig(pages);
    if (!phys) return -1;
    out->virt = phys_to_hhdm(phys);
    out->phys = phys;
    out->size = pages * PAGE_SIZE;
    kmemset(out->virt, 0, out->size);
    return 0;
}

void blk_dma_free(blk_dma_t *dma) {
    if (!dma || !dma->virt) return;
    size_t pages = (dma->size + PAGE_SIZE - 1) / PAGE_SIZE;
    pmm_free_pages_contig(dma->phys, pages);
    dma->virt = NULL;
    dma->phys = 0;
    dma->size = 0;
}

uint64_t blk_virt_to_phys(void *ptr) {
    if (!ptr) return 0;
    return vmm_virt_to_phys((uint64_t)(uintptr_t)ptr);
}

/* ------------------------------------------------------------------ */
/* Device registry                                                    */
/* ------------------------------------------------------------------ */

/* Helper: derive a simple name like "sda", "nvme0n1", etc. */
static void blk_make_name(char *out, int cap, uint8_t type, uint8_t port) {
    const char *prefix;
    switch (type) {
        case BLK_TYPE_ATA:     prefix = "sd";   break;
        case BLK_TYPE_AHCI:    prefix = "sd";   break;
        case BLK_TYPE_NVME:    prefix = "nvme"; break;
        case BLK_TYPE_VIRTIO:  prefix = "vd";   break;
        case BLK_TYPE_SDMMC:   prefix = "mmcblk"; break;
        default:               prefix = "bd";   break;
    }
    int n = 0;
    while (prefix[n] && n + 1 < cap) { out[n] = prefix[n]; n++; }
    if (type == BLK_TYPE_NVME) {
        out[n++] = '0' + port;
        out[n++] = 'n';
        out[n++] = '1';
    } else if (type == BLK_TYPE_SDMMC) {
        out[n++] = '0' + port;
    } else {
        out[n++] = 'a' + port;
    }
    out[n] = 0;
}

int blk_register(struct blk_device *dev) {
    if (!dev || blk_device_count >= BLK_MAX_DEVICES) return -1;
    if (!dev->name[0]) {
        blk_make_name(dev->name, sizeof(dev->name), dev->type, dev->port);
    }
    dev->sector_size = dev->sector_size ? dev->sector_size :
                       (1u << dev->sector_size_shift);
    if (dev->sector_size == 0) dev->sector_size = 512;
    dev->lock.lock = 0;
    dev->refcount = 1;
    dev->parent = NULL;
    dev->is_partition = false;

    blk_devices[blk_device_count++] = dev;
    kprintf("[Kernel] block: registered %s (type=%u sectors=%llu size=%u)\n",
            dev->name, dev->type,
            (unsigned long long)dev->sector_count, dev->sector_size);
    return blk_device_count - 1;
}

int blk_find(const char *name) {
    for (int i = 0; i < blk_device_count; i++) {
        if (blk_devices[i] && kstrcmp(blk_devices[i]->name, name) == 0)
            return i;
    }
    return -1;
}

struct blk_device *blk_get(int idx) {
    if (idx < 0 || idx >= blk_device_count) return NULL;
    return blk_devices[idx];
}

int blk_count(void) { return blk_device_count; }

struct blk_device *blk_device_get(struct blk_device *dev) {
    if (!dev) return NULL;
    __sync_fetch_and_add(&dev->refcount, 1);
    return dev;
}

void blk_device_put(struct blk_device *dev) {
    if (!dev) return;
    if (__sync_sub_and_fetch(&dev->refcount, 1) == 0) {
        /* Last reference: unregister */
        for (int i = 0; i < blk_device_count; i++) {
            if (blk_devices[i] == dev) {
                blk_devices[i] = NULL;
                break;
            }
        }
        kprintf("[Kernel] block: unregistered %s\n", dev->name);
    }
}

/* ------------------------------------------------------------------ */
/* Synchronous read/write/flush                                       */
/* ------------------------------------------------------------------ */

static int blk_adjust_lba(struct blk_device *dev, uint64_t *lba,
                          uint16_t *count) {
    if (!dev) return -1;
    uint64_t l = *lba;
    uint16_t c = *count;
    if (dev->is_partition) {
        if (l + c > dev->part_sector_count) {
            c = (uint16_t)(dev->part_sector_count - l);
            if (c == 0) return -1;
        }
        l += dev->part_start_lba;
    }
    *lba = l;
    *count = c;
    return 0;
}

int blk_read(const char *name, uint64_t lba, uint8_t *buf, uint16_t count) {
    const char *devname = name;
    if (kstrncmp(name, "/dev/", 5) == 0)
        devname = name + 5;
    int idx = blk_find(devname);
    if (idx < 0) return -1;
    struct blk_device *dev = blk_devices[idx];
    if (!dev || !dev->ops || !dev->ops->read_sectors) return -1;
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    blk_adjust_lba(dev, &lba, &count);
    int r = dev->ops->read_sectors(dev, lba, buf, count);
    blk_spin_unlock(&dev->lock);
    blk_device_put(dev);
    return r;
}

int blk_write(const char *name, uint64_t lba, const uint8_t *buf, uint16_t count) {
    const char *devname = name;
    if (kstrncmp(name, "/dev/", 5) == 0)
        devname = name + 5;
    int idx = blk_find(devname);
    if (idx < 0) return -1;
    struct blk_device *dev = blk_devices[idx];
    if (!dev || !dev->ops || !dev->ops->write_sectors) return -1;
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    blk_adjust_lba(dev, &lba, &count);
    int r = dev->ops->write_sectors(dev, lba, (uint8_t*)(uintptr_t)buf, count);
    blk_spin_unlock(&dev->lock);
    blk_device_put(dev);
    return r;
}

int blk_flush(const char *name) {
    int idx = blk_find(name);
    if (idx < 0) return -1;
    struct blk_device *dev = blk_devices[idx];
    if (!dev || !dev->ops || !dev->ops->flush) return 0;
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    int r = dev->ops->flush(dev);
    blk_spin_unlock(&dev->lock);
    blk_device_put(dev);
    return r;
}

int blk_submit(struct blk_device *dev, uint64_t lba, uint8_t *buf,
               uint16_t count, int dir) {
    if (!dev) return -1;
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    int r;
    if (dir == BLK_READ)
        r = dev->ops->read_sectors ? dev->ops->read_sectors(dev, lba, buf, count) : -1;
    else
        r = dev->ops->write_sectors ? dev->ops->write_sectors(dev, lba, buf, count) : -1;
    blk_spin_unlock(&dev->lock);
    blk_device_put(dev);
    return r;
}

/* ------------------------------------------------------------------ */
/* Partition scanning (MBR + GPT)                                     */
/* ------------------------------------------------------------------ */

#define MBR_SIG_OFFSET 510
#define MBR_SIG 0xAA55
#define MBR_PART_OFFSET 446
#define MBR_PART_ENTRY_SIZE 16
#define MBR_PART_COUNT 4

#define GPT_HEADER_SIG "EFI PART"
#define GPT_TYPE_UNUSED {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}

static uint16_t rd_le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd_le64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

/* Register a single partition of a parent disk. */
static int blk_register_partition(struct blk_device *parent,
                                  uint64_t start_lba, uint64_t sector_count,
                                  const char *partname, uint8_t type) {
    if (sector_count == 0) return 0;
    struct blk_device *pd = kzalloc(sizeof(*pd));
    if (!pd) return -1;
    kstrncpy(pd->name, partname, sizeof(pd->name));
    pd->type = type;
    pd->port = parent->port;
    pd->sector_size_shift = parent->sector_size_shift;
    pd->sector_size = parent->sector_size;
    pd->sector_count = sector_count;
    pd->ops = parent->ops;
    pd->driver_data = parent->driver_data;
    pd->parent = parent;
    pd->part_start_lba = start_lba;
    pd->part_sector_count = sector_count;
    pd->is_partition = true;
    pd->refcount = 1;
    pd->lock.lock = 0;
    blk_device_get(parent); /* hold parent while partition exists */
    return blk_register(pd);
}

/* Scan MBR partition table in sector 0 of `buf`. */
static void blk_scan_mbr(struct blk_device *parent, const uint8_t *buf) {
    uint16_t sig = rd_le16(buf + MBR_SIG_OFFSET);
    if (sig != MBR_SIG) return;
    for (int i = 0; i < MBR_PART_COUNT; i++) {
        const uint8_t *pe = buf + MBR_PART_OFFSET + i * MBR_PART_ENTRY_SIZE;
        uint8_t ptype = pe[4];
        if (ptype == 0) continue;
        uint32_t start = rd_le32(pe + 8);
        uint32_t size  = rd_le32(pe + 12);
        if (size == 0) continue;
        char name[32];
        ksnprintf(name, sizeof(name), "%sp%d", parent->name, i + 1);
        if (ptype == 0xEE) {
            /* GPT protective MBR: real partitioning is GPT, handled separately */
            continue;
        }
        blk_register_partition(parent, start, size, name, parent->type);
        kprintf("[Kernel] block: MBR partition %s start=%llu size=%llu type=0x%02X\n",
                name, (unsigned long long)start, (unsigned long long)size, ptype);
    }
}

/* Scan GPT. `gpt_buf` must contain partition entry array (entry_count*entry_size). */
static void blk_scan_gpt(struct blk_device *parent,
                         const uint8_t *gpt_buf, uint32_t entry_count,
                         uint32_t entry_size) {
    for (uint32_t i = 0; i < entry_count; i++) {
        const uint8_t *e = gpt_buf + i * entry_size;
        /* partition type GUID first 16 bytes; all zero = unused */
        bool empty = true;
        for (int j = 0; j < 16; j++) { if (e[j]) { empty = false; break; } }
        if (empty) continue;
        uint64_t first_lba = rd_le64(e + 32);
        uint64_t last_lba  = rd_le64(e + 40);
        if (last_lba < first_lba) continue;
        uint64_t size = last_lba - first_lba + 1;
        /* name: UTF-16LE at offset 56, up to 36 chars */
        char name[32];
        int n = 0;
        for (int j = 0; j < 36 && n + 1 < (int)sizeof(name); j++) {
            uint16_t ch = e[56 + j * 2] | (e[57 + j * 2] << 8);
            if (!ch) break;
            if (ch < 0x80) name[n++] = (char)ch;
        }
        name[n] = 0;
        if (!name[0]) ksnprintf(name, sizeof(name), "%sp%u", parent->name, i + 1);
        blk_register_partition(parent, first_lba, size, name, parent->type);
        kprintf("[Kernel] block: GPT partition %s start=%llu size=%llu\n",
                name, (unsigned long long)first_lba,
                (unsigned long long)size);
    }
}

int blk_scan_partitions(struct blk_device *dev) {
    if (!dev || dev->is_partition) return -1;
    if (!dev->ops || !dev->ops->read_sectors) return -1;

    blk_dma_t dma;
    if (blk_dma_alloc(dev->sector_size, &dma) != 0) return -1;
    uint8_t *mbr = dma.virt;

    /* Read sector 0 */
    if (dev->ops->read_sectors(dev, 0, mbr, 1) != 0) {
        blk_dma_free(&dma);
        return -1;
    }

    uint16_t sig = rd_le16(mbr + MBR_SIG_OFFSET);
    if (sig == MBR_SIG) {
        /* Check for GPT protective MBR (type 0xEE in partition 1) */
        uint8_t ptype = mbr[MBR_PART_OFFSET + 4];
        if (ptype == 0xEE) {
            /* Read GPT header at LBA 1 */
            if (dev->ops->read_sectors(dev, 1, mbr, 1) == 0) {
                uint64_t entry_lba = rd_le64(mbr + 72);
                uint32_t entry_count = rd_le32(mbr + 80);
                uint32_t entry_size = rd_le32(mbr + 92);
                if (entry_lba && entry_count && entry_size) {
                    /* Read the partition entry array */
                    size_t bytes = (size_t)entry_count * (size_t)entry_size;
                    blk_dma_free(&dma);
                    if (blk_dma_alloc(bytes, &dma) == 0 &&
                        dev->ops->read_sectors(dev, entry_lba, dma.virt,
                                               (uint16_t)((bytes + dev->sector_size - 1)/dev->sector_size)) == 0) {
                        blk_scan_gpt(dev, dma.virt, entry_count, entry_size);
                    }
                    blk_dma_free(&dma);
                }
            }
        } else {
            blk_scan_mbr(dev, mbr);
        }
    }

    blk_dma_free(&dma);
    return 0;
}
