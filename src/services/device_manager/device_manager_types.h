/* device_manager_types.h - structs, enums, and constants shared by the
 * device-manager service and its rule parser */
#ifndef WASMOS_DEVICE_MANAGER_TYPES_H
#define WASMOS_DEVICE_MANAGER_TYPES_H

#include <stdint.h>
#include "wasmos_driver_abi.h" /* wasmos_pci_bar_t, wasmos_block_descriptor_t */

/* Value a rule field carries when the corresponding ATTR{} was absent from the
 * rule line, meaning "match any device".  A device that genuinely reports 0xFF /
 * 0xFFFF in that field is therefore indistinguishable from the wildcard and
 * cannot be matched on alone — match it on another attribute instead. */
#define MATCH_ANY_U8 0xFFu    /* wildcard for class/subclass byte fields */
#define MATCH_ANY_U16 0xFFFFu /* wildcard for vendor/device ID fields */
/* The two rule roots, read in this order: the initfs copy is available before
 * any storage driver exists and carries the bootstrap rules, which mount /boot
 * and /wasmos; the system volume's copy is read once /wasmos is mounted and
 * replaces the matching tables (each dm_rules_load_* call clears its table
 * first, so loading is a replace, not a merge). The system rules carry a copy
 * of the /boot rule, so the replace drops no bootstrap rule that has yet to
 * run, and the copy stands down when /boot is mounted already
 * (docs/architecture/42-system-volumes-and-search-paths.md, "The Bootstrap
 * Set"). */
#define DEVMGR_RULES_INIT_ROOT "/init/devmgr/rules"
#define DEVMGR_RULES_SYSTEM_ROOT "/wasmos/system/devmgr/rules"
/* Where a relative RUN+= path resolves once it is not an initfs package: the
 * system volume. */
#define DEVMGR_SYSTEM_PREFIX "/wasmos/"
#define DEVMGR_RULE_FILE "default.rules"
/* Fixed read/parse buffer for the rules file. Sized for the partition matchers:
 * a rule naming a type GUID and a label runs to roughly twice the length of one
 * naming a driver and a unit, and for the rule files' comments, which explain
 * each rule in place.
 * TODO: a rules file larger than this loses the rules past its last whole line
 * within the cap; the loss is logged (dm_rules_text_usable) but the rules stay
 * unloaded. Size the read from FS_IPC_STAT_REQ, or stream it, so the file has
 * no size limit (#249). */
#define DEVMGR_RULE_TEXT_CAP 16384
#define ALWAYS_SPAWN_RULE_CAP 8
#define BLOCK_FS_RULE_CAP 8
/* PCI and ACPI rules bind one driver each to the devices they match, and a
 * device may carry several (virtio-gpu has two drivers). A rule set larger than
 * a table is loaded up to the table and the rest reported, never silently cut. */
#define PCI_MATCH_RULE_CAP 32
#define ACPI_MATCH_RULE_CAP 32

/* ACPI RSDP v2 in-memory layout (packed; not endian-converted). */
typedef struct __attribute__((packed)) {
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t ext_checksum;
    uint8_t reserved[3];
} acpi_rsdp_t;

/* State-machine phases of the device-manager main loop. */
typedef enum { HW_PHASE_INIT = 0, HW_PHASE_SPAWN, HW_PHASE_IDLE, HW_PHASE_FAILED } hw_phase_t;

/* Which subsystem is currently being spawned (one at a time). */
typedef enum {
    HW_SPAWN_NONE = 0,
    HW_SPAWN_RULE_PATH, /* spawning a rule-driven driver */
    HW_SPAWN_PCI_BUS,
    HW_SPAWN_ACPI_BUS,
} hw_spawn_target_t;

