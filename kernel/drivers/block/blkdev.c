/*
 * Block device registry.
 * Provides a common interface for all block drivers (ATA, AHCI, NVMe,
 * VirtIO, SD/MMC) to register themselves, and a syscall for userspace
 * to enumerate block devices (lsblk).
 */
#include "kernel.h"
#include "block.h"

static blk_device_t *blk_devices[BLK_MAX_DEVICES];
static int blk_device_count = 0;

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
        /* nvme<controller>n<namespace> */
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

int blk_register(blk_device_t *dev) {
    if (!dev || blk_device_count >= BLK_MAX_DEVICES) return -1;
    if (!dev->name[0]) {
        blk_make_name(dev->name, sizeof(dev->name), dev->type, dev->port);
    }
    blk_devices[blk_device_count++] = dev;
    kprintf("[Kernel] block: registered %s (type=%u sectors=%llu)\n",
            dev->name, dev->type,
            (unsigned long long)dev->sector_count);
    return blk_device_count - 1;
}

int blk_find(const char *name) {
    for (int i = 0; i < blk_device_count; i++) {
        if (blk_devices[i] && kstrcmp(blk_devices[i]->name, name) == 0)
            return i;
    }
    return -1;
}

blk_device_t *blk_get(int idx) {
    if (idx < 0 || idx >= blk_device_count) return NULL;
    return blk_devices[idx];
}

int blk_count(void) { return blk_device_count; }

int blk_read(const char *name, uint64_t lba, uint8_t *buf, uint16_t count) {
    /* Strip /dev/ prefix if present */
    const char *devname = name;
    if (kstrncmp(name, "/dev/", 5) == 0)
        devname = name + 5;
    int idx = blk_find(devname);
    if (idx < 0) return -1;
    blk_device_t *dev = blk_devices[idx];
    if (!dev || !dev->read_sectors) return -1;
    return dev->read_sectors(lba, buf, count);
}

int blk_write(const char *name, uint64_t lba, const uint8_t *buf, uint16_t count) {
    /* Strip /dev/ prefix if present */
    const char *devname = name;
    if (kstrncmp(name, "/dev/", 5) == 0)
        devname = name + 5;
    int idx = blk_find(devname);
    if (idx < 0) return -1;
    blk_device_t *dev = blk_devices[idx];
    if (!dev || !dev->write_sectors) return -1;
    return dev->write_sectors(lba, buf, count);
}

int blk_flush(const char *name) {
    int idx = blk_find(name);
    if (idx < 0) return -1;
    blk_device_t *dev = blk_devices[idx];
    if (!dev || !dev->flush) return 0;
    return dev->flush();
}
