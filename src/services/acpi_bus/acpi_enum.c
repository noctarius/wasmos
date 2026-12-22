/* acpi_enum.c - see acpi_enum.h.
 *
 * The ACPI namespace is loaded from the DSDT and every SSDT and evaluated with
 * uACPI (libs/uacpi, compiled with UACPI_REDUCED_HARDWARE): each device's _STA,
 * then _HID/_CID against the device table, then _CRS
 * (docs/architecture/16-device-manager-and-bus-enumeration.md, "AML Namespace
 * Evaluation"). The uacpi_kernel_* callbacks uACPI calls are implemented here
 * over the acpi_platform_t the caller supplies.
 *
 * uACPI's kernel API carries no context argument, so the platform of the
 * enumeration in progress lives in g_platform. acpi_enumerate() is not
 * reentrant and runs on one thread: that is what makes the lock, semaphore and
 * interrupt callbacks below sound as trivial implementations. */
#include "acpi_enum.h"

#include <stdint.h>
#include "stdio.h"
#include "stdlib.h"
#include "string.h"

#include <uacpi/acpi.h>
#include <uacpi/context.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

/* ---- Recognised device table -------------------------------------------- */

/* Maps a _HID or _CID onto the PCI-like class/subclass/prog_if the
 * device-manager rules match on. default_io: I/O window (DEFAULT_IO_PORTS
 * ports) to report when _CRS names none (0 = none); the PS/2 mouse shares the
 * i8042 with the keyboard and lists no ports of its own. */
typedef struct {
    const char* hid;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint16_t default_io;
} acpi_id_entry_t;

static const acpi_id_entry_t acpi_id_table[] = {
    {"PNP0501", 0x07, 0x00, 0x02, 0x0000},  /* 16550A serial                 */
    {"ARMH0011", 0x07, 0x00, 0x80, 0x0000}, /* Arm PL011 UART                */
    {"PNP0303", 0x09, 0x00, 0x00, 0x0000},  /* AT keyboard (i8042)           */
    {"PNP0F03", 0x09, 0x02, 0x00, 0x0060},  /* MS serial mouse               */
    {"PNP0F13", 0x09, 0x02, 0x00, 0x0060},  /* PS/2 mouse (i8042)            */
    {"PNP0700", 0x01, 0x02, 0x00, 0x0000},  /* floppy controller             */
    {"PNP0400", 0x07, 0x01, 0x00, 0x0000},  /* parallel port ECP             */
    {"PNP0401", 0x07, 0x01, 0x01, 0x0000},  /* parallel port EPP             */
    {"PNP0B00", 0x08, 0x03, 0x00, 0x0000},  /* CMOS RTC                      */
    {"PNP0C04", 0x0B, 0x80, 0x00, 0x0000},  /* FPU/coprocessor               */
    {"PNP0C02", 0x08, 0x80, 0x00, 0x0000},  /* motherboard resources         */
    {"QEMU0002", 0x08, 0x80, 0x01, 0x0000}, /* QEMU fw_cfg (ramfb lives here) */
};
#define ACPI_ID_TABLE_LEN (sizeof(acpi_id_table) / sizeof(acpi_id_table[0]))

/* Ports in a default_io window: the i8042's data (0x60) and command/status
 * (0x64) registers both fall inside it. */
#define DEFAULT_IO_PORTS 8u

static const acpi_id_entry_t* acpi_lookup(const char* hid) {
    for (uint32_t k = 0; k < ACPI_ID_TABLE_LEN; k++) {
        if (strcmp(acpi_id_table[k].hid, hid) == 0) {
            return &acpi_id_table[k];
        }
    }
    return NULL;
}

/* ---- Board devices the tables omit -------------------------------------- */

/* A device a known board has at a fixed address that its ACPI tables do not
 * describe. One is published, like a namespace device, when the DSDT's OEM ID
 * is `oem_id` and the firmware provides a table with signature `table` -- the
 * pair that tells the board apart from others by the same vendor. `hid` is not
 * an ACPI _HID: no _HID exists for the device, and the name is this table's,
 * for device-manager rules to match. */
