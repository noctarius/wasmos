/* device_manager_sysfs.c - device-manager's /sys/devices subtree. Contract in
 * device_manager_sysfs.h; layout and protocol in
 * docs/architecture/40-sysfs.md. */
#include "device_manager_sysfs.h"

#include "device_manager_records.h"

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"

/* A token names a node by what it shows, never by where it sits in sysfs:
 *
 *   bits 56..63  group: GROUP_DIR (the four fixed directories), GROUP_DEVICE
 *                (PCI functions and ACPI devices), GROUP_BLOCK, GROUP_VOLUME
 *   bits  8..39  the record's generation (device_manager_records.h); the
 *                directory number for GROUP_DIR
 *   bits  0..7   the attribute; 0 is the record's directory
 *
 * A generation is never reused, so a token of a record that was dropped
 * renders "node gone", never the record that took its identity (doc 43,
 * "sysfs"). */
#define GROUP_DIR 1u
#define GROUP_DEVICE 2u
#define GROUP_BLOCK 3u
#define GROUP_VOLUME 4u

#define DIR_PCI 1u
#define DIR_ACPI 2u
#define DIR_BLOCK 3u
#define DIR_VOLUME 4u

static uint64_t make_token(uint32_t group, uint32_t gen, uint32_t attr) {
    return ((uint64_t)group << 56) | ((uint64_t)gen << 8) | (uint64_t)(attr & 0xFFu);
}

static uint64_t dir_token(uint32_t dir) {
    return make_token(GROUP_DIR, dir, 0);
}

/* Attributes, numbered from 1 within each group (40-sysfs.md, "Layout"). */
enum { PCI_VENDOR = 1, PCI_DEVICE, PCI_CLASS, PCI_SUBCLASS, PCI_PROG_IF, PCI_IRQ, PCI_BARS };
static const char* const k_pci_attrs[] = {
    0, "vendor", "device", "class", "subclass", "prog_if", "irq", "bars"};
enum { ACPI_HID = 1, ACPI_CLASS, ACPI_IRQ, ACPI_WINDOWS };
static const char* const k_acpi_attrs[] = {0, "hid", "class", "irq", "windows"};
enum { BLOCK_SIZE = 1, BLOCK_BLOCK_SIZE, BLOCK_PARTITION, BLOCK_FSTYPE, BLOCK_LABEL };
static const char* const k_block_attrs[] = {
    0, "size", "block_size", "partition", "fstype", "label"};
enum { VOLUME_SIZE = 1, VOLUME_FSTYPE, VOLUME_LABEL, VOLUME_UUID };
static const char* const k_volume_attrs[] = {0, "size", "fstype", "label", "uuid"};
#define ATTR_COUNT(table) ((uint32_t)(sizeof(table) / sizeof((table)[0])) - 1u)

static int32_t g_sysfs_endpoint = -1;
static wasmos_sys_event_loop_t g_sysfs_loop;
static wasmos_sys_sysfs_owner_t g_sysfs_owner;

static void sysfs_log(const char* text) {
    (void)wasmos_console_write(addr_cast(int32_t, text), (int32_t)strlen(text));
}

/* The value of a filesystem type as the rules language spells it. */
static const char* fs_type_name(uint32_t fs_type) {
    switch (fs_type) {
    case FS_TYPE_FAT:
        return "fat";
    case FS_TYPE_WFS:
        return "wfs";
    default:
        return "unknown";
    }
}

/* A record name is one path component: refused when empty, "." or "..", or
 * holding a '/'. */
static int name_usable(const char* name) {
    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return 0;
    }
    return strchr(name, '/') == 0;
}

/* The token group a record's nodes are in. */
static uint32_t group_of(const dm_record_t* record) {
    switch (record->kind) {
    case DEVMGR_RECORD_KIND_PCI:
    case DEVMGR_RECORD_KIND_ACPI:
        return GROUP_DEVICE;
    case DEVMGR_RECORD_KIND_BLOCK:
        return GROUP_BLOCK;
    case DEVMGR_RECORD_KIND_VOLUME:
        return GROUP_VOLUME;
    default:
        return 0;
    }
}

