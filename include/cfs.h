#ifndef INSANEOS_CFS_H
#define INSANEOS_CFS_H

#include <stdint.h>

#define CFS_MAGIC 0x31465343u /* "CFS1" */
#define CFS_VERSION 2
#define CFS_MAX_NAME 256 /* full normalized path */
#define CFS_MAX_FILES 128
#define CFS_MAX_PATH 256

#define CFS_T_FILE 1
#define CFS_T_DIR  2

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t total_size;
    uint32_t file_count;
    uint32_t table_offset;
    uint32_t data_offset;
    uint32_t reserved[2];
} __attribute__((packed)) cfs_super_t;

typedef struct {
    char name[CFS_MAX_NAME]; /* full path like /init, /etc/services/main.iserv */
    uint32_t offset;         /* from start of image */
    uint32_t size;
    uint8_t  type;           /* CFS_T_FILE/ CFS_T_DIR */
    uint16_t perms;          /* unix-like bits (rwxr-xr-x etc), 9 bits */
    uint8_t  reserved;
    uint32_t checksum;       /* simple FNV-1a of data */
} __attribute__((packed)) cfs_disk_entry_t;

#endif