/* I/O capabilities granted to a spawned driver process. */
typedef struct {
    uint32_t cap_flags; /* reserved capability flags */
    /* A single I/O window, for a device described by its base port alone;
     * dm_caps_v2_encode turns it into the descriptor's one region grant. */
    uint16_t io_port_min;
    uint16_t io_port_max;
    /* Interrupt identifiers the driver may route (wasmos_spawn_caps_v2_t). */
    uint32_t irq_count;
    uint32_t irqs[WASMOS_IRQ_GRANT_LIMIT];
    /* Windows resolved from the driver's declared regions, in declaration order
     * (which is the region index it addresses at runtime). Non-zero count
     * supersedes io_port_min/max. */
    uint32_t region_count;
    wasmos_region_grant_t regions[WASMOS_REGION_LIMIT];
    /* The PCI function the device sits at, for a PCI driver. Only the
     * descriptor form carries it (DEVMGR_CAP_PCI_FUNCTION, dm_caps_v2_encode):
     * the kernel quiesces that function when the driver ends. */
    uint8_t pci_function_valid;
    uint16_t pci_function;
    /* The DMA pinning budget in bytes a DMA grant carries: the driver's declared
     * budget (wasmos_module_meta_desc_t.dma_budget_pages) when its metadata is
     * known, 0 for the single-page default otherwise. */
    uint32_t dma_max_bytes;
} spawn_caps_t;

/* irq_hint of a device record that names no interrupt. */
#define DM_IRQ_HINT_NONE 0xFFFFFFFFu

/* The payload of a PCI or ACPI device record (device_manager_records.h),
 * populated from pci-bus and acpi-bus descriptors. bus 0xFF marks an ACPI device: its register
 * windows are in bars[] in the order the firmware lists them, io_port_base is its first I/O window,
 * and hid/acpi_flags (WASMOS_ACPI_DEVICE_*) carry what acpi-bus reported. */
typedef struct {
    uint8_t bus;
    uint8_t device;
    uint8_t function;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t io_port_base;
    uint8_t mmio_hint;
    uint8_t irq_pin;
    /* The device's interrupt identifier (an ISA line, or a GIC SPI INTID on
     * aarch64), DM_IRQ_HINT_NONE when it names none. */
    uint32_t irq_hint;
    char hid[WASMOS_ACPI_HID_MAX];
    uint32_t acpi_flags;
    /* Every region the function decodes, as pci-bus resolved them. Kept whole
     * rather than flattened to a single "io_port_base", because which BAR holds
     * what is device-specific: legacy IDE leaves BAR0 empty and puts its
     * bus-master registers in BAR4. */
    wasmos_pci_bar_t bars[WASMOS_PCI_BAR_COUNT];
    uint16_t msi_cap_offset;
    uint16_t msix_cap_offset;
} pci_device_record_t;

/* The payload of a block-device record (device_manager_records.h).
 *
 * The device is identified by `desc.canonical_id`, which its PUBLISHER assigns:
 * a backend knows where its disks are and this service does not. Synthesizing an
 * identity here was how the ATA controller's PCI address came to be attached to
 * virtio disks that were nowhere near it.
 *
 * Every attribute -- backend, unit, capacity, partition scheme, filesystem, the
 * GPT identity fields -- lives in the descriptor rather than being unpacked into
 * fields here, so a new attribute reaches a rule without a change to this
 * struct.
 *
 * `active_service` stays outside it because it is this service's own bookkeeping,
 * not something the backend reported: the descriptor's own ACTIVE_SERVICE flag
 * is the publisher's opinion at publish time, and a mount that happens later
 * cannot go back and change it. */
typedef struct {
    /* FIXME: never set. Nothing in this service assigns it a non-zero value --
     * rule_spawn_complete marks the RULE spawned, not the record -- so it reads
     * as "no filesystem" for every device, mounted or not. Setting it on mount
     * alone would be worse than leaving it: devmgr is never told about an
     * unmount, so the flag would latch and no device mounted once could ever be
     * retired. Fixing it needs a mount/unmount notification this service does
     * not get. */
    uint8_t active_service;
    wasmos_block_descriptor_t desc;
    char hash_id[17]; /* 16-char SHA-256 prefix of desc.canonical_id + NUL */
} block_device_record_t;