typedef struct {
    const char* oem_id; /* 6 bytes, space-padded as in the SDT header */
    const char* table;  /* 4-byte signature that must also be present */
    const char* hid;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint64_t mmio;
    uint32_t length;
    uint32_t irq; /* GIC INTID */
} acpi_board_device_t;

static const acpi_board_device_t acpi_board_devices[] = {
    /* QEMU virt (aarch64): the PL031 at VIRT_RTC, 0x09010000, SPI 2 (INTID 34),
     * per the board's device tree (`arm,pl031`). Its DSDT lists no RTC, since
     * an ACPI guest is expected to use the UEFI GetTime runtime service, which
     * the firmware implements on this PL031. QEMU's x86 machines share the OEM
     * ID; the GTDT (Arm Generic Timer table) is what only the Arm board has. */
    {"BOCHS ", "GTDT", "PL031", 0x08, 0x03, 0x00, 0x09010000u, 0x1000u, 34u},
};
#define ACPI_BOARD_DEVICES_LEN (sizeof(acpi_board_devices) / sizeof(acpi_board_devices[0]))

/* ---- Platform state for the uACPI callbacks ------------------------------ */

static const acpi_platform_t* g_platform;
/* The RSDP as uACPI reads it: always the full revision-2 layout (36 bytes),
 * which it maps whatever the revision. An ACPI 1.0 RSDP is 20 bytes; the rest
 * of the copy is zero, which leaves the XSDT address empty, so uACPI takes
 * the RSDT. */
#define ACPI_RSDP_LAYOUT_LEN 36u
static uint64_t g_rsdp_phys;
static uint8_t g_rsdp[ACPI_RSDP_LAYOUT_LEN];

/* A work item uACPI scheduled and has not seen run. Work runs from
 * drain_work(), never inside the AML that scheduled it. */
typedef struct work_item {
    struct work_item* next;
    uacpi_work_handler handler;
    uacpi_handle ctx;
    int pending;
} work_item_t;

static work_item_t* g_work_head;
static work_item_t** g_work_tail = &g_work_head;

static void drain_work(void) {
    while (g_work_head) {
        work_item_t* w = g_work_head;
        g_work_head = w->next;
        if (!g_work_head) {
            g_work_tail = &g_work_head;
        }
        /* The handler may schedule this item again or free it, so everything
         * needed is taken out of it first (kernel_api.h). */
        uacpi_work_handler handler = w->handler;
        uacpi_handle ctx = w->ctx;
        w->pending = 0;
        w->next = NULL;
        handler(ctx);
    }
}

/* ---- uACPI kernel API ----------------------------------------------------- */

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr* out_rsdp_address) {
    *out_rsdp_address = (uacpi_phys_addr)g_rsdp_phys;
    return UACPI_STATUS_OK;
}

/* The RSDP is served from the bytes the kernel preserved: the memory at its
 * physical address may have been reclaimed (abi/hostcalls.yaml
 * `acpi_rsdp_phys`). Everything else is firmware table memory. uACPI writes
 * through a mapping only for a SystemMemory operation region. */
void* uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
    if (addr >= g_rsdp_phys && addr - g_rsdp_phys + len <= sizeof(g_rsdp)) {
        return g_rsdp + (addr - g_rsdp_phys);
    }
    const uint8_t* mapped = g_platform->map(g_platform->ctx, (uint64_t)addr, (uint32_t)len);
    /* uACPI tests for UACPI_MAP_FAILED, not NULL: a NULL passed through would
     * be taken for a mapping at address 0. */
    return mapped ? (void*)(uintptr_t)mapped : UACPI_MAP_FAILED;
}

/* Mappings last for the life of the platform. */
void uacpi_kernel_unmap(void* addr, uacpi_size len) {
    (void)addr;
    (void)len;
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char* msg) {
    (void)level;
    /* uACPI terminates every message with UACPI_END_OF_LOG_MSG ("\n"). */
    (void)printf("[acpi-bus] uacpi: %s", msg);
}

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle* out_handle) {
    uacpi_pci_address* dev = (uacpi_pci_address*)malloc(sizeof(*dev));
    if (!dev) {
        return UACPI_STATUS_OUT_OF_MEMORY;
    }
    *dev = address;
    *out_handle = dev;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle) {
    free(handle);
}

