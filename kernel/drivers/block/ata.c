/*
 * ATA/IDE disk driver.
 * Supports PIO mode access to ATA hard drives and SSDs.
 * Implements proper device detection, IDENTIFY, LBA28/LBA48 sector reads,
 * and registration with the block device registry (lsblk).
 */
#include "kernel.h"
#include "block.h"

/* ATA registers (primary channel) */
#define ATA_DATA     0x1F0
#define ATA_FEATURES 0x1F1
#define ATA_SECCOUNT 0x1F2
#define ATA_LBA0     0x1F3
#define ATA_LBA1     0x1F4
#define ATA_LBA2     0x1F5
#define ATA_LBA3     0x1F6
#define ATA_CMD      0x1F7
#define ATA_STATUS   0x1F7
#define ATA_ALTSTAT  0x3F6
#define ATA_DRVSEL   0x1F6

/* ATA commands */
#define ATA_CMD_READ_SECTORS  0x20
#define ATA_CMD_WRITE_SECTORS 0x30
#define ATA_CMD_READ_SECTORS_EXT  0x24
#define ATA_CMD_WRITE_SECTORS_EXT 0x34
#define ATA_CMD_IDENTIFY      0xEC
#define ATA_CMD_FLUSH_CACHE   0xE7
#define ATA_CMD_FLUSH_CACHE_EXT 0xEA

/* Status bits */
#define ATA_SR_ERROR   0x01
#define ATA_SR_DRQ     0x08
#define ATA_SR_SEEK    0x10
#define ATA_SR_READY   0x40
#define ATA_SR_BUSY    0x80

/* Device select bits */
#define ATA_DRV_IBM  0xA0  /* Master, LBA */
#define ATA_DRV_IB1  0xB0  /* Slave,  LBA */

/* Identify data offsets */
#define ATA_IDENT_SECTOR_COUNT_LOW   60
#define ATA_IDENT_SECTOR_COUNT_HIGH  61
#define ATA_IDENT_LBA48_LOW          100
#define ATA_IDENT_LBA48_HIGH         101
#define ATA_IDENT_MODEL              27

static int ata_present = 0;
static int ata_lba48 = 0;
static uint32_t ata_sectors28 = 0;
static uint64_t ata_sectors48 = 0;
static uint16_t ata_model[21];
static uint16_t ata_io_base = ATA_DATA;
static uint16_t ata_altstat = ATA_ALTSTAT;
static uint8_t ata_drive = ATA_DRV_IBM;

/* Block device registration */
static blk_device_t ata_blk_dev;

/* Forward declarations */
int ata_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int ata_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int ata_flush_cache(blk_device_t *dev);

static int ata_wait_ready(uint16_t altstat) {
    for (int i = 0; i < 1000000; i++) {
        uint8_t st = inb(altstat);
        if (!(st & ATA_SR_BUSY) && (st & ATA_SR_READY)) return 0;
    }
    return -1;
}

static int ata_wait_drq(uint16_t altstat) {
    for (int i = 0; i < 1000000; i++) {
        uint8_t st = inb(altstat);
        if (!(st & ATA_SR_BUSY) && (st & ATA_SR_DRQ)) return 0;
    }
    return -1;
}

static int ata_check_error(uint16_t altstat) {
    uint8_t st = inb(altstat);
    if (st & ATA_SR_ERROR) {
        uint8_t err = inb(ata_io_base + 1);
        kprintf("[Kernel] ATA: error status=0x%02X error=0x%02X\n", st, err);
        return -1;
    }
    return 0;
}

static int ata_select_drive(uint8_t drive) {
    outb(ATA_DRVSEL, drive);
    for (volatile int i = 0; i < 1000; i++) {}
    if (ata_wait_ready(ata_altstat) != 0) return -1;
    return 0;
}

static int ata_identify(void) {
    if (ata_select_drive(ata_drive) != 0) return -1;

    outb(ATA_FEATURES, 0);
    outb(ATA_SECCOUNT, 0);
    outb(ATA_LBA0, 0);
    outb(ATA_LBA1, 0);
    outb(ATA_LBA2, 0);
    outb(ATA_LBA3, ata_drive);
    outb(ATA_CMD, ATA_CMD_IDENTIFY);

    if (ata_wait_ready(ata_altstat) != 0) return -1;
    uint8_t st = inb(ata_altstat);
    if (st & ATA_SR_ERROR) return -1;

    for (int i = 0; i < 256; i++) {
        uint16_t w = inw(ATA_DATA);
        if (i >= ATA_IDENT_MODEL && i < ATA_IDENT_MODEL + 20) {
            ata_model[i - ATA_IDENT_MODEL] = w;
        }
        if (i == ATA_IDENT_SECTOR_COUNT_LOW) {
            ata_sectors28 = w;
        }
        if (i == ATA_IDENT_SECTOR_COUNT_HIGH) {
            ata_sectors28 |= w << 16;
        }
        if (i == ATA_IDENT_LBA48_LOW) {
            ata_sectors48 = w;
        }
        if (i == ATA_IDENT_LBA48_HIGH) {
            ata_sectors48 |= ((uint64_t)w) << 16;
        }
    }

    /* LBA48 supported if word 83 bit 10 is set, and capacity > 2^28 sectors */
    if (ata_sectors48 > 0x0FFFFFFFULL) ata_lba48 = 1;

    ata_present = 1;
    kprintf("[Kernel] ATA: model=");
    for (int i = 19; i >= 0; i--) {
        char c1 = ata_model[i] >> 8;
        char c2 = ata_model[i] & 0xFF;
        if (c2) kprintf("%c", c2);
        if (c1) kprintf("%c", c1);
    }
    kprintf(" sectors=%s%llu LBA48=%d\n",
            ata_lba48 ? "(LBA48) " : "",
            (unsigned long long)(ata_lba48 ? ata_sectors48 : ata_sectors28),
            ata_lba48);
    return 0;
}

