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
    if (!out || cap <= 0) return;
    int n = 0;
    for (int i = 0; prefix[i] && n + 1 < cap; i++) out[n++] = prefix[i];
    if (type == BLK_TYPE_NVME) {
        if (n + 1 < cap) out[n++] = (char)('0' + (port % 10));
        if (n + 1 < cap) out[n++] = 'n';
        if (n + 1 < cap) out[n++] = '1';
    } else if (type == BLK_TYPE_SDMMC) {
        if (n + 1 < cap) out[n++] = (char)('0' + (port % 10));
    } else {
        if (n + 1 < cap) out[n++] = (char)('a' + (port % 26));
    }
    out[n] = 0;
}

static int blk_active_count(void) {
    int count = 0;
    for (int i = 0; i < blk_device_count && i < BLK_MAX_DEVICES; i++) {
        if (blk_devices[i]) count++;
    }
    return count;
}

static int blk_name_exists(const char *name) {
    if (!name || !name[0]) return 0;
    for (int i = 0; i < blk_device_count && i < BLK_MAX_DEVICES; i++) {
        if (blk_devices[i] && kstrcmp(blk_devices[i]->name, name) == 0)
            return 1;
    }
    return 0;
}

int blk_register(struct blk_device *dev) {
    if (!dev) return -1;
    if (blk_active_count() >= BLK_MAX_DEVICES) return -1;
    if (!dev->name[0]) {
        blk_make_name(dev->name, sizeof(dev->name), dev->type, dev->port);
    }
    if (!dev->name[0]) return -1;
    if (blk_name_exists(dev->name)) return -1;
    if (dev->sector_count == 0) return -1;
    if (!dev->sector_size) {
        if (dev->sector_size_shift < 31)
            dev->sector_size = 1u << dev->sector_size_shift;
        if (!dev->sector_size) dev->sector_size = 512;
    }
    dev->lock.lock = 0;
    dev->refcount = 1;

    int slot = -1;
    for (int i = 0; i < BLK_MAX_DEVICES; i++) {
        if (!blk_devices[i]) { slot = i; break; }
    }
    if (slot < 0) return -1;
    blk_devices[slot] = dev;
    if (slot >= blk_device_count) blk_device_count = slot + 1;
    kprintf("[Kernel] block: registered %s (type=%u sectors=%llu size=%u)\n",
            dev->name, dev->type,
            (unsigned long long)dev->sector_count, dev->sector_size);
    return slot;
}

int blk_find(const char *name) {
    if (!name || !name[0]) return -1;
    for (int i = 0; i < blk_device_count && i < BLK_MAX_DEVICES; i++) {
        if (blk_devices[i] && kstrcmp(blk_devices[i]->name, name) == 0)
            return i;
    }
    return -1;
}

struct blk_device *blk_get(int idx) {
    if (idx < 0 || idx >= blk_device_count || idx >= BLK_MAX_DEVICES)
        return NULL;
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
        struct blk_device *parent = dev->parent;
        /* Last reference: unregister */
        for (int i = 0; i < blk_device_count && i < BLK_MAX_DEVICES; i++) {
            if (blk_devices[i] && blk_devices[i] == dev) {
                blk_devices[i] = NULL;
                break;
            }
        }
        while (blk_device_count > 0 &&
               !blk_devices[blk_device_count - 1])
            blk_device_count--;
        kprintf("[Kernel] block: unregistered %s\n", dev->name);
        dev->parent = NULL;
        if (parent) blk_device_put(parent);
    }
}

/* ------------------------------------------------------------------ */
/* Synchronous read/write/flush                                       */
/* ------------------------------------------------------------------ */

static const char *blk_strip_dev_prefix(const char *name) {
    if (!name) return NULL;
    if (kstrncmp(name, "/dev/", 5) == 0) name += 5;
    return name[0] ? name : NULL;
}