/* Register one record's directory under `dir` and its attributes in it. */
static void add_node(uint64_t dir, uint32_t group, uint32_t gen, const char* name,
                     const char* const* attrs, uint32_t attr_count) {
    uint64_t self = make_token(group, gen, 0);
    if (!name_usable(name) ||
        wasmos_sys_sysfs_owner_add(&g_sysfs_owner, dir, self, SYSFS_NODE_DIR, name, 0) != 0) {
        return;
    }
    for (uint32_t a = 1; a <= attr_count; ++a) {
        (void)wasmos_sys_sysfs_owner_add(
            &g_sysfs_owner, self, make_token(group, gen, a), SYSFS_NODE_LEAF, attrs[a], 0);
    }
}

/* A record's directory, named as doc 40 "Stable names" says: a PCI function by
 * `SSSS:BB:DD.F`, an ACPI device by `<HID>.<ordinal>` (dm_record_t.acpi_ordinal),
 * a block device or volume by its canonical id. */
static void add_record(const dm_record_t* record) {
    const uint32_t gen = dm_record_generation(record);
    char name[WASMOS_ACPI_HID_MAX + 16];
    switch (record->kind) {
    case DEVMGR_RECORD_KIND_ACPI: {
        const pci_device_record_t* rec = &record->u.dev;
        (void)snprintf(name,
                       sizeof(name),
                       "%s.%u",
                       rec->hid[0] ? rec->hid : "acpi",
                       (unsigned)record->acpi_ordinal);
        add_node(
            dir_token(DIR_ACPI), GROUP_DEVICE, gen, name, k_acpi_attrs, ATTR_COUNT(k_acpi_attrs));
        return;
    }
    case DEVMGR_RECORD_KIND_PCI: {
        const pci_device_record_t* rec = &record->u.dev;
        /* Segment 0: pci-bus enumerates the one segment its ECAM window covers. */
        (void)snprintf(name,
                       sizeof(name),
                       "0000:%02x:%02x.%u",
                       (unsigned)rec->bus,
                       (unsigned)rec->device,
                       (unsigned)rec->function);
        add_node(dir_token(DIR_PCI), GROUP_DEVICE, gen, name, k_pci_attrs, ATTR_COUNT(k_pci_attrs));
        return;
    }
    case DEVMGR_RECORD_KIND_BLOCK:
        add_node(dir_token(DIR_BLOCK),
                 GROUP_BLOCK,
                 gen,
                 record->u.block.desc.canonical_id,
                 k_block_attrs,
                 ATTR_COUNT(k_block_attrs));
        return;
    case DEVMGR_RECORD_KIND_VOLUME:
        add_node(dir_token(DIR_VOLUME),
                 GROUP_VOLUME,
                 gen,
                 record->u.volume.desc.canonical_id,
                 k_volume_attrs,
                 ATTR_COUNT(k_volume_attrs));
        return;
    default:
        return;
    }
}

/* The whole subtree, from the tables: run for every sysfs that appears. */
static void on_replay(void* user, wasmos_sys_sysfs_owner_t* owner) {
    (void)user;
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, dir_token(DIR_PCI), SYSFS_NODE_DIR, "devices/pci", 0);
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, dir_token(DIR_ACPI), SYSFS_NODE_DIR, "devices/acpi", 0);
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, dir_token(DIR_BLOCK), SYSFS_NODE_DIR, "devices/block", 0);
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, dir_token(DIR_VOLUME), SYSFS_NODE_DIR, "devices/volume", 0);
    const uint32_t kinds = DEVMGR_RECORD_KIND_PCI | DEVMGR_RECORD_KIND_ACPI |
                           DEVMGR_RECORD_KIND_BLOCK | DEVMGR_RECORD_KIND_VOLUME;
    for (dm_record_t* record = dm_record_next(kinds, 0u); record;
         record = dm_record_next(kinds, dm_record_generation(record))) {
        add_record(record);
    }
}

static void on_refused(void* user, int32_t status, int32_t index) {
    char line[128];
    (void)user;
    (void)snprintf(line,
                   sizeof(line),
                   "[device-manager] sysfs did not apply a request: %s at entry %d\n",
                   wasmos_error_code_name((wasmos_error_code_t)status),
                   (int)index);
    sysfs_log(line);
}

