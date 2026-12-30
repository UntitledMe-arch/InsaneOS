# ISH - InsaneOS Shell

ISH (InsaneOS Shell) is PID 2, the interactive command-line interface for
InsaneOS. It runs in user mode and communicates with the kernel via `int 0x80`
syscalls.

## Startup

ISH starts after init (PID 1) completes service startup. It waits for the
`.init_done` marker file created by init, then presents the prompt:

```
ish-0.1#
```

## Command Line Editing

ISH supports interactive line editing via PS/2 keyboard or serial console:

| Key | Action |
|-----|--------|
| Left/Right | Move cursor |
| Home/End | Jump to start/end |
| Delete | Delete character under cursor |
| Backspace | Delete character before cursor |
| Up/Down | Command history navigation |
| Tab | Command name completion |
| Ctrl+A | Jump to start of line |
| Ctrl+E | Jump to end of line |
| Ctrl+U | Kill line before cursor |
| Ctrl+K | Kill line after cursor |
| Ctrl+W | Kill previous word |
| Ctrl+C | Cancel current line |
| Ctrl+L | Clear screen |
| Enter | Execute command |

## Built-in Commands

### File Operations

| Command | Description |
|---------|-------------|
| `ls [dir]` | List directory contents |
| `cd <dir>` | Change directory |
| `pwd` | Print working directory |
| `cat <f>` | Show file contents |
| `hexdump <f>` | Hex + ASCII dump |
| `stat <f>` | Show file metadata |
| `cp <src> <dst>` | Copy file |
| `mv <src> <dst>` | Rename or move file |
| `mkdir <d>` | Create directory |
| `touch <f>` | Create empty file |
| `rm <f>` | Remove file or empty directory |
| `rm -r <d>` | Remove directory recursively |
| `find <d> [n]` | List paths under directory (max depth n) |
| `tree [dir]` | Recursive directory tree |

### Block Devices

| Command | Description |
|---------|-------------|
| `lsblk` | List block devices and partitions |
| `blkread <dev> <lba> [n]` | Dump raw sectors from a block device |
| `blkwrite <dev> <lba> <hex>` | Write hex bytes to one sector |
| `blkflush <dev>` | Flush a block device's write cache |
| `mkfs.cfs <dev>` | Format a block device as an empty CFS filesystem |
| `mount <dev> <dir>` | Mount a CFS filesystem from a block device at an existing directory |
| `mount` | List current mounts |

`mkfs.cfs` writes an empty CFS superblock and entry table to the device.

`mount` without arguments lists current mounts. With arguments, it mounts the
CFS filesystem on the block device at an existing directory. File operations
under the mount point persist to the block device.

Example:
```
mkfs.cfs /dev/vda
mkdir /mnt
mount /dev/vda /mnt
echo hello > /mnt/hello.txt
cat /mnt/hello.txt
```

### System Information

| Command | Description |
|---------|-------------|
| `ps` | List running processes |
| `free` | Show memory usage |
| `uptime` | System uptime |
| `date` | Show RTC date and time |
| `hostname` | Show system hostname |
| `lspci` | List PCI devices |
| `dmesg` | Show kernel boot log |
| `version` | Show OS version |
| `uname` | Show system info |

### Text Processing

| Command | Description |
|---------|-------------|
| `head <f> [-n N]` | First N lines (default 10) |
| `tail <f> [-n N]` | Last N lines (default 10) |
| `grep <p> <f>` | Print lines matching pattern |
| `wc <f>` | Count lines, words, bytes |
| `more <f>` | Page through a file (22 lines/page) |
| `sort [-u] <f>` | Sort lines (-u removes duplicates) |
| `seq <n>` | Print numbers 1..n |

### Shell Control

| Command | Description |
|---------|-------------|
| `help` | Show command list |
| `clear` | Clear screen |
| `echo <text>` | Print arguments |
| `history` | Show command history |
| `which <c>` | Check if command exists |
| `time <cmd>` | Measure command execution time |
| `sleep <s>` | Sleep for N seconds |
| `reboot` | Reboot the system |
| `shutdown` | Power off the system |

### Output Redirection

ISH supports output redirection and piping:

```
cmd > file     # Write output to file (overwrite)
cmd >> file    # Append output to file
cmd1 \| cmd2   # Pipe output of cmd1 to cmd2
```

Example:
```
ls > /tmp/filelist.txt
cat /tmp/filelist.txt | wc
```

## Command Name Completion

Press Tab at the start of a command line to complete command names. If multiple
commands match, all candidates are displayed.

## Command History

Command history is stored in memory (up to 16 entries). Use Up/Down arrows to
navigate. Consecutive duplicate commands are not stored.

## Limitations

- All filesystem access goes through CFS (`/ram`)
- Mounted CFS block devices appear under the `/ram` namespace; root `/ram`
  writes are an in-memory overlay unless they are on a mounted disk
- No networking stack in userspace
- No multi-user support
- Command history is volatile (lost on reboot)
