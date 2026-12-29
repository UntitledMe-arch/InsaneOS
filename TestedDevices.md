# InsaneOS Tested (and untested) devices, and their status

# Layout: DEVICE: STATUS

## If theres somewhere a "???", it means not tested.


## Disk
- VirtIO Disks: Working, verified in QEMU
- NVME Disks: Working, verified in QEMU (read/write/flush, GPT partitions, namespace discovery)
- SATA (AHCI): Controller found, ports enumerated, devices detected (disk I/O not yet tested)
- ATA/IDE: Not working 
- SD/MMC: ???
- USB: ???
- SCSI: ???
- USB Attached SCSI (UAS): ???
- Floppy: ???
- RAM Disk: ???

## Network
- Intel e1000e Gigabit: Detected, verified in QEMU (82574L)
- Realtek RTL8111 Gigabit: ???
- Intel E1000 Gigabit: ???
- Realtek RTL8139: ???
- NE2000 Ethernet: ???
- VirtIO Network: ???

## Audio
- Intel HD Audio (HDA): ???
- AC'97 Audio: ???

## USB
- xHCI USB 3.0: Controller detected, devices found but not fully tested

## Graphics
- UEFI GOP: Working, used for console output
- Bochs/QEMU Framebuffer: ???
- VGA Text Mode: ???

## Misc
- PC Speaker: ???
- PS/2 Mouse: ???
- CMOS RTC: Working, used for date/time