/* "<n>: <io|mem32|mem64> 0x<base> 0x<size>[ prefetchable]" per decoded region. */
static int32_t render_bars(const wasmos_pci_bar_t* bars, uint32_t count, char* out, uint32_t cap) {
    uint32_t len = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const wasmos_pci_bar_t* b = &bars[i];
        const char* kind = b->kind == WASMOS_PCI_BAR_IO      ? "io"
                           : b->kind == WASMOS_PCI_BAR_MEM32 ? "mem32"
                           : b->kind == WASMOS_PCI_BAR_MEM64 ? "mem64"
                                                             : 0;
        if (!kind) {
            continue;
        }
        int n = snprintf(out + len,
                         cap - len,
                         "%u: %s 0x%llx 0x%llx%s\n",
                         (unsigned)i,
                         kind,
                         (unsigned long long)b->base,
                         (unsigned long long)b->size,
                         b->prefetchable ? " prefetchable" : "");
        if (n < 0 || (uint32_t)n >= cap - len) {
            return WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
        len += (uint32_t)n;
    }
    return (int32_t)len;
}

static int32_t render_irq(uint32_t irq, char* out, uint32_t cap) {
    return irq == DM_IRQ_HINT_NONE ? snprintf(out, cap, "none\n")
                                   : snprintf(out, cap, "%u\n", (unsigned)irq);
}

