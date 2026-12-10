/* acpi_bus.c - WASM service: enumerates the devices the ACPI tables describe
 * (acpi_enum.c) and publishes each to device-manager as a
 * wasmos_acpi_device_desc_t (DEVMGR_PUBLISH_ACPI_DEVICE_DESC).
 *
 * This file is the platform acpi_enum.c runs on: firmware memory through
 * phys_map, the RSDP through acpi_rsdp_phys / acpi_rsdp_info, PCI configuration
 * through pci_config_read / pci_config_write_width (pci.config), ports through
 * io_in* / io_out* (acpi.opregion), and time through the scheduler tick.
 *
 * acpi-bus is the CLIENT of the inventory exchange, so it owns the descriptor
 * buffer and lends it to device-manager (docs/architecture/12-dma-transfers.md).
 * It therefore stays resident after the scan: its exit would destroy the buffer
 * while device-manager may still be reading descriptors from it. */
#include <stdint.h>
#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"
#include "acpi_enum.h"

/* Descriptors published in one scan; a device past the last slot is not
 * published. */
#define ACPI_MAX_PUBLISHED_DEVICES 32u

/* An RSDP is 20 bytes (revision 0) or 36 (revision 2 and later). */
#define ACPI_RSDP_MAX_LEN 36u

typedef struct {
    int32_t devmgr_ep;
    int32_t src_ep;
    int32_t buffer_id;
    int32_t req_id;
    uint32_t published;
    uint64_t rsdp_phys;
    uint8_t rsdp[ACPI_RSDP_MAX_LEN];
    uint32_t rsdp_len;
    /* AML Sleep blocks on a select set watching an endpoint nothing sends to,
     * so only its timeout ends the wait. Created on the first Sleep. */
    int sleep_ready;
    int32_t sleep_sel;
} acpi_bus_state_t;

/* Map the firmware table bytes [phys, phys+size) and return a pointer to the byte at phys,
 * or NULL when the kernel refuses. The mapping stays for the life of the process, and a
 * range inside one already mapped resolves to it, so the same table may be mapped twice
 * (header first, then its full length) at no extra cost (abi/hostcalls.yaml `phys_map`). */
static const uint8_t* platform_map(void* ctx, uint64_t phys, uint32_t size) {
    (void)ctx;
    int32_t off = wasmos_phys_map(
        (int32_t)(uint32_t)(phys & 0xFFFFFFFFu), (int32_t)(uint32_t)(phys >> 32), (int32_t)size);
    if (off < 0) {
        return 0;
    }
    return (const uint8_t*)(uintptr_t)(uint32_t)off;
}

static int platform_rsdp(void* ctx, uint64_t* phys, const uint8_t** bytes, uint32_t* len) {
    acpi_bus_state_t* st = (acpi_bus_state_t*)ctx;
    if (st->rsdp_len == 0) {
        return -1;
    }
    *phys = st->rsdp_phys;
    *bytes = st->rsdp;
    *len = st->rsdp_len;
    return 0;
}

static int platform_pci_read32(void* ctx, uint32_t seg, uint32_t bdf, uint32_t reg, uint32_t* out) {
    (void)ctx;
    /* pci_config_read addresses segment 0 only. */
    if (seg != 0) {
        return -1;
    }
    return wasmos_pci_config_read((int32_t)bdf, (int32_t)reg, out) == 0 ? 0 : -1;
}

/* One access of the requested width (pci_config_write_width), so a byte or
 * word write leaves the write-one-to-clear bits beside it untouched.
 * TODO(#489): no ownership check, so AML can write a function a driver owns
 * or one the reap retired, re-enabling what the quiesce disabled. */
static int platform_pci_write(void* ctx, uint32_t seg, uint32_t bdf, uint32_t reg, uint32_t width,
                              uint32_t value) {
    (void)ctx;
    if (seg != 0) {
        return -1;
    }
    return wasmos_pci_config_write_width(
               (int32_t)bdf, (int32_t)reg, (int32_t)value, (int32_t)width) == 0
               ? 0
               : -1;
}

static int platform_io_read(void* ctx, uint32_t port, uint32_t width, uint32_t* out) {
    (void)ctx;
    if (width == 1u) {
        uint8_t v = 0;
        if (wasmos_io_in8((int32_t)port, &v) != 0) {
            return -1;
        }
        *out = v;
        return 0;
    }
    if (width == 2u) {
        uint16_t v = 0;
        if (wasmos_io_in16((int32_t)port, &v) != 0) {
            return -1;
        }
        *out = v;
        return 0;
    }
    if (width == 4u) {
        return wasmos_io_in32((int32_t)port, out) == 0 ? 0 : -1;
    }
    return -1;
}

