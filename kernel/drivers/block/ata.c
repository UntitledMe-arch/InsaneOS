/*
 * ATA/IDE disk driver.
 * Supports PIO mode access to ATA hard drives.
 */
#include "kernel.h"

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

/* ATA commands */
#define ATA_CMD_READ_DMA      0xC8
#define ATA_CMD_WRITE_DMA     0xCA
#define ATA_CMD_READ_SECTORS  0x20
#define ATA_CMD_WRITE_SECTORS 0x30
#define ATA_CMD_IDENTIFY      0xEC

/* Status bits */
#define ATA_SR_ERROR   0x01
#define ATA_SR_IDX     0x02
#define ATA_SR_CORR    0x04
#define ATA_SR_DRQ     0x08
#define ATA_SR_SEEK    0x10
#define ATA_SR_WRERR   0x20
#define ATA_SR_READY   0x40
#define ATA_SR_BUSY    0x80

static int ata_present = 0;
static uint32_t ata_sectors = 0;
static uint16_t ata_model[21];

static int ata_wait_ready(void) {
    for (int i = 0; i < 100000; i++) {
        uint8_t st = inb(ATA_ALTSTAT);
        if (!(st & ATA_SR_BUSY) && (st & ATA_SR_READY)) return 0;
    }
    return -1;
}

static int ata_wait_drq(void) {
    for (int i = 0; i < 100000; i++) {
        uint8_t st = inb(ATA_ALTSTAT);
        if (!(st & ATA_SR_BUSY) && (st & ATA_SR_DRQ)) return 0;
    }
    return -1;
}

void ata_init(void) {
    /* Check if master drive present */
    outb(ATA_LBA3, 0xA0); /* Master, LBA mode */
    for (volatile int i = 0; i < 1000; i++) {}

    uint8_t st = inb(ATA_ALTSTAT);
    if (st == 0xFF) {
        ata_present = 0;
        return;
    }

    /* Send IDENTIFY command */
    outb(ATA_SECCOUNT, 0);
    outb(ATA_LBA0, 0);
    outb(ATA_LBA1, 0);
    outb(ATA_LBA2, 0);
    outb(ATA_LBA3, 0xA0);
    outb(ATA_CMD, ATA_CMD_IDENTIFY);

    if (ata_wait_ready() != 0) {
        ata_present = 0;
        return;
    }

    st = inb(ATA_ALTSTAT);
    if (st & ATA_SR_ERROR) {
        ata_present = 0;
        return;
    }

    /* Read identify data (256 words) */
    for (int i = 0; i < 256; i++) {
        uint16_t w = inw(ATA_DATA);
        if (i >= 27 && i < 47) {
            ata_model[i - 27] = w;
        }
        if (i == 60) {
            ata_sectors = w;
        }
        if (i == 61) {
            ata_sectors |= w << 16;
        }
        if (i == 100 || i == 101) {
            /* LBA48 capacity */
        }
    }

    ata_present = 1;
}

int ata_available(void) { return ata_present; }

uint32_t ata_get_sector_count(void) { return ata_sectors; }

int ata_read_sectors(uint32_t lba, uint8_t *buf, uint16_t count) {
    if (!ata_present) return -1;
    if (ata_wait_ready() != 0) return -1;

    outb(ATA_FEATURES, 0);
    outb(ATA_SECCOUNT, count);
    outb(ATA_LBA0, lba & 0xFF);
    outb(ATA_LBA1, (lba >> 8) & 0xFF);
    outb(ATA_LBA2, (lba >> 16) & 0xFF);
    outb(ATA_LBA3, 0xE0 | ((lba >> 24) & 0x0F));
    outb(ATA_CMD, ATA_CMD_READ_SECTORS);

    uint16_t *buf16 = (uint16_t *)buf;
    for (uint16_t s = 0; s < count; s++) {
        if (ata_wait_drq() != 0) return -1;
        for (int i = 0; i < 256; i++) {
            buf16[s * 256 + i] = inw(ATA_DATA);
        }
    }
    return 0;
}