static int32_t render_device(const dm_record_t* record, uint32_t attr, char* out, uint32_t cap) {
    const pci_device_record_t* rec = &record->u.dev;
    if (record->kind == DEVMGR_RECORD_KIND_ACPI) {
        switch (attr) {
        case ACPI_HID:
            return snprintf(out, cap, "%s\n", rec->hid);
        case ACPI_CLASS:
            return snprintf(out, cap, "0x%02x\n", (unsigned)rec->class_code);
        case ACPI_IRQ:
            return render_irq(rec->irq_hint, out, cap);
        case ACPI_WINDOWS:
            return render_bars(rec->bars, WASMOS_PCI_BAR_COUNT, out, cap);
        default:
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
    }
    switch (attr) {
    case PCI_VENDOR:
        return snprintf(out, cap, "0x%04x\n", (unsigned)rec->vendor_id);
    case PCI_DEVICE:
        return snprintf(out, cap, "0x%04x\n", (unsigned)rec->device_id);
    case PCI_CLASS:
        return snprintf(out, cap, "0x%02x\n", (unsigned)rec->class_code);
    case PCI_SUBCLASS:
        return snprintf(out, cap, "0x%02x\n", (unsigned)rec->subclass);
    case PCI_PROG_IF:
        return snprintf(out, cap, "0x%02x\n", (unsigned)rec->prog_if);
    case PCI_IRQ:
        return render_irq(rec->irq_hint, out, cap);
    case PCI_BARS:
        return render_bars(rec->bars, WASMOS_PCI_BAR_COUNT, out, cap);
    default:
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
}

static int32_t render_block(const block_device_record_t* rec, uint32_t attr, char* out,
                            uint32_t cap) {
    const wasmos_block_descriptor_t* d = &rec->desc;
    switch (attr) {
    case BLOCK_SIZE:
        return snprintf(
            out, cap, "%llu\n", (unsigned long long)(d->lba_count * (uint64_t)d->sector_bytes));
    case BLOCK_BLOCK_SIZE:
        return snprintf(out, cap, "%u\n", (unsigned)d->sector_bytes);
    case BLOCK_PARTITION:
        return snprintf(out, cap, "%u\n", (unsigned)d->partition);
    case BLOCK_FSTYPE:
        return snprintf(out, cap, "%s\n", fs_type_name(d->fs_type));
    case BLOCK_LABEL:
        return snprintf(out, cap, "%s\n", d->label);
    default:
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
}

static int32_t render_volume(const volume_record_t* rec, uint32_t attr, char* out, uint32_t cap) {
    const wasmos_volume_descriptor_t* d = &rec->desc;
    switch (attr) {
    case VOLUME_SIZE:
        return snprintf(
            out, cap, "%llu\n", (unsigned long long)(d->lba_count * (uint64_t)d->sector_bytes));
    case VOLUME_FSTYPE:
        return snprintf(out, cap, "%s\n", fs_type_name(d->fs_type));
    case VOLUME_LABEL:
        return snprintf(
            out, cap, "%s\n", (d->flags & VOLUME_DESCRIPTOR_FLAG_HAS_LABEL) != 0u ? d->label : "");
    case VOLUME_UUID: {
        uint32_t len = 0;
        uint32_t n =
            d->uuid_len < VOLUME_DESCRIPTOR_UUID_MAX ? d->uuid_len : VOLUME_DESCRIPTOR_UUID_MAX;
        if (cap < 2u * n + 2u) {
            return WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
        for (uint32_t i = 0; i < n; ++i) {
            len += (uint32_t)snprintf(out + len, cap - len, "%02x", (unsigned)d->uuid[i]);
        }
        out[len++] = '\n';
        return (int32_t)len;
    }
    default:
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
}

/* A render clamps snprintf's would-be length to what was written: a value
 * that does not fit is refused rather than cut. */
static int32_t clamp_render(int32_t n, uint32_t cap) {
    if (n < 0) {
        return n;
    }
    return (uint32_t)n < cap ? n : WASMOS_ERR_SYSFS_BAD_REQUEST;
}

int32_t dm_sysfs_render(uint64_t token, char* out, uint32_t cap) {
    uint32_t group = (uint32_t)(token >> 56);
    uint32_t gen = (uint32_t)(token >> 8);
    uint32_t attr = (uint32_t)token & 0xFFu;
    const dm_record_t* record = dm_record_get(gen);
    if (attr == 0u || !record || group_of(record) != group) {
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
    switch (group) {
    case GROUP_DEVICE:
        return clamp_render(render_device(record, attr, out, cap), cap);
    case GROUP_BLOCK:
        return clamp_render(render_block(&record->u.block, attr, out, cap), cap);
    case GROUP_VOLUME:
        return clamp_render(render_volume(&record->u.volume, attr, out, cap), cap);
    default:
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
}

uint64_t dm_sysfs_token(const dm_record_t* record, uint32_t attr) {
    return make_token(group_of(record), dm_record_generation(record), attr);
}

static int32_t on_render(void* user, uint64_t token, char* out, uint32_t cap) {
    (void)user;
    return dm_sysfs_render(token, out, cap);
}

void dm_sysfs_init(int32_t proc_endpoint, const int32_t* select_ids, uint32_t count) {
    g_sysfs_endpoint = wasmos_ipc_create_endpoint();
    if (g_sysfs_endpoint < 0) {
        sysfs_log("[device-manager] sysfs endpoint create failed\n");
        return;
    }
    /* The loop is pumped by dm_sysfs_poll from device-manager's own waits, so
     * the select set its init makes is not needed. */
    wasmos_sys_event_loop_init(&g_sysfs_loop, g_sysfs_endpoint, 0xE500);
    if (g_sysfs_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_sysfs_loop.select_id);
        g_sysfs_loop.select_id = -1;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (select_ids[i] >= 0 && wasmos_ipc_select_add(select_ids[i], g_sysfs_endpoint) != 0) {
            sysfs_log("[device-manager] sysfs endpoint select add failed\n");
        }
    }
    if (wasmos_sys_sysfs_owner_init(
            &g_sysfs_owner, &g_sysfs_loop, proc_endpoint, on_render, on_replay, on_refused, 0) !=
        0) {
        sysfs_log("[device-manager] sysfs owner init failed; /sys/devices stays empty\n");
        g_sysfs_endpoint = -1;
    }
}

int32_t dm_sysfs_endpoint(void) {
    return g_sysfs_endpoint;
}

void dm_sysfs_poll(void) {
    if (g_sysfs_endpoint >= 0) {
        (void)wasmos_sys_event_loop_poll(&g_sysfs_loop, 16);
    }
}

void dm_sysfs_publish(const dm_record_t* record) {
    if (g_sysfs_endpoint >= 0 && record) {
        add_record(record);
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
}

void dm_sysfs_retire(const dm_record_t* record) {
    if (g_sysfs_endpoint >= 0 && record && group_of(record) != 0u) {
        (void)wasmos_sys_sysfs_owner_unregister(&g_sysfs_owner, dm_sysfs_token(record, 0));
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
}
