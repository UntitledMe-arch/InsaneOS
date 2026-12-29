# Device Drivers

InsaneOS includes drivers for a wide range of hardware. All drivers are
configurable via Kconfig (`make menuconfig` or editing `.config`).

## Storage Drivers

### ATA/IDE (`CONFIG_STORAGE_ATA`)
Supports PIO mode access to ATA hard drives and SSDs.
- LBA28 and LBA48 addressing
- IDENTIFY device detection with model string parsing
- Sector read/write with DRQ/BUSY polling
- Cache flush support
- Registers as `sda` with the block device registry

### AHCI SATA (`CONFIG_STORAGE_AHCI`)
Supports AHCI (Serial ATA) host controllers found on most modern systems.
- MMIO-based controller access
- Port enumeration via PI register
- SATA device signature detection
- Port start sequence (FRE, ST bits)
- Registers each port as `sda`, `sdb`, etc.
- Sector read/write via command list

### NVMe SSD (`CONFIG_STORAGE_NVME`)
Supports Non-Volatile Memory Express controllers.
- Controller reset/enable in NVM command set mode with DSTRD-aware doorbells
- Admin queue setup (ASQ/ACQ) and interrupt masking (polled driver)
- Identify Controller, Active Namespace List and per-namespace Identify
- Per-namespace LBA format, sector size and capacity handling
- I/O completion/submission queue creation (qid 1)
- Block read/write/flush via I/O queue with PRP chains and MDTS chunking
- Registers each namespace as `nvme0n1`, `nvme0n2`, ...
- GPT/MBR partition scanning and `/dev/` access through the block layer

### VirtIO Block (`CONFIG_STORAGE_VIRTIO_BLK`)
Para-virtualized block device for KVM/QEMU.
- VirtIO device status negotiation
- Feature negotiation
- Capacity read from config space
- Block read/write via virtqueues
- Registers as `vda`

### SD/MMC (`CONFIG_STORAGE_SDMMC`)
Supports SD and MMC memory cards.
- Card detection via SPI or native interface
- Registers as `mmcblk0`

## Network Drivers

### Intel e1000e Gigabit (`CONFIG_NET_E1000E`)
Supports Intel Gigabit Ethernet controllers (8257x, I21x, I22x series).
- Device ID matching for known Intel devices
- MAC address read from RAR
- Software reset support
- Packet transmit via descriptor ring

### Realtek RTL8111 Gigabit (`CONFIG_NET_RTL8111`)
Supports Realtek RTL8111/8168/8111G Gigabit Ethernet controllers.
- Software reset
- MAC address read
- RX/TX configuration
- Packet transmit

### Intel E1000 (`CONFIG_NET_E1000`)
Supports Intel 8254x Gigabit Ethernet controllers.
- Basic controller detection
- Packet transmit support

### Realtek RTL8139 (`CONFIG_NET_RTL8139`)
Supports Realtek RTL8139/810x PCI Ethernet controllers.
- Software reset
- MAC address read
- RX buffer configuration
- Packet transmit

### NE2000 Ethernet (`CONFIG_NET_NE2000`)
Legacy driver for NE2000-compatible (DP83902) Ethernet cards.
- Card detection via ISR toggle
- MAC address read from config registers
- Packet transmit setup

### VirtIO Network (`CONFIG_NET_VIRTIO`)
Para-virtualized Ethernet device for KVM/QEMU.
- VirtIO status negotiation
- Feature negotiation
- Queue setup
- Packet transmit via virtqueues

## Audio Drivers

### Intel HD Audio (`CONFIG_AUDIO_HDA`)
Supports Intel High Definition Audio controllers on modern Intel/AMD chipsets.
- Controller reset sequence
- Capability register read
- Codec detection via state change status
- Interrupt enable

### AC'97 Audio (`CONFIG_AUDIO_AC97`)
Supports AC'97 compatible audio codecs on older hardware.
- Controller reset
- Codec ID read
- Master volume setup
- Tone generation stub

## USB Drivers

### xHCI USB 3.0 (`CONFIG_USB_XHCI`)
Supports xHCI (eXtensible Host Controller Interface) USB 3.0 controllers.
- Controller reset sequence
- Port scanning (PLS/CCS status)
- Device presence detection
- Slot management stub

## Graphics Drivers

### UEFI GOP (`CONFIG_FB_GOP`)
Uses UEFI Graphics Output Protocol for the console framebuffer.
- Default graphics output
- Framebuffer mirroring for boot log replay

### Bochs/QEMU Framebuffer (`CONFIG_FB_BOCHS`)
Memory-mapped display for QEMU/Bochs environments.
- Display ID detection
- Resolution/bpp/pitch read from registers
- Display enable

### VGA Text Mode (`CONFIG_FB_VGA_TEXT`)
Classic 80x25 text mode console using legacy VGA buffer at 0xB8000.
- Works on real hardware without GOP/framebuffer
- Cursor positioning
- Scrolling support
- Color attributes

## Misc Drivers

### PC Speaker (`CONFIG_DRV_SPEAKER`)
Provides beep tones via port 0x61 and timer channel 2.
- Frequency generation via PIT channel 2
- Busy-wait tone duration

### PS/2 Mouse (`CONFIG_DRV_MOUSE`)
PS/2 mouse input on IRQ 12.
- Auxiliary device enable
- Mouse reset and configuration
- Packet parsing (3-byte protocol)
- IRQ12 unmasking

### CMOS RTC (`CONFIG_DRV_RTC`)
Reads system date/time from CMOS real-time clock.
- BCD to decimal conversion
- Century detection via register 0x32

## Block Device Registry

All storage drivers register with a common block device registry,
providing a uniform interface:

- Uniform device naming (`sda`, `nvme0n1`, `vda`, `mmcblk0`)
- Common read/write/flush function pointers
- Userspace access via `SYS_BLKREAD`/`SYS_BLKWRITE` syscalls
- `lsblk` shell command to list devices

## Driver Configuration

All drivers default to disabled (`n`) except core system drivers.
Enable drivers in `.config` or via `make menuconfig`:

```sh
# Enable all storage drivers
CONFIG_STORAGE_ATA=y
CONFIG_STORAGE_AHCI=y
CONFIG_STORAGE_NVME=y
CONFIG_STORAGE_VIRTIO_BLK=y
CONFIG_STORAGE_SDMMC=y

# Enable all network drivers
CONFIG_NET_E1000E=y
CONFIG_NET_RTL8111=y
CONFIG_NET_E1000=y
CONFIG_NET_RTL8139=y
CONFIG_NET_NE2000=y
CONFIG_NET_VIRTIO=y

# Enable audio drivers
CONFIG_AUDIO_HDA=y
CONFIG_AUDIO_AC97=y

# Enable USB driver
CONFIG_USB_XHCI=y

# Enable graphics drivers
CONFIG_FB_GOP=y
CONFIG_FB_BOCHS=y
CONFIG_FB_VGA_TEXT=y

# Enable misc drivers
CONFIG_DRV_SPEAKER=y
CONFIG_DRV_MOUSE=y
CONFIG_DRV_RTC=y
```

Then rebuild:
```sh
make defconfig
make
make iso
```