/* One VOLUME, as the volume manager describes it.
 *
 * Separate from block_device_record_t rather than a flag on it, because the two
 * answer different questions and differ in both directions: a partition-table
 * entry may hold no filesystem, and a disk with no table may hold one. A rule
 * matching SUBSYSTEM=="volume" is asking what can be MOUNTED; one matching
 * SUBSYSTEM=="block" is asking what storage exists.
 *
 * The descriptor names its backing device by class instance. Resolving that to a
 * canonical id is done against the block records, where the backend that
 * assigned the id already put it -- see devmgr_backing_id_for_volume. */
typedef struct {
    uint8_t active_service; /* FIXME: never set; see block_device_record_t */
    wasmos_volume_descriptor_t desc;
} volume_record_t;

/* Rule: act unconditionally at boot (always_spawn kind).
 *
 * A rule carries EITHER `spawn_path` (RUN+=, a driver the device manager spawns
 * itself) or `fstype` (ENV{FSTYPE}, a filesystem fs-manager mounts). The two are
 * exclusive and one is required; the parser refuses a line carrying both or
 * neither.
 *
 * `mount` is the ENV{MOUNT} of the rule: mandatory beside `fstype`, optional
 * beside `spawn_path`, where it is delivered to the spawned process as a
 * `mount=` startup argument. A boot rule names no device, so there is nothing to
 * derive a mount from -- which is exactly why a filesystem with no backing
 * device (a tmpfs) can only be placed by being told.
 *
 * `fstype` names a filesystem TYPE, not an implementation: which module serves
 * it is fs-manager's table (g_fstypes), so a rule states policy and the mount
 * has one owner. That owner is also the spawned backend's PARENT, which is what
 * lets the mount be torn down again -- see docs/architecture/18-filesystem-stack.md.
 *
 * `given_up` marks a rule whose package was started and then given up on: it
 * missed its READY deadline and still runs, or it ended cleanly before READY
 * (declined). Such a rule is never queued again from this table; a respawn
 * would run a second instance beside the first, or restart a package that
 * declines every time. A rule whose spawn never got a child (its retries
 * spent) is not marked, and a later mount going live queues it again.
 *
 * `read_only` is ENV{RO}="1" on a rule naming `fstype`: the mount request
 * carries `ro=1` (docs/architecture/18-filesystem-stack.md, "Read-Only
 * Mounts"). A rule naming `spawn_path` cannot carry it. */
typedef struct {
    uint8_t active;
    uint8_t queued;
    uint8_t spawned;
    uint8_t given_up;
    uint8_t read_only;
    char spawn_path[96];
    char mount[64];
    char fstype[16];
} always_spawn_rule_t;

/* Which kind of block device a rule is willing to match.
 *
 * A partition is a block device with the same backend and unit as the disk it
 * lives on -- `block:ata:0p1` reports backend ata, unit 0, exactly as
 * `block:ata:0` does -- so a rule naming (backend, unit) alone matches BOTH, and
 * only the order the two happen to publish in decides which one a filesystem is
 * mounted on. The subsystem is what separates them, and it is not optional:
 * `SUBSYSTEM=="block"` means a whole disk and `SUBSYSTEM=="partition"` means a
 * partition of one. */
#define DEVMGR_BLOCK_SUBSYS_DISK 0u
#define DEVMGR_BLOCK_SUBSYS_PARTITION 1u
/* A volume: something with a filesystem on it, whether that is a partition or a
 * whole unpartitioned device. The distinction the two above draw -- disk versus
 * partition -- is invisible here on purpose, which is the whole point of the
 * layer: a rule says what a volume IS, not where it sits. */
#define DEVMGR_BLOCK_SUBSYS_VOLUME 2u

