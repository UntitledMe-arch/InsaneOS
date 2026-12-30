
## System Calls

InsaneOS uses a custom x86_64 system call interface through `int 0x80`.

- `RAX`: System call number and return value.
- `RDI`, `RSI`, `RDX`, `R10`, `R8`, `R9`: Arguments.

| Number | Name | Description |
|---:|---|---|
| 0 | SYS_EXIT | Exit the current process |
| 1 | SYS_WRITE | Write output |
| 2 | SYS_READ | Read input |
| 3 | SYS_GETPID | Get current process ID |
| 4 | SYS_SPAWN | Start a new process |
| 5 | SYS_WAITPID | Wait for a process |
| 6 | SYS_MKDIR | Create a directory |
| 7 | SYS_CREATE | Create a file |
| 8 | SYS_UNLINK | Delete a file |
| 9 | SYS_READFILE | Read file contents |
| 10 | SYS_WRITEFILE | Write file contents |
| 11 | SYS_STAT | Get file information |
| 12 | SYS_LIST | List directory contents |
| 13 | SYS_PS | List running processes |
| 14 | SYS_MEMINFO | Get memory information |
| 15 | SYS_MOUNTINFO | Get mounted filesystems |
| 16 | SYS_REBOOT | Reboot the system |
| 17 | SYS_SHUTDOWN | Shut down the system |
| 18 | SYS_FSCHECK | Verify filesystem integrity |
| 19 | SYS_SERVICE | Manage services |
| 20 | SYS_YIELD | Yield CPU time |
| 21 | SYS_HOSTNAME | Get or set hostname |
| 22 | SYS_LOGREAD | Read system logs |
| 23 | SYS_CLEAR | Clear the screen |
| 24 | SYS_UPTIME | Get system uptime |
| 25 | SYS_SLEEP | Sleep for a duration |
| 26 | SYS_TIME | Get system time |
| 27 | SYS_RENAME | Rename a file or directory |
| 28 | SYS_PCI | Retrieve PCI device information |
| 29 | SYS_BLKINFO | List block devices |
| 30 | SYS_BLKREAD | Read sectors from a block device |
| 31 | SYS_BLKWRITE | Write sectors to a block device |
| 32 | SYS_SETUID | Set current user ID |
| 33 | SYS_CAPSET | Set current process capabilities |
| 34 | SYS_GETUID | Get current user ID |
| 35 | SYS_GETCAPS | Get current process capabilities |
| 36 | SYS_BLKFLUSH | Flush a block device |
| 37 | SYS_MKFS | Format a block device as CFS |
| 38 | SYS_MOUNT | Mount a CFS block device at a directory |

`SYS_MKFS` takes the block device name (`"vda"` or `"/dev/vda"`) in `RDI` and formats the device as an empty CFS filesystem. It requires the `CAP_SYS_RAWIO` capability. It returns `SYS_MKFS_OK` (0) on success, or a negative error code (`SYS_MKFS_EINVAL`, `SYS_MKFS_ENODEV`, `SYS_MKFS_ENOSPC`, `SYS_MKFS_EIO`, `SYS_MKFS_ENOMEM`).

`SYS_MOUNT` takes the block device name (`"vda"` or `"/dev/vda"`) in `RDI` and an existing mount-point directory in the CFS namespace in `RSI` (e.g. `"/mnt"` or `"/ram/mnt"`; the shell resolves user paths against `/ram`, so `"/mnt"` maps to `"/ram/mnt"`). It mounts the CFS filesystem stored on the block device at that directory. It requires the `CAP_SYS_ADMIN` capability. It returns `SYS_MOUNT_OK` (0) on success, or a negative error code: `SYS_MOUNT_EINVAL` (invalid arguments or unsupported filesystem), `SYS_MOUNT_ENODEV` (block device not found), `SYS_MOUNT_EIO` (disk I/O or filesystem validation failed), `SYS_MOUNT_ENOENT` (mount point does not exist), `SYS_MOUNT_ENOTDIR` (mount point is not a directory), `SYS_MOUNT_EEXIST` (mount point is already a mount), `SYS_MOUNT_ENOMEM` (kernel mount table full), or `SYS_MOUNT_EBUSY` (mount point is not empty or nested mount).

`SYS_MOUNTINFO` lists the root CFS filesystem plus any mounted block-device filesystems, one `"cfs on <mountpoint> type cfs (rw)\n"` line per mount.

This interface is specific to InsaneOS and is not Linux-compatible.