/* Validate lba/count against the device's usable range and translate a
 * partition-relative LBA into an absolute LBA on the parent disk. Returns -1
 * for any out-of-range or overflowing request (never silently truncates). */
static int blk_check_lba_range(struct blk_device *dev, uint64_t *lba,
                               uint16_t count) {
    if (!dev || !lba || count == 0) return -1;
    uint64_t limit = dev->is_partition ? dev->part_sector_count
                                       : dev->sector_count;
    if (limit == 0) return -1;
    uint64_t l = *lba;
    if (l >= limit) return -1;
    if ((uint64_t)count > limit - l) return -1;
    if (dev->is_partition) {
        if (dev->part_start_lba > UINT64_MAX - l) return -1;
        uint64_t abs = dev->part_start_lba + l;
        if (dev->parent) {
            uint64_t pcount = dev->parent->sector_count;
            if (abs >= pcount || (uint64_t)count > pcount - abs)
                return -1;
        }
        *lba = abs;
    }
    return 0;
}

int blk_read(const char *name, uint64_t lba, uint8_t *buf, uint16_t count) {
    const char *devname = blk_strip_dev_prefix(name);
    if (!devname) return -1;
    int idx = blk_find(devname);
    if (idx < 0) return -1;
    struct blk_device *dev = blk_get(idx);
    if (!dev || !dev->ops || !dev->ops->read_sectors) return -1;
    if (!buf || count == 0) return -1;
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    uint64_t adj_lba = lba;
    int r = -1;
    if (blk_check_lba_range(dev, &adj_lba, count) == 0)
        r = dev->ops->read_sectors(dev, adj_lba, buf, count);
    blk_spin_unlock(&dev->lock);
    blk_device_put(dev);
    return r;
}

int blk_write(const char *name, uint64_t lba, const uint8_t *buf, uint16_t count) {
    const char *devname = blk_strip_dev_prefix(name);
    if (!devname) return -1;
    int idx = blk_find(devname);
    if (idx < 0) return -1;
    struct blk_device *dev = blk_get(idx);
    if (!dev || !dev->ops || !dev->ops->write_sectors) return -1;
    if (!buf || count == 0) return -1;
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    uint64_t adj_lba = lba;
    int r = -1;
    if (blk_check_lba_range(dev, &adj_lba, count) == 0)
        r = dev->ops->write_sectors(dev, adj_lba,
                                    (const uint8_t *)buf, count);
    blk_spin_unlock(&dev->lock);
    blk_device_put(dev);
    return r;
}

int blk_flush(const char *name) {
    const char *devname = blk_strip_dev_prefix(name);
    if (!devname) return -1;
    int idx = blk_find(devname);
    if (idx < 0) return -1;
    struct blk_device *dev = blk_get(idx);
    if (!dev || !dev->ops) return -1;
    if (!dev->ops->flush) return 0;
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    int r = dev->ops->flush(dev);
    blk_spin_unlock(&dev->lock);
    blk_device_put(dev);
    return r;
}