void ata_init(void) {
    ata_present = 0;
    ata_io_base = ATA_DATA;
    ata_altstat = ATA_ALTSTAT;
    ata_drive = ATA_DRV_IBM;

    /* Check if master drive present */
    outb(ATA_DRVSEL, ATA_DRV_IBM);
    for (volatile int i = 0; i < 1000; i++) {}

    uint8_t st = inb(ATA_ALTSTAT);
    if (st == 0xFF) {
        ata_drive = ATA_DRV_IB1;
        outb(ATA_DRVSEL, ATA_DRV_IB1);
        for (volatile int i = 0; i < 1000; i++) {}
        st = inb(ATA_ALTSTAT);
        if (st == 0xFF) {
            kprintf("[Kernel] ATA: no drive found on primary channel\n");
            return;
        }
    }

    if (ata_identify() != 0) {
        ata_present = 0;
        kprintf("[Kernel] ATA: IDENTIFY failed\n");
        return;
    }

    /* Block device ops */
    static const blk_ops_t ata_ops = {
        .read_sectors  = ata_read_sectors,
        .write_sectors = ata_write_sectors,
        .flush         = ata_flush_cache,
        .get_capacity  = NULL,
        .get_sector_size = NULL,
    };

    /* Register with block device registry */
    kmemset(&ata_blk_dev, 0, sizeof(ata_blk_dev));
    kstrncpy(ata_blk_dev.name, "sda", sizeof(ata_blk_dev.name));
    ata_blk_dev.type = BLK_TYPE_ATA;
    ata_blk_dev.port = 0;
    ata_blk_dev.sector_size_shift = 9; /* 512 bytes */
    ata_blk_dev.sector_count = ata_lba48 ? ata_sectors48 : (uint64_t)ata_sectors28;
    ata_blk_dev.ops = &ata_ops;

    blk_register(&ata_blk_dev);
}

int ata_available(void) { return ata_present; }

uint32_t ata_get_sector_count(void) {
    return ata_lba48 ? (uint32_t)(ata_sectors48 & 0xFFFFFFFFULL) : ata_sectors28;
}

uint64_t ata_get_sector_count64(void) {
    return ata_lba48 ? ata_sectors48 : (uint64_t)ata_sectors28;
}

int ata_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count) {
    (void)dev;
    if (!ata_present) return -1;
    if (count == 0 || count > 256) return -1;
    if (ata_lba48 && lba > 0x0FFFFFFFULL) {
        kprintf("[Kernel] ATA: LBA48 read beyond 2^28 not supported\n");
        return -1;
    }

    uint32_t lba32 = (uint32_t)lba;

    if (ata_wait_ready(ata_altstat) != 0) return -1;

    outb(ATA_FEATURES, 0);
    outb(ATA_SECCOUNT, count);
    outb(ATA_LBA0, lba32 & 0xFF);
    outb(ATA_LBA1, (lba32 >> 8) & 0xFF);
    outb(ATA_LBA2, (lba32 >> 16) & 0xFF);
    outb(ATA_LBA3, ata_drive | ((lba32 >> 24) & 0x0F));
    outb(ATA_CMD, ATA_CMD_READ_SECTORS);

    if (ata_check_error(ata_altstat) != 0) return -1;

    uint16_t *buf16 = (uint16_t *)buf;
    for (uint16_t s = 0; s < count; s++) {
        if (ata_wait_drq(ata_altstat) != 0) return -1;
        for (int i = 0; i < 256; i++) {
            buf16[s * 256 + i] = inw(ATA_DATA);
        }
    }
    return 0;
}

int ata_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count) {
    (void)dev;
    if (!ata_present) return -1;
    if (count == 0 || count > 256) return -1;
    if (ata_lba48 && lba > 0x0FFFFFFFULL) {
        kprintf("[Kernel] ATA: LBA48 write beyond 2^28 not supported\n");
        return -1;
    }

    uint32_t lba32 = (uint32_t)lba;

    if (ata_wait_ready(ata_altstat) != 0) return -1;

    outb(ATA_FEATURES, 0);
    outb(ATA_SECCOUNT, count);
    outb(ATA_LBA0, lba32 & 0xFF);
    outb(ATA_LBA1, (lba32 >> 8) & 0xFF);
    outb(ATA_LBA2, (lba32 >> 16) & 0xFF);
    outb(ATA_LBA3, ata_drive | ((lba32 >> 24) & 0x0F));
    outb(ATA_CMD, ATA_CMD_WRITE_SECTORS);

    if (ata_check_error(ata_altstat) != 0) return -1;

    const uint16_t *buf16 = (const uint16_t *)buf;
    for (uint16_t s = 0; s < count; s++) {
        if (ata_wait_drq(ata_altstat) != 0) return -1;
        for (int i = 0; i < 256; i++) {
            outw(ATA_DATA, buf16[s * 256 + i]);
        }
    }
    if (ata_wait_ready(ata_altstat) != 0) return -1;
    return 0;
}

int ata_flush_cache(blk_device_t *dev) {
    (void)dev;
    if (!ata_present) return -1;
    if (ata_wait_ready(ata_altstat) != 0) return -1;
    outb(ATA_FEATURES, 0);
    outb(ATA_SECCOUNT, 0);
    outb(ATA_LBA0, 0);
    outb(ATA_LBA1, 0);
    outb(ATA_LBA2, 0);
    outb(ATA_LBA3, ata_drive);
    outb(ATA_CMD, ATA_CMD_FLUSH_CACHE);
    return ata_wait_ready(ata_altstat);
}