/* Rule: spawn a block-filesystem driver for a specific block device.
 *
 * A DISK rule names the device by (backend, unit), because a unit alone is
 * ambiguous across backends -- an unqualified `ATTR{unit}=="0"` would match both
 * the ATA boot disk and a virtio-blk device's only disk, and spawn a filesystem
 * twice on the same mount. BLOCK_BACKEND_UNKNOWN in `backend` means the rule
 * named no DRIVER and matches any, which is kept only so an existing unqualified
 * rule still parses.
 *
 * A PARTITION rule matches on what a partition table says about the volume
 * instead: its PARTUUID, its label, its type GUID, the filesystem probed in it,
 * or the scheme of the table it came from. Those come from the disk rather than
 * from this file, which is the point -- a GPT partition labelled with a path
 * names its own mount and needs no rule naming a device at all.
 *
 * Every matcher is optional and an omitted one matches anything; a rule with no
 * matcher at all matches every device of its subsystem. Matching is exact, with
 * no globbing: a label or a UUID is an exact thing, and a pattern engine here is
 * easy to add later and hard to remove. */
typedef struct {
    uint8_t active;
    uint8_t queued;
    uint8_t spawned;
    uint8_t subsystem; /* DEVMGR_BLOCK_SUBSYS_* */
    uint8_t backend;   /* BLOCK_BACKEND_*, or UNKNOWN to match any */
    uint8_t unit;      /* unit index within that backend; 0xFF matches any */
    /* Partition matchers. `has_*` distinguishes "the rule did not say" from a
     * value that happens to be zero -- FS_TYPE_UNKNOWN and PARTITION_SCHEME_NONE
     * are both legitimate things to match on. */
    uint8_t has_type_guid;
    uint8_t has_part_guid;
    uint8_t has_fs_type;
    uint8_t has_scheme;
    uint8_t type_guid[16]; /* raw on-disk bytes, as the descriptor carries them */
    uint8_t part_guid[16];
    uint32_t fs_type; /* FS_TYPE_* */
    uint32_t scheme;  /* PARTITION_SCHEME_* */
    char partlabel[BLOCK_DESCRIPTOR_LABEL_MAX];
    char device_name[BLOCK_DESCRIPTOR_ID_MAX]; /* ATTR{name}: the canonical id */
    /* Volume matchers. ATTR{label} is the FILESYSTEM's own label, which is not
     * ATTR{partlabel}: the ESP's partition table carries no label at all while
     * its FAT boot sector says "QEMU VVFAT", and make_gpt_image writes the GPT
     * name `user` beside a FAT volume label `USER`. Matching the wrong one finds
     * nothing, so they are separate matchers rather than one spelling. */
    uint8_t has_uuid;
    uint8_t uuid[VOLUME_DESCRIPTOR_UUID_MAX];
    /* `has_label` is not `label[0]`. A FAT volume may genuinely be named "", and
     * the descriptor already separates that from a format carrying no label at
     * all (VOLUME_DESCRIPTOR_FLAG_HAS_LABEL); a rule has to be able to say the
     * same thing. Inferring presence from the first byte made ATTR{label}==""
     * inexpressible, and made it invisible to the cross-subsystem check that
     * refuses a volume matcher on a block rule. */
    uint8_t has_label;
    char label[VOLUME_DESCRIPTOR_LABEL_MAX];
    /* ATTR{boot}: the volume this system was loaded from, as the FIRMWARE named
     * it. The one identity nothing on the volume itself can supply -- an ESP's
     * filesystem looks like any other FAT volume -- and the only way /boot can be
     * selected without naming a disk. `boot` holds the value matched so
     * ATTR{boot}=="0" can select a volume that is NOT the boot one. */
    uint8_t has_boot;
    uint8_t boot;
    /* ATTR{system}: the volume whose uuid the kernel command line names as
     * `system.volume=<uuid>` (docs/architecture/42-system-volumes-and-search-
     * paths.md), the system volume mounted at /wasmos. A fact of this boot like
     * ATTR{boot}, so the rule names no uuid and the initfs that carries it fits
     * any built image. `system` holds the value matched, as `boot` does. */
    uint8_t has_system;
    uint8_t system;
    /* The device that actually matched, filled in when the rule is queued. The
     * filesystem driver is told about THIS, not about the rule's pattern: a
     * wildcard rule has no unit of its own to pass on, and passing the pattern
     * handed the driver 0xFF as though it were a unit number. */
    uint8_t matched_backend;
    uint8_t matched_unit;
    /* Whether a VOLUME selected this rule, as opposed to the block device.
     * `matched_id` is the backing device's id either way -- the driver mounts a
     * block device -- so without this a retiring volume could not tell which
     * queued rules it had armed, and would cancel a rule the DISK had matched.
     * Meaningful only while `queued`. */
    uint8_t matched_from_volume;
    /* The matched device's canonical id, copied verbatim so the filesystem
     * driver can fingerprint the SAME string its backend registered under. The
     * driver is given the id rather than (driver, unit) to rebuild it from,
     * because a second place that spells the id is a second place that can
     * disagree with the publisher -- and a disagreement means the filesystem
     * looks up a class instance nothing holds. */
    char matched_id[BLOCK_DESCRIPTOR_ID_MAX];
    /* Where the volume mounts, as a full VFS path. Delivered to the filesystem
     * driver as `mount=` in its startup arguments; nothing overrides it
     * afterwards, and nothing derives it from the device.
     *
     * A partition's LABEL is a MATCHER, not a mount path: `/user` is mounted by
     * a rule matching ATTR{partlabel}=="user", which is what lets a GPT volume
     * be found without naming a disk -- but the rule still says where it goes.
     * Keeping the two apart is what allows one labelled volume to be mounted
     * somewhere else by editing a rule rather than rewriting a partition
     * table. */
    char mount[16];
    /* ENV{RO}="1": the volume mounts read-only. Set only on a rule naming
     * `fstype` (a rule naming `spawn_path` with it is refused at load).
     * Delivered as `ro=1` in the mount descriptor; fs-manager refuses it for a
     * type without a read-only mode and otherwise hands it to the driver it
     * starts, which refuses every write with WASMOS_ERR_FS_READ_ONLY before it
     * reaches the device (docs/architecture/18-filesystem-stack.md, "Read-Only
     * Mounts"). */
    uint8_t read_only;
    /* The rule's target, exactly one of which is set -- see always_spawn_rule_t.
     * `fstype` means fs-manager mounts this volume and owns the result;
     * `spawn_path` means the device manager starts the module itself, which only
     * /boot still needs: its rule predates the fstype form and spawns the
     * initfs copy of fs_fat. */
    char spawn_path[96];
    char fstype[16];
} block_fs_rule_t;