static uint32_t pci_bdf(const uacpi_pci_address* dev) {
    return ((uint32_t)dev->bus << 8) | ((uint32_t)dev->device << 3) | dev->function;
}

/* The platform moves whole dwords; a narrower read is sliced out of the
 * enclosing one. */
static uacpi_status pci_read(uacpi_handle handle, uacpi_size offset, uint32_t width,
                             uint32_t* out) {
    const uacpi_pci_address* dev = (const uacpi_pci_address*)handle;
    uint32_t dword = 0;
    if (offset > 0xFFu || (offset & (width - 1u)) != 0u ||
        g_platform->pci_read32(
            g_platform->ctx, dev->segment, pci_bdf(dev), (uint32_t)offset & ~3u, &dword) != 0) {
        return UACPI_STATUS_HARDWARE_TIMEOUT;
    }
    uint32_t shift = ((uint32_t)offset & 3u) * 8u;
    *out = width == 4u ? dword : (dword >> shift) & ((1u << (width * 8u)) - 1u);
    return UACPI_STATUS_OK;
}

/* A write keeps its width: rewriting the enclosing dword would replay the
 * other bytes, and a write-one-to-clear bit among them would be cleared. */
static uacpi_status pci_write(uacpi_handle handle, uacpi_size offset, uint32_t width,
                              uint32_t value) {
    const uacpi_pci_address* dev = (const uacpi_pci_address*)handle;
    if (offset > 0xFFu || (offset & (width - 1u)) != 0u ||
        g_platform->pci_write(
            g_platform->ctx, dev->segment, pci_bdf(dev), (uint32_t)offset, width, value) != 0) {
        return UACPI_STATUS_HARDWARE_TIMEOUT;
    }
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read8(uacpi_handle device, uacpi_size offset, uacpi_u8* value) {
    uint32_t v = 0;
    uacpi_status st = pci_read(device, offset, 1u, &v);
    *value = (uacpi_u8)v;
    return st;
}

uacpi_status uacpi_kernel_pci_read16(uacpi_handle device, uacpi_size offset, uacpi_u16* value) {
    uint32_t v = 0;
    uacpi_status st = pci_read(device, offset, 2u, &v);
    *value = (uacpi_u16)v;
    return st;
}

uacpi_status uacpi_kernel_pci_read32(uacpi_handle device, uacpi_size offset, uacpi_u32* value) {
    return pci_read(device, offset, 4u, value);
}

uacpi_status uacpi_kernel_pci_write8(uacpi_handle device, uacpi_size offset, uacpi_u8 value) {
    return pci_write(device, offset, 1u, value);
}

uacpi_status uacpi_kernel_pci_write16(uacpi_handle device, uacpi_size offset, uacpi_u16 value) {
    return pci_write(device, offset, 2u, value);
}

uacpi_status uacpi_kernel_pci_write32(uacpi_handle device, uacpi_size offset, uacpi_u32 value) {
    return pci_write(device, offset, 4u, value);
}

/* An I/O "mapping" is its base port: the platform authorises every access as
 * it is made (acpi.opregion, docs/architecture/10). */
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len, uacpi_handle* out_handle) {
    if (base > 0xFFFFu || len > 0x10000u - base) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    *out_handle = (uacpi_handle)(uintptr_t)(base + 1u); /* never UACPI_NULL */
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) {
    (void)handle;
}

static uint32_t io_port(uacpi_handle handle, uacpi_size offset) {
    return (uint32_t)((uintptr_t)handle - 1u + offset);
}

static uacpi_status io_read(uacpi_handle handle, uacpi_size offset, uint32_t width, uint32_t* out) {
    if (g_platform->io_read(g_platform->ctx, io_port(handle, offset), width, out) != 0) {
        return UACPI_STATUS_HARDWARE_TIMEOUT;
    }
    return UACPI_STATUS_OK;
}

static uacpi_status io_write(uacpi_handle handle, uacpi_size offset, uint32_t width,
                             uint32_t value) {
    if (g_platform->io_write(g_platform->ctx, io_port(handle, offset), width, value) != 0) {
        return UACPI_STATUS_HARDWARE_TIMEOUT;
    }
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read8(uacpi_handle h, uacpi_size offset, uacpi_u8* out_value) {
    uint32_t v = 0;
    uacpi_status st = io_read(h, offset, 1u, &v);
    *out_value = (uacpi_u8)v;
    return st;
}

uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size offset, uacpi_u16* out_value) {
    uint32_t v = 0;
    uacpi_status st = io_read(h, offset, 2u, &v);
    *out_value = (uacpi_u16)v;
    return st;
}

uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size offset, uacpi_u32* out_value) {
    return io_read(h, offset, 4u, out_value);
}

uacpi_status uacpi_kernel_io_write8(uacpi_handle h, uacpi_size offset, uacpi_u8 in_value) {
    return io_write(h, offset, 1u, in_value);
}

uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size offset, uacpi_u16 in_value) {
    return io_write(h, offset, 2u, in_value);
}

uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size offset, uacpi_u32 in_value) {
    return io_write(h, offset, 4u, in_value);
}

void* uacpi_kernel_alloc(uacpi_size size) {
    return malloc(size);
}

void uacpi_kernel_free(void* mem) {
    free(mem);
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
    return g_platform->now_ns(g_platform->ctx);
}

void uacpi_kernel_stall(uacpi_u8 usec) {
    g_platform->stall_us(g_platform->ctx, usec);
}

void uacpi_kernel_sleep(uacpi_u64 msec) {
    g_platform->sleep_ms(g_platform->ctx, msec);
}

/* A semaphore is its count of units. With one thread, a wait that finds no
 * unit can never be satisfied: nothing else runs to signal it. */
uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
    uint32_t* units = (uint32_t*)malloc(sizeof(*units));
    if (units) {
        *units = initial_units;
    }
    return units;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) {
    free(handle);
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout) {
    uint32_t* units = (uint32_t*)handle;
    if (*units > 0u) {
        (*units)--;
        return UACPI_STATUS_OK;
    }
    /* 0xFFFF waits forever, which here would never end. */
    return timeout == 0xFFFFu ? UACPI_STATUS_INTERNAL_ERROR : UACPI_STATUS_TIMEOUT;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
    uint32_t* units = (uint32_t*)handle;
    (*units)++;
}

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
    return (uacpi_thread_id)1;
}

/* Nothing interrupts acpi-bus's thread inside uACPI: no SCI is installed. */
uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
    return 0;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
    (void)state;
}

uacpi_handle uacpi_kernel_create_spinlock(void) {
    static uint8_t lock;
    return &lock; /* any non-NULL handle: a spinlock no other thread contends */
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) {
    (void)handle;
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
    (void)handle;
    return 0;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
    (void)handle;
    (void)flags;
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request* request) {
    if (request->type == UACPI_FIRMWARE_REQUEST_TYPE_FATAL) {
        (void)printf("[acpi-bus] firmware AML raised Fatal type=%u code=0x%X arg=0x%llX\n",
                     (unsigned)request->fatal.type,
                     (unsigned)request->fatal.code,
                     (unsigned long long)request->fatal.arg);
    }
    return UACPI_STATUS_OK;
}

uacpi_handle uacpi_kernel_create_work_item(void) {
    work_item_t* w = (work_item_t*)malloc(sizeof(*w));
    if (w) {
        memset(w, 0, sizeof(*w));
    }
    return w;
}

void uacpi_kernel_free_work_item(uacpi_handle handle) {
    free(handle);
}

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle work_item,
                                uacpi_work_handler handler, uacpi_handle ctx) {
    (void)type;
    work_item_t* w = (work_item_t*)work_item;
    w->handler = handler;
    w->ctx = ctx;
    w->pending = 1;
    w->next = NULL;
    *g_work_tail = w;
    g_work_tail = &w->next;
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    drain_work();
    return UACPI_STATUS_OK;
}

/* ---- Enumeration ---------------------------------------------------------- */

/* The console UART the firmware names in its SPCR table: the address space
 * (0 = memory, 1 = I/O) and base address of its register window. */
typedef struct {
    int present;
    uint8_t space;
    uint64_t address;
} acpi_console_t;

typedef struct {
    acpi_console_t console;
    uint32_t published;
    /* QEMU's virt lists 32 virtio-mmio slots under one _HID; an unknown _HID
     * is reported once, not once per device. */
    char last_unknown[WASMOS_ACPI_HID_MAX];
} enum_state_t;

