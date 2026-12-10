/* acpi_enum.h - ACPI device enumeration behind a platform interface.
 *
 * acpi_enumerate() finds the devices the firmware's ACPI tables describe and
 * hands each recognised one to the platform's publish callback as a
 * wasmos_acpi_device_desc_t. It reaches firmware memory and hardware only
 * through acpi_platform_t, which acpi-bus implements over host calls and the
 * host unit tests implement over fake firmware memory and fake hardware
 * (docs/architecture/16-device-manager-and-bus-enumeration.md). */
#ifndef WASMOS_ACPI_ENUM_H
#define WASMOS_ACPI_ENUM_H

#include <stdint.h>
#include "wasmos_driver_abi.h"

typedef struct acpi_platform {
    void* ctx;
    /* The RSDP: its firmware physical address, which names it (acpi_rsdp_phys),
     * and its bytes, which the kernel preserved (acpi_rsdp_info). The bytes stay
     * valid for the life of the platform. Returns 0, or nonzero when the firmware
     * handed over no RSDP. */
    int (*rsdp)(void* ctx, uint64_t* phys, const uint8_t** bytes, uint32_t* len);
    /* Firmware table memory [phys, phys + size), or NULL when it cannot be
     * mapped. A mapping stays valid for the life of the platform. */
    const uint8_t* (*map)(void* ctx, uint64_t phys, uint32_t size);
    /* The dword at register `reg` (dword-aligned, <= 0xFC) of PCI function
     * `bdf` (bus << 8 | device << 3 | function) in segment `seg`. Return 0, or
     * nonzero when the access is refused. */
    int (*pci_read32)(void* ctx, uint32_t seg, uint32_t bdf, uint32_t reg, uint32_t* out);
    /* Write the low `width` bytes (1, 2 or 4) of `value` at byte offset `reg`
     * (aligned to `width`) as one access of that width. Never emulated by
     * rewriting the enclosing dword: its other bytes may hold
     * write-one-to-clear bits. Return 0, or nonzero when the access is
     * refused. */
    int (*pci_write)(void* ctx, uint32_t seg, uint32_t bdf, uint32_t reg, uint32_t width,
                     uint32_t value);
    /* `width` bytes (1, 2 or 4) at I/O port `port`. Return 0, or nonzero when
     * the access is refused. */
    int (*io_read)(void* ctx, uint32_t port, uint32_t width, uint32_t* out);
    int (*io_write)(void* ctx, uint32_t port, uint32_t width, uint32_t value);
    /* Monotonic time since boot, in nanoseconds; its resolution may be coarse. */
    uint64_t (*now_ns)(void* ctx);
    /* Delay at least `us` microseconds (AML Stall) and at least `ms`
     * milliseconds (AML Sleep). */
    void (*stall_us)(void* ctx, uint32_t us);
    void (*sleep_ms)(void* ctx, uint64_t ms);
    /* Publish one device. Called in enumeration order; returns 0 when the device
     * was published, nonzero when it was not (it is then not counted). */
    int (*publish)(void* ctx, const wasmos_acpi_device_desc_t* desc);
} acpi_platform_t;

/* Enumerate the devices the ACPI tables reachable from the platform's RSDP
 * describe, publishing each recognised one through platform->publish, and the
 * board devices the tables omit (acpi_enum.c). Logs what it skips. Returns the
 * number of devices published. */
uint32_t acpi_enumerate(const acpi_platform_t* platform);

#endif