static int platform_io_write(void* ctx, uint32_t port, uint32_t width, uint32_t value) {
    (void)ctx;
    if (width == 1u) {
        return wasmos_io_out8((int32_t)port, (int32_t)value) == 0 ? 0 : -1;
    }
    if (width == 2u) {
        return wasmos_io_out16((int32_t)port, (int32_t)value) == 0 ? 0 : -1;
    }
    if (width == 4u) {
        return wasmos_io_out32((int32_t)port, (int32_t)value) == 0 ? 0 : -1;
    }
    return -1;
}

/* Scheduler ticks are the only monotonic clock a guest reads
 * (WASMOS_SCHED_TICK_HZ), so time has their resolution. */
static uint64_t platform_now_ns(void* ctx) {
    (void)ctx;
    return (uint64_t)(uint32_t)wasmos_sched_ticks() * (1000000000ull / WASMOS_SCHED_TICK_HZ);
}

static void platform_sleep_ms(void* ctx, uint64_t ms);

/* Each io_wait is a write to port 0x80, about a microsecond on real hardware.
 * Where there is no such port (aarch64) or it is refused, the remainder is
 * slept instead, which guarantees the delay at the tick's resolution. */
static void platform_stall_us(void* ctx, uint32_t us) {
    uint32_t done = 0;
    while (done < us && wasmos_io_wait() == 0) {
        done++;
    }
    if (done < us) {
        platform_sleep_ms(ctx, ((uint64_t)(us - done) + 999u) / 1000u);
    }
}

/* At least `ms` milliseconds. The clock reads in whole ticks and can lag real
 * time by up to one, so the deadline carries one tick more than asked. */
static void platform_sleep_ms(void* ctx, uint64_t ms) {
    acpi_bus_state_t* st = (acpi_bus_state_t*)ctx;
    if (!st->sleep_ready) {
        int32_t ep = wasmos_ipc_create_endpoint();
        int32_t sel = ep >= 0 ? wasmos_ipc_select_create() : -1;
        if (sel < 0 || wasmos_ipc_select_add(sel, ep) != 0) {
            (void)printf("[acpi-bus] AML Sleep unavailable: no select set\n");
            return;
        }
        st->sleep_sel = sel;
        st->sleep_ready = 1;
    }
    uint64_t end = platform_now_ns(ctx) + ms * 1000000ull + 1000000000ull / WASMOS_SCHED_TICK_HZ;
    for (uint64_t now = platform_now_ns(ctx); now < end; now = platform_now_ns(ctx)) {
        uint64_t left_ms = (end - now + 999999ull) / 1000000ull;
        /* A timeout of 0 would wait forever. */
        (void)wasmos_ipc_select_wait_timeout(
            st->sleep_sel, (int32_t)(left_ms > 0x7FFFFFFFull ? 0x7FFFFFFF : left_ms));
    }
}

/* Write `desc` into the next descriptor slot of the buffer lent to
 * device-manager and announce it. Returns 0, or -1 when the slots are full or
 * the write fails (the device is then not published). */
static int platform_publish(void* ctx, const wasmos_acpi_device_desc_t* desc) {
    acpi_bus_state_t* st = (acpi_bus_state_t*)ctx;
    if (st->published >= ACPI_MAX_PUBLISHED_DEVICES) {
        (void)printf("[acpi-bus] %s not published: descriptor slots full\n", desc->hid);
        return -1;
    }
    (void)printf("[acpi-bus] %s %s=0x%X irq=%d windows=%u class=0x%02X%s\n",
                 desc->hid,
                 desc->windows[0].kind == WASMOS_REGION_GRANT_IO ? "io" : "mmio",
                 (unsigned)desc->windows[0].base,
                 desc->irq == WASMOS_ACPI_NO_IRQ ? -1 : (int)desc->irq,
                 (unsigned)desc->window_count,
                 (unsigned)desc->class_code,
                 (desc->flags & WASMOS_ACPI_DEVICE_CONSOLE) ? " console" : "");
    uint32_t offset = st->published * (uint32_t)sizeof(*desc);
    if (wasmos_xfer_buffer_write(st->buffer_id, desc, (int32_t)sizeof(*desc), (int32_t)offset) !=
        0) {
        (void)printf("[acpi-bus] descriptor write failed\n");
        return -1;
    }
    int32_t rc = wasmos_ipc_send(st->devmgr_ep,
                                 st->src_ep,
                                 DEVMGR_PUBLISH_ACPI_DEVICE_DESC,
                                 st->req_id++,
                                 st->buffer_id,
                                 (int32_t)offset,
                                 (int32_t)sizeof(*desc),
                                 0);
    if (rc != 0) {
        (void)printf(
            "[acpi-bus] %s not published: inventory send refused (%d)\n", desc->hid, (int)rc);
        return -1;
    }
    st->published++;
    return 0;
}

/* Fetch the RSDP's bytes and physical address into `st`. Returns 0, or -1 when
 * the kernel reports none. */