/* Append one register window to the descriptor; windows past
 * WASMOS_REGION_LIMIT are dropped. */
static void add_window(wasmos_acpi_device_desc_t* desc, uint32_t kind, uint64_t base,
                       uint32_t length) {
    if (length == 0 || desc->window_count >= WASMOS_REGION_LIMIT) {
        return;
    }
    wasmos_region_grant_t* w = &desc->windows[desc->window_count++];
    w->kind = kind;
    w->length = length;
    w->base = base;
}

/* Every I/O Port, Fixed I/O Port and 32-bit (Fixed) Memory Range becomes a
 * register window, in resource order; the first IRQ or Extended Interrupt is
 * the device's interrupt. */
static uacpi_iteration_decision collect_resource(void* user, uacpi_resource* res) {
    wasmos_acpi_device_desc_t* desc = (wasmos_acpi_device_desc_t*)user;
    switch (res->type) {
    case UACPI_RESOURCE_TYPE_IO:
        add_window(desc, WASMOS_REGION_GRANT_IO, res->io.minimum, res->io.length);
        break;
    case UACPI_RESOURCE_TYPE_FIXED_IO:
        add_window(desc, WASMOS_REGION_GRANT_IO, res->fixed_io.address, res->fixed_io.length);
        break;
    case UACPI_RESOURCE_TYPE_MEMORY32:
        add_window(desc, WASMOS_REGION_GRANT_MMIO, res->memory32.minimum, res->memory32.length);
        break;
    case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
        add_window(desc,
                   WASMOS_REGION_GRANT_MMIO,
                   res->fixed_memory32.address,
                   res->fixed_memory32.length);
        break;
    case UACPI_RESOURCE_TYPE_IRQ:
        if (desc->irq == WASMOS_ACPI_NO_IRQ && res->irq.num_irqs > 0) {
            desc->irq = res->irq.irqs[0];
        }
        break;
    case UACPI_RESOURCE_TYPE_EXTENDED_IRQ:
        if (desc->irq == WASMOS_ACPI_NO_IRQ && res->extended_irq.num_irqs > 0) {
            desc->irq = res->extended_irq.irqs[0];
        }
        break;
    default:
        break;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static void log_node(const char* what, uacpi_namespace_node* node, uacpi_status st) {
    const uacpi_char* path = uacpi_namespace_node_generate_absolute_path(node);
    (void)printf("[acpi-bus] %s %s: %s\n", path ? path : "?", what, uacpi_status_to_string(st));
    uacpi_free_absolute_path(path);
}

/* The device-table entry for the device's _HID, else its first _CID that has
 * one; *hid receives the id that matched. NULL when none does, after logging
 * the _HID once per run of identical ids. */
static const acpi_id_entry_t* identify(uacpi_namespace_node* node, enum_state_t* es,
                                       char hid[WASMOS_ACPI_HID_MAX]) {
    const acpi_id_entry_t* entry = NULL;
    uacpi_id_string* id = NULL;
    char unknown[WASMOS_ACPI_HID_MAX] = {0};
    if (uacpi_eval_hid(node, &id) == UACPI_STATUS_OK && id) {
        entry = acpi_lookup(id->value);
        str_copy(entry ? hid : unknown, WASMOS_ACPI_HID_MAX, id->value);
        uacpi_free_id_string(id);
    }
    if (!entry) {
        uacpi_pnp_id_list* cids = NULL;
        if (uacpi_eval_cid(node, &cids) == UACPI_STATUS_OK && cids) {
            for (uint32_t i = 0; i < cids->num_ids && !entry; i++) {
                entry = acpi_lookup(cids->ids[i].value);
                if (entry) {
                    str_copy(hid, WASMOS_ACPI_HID_MAX, cids->ids[i].value);
                }
            }
            uacpi_free_pnp_id_list(cids);
        }
    }
    if (!entry && unknown[0] && strcmp(unknown, es->last_unknown) != 0) {
        (void)printf("[acpi-bus] unknown %s, skipping\n", unknown);
        str_copy(es->last_unknown, sizeof(es->last_unknown), unknown);
    }
    return entry;
}

static void publish(enum_state_t* es, const wasmos_acpi_device_desc_t* desc) {
    if (g_platform->publish(g_platform->ctx, desc) == 0) {
        es->published++;
    }
}

/* _STA bits (ACPI 6.5 §6.3.7). */
#define ACPI_STA_PRESENT 0x01u
#define ACPI_STA_FUNCTIONING 0x08u

static uacpi_iteration_decision visit_device(void* user, uacpi_namespace_node* node,
                                             uacpi_u32 depth) {
    (void)depth;
    enum_state_t* es = (enum_state_t*)user;
    uacpi_u32 sta = 0;
    uacpi_status st = uacpi_eval_sta(node, &sta);
    if (st != UACPI_STATUS_OK) {
        log_node("_STA", node, st);
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    if ((sta & (ACPI_STA_PRESENT | ACPI_STA_FUNCTIONING)) == 0u) {
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    if ((sta & ACPI_STA_PRESENT) == 0u) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }

    char hid[WASMOS_ACPI_HID_MAX] = {0};
    const acpi_id_entry_t* entry = identify(node, es, hid);
    if (!entry) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }

    wasmos_acpi_device_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_ACPI_DEVICE_DESC_VERSION;
    desc.class_code = entry->class_code;
    desc.subclass = entry->subclass;
    desc.prog_if = entry->prog_if;
    desc.irq = WASMOS_ACPI_NO_IRQ;
    str_copy(desc.hid, sizeof(desc.hid), hid);
    /* The namespace path is the record's identity (43-device-lifecycle.md): one
     * that is unknown or does not fit names no place, so the device is not
     * published rather than published under a truncated name. */
    const uacpi_char* path = uacpi_namespace_node_generate_absolute_path(node);
    size_t path_len = path ? strlen(path) : 0u;
    if (path_len == 0u || path_len >= sizeof(desc.path)) {
        (void)printf("[acpi-bus] %s %s: namespace path does not fit; not published\n",
                     path ? path : "?",
                     hid);
        uacpi_free_absolute_path(path);
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    str_copy(desc.path, sizeof(desc.path), path);
    uacpi_free_absolute_path(path);

    uacpi_resources* res = NULL;
    st = uacpi_get_current_resources(node, &res);
    if (st == UACPI_STATUS_OK) {
        (void)uacpi_for_each_resource(res, collect_resource, &desc);
        uacpi_free_resources(res);
    } else if (st != UACPI_STATUS_NOT_FOUND) {
        log_node("_CRS", node, st);
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    if (desc.window_count == 0 && entry->default_io != 0) {
        add_window(&desc, WASMOS_REGION_GRANT_IO, entry->default_io, DEFAULT_IO_PORTS);
    }
    if (desc.window_count == 0) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    if (es->console.present) {
        desc.flags |= WASMOS_ACPI_DEVICE_CONSOLE_KNOWN;
    }
    for (uint32_t w = 0; es->console.present && w < desc.window_count; w++) {
        uint32_t want = es->console.space == 0 ? WASMOS_REGION_GRANT_MMIO : WASMOS_REGION_GRANT_IO;
        if (desc.windows[w].kind == want && desc.windows[w].base == es->console.address) {
            desc.flags |= WASMOS_ACPI_DEVICE_CONSOLE;
        }
    }
    publish(es, &desc);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/* SPCR: the console's Generic Address Structure at offset 40 -- address space
 * at +0, 64-bit address at +4. */
static void find_console(acpi_console_t* console) {
    uacpi_table tbl;
    if (uacpi_table_find_by_signature("SPCR", &tbl) != UACPI_STATUS_OK) {
        return;
    }
    if (tbl.hdr->length >= 52u) {
        const uint8_t* gas = (const uint8_t*)tbl.ptr + 40u;
        console->present = 1;
        console->space = gas[0];
        __builtin_memcpy(&console->address, gas + 4, 8u);
    }
    (void)uacpi_table_unref(&tbl);
}

/* The DSDT uACPI mapped (through the platform's map, phys_map in acpi-bus),
 * by size: tests/test_phys_map.py reads this line as the evidence that
 * acpi-bus mapped a firmware table at boot. */
static void log_dsdt(void) {
    uacpi_table dsdt;
    if (uacpi_table_find_by_signature("DSDT", &dsdt) != UACPI_STATUS_OK) {
        (void)printf("[acpi-bus] no DSDT\n");
        return;
    }
    (void)printf("[acpi-bus] DSDT %u bytes\n", (unsigned)dsdt.hdr->length);
    (void)uacpi_table_unref(&dsdt);
}

/* Publish every board device whose board the tables identify. */
static void publish_board_devices(enum_state_t* es) {
    uacpi_table dsdt;
    if (uacpi_table_find_by_signature("DSDT", &dsdt) != UACPI_STATUS_OK) {
        return;
    }
    for (uint32_t i = 0; i < ACPI_BOARD_DEVICES_LEN; i++) {
        const acpi_board_device_t* board = &acpi_board_devices[i];
        uacpi_table marker;
        if (memcmp(dsdt.hdr->oemid, board->oem_id, 6u) != 0 ||
            uacpi_table_find_by_signature(board->table, &marker) != UACPI_STATUS_OK) {
            continue;
        }
        (void)uacpi_table_unref(&marker);
        wasmos_acpi_device_desc_t desc;
        memset(&desc, 0, sizeof(desc));
        desc.version = WASMOS_ACPI_DEVICE_DESC_VERSION;
        desc.class_code = board->class_code;
        desc.subclass = board->subclass;
        desc.prog_if = board->prog_if;
        desc.irq = board->irq;
        str_copy(desc.hid, sizeof(desc.hid), board->hid);
        /* A board device has no namespace node; its path is
         * "board:<HID>@<MMIO base>", which no namespace path (always rooted
         * at '\\') can equal (docs/architecture/43-device-lifecycle.md). */
        (void)snprintf(desc.path,
                       sizeof(desc.path),
                       "board:%s@%08llx",
                       board->hid,
                       (unsigned long long)board->mmio);
        add_window(&desc, WASMOS_REGION_GRANT_MMIO, board->mmio, board->length);
        publish(es, &desc);
    }
    (void)uacpi_table_unref(&dsdt);
}

uint32_t acpi_enumerate(const acpi_platform_t* platform) {
    enum_state_t es;
    memset(&es, 0, sizeof(es));
    /* A previous enumeration's namespace and tables are dropped first; acpi-bus
     * enumerates once, the host tests once per case. */
    uacpi_state_reset();
    g_work_head = NULL;
    g_work_tail = &g_work_head;
    g_platform = platform;
    const uint8_t* rsdp_bytes = NULL;
    uint32_t rsdp_len = 0;
    if (platform->rsdp(platform->ctx, &g_rsdp_phys, &rsdp_bytes, &rsdp_len) != 0 ||
        rsdp_len < 20u) {
        (void)printf("[acpi-bus] RSDP not found\n");
        return 0;
    }
    memset(g_rsdp, 0, sizeof(g_rsdp));
    memcpy(g_rsdp, rsdp_bytes, rsdp_len < sizeof(g_rsdp) ? rsdp_len : sizeof(g_rsdp));

    uacpi_context_set_log_level(UACPI_LOG_WARN);
    uacpi_status st = uacpi_initialize(0);
    if (st != UACPI_STATUS_OK) {
        (void)printf("[acpi-bus] uACPI initialisation failed: %s\n", uacpi_status_to_string(st));
        return 0;
    }
    find_console(&es.console);
    log_dsdt();

    st = uacpi_namespace_load();
    if (st != UACPI_STATUS_OK) {
        (void)printf("[acpi-bus] namespace load failed: %s\n", uacpi_status_to_string(st));
        return 0;
    }
    st = uacpi_namespace_initialize();
    if (st != UACPI_STATUS_OK) {
        /* _INI/_REG failures are logged by uACPI per method; the namespace is
         * still walked, and each device stands or falls by its own methods. */
        (void)printf("[acpi-bus] namespace initialisation: %s\n", uacpi_status_to_string(st));
    }
    drain_work();

    (void)uacpi_namespace_for_each_child(uacpi_namespace_root(),
                                         visit_device,
                                         UACPI_NULL,
                                         UACPI_OBJECT_DEVICE_BIT,
                                         UACPI_MAX_DEPTH_ANY,
                                         &es);
    drain_work();
    publish_board_devices(&es);
    return es.published;
}