/* Rule: spawn a driver when a PCI device matching class/vendor/device is found.
 * Which devices it spawned for, or gave up on, is kept on each device's record
 * (dm_record_t.pci_rules_*), by this rule's index.
 *
 * `meta` caches what the driver this rule names declares about itself, fetched
 * when the PCI inventory is consumed: synchronously by module index for a boot
 * module (`meta_from_module`, which also means the driver is spawned from
 * /init), and with a deferred PROC_IPC_MODULE_META_FILE for a driver on a
 * filesystem (`meta_pending` until the answer arrives; the rule is not armed
 * meanwhile, so it cannot spawn without the windows it declared). It is cached
 * rather than queried on demand because the queue walk runs inside
 * event-handler dispatch; with the descriptor in hand, resolving a device's
 * windows is pure. `meta_valid` is 0 when the driver could not be described, in
 * which case the rule still spawns, just without declared windows. */
typedef struct {
    uint8_t active;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint16_t vendor_id;
    uint16_t device_id;
    char spawn_path[96];
    uint8_t meta_valid;
    uint8_t meta_from_module;
    uint8_t meta_pending;
    wasmos_module_meta_desc_t meta;
    /* ENV{RESTART}, as on acpi_match_rule_t. */
    char restart[12];
} pci_match_rule_t;