int blk_submit(struct blk_device *dev, uint64_t lba, uint8_t *buf,
               uint16_t count, int dir) {
    if (!dev || !dev->ops || !buf || count == 0) return -1;
    if (dir != BLK_READ && dir != BLK_WRITE) return -1;
    if (dir == BLK_READ) {
        if (!dev->ops->read_sectors) return -1;
    } else {
        if (!dev->ops->write_sectors) return -1;
    }
    blk_device_get(dev);
    blk_spin_lock(&dev->lock);
    uint64_t adj_lba = lba;
    int r = -1;
    if (blk_check_lba_range(dev, &adj_lba, count) == 0) {
        if (dir == BLK_READ)
            r = dev->ops->read_sectors(dev, adj_lba, buf, count);
        else
            r = dev->ops->write_sectors(dev, adj_lba, buf, count);
    }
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

static bool mbr_is_extended(uint8_t type) {
    return type == 0x05 || type == 0x0F || type == 0x85;
}

/* Register a single partition of a parent disk. */
static int blk_register_partition(struct blk_device *parent,
                                  uint64_t start_lba, uint64_t sector_count,
                                  const char *partname, uint8_t type) {
    if (!parent || parent->is_partition) return -1;
    if (parent->sector_count == 0 || sector_count == 0) return -1;
    if (start_lba > parent->sector_count ||
        sector_count > parent->sector_count - start_lba) return -1;
    if (!partname || !partname[0]) return -1;

    int children = 0;
    for (int i = 0; i < blk_device_count && i < BLK_MAX_DEVICES; i++) {
        struct blk_device *d = blk_devices[i];
        if (d && d->is_partition && d->parent == parent) children++;
    }
    if (children >= BLK_MAX_PARTITIONS) return -1;
    if (blk_active_count() >= BLK_MAX_DEVICES) return -1;
    if (blk_name_exists(partname)) return -1;

    struct blk_device *pd = kzalloc(sizeof(*pd));
    if (!pd) return -1;
    kstrncpy(pd->name, partname, sizeof(pd->name) - 1);
    pd->name[sizeof(pd->name) - 1] = '\0';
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
    int idx = blk_register(pd);
    if (idx < 0) {
        blk_device_put(parent);
        kfree(pd);
        return -1;
    }
    return idx;
}

/* Follow an extended MBR/EBR chain, registering logical partitions. */
static void blk_scan_ebr(struct blk_device *parent, uint64_t ext_base,
                         uint64_t ext_size, int *logical_index,
                         uint8_t *sector_buf) {
    if (!parent || !parent->ops || !parent->ops->read_sectors ||
        !sector_buf || !logical_index)
        return;
    if (ext_base >= parent->sector_count) return;
    if (ext_size == 0 || ext_size > parent->sector_count - ext_base) return;

    uint64_t ebr_lba = ext_base;
    for (int loop = 0; loop < 16; loop++) {
        if (ebr_lba >= parent->sector_count) break;
        if (parent->ops->read_sectors(parent, ebr_lba, sector_buf, 1) != 0)
            break;
        if (rd_le16(sector_buf + MBR_SIG_OFFSET) != MBR_SIG) break;

        const uint8_t *e0 = sector_buf + MBR_PART_OFFSET;
        const uint8_t *e1 = e0 + MBR_PART_ENTRY_SIZE;
        uint8_t t0 = e0[4];
        uint32_t rel0 = rd_le32(e0 + 8);
        uint32_t size0 = rd_le32(e0 + 12);
        if (t0 != 0 && !mbr_is_extended(t0) && size0 != 0) {
            if (ebr_lba <= UINT64_MAX - (uint64_t)rel0) {
                uint64_t abs = ebr_lba + (uint64_t)rel0;
                if (abs < parent->sector_count &&
                    (uint64_t)size0 <= parent->sector_count - abs) {
                    char name[32];
                    ksnprintf(name, sizeof(name), "%sp%d", parent->name,
                              *logical_index);
                    int idx = blk_register_partition(parent, abs, size0, name,
                                                     parent->type);
                    if (idx >= 0) {
                        kprintf("[Kernel] block: MBR logical partition %s start=%llu size=%llu type=0x%02X\n",
                                name, (unsigned long long)abs,
                                (unsigned long long)size0, t0);
                        (*logical_index)++;
                    }
                }
            }
        }

        uint8_t t1 = e1[4];
        if (!mbr_is_extended(t1)) break;
        uint32_t rel1 = rd_le32(e1 + 8);
        if (rel1 == 0) break;
        if (ext_base > UINT64_MAX - (uint64_t)rel1) break;
        uint64_t next_lba = ext_base + (uint64_t)rel1;
        if (next_lba <= ebr_lba || next_lba >= parent->sector_count) break;
        ebr_lba = next_lba;
    }
}

/* Scan MBR partition table in sector 0 of `buf`. */
static void blk_scan_mbr(struct blk_device *parent, const uint8_t *buf,
                         uint8_t *sector_buf) {
    if (!parent || !buf) return;
    if (rd_le16(buf + MBR_SIG_OFFSET) != MBR_SIG) return;

    /* Snapshot the primary entries: EBR reads reuse sector_buf, which may
     * alias buf. */
    uint8_t entries[MBR_PART_COUNT][MBR_PART_ENTRY_SIZE];
    for (int i = 0; i < MBR_PART_COUNT; i++)
        kmemcpy(entries[i], buf + MBR_PART_OFFSET + i * MBR_PART_ENTRY_SIZE,
                MBR_PART_ENTRY_SIZE);

    int logical_index = 5;
    for (int i = 0; i < MBR_PART_COUNT; i++) {
        const uint8_t *pe = entries[i];
        uint8_t ptype = pe[4];
        if (ptype == 0 || ptype == 0xEE) continue;
        uint32_t start = rd_le32(pe + 8);
        uint32_t size  = rd_le32(pe + 12);
        if (mbr_is_extended(ptype)) {
            if (start != 0 && size != 0)
                blk_scan_ebr(parent, start, size, &logical_index, sector_buf);
            continue;
        }
        if (size == 0) continue;
        if ((uint64_t)start >= parent->sector_count) continue;
        if ((uint64_t)size > parent->sector_count - (uint64_t)start) continue;
        char name[32];
        ksnprintf(name, sizeof(name), "%sp%d", parent->name, i + 1);
        int idx = blk_register_partition(parent, start, size, name,
                                         parent->type);
        if (idx >= 0) {
            kprintf("[Kernel] block: MBR partition %s start=%llu size=%llu type=0x%02X\n",
                    name, (unsigned long long)start,
                    (unsigned long long)size, ptype);
        }
    }
}

/* Scan GPT. `gpt_buf` must contain partition entry array (entry_count*entry_size). */
static void blk_scan_gpt(struct blk_device *parent,
                         const uint8_t *gpt_buf, uint32_t entry_count,
                         uint32_t entry_size, uint64_t disk_sectors) {
    if (!parent || !gpt_buf || entry_size < 128 || entry_size > 512)
        return;
    if (disk_sectors == 0) return;
    for (uint32_t i = 0; i < entry_count; i++) {
        const uint8_t *e = gpt_buf + (size_t)i * entry_size;
        /* partition type GUID first 16 bytes; all zero = unused */
        bool empty = true;
        for (int j = 0; j < 16; j++) { if (e[j]) { empty = false; break; } }
        if (empty) continue;
        uint64_t first_lba = rd_le64(e + 32);
        uint64_t last_lba  = rd_le64(e + 40);
        if (last_lba < first_lba) continue;
        if (first_lba >= disk_sectors || last_lba >= disk_sectors) continue;
        uint64_t size = last_lba - first_lba + 1;
        /* name: UTF-16LE at offset 56, up to 36 chars */
        char name[32];
        int n = 0;
        for (int j = 0; j < 36 && n + 1 < (int)sizeof(name); j++) {
            uint16_t ch = (uint16_t)(e[56 + j * 2] | (e[57 + j * 2] << 8));
            if (!ch) break;
            if (ch >= 0x20 && ch < 0x7f) name[n++] = (char)ch;
        }
        name[n] = 0;
        if (!name[0] || blk_name_exists(name)) {
            bool unique = false;
            for (uint32_t attempt = 0; attempt < 64; attempt++) {
                ksnprintf(name, sizeof(name), "%sp%u", parent->name,
                          i + 1 + attempt);
                if (!blk_name_exists(name)) { unique = true; break; }
            }
            if (!unique) continue;
        }
        int idx = blk_register_partition(parent, first_lba, size, name,
                                         parent->type);
        if (idx >= 0) {
            kprintf("[Kernel] block: GPT partition %s start=%llu size=%llu\n",
                    name, (unsigned long long)first_lba,
                    (unsigned long long)size);
        }
    }
}

int blk_scan_partitions(struct blk_device *dev) {
    if (!dev || dev->is_partition) return -1;
    if (!dev->ops || !dev->ops->read_sectors) return -1;
    if (dev->partitions_scanned) return 0;
    dev->partitions_scanned = true;
    if (dev->sector_count == 0) return -1;
    if (dev->sector_size < 512 || dev->sector_size > 4096) return -1;

    blk_dma_t sec;
    if (blk_dma_alloc(dev->sector_size, &sec) != 0) return -1;
    uint8_t *mbr = (uint8_t*)sec.virt;

    /* Read sector 0 */
    if (dev->ops->read_sectors(dev, 0, mbr, 1) != 0) {
        blk_dma_free(&sec);
        return -1;
    }
    if (rd_le16(mbr + MBR_SIG_OFFSET) != MBR_SIG) {
        blk_dma_free(&sec);
        return 0;
    }

    /* Any of the four MBR entries may carry the GPT protective type. */
    bool gpt_protective = false;
    for (int i = 0; i < MBR_PART_COUNT; i++) {
        if (mbr[MBR_PART_OFFSET + i * MBR_PART_ENTRY_SIZE + 4] == 0xEE) {
            gpt_protective = true;
            break;
        }
    }

    int ret = 0;
    if (gpt_protective) {
        ret = -1;
        do {
            if (dev->sector_count <= 1) break;
            if (dev->ops->read_sectors(dev, 1, mbr, 1) != 0) break;
            if (kmemcmp(mbr, GPT_HEADER_SIG, 8) != 0) break;
            uint32_t hdr_size = rd_le32(mbr + 12);
            if (hdr_size < 92 || hdr_size > dev->sector_size) break;
            uint64_t entry_lba = rd_le64(mbr + 72);
            uint32_t entry_count = rd_le32(mbr + 80);
            uint32_t entry_size = rd_le32(mbr + 84);
            if (entry_count == 0) break;
            if (entry_count > 256) entry_count = 256;
            if (entry_size < 128 || entry_size > 512 ||
                (entry_size % 8) != 0)
                break;
            if (entry_lba == 0) break;
            uint64_t bytes = (uint64_t)entry_count * (uint64_t)entry_size;
            uint64_t sec_sz = dev->sector_size;
            uint64_t entry_sectors = (bytes + sec_sz - 1) / sec_sz;
            if (entry_sectors == 0 || entry_sectors > 0xFFFF) break;
            if (entry_lba > dev->sector_count ||
                entry_sectors > dev->sector_count - entry_lba)
                break;
            blk_dma_t entries;
            if (blk_dma_alloc((size_t)bytes, &entries) != 0) break;
            if (dev->ops->read_sectors(dev, entry_lba,
                                       (uint8_t*)entries.virt,
                                       (uint16_t)entry_sectors) != 0) {
                blk_dma_free(&entries);
                break;
            }
            blk_scan_gpt(dev, (const uint8_t*)entries.virt, entry_count,
                         entry_size, dev->sector_count);
            blk_dma_free(&entries);
            ret = 0;
        } while (0);
    } else {
        blk_scan_mbr(dev, mbr, mbr);
    }

    blk_dma_free(&sec);
    return ret;
}

void blk_scan_all_partitions(void) {
    int initial = blk_device_count;
    if (initial > BLK_MAX_DEVICES) initial = BLK_MAX_DEVICES;
    for (int i = 0; i < initial; i++) {
        struct blk_device *dev = blk_devices[i];
        if (!dev || dev->is_partition || dev->partitions_scanned)
            continue;
        if (dev->sector_count == 0) continue;
        if (!dev->ops || !dev->ops->read_sectors) continue;
        blk_scan_partitions(dev);
    }
}
