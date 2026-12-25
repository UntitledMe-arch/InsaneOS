# PCI Subsystem

InsaneOS includes a PCI (Peripheral Component Interconnect) enumerator that
scans all PCI buses, slots, and functions at boot time to discover hardware
devices.

## PCI Enumeration

The `pci_init()` function scans the PCI configuration space using the standard
configuration mechanism (I/O ports 0xCF8/0xCFC):

```
for bus in 0..255:
    for slot in 0..31:
        for func in 0..7:
            read vendor ID
            if vendor == 0xFFFF:
                if func == 0: break to next slot
                else: continue to next function
            read device ID, class code, subclass, programming interface
            record device
            if not multifunction device: break to next slot
```

Multifunction devices are detected by checking bit 7 of the header type byte
at offset 0x0E.

## Device Storage

Discovered devices are stored in a static array:

```c
typedef struct {
    uint8_t bus, slot, func;
    uint16_t vendor, device;
    uint8_t classc, subclass, prog;
} pci_dev_t;
```

Up to 64 devices can be tracked.

## PCI Helpers

### `pci_find_by_class()`

Find the first PCI device matching a class/subclass/programming interface:

```c
int pci_find_by_class(uint8_t classc, uint8_t subclass, uint8_t prog,
                      uint8_t *bus, uint8_t *slot, uint8_t *func,
                      uint16_t *vendor, uint16_t *device);
```

Returns 1 if found, 0 if not. Set `prog` to `0xFF` to match any programming
interface.

### `pci_find_by_vendor()`

Find the first PCI device matching a vendor ID:

```c
int pci_find_by_vendor(uint16_t vendor,
                       uint8_t *bus, uint8_t *slot, uint8_t *func,
                       uint16_t *device);
```

### `pci_read_bar()`

Read and decode a PCI Base Address Register:

```c
uint64_t pci_read_bar(uint8_t bus, uint8_t slot, uint8_t func, int bar_index);
```

Returns the decoded base address (MMIO or I/O port), or 0 if the BAR is not
implemented. Handles both 32-bit and 64-bit BARs.

### `pci_for_each_bar()`

Iterate over all PCI devices matching class/subclass/prog, calling a callback
for each valid BAR:

```c
typedef int (*pci_bar_cb_t)(uint8_t bus, uint8_t slot, uint8_t func,
                            uint64_t bar, uint16_t vendor, uint16_t device,
                            void *ctx);

void pci_for_each_bar(uint8_t classc, uint8_t subclass, uint8_t prog,
                      pci_bar_cb_t cb, void *ctx);
```

Returns early if the callback returns non-zero.

### `pci_for_each_vendor()`

Iterate over all PCI devices matching a vendor ID:

```c
void pci_for_each_vendor(uint16_t vendor, pci_bar_cb_t cb, void *ctx);
```

## PCI Class Codes

Common class codes used by InsaneOS drivers:

| Class | Subclass | Description |
|-------|----------|-------------|
| 0x01 | 0x06 | Mass Storage Controller |
| 0x01 | 0x06 | 0x01 | AHCI (SATA) |
| 0x01 | 0x08 | 0xFF | NVMe |
| 0x02 | 0x00 | 0xFF | Ethernet Controller |
| 0x04 | 0x03 | 0x00 | Audio Controller |
| 0x0C | 0x03 | 0x30 | xHCI USB 3.0 |

## BAR Decoding

PCI BARs can be I/O port or MMIO:

- **I/O Port BAR**: bit 0 = 1, address in bits [31:2]
- **MMIO BAR**: bit 0 = 0, address in bits [31:4]
  - Type 0: 32-bit address
  - Type 1: 64-bit address (consumes two BAR slots)

## Userspace Access

The `SYS_PCI` syscall returns PCI device information to userspace:

```c
typedef struct {
    uint16_t vendor, device;
    uint8_t bus, slot, func;
    uint8_t classc, subclass, prog;
} sys_pciinfo_t;
```

The `lspci` shell command displays all enumerated PCI devices.