/* Rule: spawn a driver when an ACPI/ISA device with matching class is found.
 * Its per-device bookkeeping is on the records (dm_record_t.acpi_rules_*). */
typedef struct {
    uint8_t active;
    uint8_t class_code;            /* 0xFF = match any */
    uint8_t subclass;              /* 0xFF = match any */
    uint16_t io_base;              /* ATTR{io}: the device's I/O base; 0 = match any */
    char hid[WASMOS_ACPI_HID_MAX]; /* ATTR{hid}: the device's ACPI _HID; "" = match any */
    /* ATTR{console}: 1 = the device the firmware names as console, 0 = any
     * other, MATCH_ANY_U8 = either. */
    uint8_t console;
    char spawn_path[96];
    /* The driver's module descriptor, fetched as on pci_match_rule_t but only
     * through the deferred PROC_IPC_MODULE_META_FILE request. Only its DMA
     * capability and budget are used: the firmware, not the driver, describes
     * an ACPI device's windows. A rule waits while `meta_pending`; with
     * `meta_valid` 0 it spawns without DMA. */
    uint8_t meta_valid;
    uint8_t meta_pending;
    wasmos_module_meta_desc_t meta;
    /* ENV{RESTART}: the supervisor's restart policy (never, on-failure or
     * always) for a driver the rule hands to it; empty when the device manager
     * spawns the driver itself. */
    char restart[12];
} acpi_match_rule_t;

/* The rule kind of the armed spawn (device_manager_state_t
 * active_rule_spawn_kind): active_rule_spawn_index indexes that kind's rule
 * array. */
#define RULE_SPAWN_KIND_NONE 0u
#define RULE_SPAWN_KIND_ALWAYS 1u
#define RULE_SPAWN_KIND_BLOCK_FS 2u
#define RULE_SPAWN_KIND_PCI_MATCH 3u
#define RULE_SPAWN_KIND_ACPI_MATCH 4u

