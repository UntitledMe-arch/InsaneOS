# Configuration

InsaneOS uses Kconfig for build-time configuration. Configuration options are
defined in `config/kconfig.in` and stored in `.config`. A generated header
`include/config/auto.conf.h` is created from `.config` during the build.

## Configuration Workflow

```sh
# Generate default .config
make defconfig

# Interactive configuration
make menuconfig

# Build with current config
make

# Build ISO
make iso
```

## Configuration Options

### Kernel Configuration

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_KERNEL_DEBUG` | bool | n | Enable kernel debug output |
| `CONFIG_MAX_PROCS` | int (4-64) | 16 | Maximum concurrent processes |
| `CONFIG_CFS_MAX_FILES` | int (16-1024) | 128 | Maximum CFS file entries |
| `CONFIG_KERNEL_HEAP_SIZE` | hex | 0x40000 | Kernel heap size in bytes |
| `CONFIG_DEFAULT_HOSTNAME` | string | "insaneos" | Default system hostname |

### Graphics Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_FB_GOP` | bool | y | UEFI GOP framebuffer |
| `CONFIG_FB_BOCHS` | bool | n | Bochs/QEMU framebuffer |
| `CONFIG_FB_VGA_TEXT` | bool | n | VGA text mode console (80x25) |
| `CONFIG_CONSOLE_FG_COLOR` | hex | 0xE6E6E6 | Console foreground color |
| `CONFIG_CONSOLE_BG_COLOR` | hex | 0x000000 | Console background color |

### Core Kernel Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_DRV_ACPI` | bool | y | ACPI support |
| `CONFIG_DRV_PCI` | bool | y | PCI enumeration |
| `CONFIG_DRV_SERIAL` | bool | y | Serial port driver (COM1) |
| `CONFIG_DRV_TIMER` | bool | y | PIT timer driver |

### Misc Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_DRV_SPEAKER` | bool | n | PC speaker |
| `CONFIG_DRV_MOUSE` | bool | n | PS/2 mouse |
| `CONFIG_DRV_RTC` | bool | y | CMOS real-time clock |

### Keyboard Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_DRV_KBD_PS2` | bool | y | PS/2 keyboard |
| `CONFIG_DRV_KBD_USB` | bool | n | USB keyboard (stub) |

### Audio Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_AUDIO_AC97` | bool | n | AC'97 audio codec |
| `CONFIG_AUDIO_HDA` | bool | n | Intel HD Audio controller |

### USB Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_USB_XHCI` | bool | n | xHCI USB 3.0 host controller |

### Network Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_NET_NE2000` | bool | n | NE2000 Ethernet |
| `CONFIG_NET_RTL8139` | bool | n | RTL8139 Ethernet |
| `CONFIG_NET_VIRTIO` | bool | n | VirtIO network |
| `CONFIG_NET_E1000E` | bool | n | Intel Gigabit (e1000e/I21x/I22x) |
| `CONFIG_NET_RTL8111` | bool | n | Realtek Gigabit (RTL8111/8168) |

### Storage Drivers

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_STORAGE_ATA` | bool | n | ATA/IDE disk |
| `CONFIG_STORAGE_AHCI` | bool | n | AHCI SATA controller |
| `CONFIG_STORAGE_NVME` | bool | n | NVMe SSD |
| `CONFIG_STORAGE_VIRTIO_BLK` | bool | n | VirtIO block device |
| `CONFIG_STORAGE_SDMMC` | bool | n | SD/MMC card |

### Shell Configuration

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_SHELL_HISTORY` | bool | y | Command history |
| `CONFIG_SHELL_COMPLETION` | bool | y | Tab completion |

### Init Configuration

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_INIT_VERBOSE` | bool | y | Verbose init output |
| `CONFIG_INIT_AUTO_SERVICES` | bool | y | Auto-start services |

## Example .config

```
CONFIG_MAX_PROCS=16
CONFIG_CFS_MAX_FILES=128
CONFIG_KERNEL_HEAP_SIZE=0x40000
CONFIG_DEFAULT_HOSTNAME="insaneos"
CONFIG_FB_GOP=y
CONFIG_DRV_ACPI=y
CONFIG_DRV_PCI=y
CONFIG_DRV_SERIAL=y
CONFIG_DRV_TIMER=y
CONFIG_DRV_RTC=y
CONFIG_DRV_KBD_PS2=y
CONFIG_STORAGE_AHCI=y
CONFIG_STORAGE_NVME=y
CONFIG_STORAGE_VIRTIO_BLK=y
CONFIG_NET_E1000E=y
CONFIG_NET_VIRTIO=y
CONFIG_AUDIO_HDA=y
CONFIG_USB_XHCI=y
CONFIG_SHELL_HISTORY=y
CONFIG_SHELL_COMPLETION=y
CONFIG_INIT_VERBOSE=y
CONFIG_INIT_AUTO_SERVICES=y
```

## How Options Affect the Build

The Makefile conditionally compiles driver source files based on `.config`
settings. Drivers that are not enabled are not compiled, reducing kernel size
and avoiding initialization of hardware that is not present.

For example:
- `CONFIG_STORAGE_AHCI=y` → compiles `kernel/drivers/block/ahci.c`
- `CONFIG_NET_E1000E=y` → compiles `kernel/drivers/net/e1000e.c`
- `CONFIG_AUDIO_HDA=y` → compiles `kernel/drivers/audio/hda.c`

Core drivers (ACPI, PCI, serial, timer, PS/2 keyboard, RTC) are always compiled
and are required for basic system operation.
