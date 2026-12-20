/* device_manager_sysfs.c - device-manager's /sys/devices subtree. Contract in
 * device_manager_sysfs.h; layout and protocol in
 * docs/architecture/40-sysfs.md. */
#include "device_manager_sysfs.h"

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"

/* A token names a node by what it shows, never by where it sits in sysfs:
 *
 *   bits 56..63  group: GROUP_DIR (the four fixed directories), GROUP_DEVICE
 *                (registry: PCI functions and ACPI devices), GROUP_BLOCK,
 *                GROUP_VOLUME
 *   bits 24..47  the slot's generation (block and volume; 0 otherwise)
 *   bits  8..23  the record's slot in its table
 *   bits  0..7   the attribute; 0 is the record's directory
 *
 * A retired block or volume slot starts a new generation, so a token of the
 * record that left it renders "node gone" rather than the record that
 * reuses it. */
#define GROUP_DIR 1u
#define GROUP_DEVICE 2u
#define GROUP_BLOCK 3u
#define GROUP_VOLUME 4u

#define DIR_PCI 1u
#define DIR_ACPI 2u
#define DIR_BLOCK 3u
#define DIR_VOLUME 4u

static uint64_t make_token(uint32_t group, uint32_t gen, uint32_t slot, uint32_t attr) {
    return ((uint64_t)group << 56) | ((uint64_t)(gen & 0xFFFFFFu) << 24) |
           ((uint64_t)(slot & 0xFFFFu) << 8) | (uint64_t)(attr & 0xFFu);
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

static const device_manager_state_t* g_sysfs_dm;
static int32_t g_sysfs_endpoint = -1;
static wasmos_sys_event_loop_t g_sysfs_loop;
static wasmos_sys_sysfs_owner_t g_sysfs_owner;
static uint32_t g_block_gen[BLOCK_REGISTRY_CAP];
static uint32_t g_volume_gen[VOLUME_REGISTRY_CAP];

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

static int is_acpi(const pci_device_record_t* rec) {
    return rec->bus == 0xFFu;
}

/* An ACPI device's name: its _HID and its ordinal among the devices of that
 * _HID, in the order acpi-bus published them ("PNP0501.0"). */
static void acpi_name(uint32_t slot, char* out, uint32_t cap) {
    const pci_device_record_t* rec = &g_sysfs_dm->registry[slot];
    uint32_t ordinal = 0;
    for (uint32_t i = 0; i < slot; ++i) {
        const pci_device_record_t* other = &g_sysfs_dm->registry[i];
        if (is_acpi(other) && strcmp(other->hid, rec->hid) == 0) {
            ordinal++;
        }
    }
    (void)snprintf(out, cap, "%s.%u", rec->hid[0] ? rec->hid : "acpi", (unsigned)ordinal);
}

/* Register one record's directory under `dir` and its attributes in it. */
static void add_record(uint64_t dir, uint32_t group, uint32_t gen, uint32_t slot, const char* name,
                       const char* const* attrs, uint32_t attr_count) {
    uint64_t self = make_token(group, gen, slot, 0);
    if (!name_usable(name) ||
        wasmos_sys_sysfs_owner_add(&g_sysfs_owner, dir, self, SYSFS_NODE_DIR, name, 0) != 0) {
        return;
    }
    for (uint32_t a = 1; a <= attr_count; ++a) {
        (void)wasmos_sys_sysfs_owner_add(
            &g_sysfs_owner, self, make_token(group, gen, slot, a), SYSFS_NODE_LEAF, attrs[a], 0);
    }
}

static void add_device(uint32_t slot) {
    const pci_device_record_t* rec = &g_sysfs_dm->registry[slot];
    char name[WASMOS_ACPI_HID_MAX + 16];
    if (is_acpi(rec)) {
        acpi_name(slot, name, sizeof(name));
        add_record(make_token(GROUP_DIR, 0, 0, DIR_ACPI),
                   GROUP_DEVICE,
                   0,
                   slot,
                   name,
                   k_acpi_attrs,
                   ATTR_COUNT(k_acpi_attrs));
        return;
    }
    /* Segment 0: pci-bus enumerates the one segment its ECAM window covers. */
    (void)snprintf(name,
                   sizeof(name),
                   "0000:%02x:%02x.%u",
                   (unsigned)rec->bus,
                   (unsigned)rec->device,
                   (unsigned)rec->function);
    add_record(make_token(GROUP_DIR, 0, 0, DIR_PCI),
               GROUP_DEVICE,
               0,
               slot,
               name,
               k_pci_attrs,
               ATTR_COUNT(k_pci_attrs));
}

static void add_block(uint32_t slot) {
    const block_device_record_t* rec = &g_sysfs_dm->block_registry[slot];
    if (rec->in_use) {
        add_record(make_token(GROUP_DIR, 0, 0, DIR_BLOCK),
                   GROUP_BLOCK,
                   g_block_gen[slot],
                   slot,
                   rec->desc.canonical_id,
                   k_block_attrs,
                   ATTR_COUNT(k_block_attrs));
    }
}

static void add_volume(uint32_t slot) {
    const volume_record_t* rec = &g_sysfs_dm->volume_registry[slot];
    if (rec->in_use) {
        add_record(make_token(GROUP_DIR, 0, 0, DIR_VOLUME),
                   GROUP_VOLUME,
                   g_volume_gen[slot],
                   slot,
                   rec->desc.canonical_id,
                   k_volume_attrs,
                   ATTR_COUNT(k_volume_attrs));
    }
}

/* The whole subtree, from the tables: run for every sysfs that appears. */
static void on_replay(void* user, wasmos_sys_sysfs_owner_t* owner) {
    (void)user;
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, make_token(GROUP_DIR, 0, 0, DIR_PCI), SYSFS_NODE_DIR, "devices/pci", 0);
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, make_token(GROUP_DIR, 0, 0, DIR_ACPI), SYSFS_NODE_DIR, "devices/acpi", 0);
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, make_token(GROUP_DIR, 0, 0, DIR_BLOCK), SYSFS_NODE_DIR, "devices/block", 0);
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, make_token(GROUP_DIR, 0, 0, DIR_VOLUME), SYSFS_NODE_DIR, "devices/volume", 0);
    for (uint32_t i = 0; i < g_sysfs_dm->registry_count; ++i) {
        add_device(i);
    }
    for (uint32_t i = 0; i < g_sysfs_dm->block_registry_count; ++i) {
        add_block(i);
    }
    for (uint32_t i = 0; i < g_sysfs_dm->volume_registry_count; ++i) {
        add_volume(i);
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

static int32_t render_device(uint32_t slot, uint32_t attr, char* out, uint32_t cap) {
    const pci_device_record_t* rec = &g_sysfs_dm->registry[slot];
    if (is_acpi(rec)) {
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

static int32_t on_render(void* user, uint64_t token, char* out, uint32_t cap) {
    uint32_t group = (uint32_t)(token >> 56);
    uint32_t gen = (uint32_t)(token >> 24) & 0xFFFFFFu;
    uint32_t slot = (uint32_t)(token >> 8) & 0xFFFFu;
    uint32_t attr = (uint32_t)token & 0xFFu;
    (void)user;
    if (attr == 0u) {
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
    if (group == GROUP_DEVICE && slot < g_sysfs_dm->registry_count) {
        return clamp_render(render_device(slot, attr, out, cap), cap);
    }
    if (group == GROUP_BLOCK && slot < g_sysfs_dm->block_registry_count &&
        g_sysfs_dm->block_registry[slot].in_use && gen == (g_block_gen[slot] & 0xFFFFFFu)) {
        return clamp_render(render_block(&g_sysfs_dm->block_registry[slot], attr, out, cap), cap);
    }
    if (group == GROUP_VOLUME && slot < g_sysfs_dm->volume_registry_count &&
        g_sysfs_dm->volume_registry[slot].in_use && gen == (g_volume_gen[slot] & 0xFFFFFFu)) {
        return clamp_render(render_volume(&g_sysfs_dm->volume_registry[slot], attr, out, cap), cap);
    }
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

void dm_sysfs_init(const device_manager_state_t* dm, int32_t proc_endpoint,
                   const int32_t* select_ids, uint32_t count) {
    g_sysfs_dm = dm;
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

void dm_sysfs_publish_device(uint32_t slot) {
    if (g_sysfs_endpoint >= 0 && slot < g_sysfs_dm->registry_count) {
        add_device(slot);
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
}

void dm_sysfs_publish_block(uint32_t slot) {
    if (g_sysfs_endpoint >= 0 && slot < g_sysfs_dm->block_registry_count) {
        add_block(slot);
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
}

void dm_sysfs_publish_volume(uint32_t slot) {
    if (g_sysfs_endpoint >= 0 && slot < g_sysfs_dm->volume_registry_count) {
        add_volume(slot);
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
}

void dm_sysfs_retire_block(uint32_t slot) {
    if (slot >= BLOCK_REGISTRY_CAP) {
        return;
    }
    if (g_sysfs_endpoint >= 0) {
        (void)wasmos_sys_sysfs_owner_unregister(
            &g_sysfs_owner, make_token(GROUP_BLOCK, g_block_gen[slot], slot, 0));
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
    g_block_gen[slot]++;
}

void dm_sysfs_retire_volume(uint32_t slot) {
    if (slot >= VOLUME_REGISTRY_CAP) {
        return;
    }
    if (g_sysfs_endpoint >= 0) {
        (void)wasmos_sys_sysfs_owner_unregister(
            &g_sysfs_owner, make_token(GROUP_VOLUME, g_volume_gen[slot], slot, 0));
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
    g_volume_gen[slot]++;
}