/* Full service state for the device-manager; single static instance. */
typedef struct {
    hw_phase_t phase;
    hw_spawn_target_t pending;
    int32_t reply_endpoint;
    int32_t proc_endpoint;
    int32_t inventory_endpoint;   /* endpoint receiving PCI/ACPI publish msgs */
    int32_t query_endpoint;       /* endpoint for devmgr.query queries */
    int32_t rule_reply_endpoint;  /* endpoint for rule-file FS reads */
    int32_t mount_reply_endpoint; /* endpoint for the mount requests sent to fs-manager */
    int32_t fs_endpoint;
    int32_t request_id;
    int32_t module_count;
    uint8_t need_pci_bus;
    uint8_t need_acpi_bus;
    int32_t pci_bus_index;
    int32_t acpi_bus_index;
    spawn_caps_t active_rule_spawn_caps;
    /* The PCI function the storage-bootstrap driver was matched to. Kept because
     * the block records name their units by that address and the mount-info
     * replies report it; the driver's own grants come from the rule spawn like
     * every other driver's. */
    uint8_t selected_storage_has_record;
    pci_device_record_t selected_storage_record;
    /* A rule set was loaded and the per-rule module descriptors need refetching.
     * Refreshing takes blocking requests to process-manager, which must not run
     * while a rule spawn is in flight -- draining the reply endpoint mid-spawn
     * corrupts active_rule_spawn_* state -- so the refresh is deferred to a
     * point where nothing is pending. */
    uint8_t pci_rule_meta_dirty;
    /* One PROC_IPC_MODULE_META_FILE in flight at a time, sent for rule set
     * generation meta_req_generation; a reply for an older generation (the rules
     * were reloaded meanwhile) only releases its buffer. */
    uint8_t meta_req_pending;
    int32_t meta_req_bid;
    uint32_t meta_req_generation;
    uint32_t meta_generation;
    uint8_t rules_roots_logged;
    uint8_t idle_logged;
    uint8_t rules_init_fail_logged;
    uint8_t rules_init_loaded;
    uint8_t rules_system_loaded;
    uint16_t rules_system_retry_delay;
    uint8_t rules_system_failures;
    uint16_t rules_init_active;
    uint16_t rules_system_active;
    uint8_t rule_spawn_pending;
    uint8_t rule_spawn_retries;
    char rule_spawn_path[96];
    /* The armed rule's ENV{FSTYPE}, empty when the rule spawns a module instead.
     * Copied at arm time beside rule_spawn_path, because the dispatch that acts
     * on it must not have to know which rule array the index points into. */
    char active_rule_fstype[16];
    /* One mount request in flight, sent to fs-manager for the armed rule and
     * answered later. rule_spawn_pending stays SET across it -- the rule is not
     * retired until the reply arrives -- so next_spawn_target must refuse to
     * re-drive the same rule while this is set. */
    uint8_t mount_req_pending;
    int32_t mount_req_id;
    int32_t mount_req_bid; /* owner-push xfer buffer_id holding the descriptor */
    /* One SUPERVISOR_IPC_SUBMIT_REQ in flight for the armed rule, held like
     * mount_req_pending: the rule is retired when the supervisor answers. */
    uint8_t submit_req_pending;
    int32_t submit_req_bid; /* owner-push buffer lent READ to the supervisor */
    /* Set when the record the submission is for was removed before the
     * supervisor answered: an accepted unit is retracted, not recorded. */
    uint8_t submit_cancelled;
    char submit_unit[SUPERVISOR_UNIT_NAME_MAX + 1]; /* the submitted unit's name */
    int32_t sv_endpoint;         /* receives the submit reply and the name watch's events;
                                  * -1 when the supervisor is not followed */
    int32_t supervisor_endpoint; /* bound by the "supervisor" name watch; -1 until then */
    /* One PROC_IPC_SPAWN_WATCHED in flight for the armed PCI or ACPI rule, held
     * like submit_req_pending: the rule is retired when its child latches READY
     * (PROC_IPC_CHILD_READY), retried when the child exits first, and given up
     * when watch_spawn_deadline passes with neither. */
    uint8_t watch_spawn_pending;
    /* Set when the record the spawn is for was removed before the PM answered:
     * the child it names is killed with PROC_EXIT_REASON_DEVICE_GONE. The spawn
     * stays pending until that answer, so no other spawn is sent meanwhile. */
    uint8_t watch_spawn_cancelled;
    int32_t watch_spawn_bid;         /* owner-push buffer lent READ|WRITE to the PM */
    uint32_t watch_spawn_pid;        /* the child, once the PM has answered; 0 before */
    uint32_t watch_spawn_deadline;   /* sched_ticks by which the child must be READY */
    int32_t spawn_endpoint;          /* receives the spawn reply and the child's events */
    uint8_t active_rule_spawn_kind;  /* which rule kind is driving the spawn */
    int32_t active_rule_spawn_index; /* index into the corresponding rule array */
    /* The generation of the device record a PCI or ACPI rule was armed for, 0
     * otherwise. A record dropped meanwhile is found by no lookup. */
    uint32_t active_rule_spawn_generation;
    always_spawn_rule_t always_spawn_rules[ALWAYS_SPAWN_RULE_CAP];
    uint32_t always_spawn_rule_count;
    block_fs_rule_t block_fs_rules[BLOCK_FS_RULE_CAP];
    uint32_t block_fs_rule_count;
    pci_match_rule_t pci_match_rules[PCI_MATCH_RULE_CAP];
    uint32_t pci_match_rule_count;
    acpi_match_rule_t acpi_match_rules[ACPI_MATCH_RULE_CAP];
    uint32_t acpi_match_rule_count;
    uint8_t boot_mount_ready;   /* non-zero once the /boot mount is live */
    uint8_t system_mount_ready; /* non-zero once the /wasmos mount is live */
    uint8_t user_mount_ready;   /* non-zero once the user FS mount is live */
} device_manager_state_t;

#endif