static int load_rsdp(acpi_bus_state_t* st) {
    uint32_t len = 0;
    if (wasmos_acpi_rsdp_info(addr_cast(int32_t, st->rsdp),
                              addr_cast(int32_t, &len),
                              (int32_t)sizeof(st->rsdp)) != 0) {
        return -1;
    }
    if (wasmos_sync_user_read(addr_cast(int32_t, &len), (int32_t)sizeof(len)) != 0 ||
        wasmos_sync_user_read(addr_cast(int32_t, st->rsdp), (int32_t)sizeof(st->rsdp)) != 0) {
        return -1;
    }
    if (wasmos_acpi_rsdp_phys(&st->rsdp_phys) != 0) {
        return -1;
    }
    st->rsdp_len = len;
    return 0;
}

/* With the boot option debug.acpi_bus_delay_ms=<ms>, hold the scan that long
 * after signalling ready, standing in for firmware whose AML takes that long to
 * evaluate (tests/test_acpi_scan_off_boot_path.py). Absent or malformed: no
 * delay. */
static void debug_delay_scan(acpi_bus_state_t* st) {
    static const char key[] = "debug.acpi_bus_delay_ms";
    char value[16];
    int32_t n = wasmos_env_get(key, (int32_t)(sizeof(key) - 1u), value, (int32_t)sizeof(value));
    if (n <= 0) {
        return;
    }
    uint64_t ms = 0;
    for (int32_t i = 0; i < n && value[i] >= '0' && value[i] <= '9'; i++) {
        ms = ms * 10u + (uint64_t)(value[i] - '0');
    }
    if (ms == 0) {
        return;
    }
    (void)printf("[acpi-bus] debug: scan delayed %u ms\n", (unsigned)ms);
    platform_sleep_ms(st, ms);
}

/* ---- Main entry point ---------------------------------------------------- */

/* Service entry point called by PM. Signals readiness to PM, enumerates the
 * ACPI devices (acpi_enum.c) and publishes each to device-manager, then sends
 * DEVMGR_ACPI_SCAN_DONE (success or failure, so device-manager never stalls
 * waiting for the scan) and stays parked on its endpoint (see the file
 * header). */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    /* The proc endpoint comes from the spawn-info contract; the entry args carry
     * nothing and the parameter is overwritten. */
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();
    if (proc_endpoint < 0) {
        return WASMOS_NOENT;
    }

    static acpi_bus_state_t st;
    st.src_ep = wasmos_ipc_create_endpoint();
    if (st.src_ep < 0) {
        return WASMOS_NOMEM;
    }
    st.devmgr_ep = wasmos_sys_svc_lookup_retry(proc_endpoint, st.src_ep, "devmgr.inv", 1, 1024);
    if (st.devmgr_ep < 0) {
        return WASMOS_NOENT;
    }
    st.req_id = 1;
    /* Ready means started, not enumerated: device-manager spawns acpi-bus with
     * a ready deadline (DM_SPAWN_TIMEOUT_MS) and then waits, without one, for
     * DEVMGR_ACPI_SCAN_DONE. Evaluating the namespace runs AML and takes as
     * long as the firmware's methods and the machine make it, so it must not
     * stand between the spawn and its deadline. */
    wasmos_sys_notify_ready(proc_endpoint, st.src_ep);
    debug_delay_scan(&st);

    /* One buffer, one slot per device, lent to device-manager for reading. */
    st.buffer_id = wasmos_xfer_buffer_acquire(
        (int32_t)(ACPI_MAX_PUBLISHED_DEVICES * sizeof(wasmos_acpi_device_desc_t)));
    if (st.buffer_id < 0 ||
        wasmos_xfer_buffer_borrow(st.devmgr_ep, st.buffer_id, WASMOS_BUFFER_GRANT_READ) < 0) {
        (void)printf("[acpi-bus] descriptor buffer unavailable\n");
    } else if (load_rsdp(&st) != 0) {
        (void)printf("[acpi-bus] RSDP not found\n");
    } else {
        const acpi_platform_t platform = {
            .ctx = &st,
            .rsdp = platform_rsdp,
            .map = platform_map,
            .pci_read32 = platform_pci_read32,
            .pci_write = platform_pci_write,
            .io_read = platform_io_read,
            .io_write = platform_io_write,
            .now_ns = platform_now_ns,
            .stall_us = platform_stall_us,
            .sleep_ms = platform_sleep_ms,
            .publish = platform_publish,
        };
        (void)acpi_enumerate(&platform);
    }

    int32_t done_rc =
        wasmos_ipc_send(st.devmgr_ep, st.src_ep, DEVMGR_ACPI_SCAN_DONE, st.req_id, 0, 0, 0, 0);
    if (done_rc != 0) {
        (void)printf("[acpi-bus] scan end not sent: inventory send refused (%d)\n", (int)done_rc);
    }
    /* Resident from here on: nothing is served, and the process stays only so
     * the descriptor buffer outlives device-manager's reads of it. */
    for (;;) {
        (void)wasmos_ipc_select_one(st.src_ep);
    }
}
