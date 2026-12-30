#ifndef INSANEOS_SYSCALL_H
#define INSANEOS_SYSCALL_H

#include <stdint.h>

/*
 * InsaneOS 0.1 syscall ABI (int 0x80).
 * Registers: rax = syscall number, rdi/rsi/rdx/r10/r8/r9 = arguments,
 * return value in rax. All buffers are user virtual addresses.
 */
#define SYS_EXIT        0
#define SYS_WRITE       1
#define SYS_READ        2
#define SYS_GETPID      3
#define SYS_SPAWN       4
#define SYS_WAITPID     5
#define SYS_MKDIR       6
#define SYS_CREATE      7
#define SYS_UNLINK      8
#define SYS_READFILE    9
#define SYS_WRITEFILE   10
#define SYS_STAT        11
#define SYS_LIST        12
#define SYS_PS          13
#define SYS_MEMINFO     14
#define SYS_MOUNTINFO   15
#define SYS_REBOOT      16
#define SYS_SHUTDOWN    17
#define SYS_FSCHECK     18
#define SYS_SERVICE     19
#define SYS_YIELD       20
#define SYS_HOSTNAME    21
#define SYS_LOGREAD     22
#define SYS_CLEAR       23
#define SYS_UPTIME      24
#define SYS_SLEEP       25
#define SYS_TIME        26
#define SYS_RENAME      27
#define SYS_PCI         28
#define SYS_BLKINFO     29
#define SYS_BLKREAD     30
#define SYS_BLKWRITE    31
#define SYS_SETUID      32
#define SYS_CAPSET      33
#define SYS_GETUID      34
#define SYS_GETCAPS     35
#define SYS_BLKFLUSH    36
#define SYS_MKFS        37
#define SYS_MOUNT       38

/* SYS_MKFS: a1 = block device name ("vda" or "/dev/vda"). Formats the
 * device as an empty CFS filesystem. Requires CAP_SYS_RAWIO.
 * Returns SYS_MKFS_OK (0) or one of the negative error codes below. */
#define SYS_MKFS_OK      0
#define SYS_MKFS_EINVAL  (-1) /* invalid name/device or unsupported geometry */
#define SYS_MKFS_ENODEV  (-2) /* block device not found */
#define SYS_MKFS_ENOSPC  (-3) /* device too small for CFS metadata */
#define SYS_MKFS_EIO     (-4) /* write or flush failed */
#define SYS_MKFS_ENOMEM  (-5) /* temporary DMA buffer allocation failed */

/* SYS_MOUNT: a1 = block device name ("vda" or "/dev/vda"), a2 = existing
 * directory inside the CFS namespace (e.g. "/mnt" or "/ram/mnt"). Mounts the
 * CFS filesystem on the block device at that directory. Requires
 * CAP_SYS_ADMIN. Returns SYS_MOUNT_OK (0) or one of the negative codes below.
 * The shell resolves user paths against /ram, so "/mnt" maps to "/ram/mnt". */
#define SYS_MOUNT_OK      0
#define SYS_MOUNT_EINVAL  (-1) /* invalid arguments or unsupported filesystem */
#define SYS_MOUNT_ENODEV  (-2) /* block device not found */
#define SYS_MOUNT_EIO     (-3) /* disk I/O or filesystem validation failed */
#define SYS_MOUNT_ENOENT  (-4) /* mount point does not exist */
#define SYS_MOUNT_ENOTDIR (-5) /* mount point is not a directory */
#define SYS_MOUNT_EEXIST  (-6) /* mount point is already a mount */
#define SYS_MOUNT_ENOMEM  (-7) /* kernel mount table/full */
#define SYS_MOUNT_EBUSY   (-8) /* mount point is not empty or nested mount */

/* SYS_SPAWN flags (second argument). Without SPAWN_INHERIT_CREDS the child
 * runs unprivileged (no capabilities, nobody uid when the parent is root). */
#define SPAWN_INHERIT_CREDS 1

/* fd values for SYS_WRITE / SYS_READ */
#define STDIN_FD  0
#define STDOUT_FD 1  /* serial + framebuffer */
#define STDERR_FD 2  /* serial + framebuffer, not retained in the boot log */

/* SYS_READFILE: a1=path, a2=buffer, a3=max bytes, a4(r10)=file offset. */

/* CFS entry type values shared with userspace. */
#define CFS_T_FILE 1
#define CFS_T_DIR  2

/* Maximum single path component / full normalized path length. */
#define SYS_NAME_MAX 256
#define SYS_PATH_MAX 256

typedef struct {
    char name[SYS_NAME_MAX];
    uint32_t size;
    uint8_t type;
    uint16_t perms; /* 9 permission bits: 0644, 0755, ... */
    uint8_t reserved;
} __attribute__((packed)) sys_dirent_t;

typedef struct {
    int pid;
    int ppid;
    int state; /* 0=idle,1=ready,2=running,3=blocked,4=zombie */
    char name[32];
} __attribute__((packed)) sys_procinfo_t;

/* One PCI function, as filled by SYS_PCI. */
typedef struct {
    uint16_t vendor, device;
    uint8_t bus, slot, func;
    uint8_t classc, subclass, prog;
} __attribute__((packed)) sys_pciinfo_t;

/* One block device, as filled by SYS_BLKINFO. */
typedef struct {
    char name[32];        /* e.g. "sda", "nvme0n1", "vda", "mmcblk0" */
    uint8_t type;         /* BLK_TYPE_* */
    uint8_t port;         /* controller/port index */
    uint8_t sector_size_shift; /* log2(sector size), usually 9 (512) */
    uint8_t is_partition; /* 1 if this entry is a partition */
    uint64_t sector_count;  /* total sectors */
    uint64_t part_start_lba; /* offset in parent disk (0 for whole disk) */
} __attribute__((packed)) sys_blkinfo_t;

/* Filled by SYS_TIME from the CMOS real-time clock (local time). */
typedef struct {
    int year, month, day, hour, minute, second;
} __attribute__((packed)) sys_time_t;

/* Keyboard history control codes emitted by the PS/2 driver. */
#define KEY_HISTORY_UP   0x10
#define KEY_HISTORY_DOWN 0x11

/* Services started from /etc/services/main.iserv */
#define SYS_SERVICE_START 1
#define SYS_SERVICE_STATUS 2

#endif
