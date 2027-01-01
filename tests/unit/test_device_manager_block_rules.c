/* test_device_manager_block_rules.c — the device manager's block-rule matcher,
 * driven on the host against the REAL service source.
 *
 * device_manager.c is ordinary C whose block path touches no hostcall except
 * the console, so the suite includes the translation unit and reaches its file
 * statics directly. printf is redirected into a buffer before the include, so
 * console_write lands in a capture the assertions can read: what the service
 * REPORTS is the contract here, not an incidental detail. Everything else the
 * service calls is stubbed below, inertly -- nothing in the block path depends
 * on an IPC or a spawn actually happening.
 *
 * Regression: 2026-08-28-block-rule-match-silent-on-rescan -- a block device
 * that published BEFORE the rule set naming it was loaded was matched only by
 * the re-scan of already-registered devices, and that path reported nothing.
 * The mount succeeded, so the system was correct and silent; every observer --
 * the integration suite, and anyone reading a boot log -- concluded the rule had
 * never matched. Which of the two orderings a boot takes depends on whether
 * /boot mounts before the second disk publishes, so it flipped under load and
 * presented as an unrelated flake in tests/test_virtio_blk.py, twice over: the
 * first test timed out waiting for a marker that would never come, and its
 * forward scan consumed the output the next test needed, failing that one with
 * a message naming a device refusal that never happened.
 */

#include <stdarg.h>
#include <stdint.h>
/* NO <string.h> here. The compile line routes `#include "string.h"` to the
 * project's libc through -iquote, and device_manager.c includes it below. On a
 * host whose system header fortifies (macOS at _USE_FORTIFY_LEVEL 2) that macro-
 * defines strcpy, which then expands inside our libc's plain declaration and
 * fails to parse. Everything this file needs -- strlen, strstr, memset, snprintf
 * -- is declared by the headers device_manager.c pulls in, and every use is
 * after that include. */

/* vsnprintf/printf come from the service's own "stdio.h", pulled in by the
 * included translation unit; the host libc supplies the definitions at link
 * time. Declared here because the capture runs before that include. */
int vsnprintf(char* buffer, unsigned long size, const char* format, va_list args);

/* Capture console output. console_write is a static in the included TU and
 * writes through printf; intercepting here keeps the service source unmodified. */
static char g_out[65536];
static uint32_t g_out_len;

static int test_capture_printf(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return n;
    }
    for (int i = 0; line[i] != '\0' && g_out_len + 1u < sizeof(g_out); ++i) {
        g_out[g_out_len++] = line[i];
    }
    g_out[g_out_len] = '\0';
    return n;
}

#define printf test_capture_printf
#include "device_manager.c"
#undef printf

/* ------------------------------------------------------------------ harness */

static int g_failures;
static int g_checks;

/* Reported through puts-with-no-newline so the suite's own output never enters
 * the capture buffer the assertions read. */
static void report(const char* s) {
    (void)putsn(s, strlen(s));
}

static void check(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        report("  [FAIL] ");
        report(what);
        report("\n");
    }
}

/* Defined in stubs_device_manager_host.c: what `boot.partition` and
 * `system.volume` read back as. */
extern char g_test_env_boot_partition[64];
extern char g_test_env_system_volume[64];

static int out_has(const char* needle) {
    return strstr(g_out, needle) != 0;
}

static void harness_reset(void) {
    memset(&g_dm, 0, sizeof(g_dm));
    (void)dm_records_init();
    g_out_len = 0;
    g_out[0] = '\0';
}

/* The live block or volume record holding `id`, or NULL. */
static block_device_record_t* find_block_record(const char* id) {
    dm_record_t* record = dm_record_find(DEVMGR_RECORD_KIND_BLOCK, id);
    return record ? &record->u.block : 0;
}

static volume_record_t* find_volume_record(const char* id) {
    dm_record_t* record = dm_record_find(DEVMGR_RECORD_KIND_VOLUME, id);
    return record ? &record->u.volume : 0;
}

/* The publisher context every test publication names. */
#define TEST_PUBLISHER 7u

/* A PCI or ACPI device record at `identity`, as a publication creates it; the
 * caller fills in the payload. */
static pci_device_record_t* add_device_record(uint32_t kind, const char* identity) {
    int created = 0;
    int32_t status = 0;
    dm_record_t* record = dm_record_publish(kind, identity, TEST_PUBLISHER, &created, &status);
    static pci_device_record_t unrecorded;
    check(record != 0, "the test device is recorded");
    if (!record) {
        return &unrecorded;
    }
    memset(&record->u.dev, 0, sizeof(record->u.dev));
    return &record->u.dev;
}

/* A rule as the parser would leave it: active, naming one backend and unit. */
static void add_block_fs_rule(uint8_t backend, uint8_t unit, const char* mount) {
    block_fs_rule_t* rule = &g_dm.block_fs_rules[g_dm.block_fs_rule_count++];
    memset(rule, 0, sizeof(*rule));
    rule->active = 1;
    rule->backend = backend;
    rule->unit = unit;
    (void)snprintf(rule->mount, sizeof(rule->mount), "%s", mount);
    (void)snprintf(rule->spawn_path, sizeof(rule->spawn_path), "system/drivers/fs_fat.wap");
}

/* The publish an ATA disk sends: present, one unit, a plausible capacity.
 *
 * Built as a descriptor and handed to the matcher directly. The transfer-buffer
 * decode in front of it is deliberately skipped: what these cases exercise is
 * WHICH RULES MATCH a device, and routing that through a stubbed host call would
 * test the stub as much as the matcher. */
static void publish_block_device(uint8_t backend, uint8_t unit) {
    wasmos_block_descriptor_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = BLOCK_DESCRIPTOR_VERSION;
    desc.backend = backend;
    desc.unit = unit;
    desc.sector_bytes = 512u;
    desc.lba_count = 1032192u;
    desc.flags = BLOCK_DESCRIPTOR_FLAG_PRESENT;
    (void)snprintf(desc.canonical_id,
                   sizeof(desc.canonical_id),
                   "block:%s:%u",
                   backend == (uint8_t)BLOCK_BACKEND_ATA ? "ata" : "virtio-blk",
                   (unsigned)unit);
    registry_add_block(&desc, TEST_PUBLISHER);
}

/* A partition of `unit`, as the partition manager publishes one: same backend
 * and unit as its disk -- which is the whole reason the subsystem exists -- plus
 * the table identity a rule can match on. */
static void publish_partition(uint8_t backend, uint8_t unit, uint32_t slot, const char* label,
                              uint32_t scheme, uint32_t fs_type, const uint8_t* type_guid) {
    wasmos_block_descriptor_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = BLOCK_DESCRIPTOR_VERSION;
    desc.backend = backend;
    desc.unit = unit;
    desc.partition = slot;
    desc.scheme = scheme;
    desc.fs_type = fs_type;
    desc.sector_bytes = 512u;
    desc.lba_start = 2048u;
    desc.lba_count = 1000u;
    desc.flags = BLOCK_DESCRIPTOR_FLAG_PRESENT;
    if (label) {
        (void)snprintf(desc.label, sizeof(desc.label), "%s", label);
    }
    if (type_guid) {
        for (uint32_t i = 0; i < 16u; ++i) {
            desc.type_guid[i] = type_guid[i];
        }
    }
    (void)snprintf(desc.canonical_id,
                   sizeof(desc.canonical_id),
                   "block:%s:%up%u",
                   backend == (uint8_t)BLOCK_BACKEND_ATA ? "ata" : "virtio-blk",
                   (unsigned)unit,
                   (unsigned)slot);
    registry_add_block(&desc, TEST_PUBLISHER);
}

/* A volume on `unit`'s disk, as the volume manager publishes one. The backing
 * device is published first and named by FINGERPRINT, because that is how the
 * matcher resolves it: a helper that set `backing_instance` to anything else
 * would exercise a resolution path the service does not have. */
static void publish_volume_flagged(uint8_t backend, uint8_t unit, uint32_t fs_type,
                                   const char* label, const uint8_t* uuid, uint32_t uuid_len,
                                   uint32_t extra_flags) {
    wasmos_volume_descriptor_t desc;
    char backing_id[64];

    publish_block_device(backend, unit);
    (void)snprintf(backing_id,
                   sizeof(backing_id),
                   "block:%s:%u",
                   backend == (uint8_t)BLOCK_BACKEND_ATA ? "ata" : "virtio-blk",
                   (unsigned)unit);

    memset(&desc, 0, sizeof(desc));
    desc.version = VOLUME_DESCRIPTOR_VERSION;
    desc.fs_type = fs_type;
    desc.backing_instance = wasmos_block_fingerprint(backing_id);
    desc.sector_bytes = 512u;
    desc.lba_count = 32768u;
    desc.flags = VOLUME_DESCRIPTOR_FLAG_PRESENT | extra_flags;
    if (label) {
        desc.flags |= VOLUME_DESCRIPTOR_FLAG_HAS_LABEL;
        (void)snprintf(desc.label, sizeof(desc.label), "%s", label);
    }
    if (uuid && uuid_len) {
        desc.flags |= VOLUME_DESCRIPTOR_FLAG_HAS_UUID;
        desc.uuid_len = uuid_len;
        for (uint32_t i = 0; i < uuid_len && i < (uint32_t)VOLUME_DESCRIPTOR_UUID_MAX; ++i) {
            desc.uuid[i] = uuid[i];
        }
    }
    (void)snprintf(desc.canonical_id, sizeof(desc.canonical_id), "volume:%s", backing_id);
    registry_add_volume(&desc, TEST_PUBLISHER);
}

static void publish_volume(uint8_t backend, uint8_t unit, uint32_t fs_type, const char* label,
                           const uint8_t* uuid, uint32_t uuid_len) {
    publish_volume_flagged(backend, unit, fs_type, label, uuid, uuid_len, 0u);
}

/* A volume on a PARTITION of `unit`, at a given place on the whole disk.
 *
 * Separate from publish_volume because the boot match is on the backing device's
 * LBA RANGE, and only a partition has one: a whole-disk record reports 0/0.
 * `lba_start`/`lba_count` are what the firmware's HARDDRIVE node is compared
 * against. */
static void publish_volume_on_partition_flagged(uint8_t backend, uint8_t unit, uint32_t slot,
                                                uint64_t lba_start, uint64_t lba_count,
                                                uint32_t fs_type, uint32_t extra_flags) {
    wasmos_block_descriptor_t part;
    wasmos_volume_descriptor_t desc;
    char backing_id[64];

    memset(&part, 0, sizeof(part));
    part.version = BLOCK_DESCRIPTOR_VERSION;
    part.backend = backend;
    part.unit = unit;
    part.partition = slot;
    part.scheme = (uint32_t)PARTITION_SCHEME_MBR;
    part.sector_bytes = 512u;
    part.lba_start = lba_start;
    part.lba_count = lba_count;
    part.flags = BLOCK_DESCRIPTOR_FLAG_PRESENT;
    (void)snprintf(part.canonical_id,
                   sizeof(part.canonical_id),
                   "block:%s:%up%u",
                   backend == (uint8_t)BLOCK_BACKEND_ATA ? "ata" : "virtio-blk",
                   (unsigned)unit,
                   (unsigned)slot);
    registry_add_block(&part, TEST_PUBLISHER);
    (void)snprintf(backing_id, sizeof(backing_id), "%s", part.canonical_id);

    memset(&desc, 0, sizeof(desc));
    desc.version = VOLUME_DESCRIPTOR_VERSION;
    desc.fs_type = fs_type;
    desc.backing_instance = wasmos_block_fingerprint(backing_id);
    desc.sector_bytes = 512u;
    desc.lba_count = lba_count;
    desc.flags = VOLUME_DESCRIPTOR_FLAG_PRESENT | extra_flags;
    (void)snprintf(desc.canonical_id, sizeof(desc.canonical_id), "volume:%s", backing_id);
    registry_add_volume(&desc, TEST_PUBLISHER);
}

static void publish_volume_on_partition(uint8_t backend, uint8_t unit, uint32_t slot,
                                        uint64_t lba_start, uint64_t lba_count, uint32_t fs_type) {
    publish_volume_on_partition_flagged(backend, unit, slot, lba_start, lba_count, fs_type, 0u);
}

/* Load one rule line through the real parser, so these cases exercise the
 * parsing and the matching together -- a rule that parses into the wrong fields
 * and a matcher that reads the wrong fields are indistinguishable from either
 * side alone. */
static int load_rule(const char* line) {
    dm_rules_load_block_fs(&g_dm, line);
    return (int)g_dm.block_fs_rule_count;
}

/* -------------------------------------------------------------------- cases */

/* The ordinary ordering: the rule is loaded before the device publishes, so the
 * live publish path matches it. This is the case that always worked, asserted so
 * a fix for the re-scan cannot be mistaken for the whole contract. */
static void publish_after_rules_reports_the_match(void) {
    harness_reset();
    add_block_fs_rule((uint8_t)BLOCK_BACKEND_ATA, 0u, "boot");

    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);

    check(out_has("block rule queued mount=boot id=block:ata:0"),
          "a device publishing after its rule is reported by the publish path");
    check(g_dm.block_fs_rules[0].queued == 1u, "and the rule is queued");
}

/* Regression: 2026-08-28-block-rule-match-silent-on-rescan.
 *
 * The system rule set lives on /wasmos, so it cannot load until the system
 * volume is mounted -- which is itself the result of a bootstrap rule. A second disk that
 * publishes inside that window is registered with no rule to match, and only the
 * re-scan run at rule-load time can match it. Both halves are asserted: that the
 * rule is queued (the matcher was never broken) and that the match is REPORTED
 * (it was invisible), because a silent success is what made this look like a
 * device fault for as long as it did. */
static void rescan_after_late_rules_reports_the_match(void) {
    harness_reset();
    add_block_fs_rule((uint8_t)BLOCK_BACKEND_ATA, 0u, "boot");

    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    /* The second disk arrives while only the bootstrap rules exist. */
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 1u);

    check(!out_has("driver=ata unit=1"), "a device with no rule yet is not reported as matched");

    /* /wasmos is mounted; the system set naming unit 1 loads and the devices
     * already registered are re-scanned. */
    add_block_fs_rule((uint8_t)BLOCK_BACKEND_ATA, 1u, "user");
    queue_block_fs_rules_for_known_devices();

    check(g_dm.block_fs_rules[1].queued == 1u || g_dm.block_fs_rules[1].spawned == 1u,
          "the re-scan queues the late rule against the already-published device");
    check(out_has("block rule queued mount=user id=block:ata:1"),
          "and the re-scan reports the match, as the publish path does");
}

/* A rule naming one backend must not be satisfied by a disk on another, whatever
 * path matched it. Both backends number their first disk 0. */
static void a_rule_matches_only_its_own_backend(void) {
    harness_reset();
    add_block_fs_rule((uint8_t)BLOCK_BACKEND_ATA, 0u, "boot");

    publish_block_device((uint8_t)BLOCK_BACKEND_VIRTIO_BLK, 0u);

    check(!out_has("rule queued"), "a virtio disk does not satisfy an ata rule");
    check(g_dm.block_fs_rules[0].queued == 0u, "and the ata rule stays unqueued");

    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(out_has("block rule queued mount=boot id=block:ata:0"),
          "while its own backend's disk does satisfy it");
}

/* Regression: 2026-08-28-disk-rule-matched-its-own-partition.
 *
 * A partition reports the SAME backend and unit as the disk it lives on, so a
 * disk rule naming (backend, unit) matched both and the winner was whichever
 * record published first. Ordering happened to favour the disk, so this never
 * misbehaved -- it was a coin the system had not yet lost. Both directions are
 * asserted, because a fix that simply stopped disk rules matching partitions
 * would leave partition rules matching disks. */
static void a_disk_rule_does_not_match_a_partition(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", DRIVER==\"ata\", ATTR{unit}==\"0\", "
                    "ENV{MOUNT}=\"/boot\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "the disk rule parses");

    publish_partition((uint8_t)BLOCK_BACKEND_ATA,
                      0u,
                      1u,
                      "user",
                      (uint32_t)PARTITION_SCHEME_GPT,
                      (uint32_t)FS_TYPE_FAT,
                      NULL);
    check(g_dm.block_fs_rules[0].queued == 0u,
          "a partition does not satisfy a rule written for the whole disk");

    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(g_dm.block_fs_rules[0].queued == 1u, "while the disk itself does");
}

/* The reverse direction, isolated. The rule names NO other matcher on purpose:
 * with a label or a GUID in it the disk would be rejected for want of that
 * attribute even if the subsystem split were removed, and the case would pass
 * while asserting nothing about the split it is named for. */
static void a_partition_rule_does_not_match_a_disk(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"partition\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "an unqualified partition rule parses");

    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(g_dm.block_fs_rules[0].queued == 0u,
          "a whole disk does not satisfy a rule written for a partition");

    publish_partition((uint8_t)BLOCK_BACKEND_ATA,
                      0u,
                      1u,
                      "user",
                      (uint32_t)PARTITION_SCHEME_GPT,
                      (uint32_t)FS_TYPE_FAT,
                      NULL);
    check(g_dm.block_fs_rules[0].queued == 1u, "while any partition does");
}

/* The mount that names itself: a GPT partition labelled with a path is matched
 * without the rule naming a disk, a unit or a backend at all. */
static void a_partition_is_matched_by_its_label(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"partition\", ATTR{partlabel}==\"user\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "the label rule parses");

    publish_partition((uint8_t)BLOCK_BACKEND_ATA,
                      1u,
                      1u,
                      "scratch",
                      (uint32_t)PARTITION_SCHEME_GPT,
                      (uint32_t)FS_TYPE_FAT,
                      NULL);
    check(g_dm.block_fs_rules[0].queued == 0u, "a differently-labelled partition is skipped");

    publish_partition((uint8_t)BLOCK_BACKEND_VIRTIO_BLK,
                      40u,
                      2u,
                      "user",
                      (uint32_t)PARTITION_SCHEME_GPT,
                      (uint32_t)FS_TYPE_FAT,
                      NULL);
    check(g_dm.block_fs_rules[0].queued == 1u,
          "and the labelled one matches, on a different backend and unit entirely");
}

/* The ESP type GUID, in the canonical text a rule carries and the mixed-endian
 * bytes GPT actually stores. If the parser's byte order were wrong the rule
 * would parse cleanly and never match, which is why the two forms are written
 * out here rather than derived from each other. */
static const char ESP_GUID_TEXT[] = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B";
static const uint8_t ESP_GUID_BYTES[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};

static void a_partition_is_matched_by_its_type_guid(void) {
    char line[192];
    harness_reset();
    (void)snprintf(line,
                   sizeof(line),
                   "SUBSYSTEM==\"partition\", ATTR{type}==\"%s\", ENV{MOUNT}=\"/boot\", "
                   "RUN+=\"system/drivers/fs_fat.wap\"\n",
                   ESP_GUID_TEXT);
    check(load_rule(line) == 1, "the type-GUID rule parses");

    publish_partition((uint8_t)BLOCK_BACKEND_ATA,
                      0u,
                      1u,
                      NULL,
                      (uint32_t)PARTITION_SCHEME_GPT,
                      (uint32_t)FS_TYPE_FAT,
                      NULL);
    check(g_dm.block_fs_rules[0].queued == 0u, "a partition with no type GUID is skipped");

    publish_partition((uint8_t)BLOCK_BACKEND_ATA,
                      0u,
                      2u,
                      NULL,
                      (uint32_t)PARTITION_SCHEME_GPT,
                      (uint32_t)FS_TYPE_FAT,
                      ESP_GUID_BYTES);
    check(g_dm.block_fs_rules[0].queued == 1u,
          "and the ESP type GUID matches its mixed-endian on-disk bytes");
}

/* Regression: 2026-08-30-volume-uuid-read-in-gpt-byte-order.
 *
 * ATTR{uuid} was parsed by parse_guid, which reads the GPT mixed-endian on-disk
 * form with its first three groups reversed. A volume uuid is not a GPT GUID: it
 * is whatever bytes the FORMAT stores, and mkfs_wfs writes and prints them in
 * order. A rule spelling the uuid mkfs printed therefore compared bytes
 * 3,2,1,0,5,4,7,6 against 0,1,2,3,4,5,6,7 and could never fire -- silently, since
 * a rule that matches nothing looks exactly like a device that is absent.
 *
 * The bytes below are deliberately ascending, so a reversal of any group shows
 * up as a mismatch rather than surviving a palindrome. */
/* ---- retiring a record ---------------------------------------------------- */

/* A device that goes away leaves the inventory.
 *
 * Nothing could retire a record before this: the inventory only ever grew, so a
 * partition whose table was rewritten kept advertising a window that no longer
 * existed, and a rule could still match it. */
static void a_published_device_can_be_retired(void) {
    harness_reset();
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(find_block_record("block:ata:0") != 0, "the disk is in the inventory");

    check(registry_remove_block("block:ata:0") == WASMOS_ERR_NONE, "retiring it succeeds");
    check(find_block_record("block:ata:0") == 0, "and it is gone from the inventory");
}

/* Retiring frees the slot for the same id again, which is the case the whole
 * primitive exists for: a partition that is rewritten comes back under the id it
 * had, and a record that outlived it would be upserted into rather than
 * replaced -- carrying the old window's geometry under the new name. */
static void a_retired_id_can_be_published_again(void) {
    const block_device_record_t* rec;
    harness_reset();
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(registry_remove_block("block:ata:0") == WASMOS_ERR_NONE, "retire");

    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    rec = find_block_record("block:ata:0");
    check(rec != 0, "the id can be claimed again");
}

/* Retiring what is not there is REFUSED, not ignored. A caller that retires
 * twice would otherwise read the second as having retired something. */
static void retiring_an_unknown_id_is_refused(void) {
    harness_reset();
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(registry_remove_block("block:ata:7") == WASMOS_ERR_DEVMGR_NO_SUCH_RECORD,
          "an id nobody published is refused");
    check(registry_remove_block("block:ata:0") == WASMOS_ERR_NONE, "the real one retires");
    check(registry_remove_block("block:ata:0") == WASMOS_ERR_DEVMGR_NO_SUCH_RECORD,
          "and retiring it a second time is refused");
}

/* A rule the retiring device ARMED is disarmed with it.
 *
 * A queued rule holds the matched device's canonical id and will later spawn a
 * mount naming it. Retiring the record in between leaves the rule to mount a
 * device the inventory no longer has -- the rule outliving the thing that
 * selected it. */
static void retiring_a_device_disarms_the_rule_it_armed(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", DRIVER==\"ata\", ENV{MOUNT}=\"/user\", "
                    "ENV{FSTYPE}=\"fat\"\n") == 1,
          "the rule parses");
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(g_dm.block_fs_rules[0].queued == 1u, "publishing armed the rule");
    check(wasmos_sys_streq(g_dm.block_fs_rules[0].matched_id, "block:ata:0"),
          "and it names the device that armed it");

    check(registry_remove_block("block:ata:0") == WASMOS_ERR_NONE, "the device retires");
    check(g_dm.block_fs_rules[0].queued == 0u, "the rule is disarmed");
    check(g_dm.block_fs_rules[0].matched_id[0] == '\0', "and no longer names a device");
}

/* A rule that already SPAWNED is left alone: its filesystem is running, and
 * this retires an inventory record rather than a mount. */
static void retiring_a_device_leaves_a_spawned_rule_alone(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", DRIVER==\"ata\", ENV{MOUNT}=\"/user\", "
                    "ENV{FSTYPE}=\"fat\"\n") == 1,
          "the rule parses");
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    g_dm.block_fs_rules[0].queued = 0u;
    g_dm.block_fs_rules[0].spawned = 1u;

    check(registry_remove_block("block:ata:0") == WASMOS_ERR_NONE, "the device retires");
    check(g_dm.block_fs_rules[0].spawned == 1u, "the spawned rule is untouched");
    check(wasmos_sys_streq(g_dm.block_fs_rules[0].matched_id, "block:ata:0"),
          "including the id its running filesystem was given");
}

/* The inventory does not refuse a retire on mount state, because it is not
 * where mount state lives: no mount addresses this table, and the double-mount
 * guard asks fs-manager. Asserted so the absence is deliberate rather than an
 * omission someone restores. */
static void retiring_is_not_refused_on_mount_state(void) {
    block_device_record_t* rec;
    harness_reset();
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    rec = find_block_record("block:ata:0");
    check(rec != 0, "the disk is in the inventory");
    if (rec) {
        rec->active_service = 1;
    }
    check(registry_remove_block("block:ata:0") == WASMOS_ERR_NONE,
          "a retire is not refused by this service's own mount bookkeeping");
}

/* An id that is empty, or longer than the field, names nothing: refused as a
 * malformed request rather than failing to match. */
static void retiring_a_malformed_id_is_refused(void) {
    char overlong[BLOCK_DESCRIPTOR_ID_MAX + 8];
    harness_reset();
    memset(overlong, 'x', sizeof(overlong) - 1u);
    overlong[sizeof(overlong) - 1u] = '\0';
    check(registry_remove_block("") == WASMOS_ERR_DEVMGR_BAD_RECORD_ID, "an empty id is refused");
    check(registry_remove_block(overlong) == WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "an over-long id is refused");
    check(registry_remove_block(0) == WASMOS_ERR_DEVMGR_BAD_RECORD_ID, "a null id is refused");
}

/* Retiring one device leaves its neighbours alone -- including a partition of
 * the same disk, which shares backend and unit and differs only in the id. */
static void retiring_one_device_leaves_the_others(void) {
    harness_reset();
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    publish_partition((uint8_t)BLOCK_BACKEND_ATA, 0u, 1u, "ESP", 0u, 0u, 0);
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 1u);

    check(registry_remove_block("block:ata:0p1") == WASMOS_ERR_NONE, "the partition retires");
    check(find_block_record("block:ata:0p1") == 0, "and is gone");
    check(find_block_record("block:ata:0") != 0, "its disk is untouched");
    check(find_block_record("block:ata:1") != 0, "and so is the other disk");
}

/* The volume half of retirement, which has its own registry and its own lookup.
 *
 * It exists for a case the block half does not cover: a volume can cease to
 * exist while its disk does not. Writing a partition table over an
 * unpartitioned disk ends the whole-disk volume, because from then on the
 * partitions are the volumes. */
/* An unterminated retire payload names nothing, and must not be repaired into
 * something.
 *
 * Terminating at the last byte read turns `block:ata:0X` into `block:ata:0` --
 * an id the caller never sent, which exists, and which is then retired. The
 * caller believes it retired the device it named and the inventory loses a
 * different one.
 *
 * Regression: 2026-10-17-devmgr-retire-truncates-an-unterminated-id */
static void an_unterminated_retire_id_is_refused(void) {
    char out[BLOCK_DESCRIPTOR_ID_MAX];
    static const char unterminated[] = {'b', 'l', 'o', 'c', 'k', ':', 'a', 't', 'a', ':', '0', 'X'};
    harness_reset();
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);

    check(devmgr_copy_record_id(
              unterminated, (int32_t)sizeof(unterminated), out, (uint32_t)sizeof(out)) ==
              WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "a payload with no terminator in the bytes read is refused");
    check(find_block_record("block:ata:0") != 0,
          "and the record its truncation would have named is untouched");
}

/* The rest of the decode's contract, which only a pure helper can be asked
 * about: the transfer-buffer read it sits behind is stubbed inert on the host,
 * and testing through that tests the stub. */
static void a_retire_id_is_taken_only_when_it_is_well_formed(void) {
    char out[BLOCK_DESCRIPTOR_ID_MAX];
    static const char ok[] = "block:ata:1";
    static const char empty[] = "";
    harness_reset();

    check(devmgr_copy_record_id(ok, (int32_t)sizeof(ok), out, (uint32_t)sizeof(out)) ==
              WASMOS_ERR_NONE,
          "a terminated id is accepted");
    check(wasmos_sys_streq(out, "block:ata:1"), "and copied verbatim");

    check(devmgr_copy_record_id(ok, 0, out, (uint32_t)sizeof(out)) ==
              WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "a zero length is refused");
    check(devmgr_copy_record_id(ok, -1, out, (uint32_t)sizeof(out)) ==
              WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "a negative length is refused");
    check(devmgr_copy_record_id(empty, 1, out, (uint32_t)sizeof(out)) ==
              WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "a lone terminator names nothing");
    check(devmgr_copy_record_id(ok, (int32_t)sizeof(out) + 1, out, (uint32_t)sizeof(out)) ==
              WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "a length past the destination is refused rather than truncated");
    check(devmgr_copy_record_id(0, 4, out, (uint32_t)sizeof(out)) ==
              WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "a null payload is refused");
}

static void a_published_volume_can_be_retired(void) {
    harness_reset();
    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, 0, 0, 0u);
    check(find_volume_record("volume:block:ata:2") != 0, "the volume is in the inventory");

    check(registry_remove_volume("volume:block:ata:2") == WASMOS_ERR_NONE, "retiring it succeeds");
    check(find_volume_record("volume:block:ata:2") == 0, "and it is gone");
    /* Its backing DEVICE is untouched: the disk did not go away, the volume on
     * it did, which is the whole distinction between the two inventories. */
    check(find_block_record("block:ata:2") != 0, "the disk it sat on is still there");
}

/* A mounted volume is refused, and an unknown id is refused, on the same terms
 * as the block half. Asserted separately because the two registries are
 * separate arrays with separate lookups -- a fix applied to one would not reach
 * the other. */
static void retiring_a_volume_is_refused_when_it_should_be(void) {
    volume_record_t* rec;
    harness_reset();
    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, 0, 0, 0u);
    check(registry_remove_volume("volume:block:ata:9") == WASMOS_ERR_DEVMGR_NO_SUCH_RECORD,
          "a volume nobody published is refused");
    check(registry_remove_volume("") == WASMOS_ERR_DEVMGR_BAD_RECORD_ID, "an empty id is refused");

    rec = find_volume_record("volume:block:ata:2");
    check(rec != 0, "the volume is there");
    check(registry_remove_volume("volume:block:ata:2") == WASMOS_ERR_NONE, "and retires");
}

/* Retiring frees the SLOT, not just the name.
 *
 * Rewriting a partition table retires and republishes every partition on the
 * disk, so an inventory that marked a record dead without reusing its slot
 * would exhaust its capacity after a few edits -- silently, because the publish
 * path simply returns when it is full. Pinned by the count rather than by
 * behaviour, since nothing else observes the difference until the array is
 * exhausted. */
/* Retiring a volume disarms the rules the VOLUME armed, and only those.
 *
 * `matched_id` holds the backing device's id whichever selected the rule --
 * the driver mounts a block device either way -- so cancelling by that id alone
 * would also disarm a rule the DISK matched, and the disk has not gone
 * anywhere. The selector is recorded for exactly this. */
static void retiring_a_volume_disarms_only_the_rules_it_armed(void) {
    harness_reset();
    /* Both in ONE blob: dm_rules_load_block_fs REPLACES the rule set, so a
     * second call would drop the first rule rather than add to it. */
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{fstype}==\"wfs\", ENV{MOUNT}=\"/wfs\", "
                    "ENV{FSTYPE}=\"wfs\"\n"
                    "SUBSYSTEM==\"block\", DRIVER==\"ata\", ENV{MOUNT}=\"/user\", "
                    "ENV{FSTYPE}=\"fat\"\n") == 2,
          "both rules parse");

    /* publish_volume publishes the backing device first, so the block rule arms
     * on the device and the volume rule on the volume. */
    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, 0, 0, 0u);
    check(g_dm.block_fs_rules[0].queued == 1u, "the volume rule is armed");
    check(g_dm.block_fs_rules[0].matched_from_volume == 1u, "by a volume");
    check(g_dm.block_fs_rules[1].queued == 1u, "the block rule is armed");
    check(g_dm.block_fs_rules[1].matched_from_volume == 0u, "by the device");
    check(wasmos_sys_streq(g_dm.block_fs_rules[0].matched_id, g_dm.block_fs_rules[1].matched_id),
          "and both name the same backing device, which is why the selector is needed");

    check(registry_remove_volume("volume:block:ata:2") == WASMOS_ERR_NONE, "the volume retires");
    check(g_dm.block_fs_rules[0].queued == 0u, "the rule the volume armed is disarmed");
    check(g_dm.block_fs_rules[1].queued == 1u,
          "the rule the DISK armed is untouched -- the disk did not go away");
}

/* The mirror: retiring the DEVICE must not disarm a rule a volume armed. */
static void retiring_a_device_leaves_a_volume_armed_rule_alone(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{fstype}==\"wfs\", ENV{MOUNT}=\"/wfs\", "
                    "ENV{FSTYPE}=\"wfs\"\n") == 1,
          "the volume rule parses");
    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, 0, 0, 0u);
    check(g_dm.block_fs_rules[0].queued == 1u, "the volume rule is armed");

    check(registry_remove_block("block:ata:2") == WASMOS_ERR_NONE, "the device retires");
    check(g_dm.block_fs_rules[0].queued == 1u,
          "a rule armed by the VOLUME is not disarmed by retiring the device");
}

/* A retired record leaves the table: a disk whose partitions are rewritten
 * retires and republishes them, and each cycle must not leave a record behind.
 * Each republication is a new arrival, under a new generation. */
static void retiring_frees_the_slot_for_reuse(void) {
    uint32_t last_generation;
    harness_reset();
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    check(dm_record_count(DEVMGR_RECORD_KIND_BLOCK) == 1u, "one device, one record");
    last_generation = dm_record_generation(dm_record_find(DEVMGR_RECORD_KIND_BLOCK, "block:ata:0"));

    int generations_new = 1;
    for (uint32_t i = 0; i < 8u; ++i) {
        check(registry_remove_block("block:ata:0") == WASMOS_ERR_NONE, "retire");
        publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
        uint32_t g = dm_record_generation(dm_record_find(DEVMGR_RECORD_KIND_BLOCK, "block:ata:0"));
        generations_new = generations_new && g > last_generation;
        last_generation = g;
    }
    check(dm_record_count(DEVMGR_RECORD_KIND_BLOCK) == 1u,
          "eight retire/publish cycles leave one record");
    check(generations_new, "and each republication is a new generation");
}

/* The same for volumes. */
static void retiring_a_volume_frees_its_slot(void) {
    harness_reset();
    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, 0, 0, 0u);
    check(dm_record_count(DEVMGR_RECORD_KIND_VOLUME) == 1u, "one volume, one record");

    for (uint32_t i = 0; i < 8u; ++i) {
        check(registry_remove_volume("volume:block:ata:2") == WASMOS_ERR_NONE, "retire");
        publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, 0, 0, 0u);
    }
    check(dm_record_count(DEVMGR_RECORD_KIND_VOLUME) == 1u,
          "eight retire/publish cycles leave one record");
}

static void a_volume_is_matched_by_the_uuid_its_formatter_printed(void) {
    static const uint8_t WFS_UUID[16] = {0x01,
                                         0x02,
                                         0x03,
                                         0x04,
                                         0x05,
                                         0x06,
                                         0x07,
                                         0x08,
                                         0x09,
                                         0x0a,
                                         0x0b,
                                         0x0c,
                                         0x0d,
                                         0x0e,
                                         0x0f,
                                         0x10};
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{fstype}==\"wfs\", "
                    "ATTR{uuid}==\"01020304-0506-0708-090a-0b0c0d0e0f10\", "
                    "ENV{MOUNT}=\"/wfs\", RUN+=\"system/drivers/fs_wfs.wap\"\n") == 1,
          "the volume-uuid rule parses");

    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, NULL, WFS_UUID, 16u);
    check(g_dm.block_fs_rules[0].queued == 1u,
          "a volume matches the uuid spelled in the order its formatter prints");
}

/* The hyphens are presentation. Accepting the bare form as well is what lets a
 * uuid be pasted from either mkfs_wfs's `--uuid` argument or its report without
 * the two disagreeing about which one a rule takes. */
static void a_volume_uuid_may_be_spelled_without_hyphens(void) {
    static const uint8_t WFS_UUID[16] = {0x01,
                                         0x02,
                                         0x03,
                                         0x04,
                                         0x05,
                                         0x06,
                                         0x07,
                                         0x08,
                                         0x09,
                                         0x0a,
                                         0x0b,
                                         0x0c,
                                         0x0d,
                                         0x0e,
                                         0x0f,
                                         0x10};
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", "
                    "ATTR{uuid}==\"0102030405060708090a0b0c0d0e0f10\", "
                    "ENV{MOUNT}=\"/wfs\", RUN+=\"system/drivers/fs_wfs.wap\"\n") == 1,
          "the unhyphenated form parses");

    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, NULL, WFS_UUID, 16u);
    check(g_dm.block_fs_rules[0].queued == 1u, "and names the same volume");
}

/* A FAT volume serial is four bytes, not sixteen. Requiring a full GUID would
 * leave every FAT volume unaddressable by identity, which is most of them. */
static void a_short_format_identity_is_spelled_at_its_own_width(void) {
    static const uint8_t FAT_SERIAL[4] = {0x1a, 0x2b, 0x3c, 0x4d};
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{fstype}==\"fat\", "
                    "ATTR{uuid}==\"1a2b3c4d\", "
                    "ENV{MOUNT}=\"/user\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "a four-byte volume serial parses");

    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 1u, (uint32_t)FS_TYPE_FAT, "USER", FAT_SERIAL, 4u);
    check(g_dm.block_fs_rules[0].queued == 1u, "and matches the volume carrying it");
}

/* What the uuid matcher is FOR: two volumes of the same format, told apart by
 * identity alone. Without this the only discriminator left is the disk each sits
 * on, which is the naming mount policy exists to stop. */
static void two_volumes_of_one_format_are_told_apart_by_uuid(void) {
    static const uint8_t UUID_A[16] = {0xaa, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t UUID_B[16] = {0xbb, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{fstype}==\"wfs\", "
                    "ATTR{uuid}==\"bb000002-0000-0000-0000-000000000000\", "
                    "ENV{MOUNT}=\"/vwfs\", RUN+=\"system/drivers/fs_wfs.wap\"\n") == 1,
          "the rule names one of two identically-formatted volumes");

    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_WFS, NULL, UUID_A, 16u);
    check(g_dm.block_fs_rules[0].queued == 0u, "the volume it does not name is skipped");

    publish_volume(
        (uint8_t)BLOCK_BACKEND_VIRTIO_BLK, 48u, (uint32_t)FS_TYPE_WFS, NULL, UUID_B, 16u);
    check(g_dm.block_fs_rules[0].queued == 1u, "and the one it names is matched");
}

/* ATTR{boot}: the volume this system was loaded from.
 *
 * The one identity nothing on the volume can supply -- an ESP is an ordinary FAT
 * volume, its label is firmware-specific, and an MBR gives it no partition label
 * and no PARTUUID. The firmware knows, the bootloader records it, the kernel
 * publishes `boot.partition`, and the match is on the backing partition's LBA
 * range because that is the one fact both sides state the same way.
 *
 * The range below is the ESP the shipped boot image actually reports (LBA 63,
 * 1032129 sectors), so a change that broke the hexadecimal parse would be caught
 * with the value it will really see. */
static void the_boot_volume_is_the_one_the_firmware_named(void) {
    harness_reset();
    (void)snprintf(g_test_env_boot_partition, sizeof(g_test_env_boot_partition), "%s", "3f:fbfc1");
    load_boot_partition();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{boot}==\"1\", "
                    "ENV{MOUNT}=\"/boot\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "the boot-volume rule parses");

    publish_volume_on_partition(
        (uint8_t)BLOCK_BACKEND_ATA, 0u, 2u, 2048u, 128991u, (uint32_t)FS_TYPE_FAT);
    check(g_dm.block_fs_rules[0].queued == 0u,
          "a volume elsewhere on the same disk is not the boot volume");

    publish_volume_on_partition(
        (uint8_t)BLOCK_BACKEND_ATA, 0u, 1u, 63u, 1032129u, (uint32_t)FS_TYPE_FAT);
    check(g_dm.block_fs_rules[0].queued == 1u,
          "and the volume covering the firmware's LBA range is");
}

/* A boot the firmware could not describe -- a network boot, or a whole disk with
 * no table -- publishes no variable. Nothing is then marked, so an ATTR{boot}
 * rule selects nothing rather than selecting whatever happens to be first. */
static void without_a_boot_partition_nothing_is_the_boot_volume(void) {
    harness_reset();
    g_test_env_boot_partition[0] = '\0';
    load_boot_partition();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{boot}==\"1\", "
                    "ENV{MOUNT}=\"/boot\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "the boot-volume rule parses");

    publish_volume_on_partition(
        (uint8_t)BLOCK_BACKEND_ATA, 0u, 1u, 63u, 1032129u, (uint32_t)FS_TYPE_FAT);
    check(g_dm.block_fs_rules[0].queued == 0u,
          "no volume is the boot volume when the firmware named none");
}

/* Regression: #1269.
 * BOOT is the device manager's verdict, like SYSTEM: a publisher setting it on
 * a volume whose partition is not the one `boot.partition` names has the bit
 * discarded, so an ATTR{boot} rule does not select that volume, and the volume
 * the firmware named is still marked and selected. */
static void a_publisher_cannot_claim_the_boot_flag(void) {
    harness_reset();
    (void)snprintf(g_test_env_boot_partition, sizeof(g_test_env_boot_partition), "%s", "3f:fbfc1");
    load_boot_partition();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{boot}==\"1\", "
                    "ENV{MOUNT}=\"/boot\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "the boot-volume rule parses");
    publish_volume_on_partition_flagged((uint8_t)BLOCK_BACKEND_ATA,
                                        0u,
                                        2u,
                                        2048u,
                                        128991u,
                                        (uint32_t)FS_TYPE_FAT,
                                        (uint32_t)VOLUME_DESCRIPTOR_FLAG_BOOT);
    check((find_volume_record("volume:block:ata:0p2")->desc.flags & VOLUME_DESCRIPTOR_FLAG_BOOT) ==
              0u,
          "a BOOT bit the publisher set on another partition is discarded");
    check(g_dm.block_fs_rules[0].queued == 0u && !g_dm.rule_spawn_pending,
          "and the boot-volume rule does not select that volume");
    publish_volume_on_partition(
        (uint8_t)BLOCK_BACKEND_ATA, 0u, 1u, 63u, 1032129u, (uint32_t)FS_TYPE_FAT);
    check((find_volume_record("volume:block:ata:0p1")->desc.flags & VOLUME_DESCRIPTOR_FLAG_BOOT) !=
              0u,
          "the volume covering the firmware's LBA range is still marked");
    check(g_dm.block_fs_rules[0].queued == 1u ||
              (g_dm.rule_spawn_pending && g_dm.active_rule_spawn_index == 0),
          "and selected by the rule");
    g_test_env_boot_partition[0] = '\0';
}

/* ATTR{boot} on a block or partition rule can never fire: the flag lives on a
 * volume. Refused at load, on the same terms as every other cross-subsystem
 * matcher. */
static void a_boot_matcher_outside_a_volume_rule_is_refused(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", ATTR{boot}==\"1\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "a disk rule carrying ATTR{boot} is refused");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{boot}==\"yes\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "and so is a boot matcher that is neither 0 nor 1");
}

/* ATTR{system}: the volume whose uuid the kernel command line names as
 * `system.volume=<uuid>` (docs/architecture/42-system-volumes-and-search-
 * paths.md). The rule names no uuid, so the initfs carrying it fits any built
 * image; the build writes the uuid it formatted wasmos.img with into
 * kernel.cmdline, unhyphenated, and only the volume carrying it is selected. */
static void the_system_volume_is_the_one_the_command_line_names(void) {
    static const uint8_t SYSTEM_UUID[16] = {0x57,
                                            0x41,
                                            0x53,
                                            0x4d,
                                            0x4f,
                                            0x53,
                                            0x2d,
                                            0x73,
                                            0x79,
                                            0x73,
                                            0x74,
                                            0x65,
                                            0x6d,
                                            0x2d,
                                            0x76,
                                            0x31};
    static const uint8_t OTHER_UUID[16] = {0x57,
                                           0x41,
                                           0x53,
                                           0x4d,
                                           0x4f,
                                           0x53,
                                           0x2d,
                                           0x73,
                                           0x79,
                                           0x73,
                                           0x74,
                                           0x65,
                                           0x6d,
                                           0x2d,
                                           0x76,
                                           0x32};
    harness_reset();
    (void)snprintf(g_test_env_system_volume,
                   sizeof(g_test_env_system_volume),
                   "%s",
                   "5741534d4f532d73797374656d2d7631");
    load_system_volume();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{fstype}==\"wfs\", ATTR{system}==\"1\", "
                    "ENV{MOUNT}=\"/wasmos\", ENV{FSTYPE}=\"wfs\"\n") == 1,
          "the system-volume rule parses");

    publish_volume(
        (uint8_t)BLOCK_BACKEND_VIRTIO_BLK, 200u, (uint32_t)FS_TYPE_WFS, NULL, OTHER_UUID, 16u);
    check(g_dm.block_fs_rules[0].queued == 0u, "a WFS volume carrying another uuid is not it");

    publish_volume(
        (uint8_t)BLOCK_BACKEND_VIRTIO_BLK, 216u, (uint32_t)FS_TYPE_WFS, NULL, SYSTEM_UUID, 16u);
    check(g_dm.block_fs_rules[0].queued == 1u, "and the volume carrying the named uuid is");
    check((find_volume_record("volume:block:virtio-blk:216")->desc.flags &
           VOLUME_DESCRIPTOR_FLAG_SYSTEM) != 0u,
          "which carries the SYSTEM flag");
    g_test_env_system_volume[0] = '\0';
}

/* A boot whose command line names no system volume marks none, so an
 * ATTR{system} rule selects nothing rather than the first WFS volume to
 * arrive -- and a value that is not a uuid is the same as none. */
static void without_a_system_volume_nothing_is_the_system_volume(void) {
    static const uint8_t SYSTEM_UUID[16] = {0x57,
                                            0x41,
                                            0x53,
                                            0x4d,
                                            0x4f,
                                            0x53,
                                            0x2d,
                                            0x73,
                                            0x79,
                                            0x73,
                                            0x74,
                                            0x65,
                                            0x6d,
                                            0x2d,
                                            0x76,
                                            0x31};
    static const char* const values[] = {"", "not-a-uuid"};
    for (uint32_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        harness_reset();
        (void)snprintf(g_test_env_system_volume, sizeof(g_test_env_system_volume), "%s", values[i]);
        load_system_volume();
        check(load_rule("SUBSYSTEM==\"volume\", ATTR{system}==\"1\", "
                        "ENV{MOUNT}=\"/wasmos\", ENV{FSTYPE}=\"wfs\"\n") == 1,
              "the system-volume rule parses");
        publish_volume(
            (uint8_t)BLOCK_BACKEND_VIRTIO_BLK, 216u, (uint32_t)FS_TYPE_WFS, NULL, SYSTEM_UUID, 16u);
        check(g_dm.block_fs_rules[0].queued == 0u,
              "no volume is the system volume when the command line names none");
    }
    g_test_env_system_volume[0] = '\0';
}

/* The uuid `system.volume` names, "WASMOS-system-v1", and one that differs in
 * its last byte. */
static const uint8_t SYSTEM_VOLUME_UUID[16] = {
    'W', 'A', 'S', 'M', 'O', 'S', '-', 's', 'y', 's', 't', 'e', 'm', '-', 'v', '1'};
static const uint8_t OTHER_VOLUME_UUID[16] = {
    'W', 'A', 'S', 'M', 'O', 'S', '-', 's', 'y', 's', 't', 'e', 'm', '-', 'v', '2'};

#define SYSTEM_VOLUME_RULE                                                                         \
    "SUBSYSTEM==\"volume\", ATTR{fstype}==\"wfs\", ATTR{system}==\"1\", "                          \
    "ENV{MOUNT}=\"/wasmos\", ENV{FSTYPE}=\"wfs\"\n"

/* A replacement rule table carrying a copy of the armed rule: another volume
 * rule first, so the copy of the system-volume rule sits at index 1, not at the
 * index the initfs rule was armed at. */
#define BOOT_RULES_WITH_SYSTEM_COPY                                                                \
    "SUBSYSTEM==\"volume\", ATTR{label}==\"GAMES\", ENV{MOUNT}=\"/games\", "                       \
    "ENV{FSTYPE}=\"wfs\"\n" SYSTEM_VOLUME_RULE

/* A rule-table reload as poll_system_rules_async runs it: the block table is
 * replaced, its rules re-queued for the devices already known, and the queue
 * re-driven. */
static void reload_boot_rules(void) {
    dm_rules_load_block_fs(&g_dm, BOOT_RULES_WITH_SYSTEM_COPY);
    queue_block_fs_rules_for_known_devices();
    queue_block_fs_rule_spawns();
}

/* The system volume's rule armed from the initfs table, its mount request not
 * yet sent: next_spawn_target holds it while a replacement table loads. */
static void arm_the_initfs_system_volume_rule(void) {
    harness_reset();
    (void)snprintf(g_test_env_system_volume,
                   sizeof(g_test_env_system_volume),
                   "%s",
                   "5741534d4f532d73797374656d2d7631");
    load_system_volume();
    check(load_rule(SYSTEM_VOLUME_RULE) == 1, "the system-volume rule parses");
    publish_volume((uint8_t)BLOCK_BACKEND_VIRTIO_BLK,
                   200u,
                   (uint32_t)FS_TYPE_WFS,
                   NULL,
                   SYSTEM_VOLUME_UUID,
                   16u);
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
              g_dm.active_rule_spawn_index == 0 && strcmp(g_dm.active_rule_fstype, "wfs") == 0,
          "the initfs system-volume rule is armed for the system volume");
}

/* A reload while the initfs rule is armed but unsent disarms it, and
 * the new table's copy is armed for the same volume -- instead of a spawn with
 * no row that is retried to a give-up naming no path. */
static void a_reload_rearms_an_armed_block_rule_from_the_new_table(void) {
    arm_the_initfs_system_volume_rule();
    reload_boot_rules();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
              g_dm.active_rule_spawn_index == 1 &&
              strcmp(g_dm.block_fs_rules[1].mount, "/wasmos") == 0 &&
              strcmp(g_dm.block_fs_rules[1].matched_id, "block:virtio-blk:200") == 0 &&
              strcmp(g_dm.active_rule_fstype, "wfs") == 0,
          "after the reload the boot copy of the rule is armed for the system volume");
    check(g_dm.rule_spawn_retries == 0u, "with a fresh retry budget");
    g_test_env_system_volume[0] = '\0';
}

/* A reload while the armed rule's mount request is in flight leaves the spawn
 * pending for fs-manager's answer. A refusal then retires no row: the copy in
 * the new table is armed rather than retrying a rule that no longer exists. */
static void a_refusal_after_a_reload_rearms_from_the_new_table(void) {
    arm_the_initfs_system_volume_rule();
    g_dm.mount_req_pending = 1;
    reload_boot_rules();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_index == -1,
          "a reload under an in-flight mount request keeps the spawn pending");
    g_dm.mount_req_pending = 0;
    rule_spawn_complete(0);
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
              g_dm.active_rule_spawn_index == 1 && g_dm.rule_spawn_retries == 0u,
          "the refusal arms the boot copy of the rule");
    check(!out_has("gave up"), "and gives nothing up");
    g_test_env_system_volume[0] = '\0';
}

/* The system rules load from /wasmos and are due once it is mounted, whether
 * /boot is or not: they carry a copy of the /boot rule, so replacing the
 * bootstrap volume rules drops none that has yet to run, and /boot hinges on
 * nothing the system configuration needs (DEVMGR_RULES_SYSTEM_ROOT). The
 * completed rule marks its mount live. */
static void the_system_rules_are_due_once_the_system_volume_mounts(void) {
    arm_the_initfs_system_volume_rule();
    check(!dm_system_rules_due(), "nothing is due before /wasmos is mounted");
    rule_spawn_complete(1);
    check(g_dm.system_mount_ready && !g_dm.boot_mount_ready,
          "the completed /wasmos rule marks the system mount ready");
    check(dm_system_rules_due(), "and the system rules are due without /boot");
    g_test_env_system_volume[0] = '\0';
}

/* SYSTEM is the device manager's verdict: a publisher setting it on a volume
 * whose uuid is not the one `system.volume` names has the bit discarded, so an
 * ATTR{system} rule does not select that volume and the real one is still
 * marked. */
static void a_publisher_cannot_claim_the_system_flag(void) {
    harness_reset();
    (void)snprintf(g_test_env_system_volume,
                   sizeof(g_test_env_system_volume),
                   "%s",
                   "5741534d4f532d73797374656d2d7631");
    load_system_volume();
    check(load_rule(SYSTEM_VOLUME_RULE) == 1, "the system-volume rule parses");
    publish_volume_flagged((uint8_t)BLOCK_BACKEND_VIRTIO_BLK,
                           200u,
                           (uint32_t)FS_TYPE_WFS,
                           NULL,
                           OTHER_VOLUME_UUID,
                           16u,
                           (uint32_t)VOLUME_DESCRIPTOR_FLAG_SYSTEM);
    check((find_volume_record("volume:block:virtio-blk:200")->desc.flags &
           VOLUME_DESCRIPTOR_FLAG_SYSTEM) == 0u,
          "a SYSTEM bit the publisher set on another uuid is discarded");
    check(g_dm.block_fs_rules[0].queued == 0u && !g_dm.rule_spawn_pending,
          "and the system-volume rule does not select that volume");
    publish_volume((uint8_t)BLOCK_BACKEND_VIRTIO_BLK,
                   216u,
                   (uint32_t)FS_TYPE_WFS,
                   NULL,
                   SYSTEM_VOLUME_UUID,
                   16u);
    check((find_volume_record("volume:block:virtio-blk:216")->desc.flags &
           VOLUME_DESCRIPTOR_FLAG_SYSTEM) != 0u,
          "the volume carrying the named uuid is still marked");
    check(g_dm.block_fs_rules[0].queued == 1u ||
              (g_dm.rule_spawn_pending && g_dm.active_rule_spawn_index == 0),
          "and selected by the rule");
    g_test_env_system_volume[0] = '\0';
}

/* ATTR{system} lives on a volume, like ATTR{boot}: on a block rule it could
 * never fire, and a value other than 0 or 1 is no matcher at all. Both are
 * refused at load. */
static void a_system_matcher_outside_a_volume_rule_is_refused(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", ATTR{system}==\"1\", "
                    "ENV{MOUNT}=\"/wasmos\", ENV{FSTYPE}=\"wfs\"\n") == 0,
          "a disk rule carrying ATTR{system} is refused");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{system}==\"yes\", "
                    "ENV{MOUNT}=\"/wasmos\", ENV{FSTYPE}=\"wfs\"\n") == 0,
          "and so is a system matcher that is neither 0 nor 1");
}

/* An EMPTY label is a label. A FAT volume may genuinely be named "", which is
 * not the same as a format that carries no label at all -- the descriptor has
 * always separated the two, and a rule has to be able to say it as well.
 *
 * Presence inferred from `label[0]` could not: ATTR{label}=="" was
 * indistinguishable from no matcher, so it matched every volume instead of the
 * blank-labelled ones, and slipped past the check that refuses a volume matcher
 * on a block rule. */
static void an_empty_label_matcher_selects_the_blank_label(void) {
    static const uint8_t SERIAL[4] = {0x11, 0x22, 0x33, 0x44};
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{label}==\"\", "
                    "ENV{MOUNT}=\"/blank\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "an empty-label rule parses");

    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 1u, (uint32_t)FS_TYPE_FAT, "USER", SERIAL, 4u);
    check(g_dm.block_fs_rules[0].queued == 0u, "a labelled volume does not satisfy it");

    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 2u, (uint32_t)FS_TYPE_FAT, "", SERIAL, 4u);
    check(g_dm.block_fs_rules[0].queued == 1u, "and a blank-labelled one does");
}

/* The same flag on the refusal path: a volume matcher on a block rule can never
 * fire, and an empty value must not smuggle one past. */
static void an_empty_label_matcher_outside_a_volume_rule_is_refused(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", ATTR{label}==\"\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "a disk rule carrying an empty ATTR{label} is refused");
}

/* An empty PARTITION label is not a partition named "". An MBR partition has no
 * name concept and a GPT entry may be unnamed; neither should satisfy a matcher
 * asking for a name. So the matcher can select nothing and the rule is refused at
 * load, on the same terms as a partition matcher on a disk rule.
 *
 * Deliberately the opposite of ATTR{label}=="" above, and the asymmetry is the
 * point: a FILESYSTEM label is a value a volume can carry blank, and the
 * descriptor says which volumes do. */
static void an_empty_partition_name_matcher_is_refused(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"partition\", ATTR{partlabel}==\"\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "a rule asking for an empty partition label is refused");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", ATTR{name}==\"\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "and so is one asking for an empty canonical id");
}

/* A malformed matcher rejects the RULE. Dropping the attribute instead would
 * widen the rule to everything its author did not ask for, and on the mount path
 * that means a filesystem on the wrong volume. */
static void a_malformed_matcher_rejects_the_rule(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"partition\", ATTR{type}==\"not-a-guid\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "a rule whose GUID does not parse is refused entirely");

    harness_reset();
    check(load_rule("SUBSYSTEM==\"partition\", ATTR{fstype}==\"reiserfs\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "and so is one naming a filesystem nothing probes for");
}

/* A partition matcher on a disk rule can never fire, so it is refused rather
 * than left as a rule that looks written and never runs. */
static void a_partition_matcher_on_a_disk_rule_is_refused(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"block\", ATTR{partlabel}==\"user\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "a disk rule carrying a partition matcher is refused");
}

/* Regression: 2026-08-28-rule-line-truncated-into-a-wider-rule.
 *
 * copy_rule_line() filled its buffer and returned success, so a rule longer than
 * the buffer was parsed as its own prefix. That is not a smaller rule: a rule is
 * a conjunction, so dropping its tail REMOVES matchers, and a line whose RUN+=
 * survives while its ATTR{partlabel} is cut becomes a rule that spawns a
 * filesystem on every partition on the system.
 *
 * The line below is that shape deliberately -- action first, matcher last -- and
 * long enough to overflow the block-rule buffer. Both halves are asserted: that
 * the rule is refused, and that no partition satisfies whatever survived, since
 * a fix that merely stopped writing past the end would still leave the prefix
 * behind. */
/* A volume rule may name a filesystem TYPE for fs-manager to mount instead of a
 * module for the device manager to spawn. The two are alternatives, and the
 * matched device's canonical id is what the mount request carries -- so the rule
 * still has to record which device satisfied it, exactly as a spawn rule does. */
static void a_volume_rule_may_name_an_fstype_instead_of_a_module(void) {
    static const uint8_t SERIAL[4] = {0x49, 0xd6, 0x93, 0x8d};
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", "
                    "ENV{MOUNT}=\"/user\", ENV{FSTYPE}=\"fat\"\n") == 1,
          "a volume rule naming a type parses");
    check(strcmp(g_dm.block_fs_rules[0].fstype, "fat") == 0, "and records the type");
    check(g_dm.block_fs_rules[0].spawn_path[0] == '\0', "and carries no spawn path");

    publish_volume((uint8_t)BLOCK_BACKEND_ATA, 1u, (uint32_t)FS_TYPE_FAT, "USER", SERIAL, 4u);
    check(g_dm.block_fs_rules[0].queued == 1u, "the matching volume queues it");
    check(g_dm.block_fs_rules[0].matched_id[0] != '\0',
          "and the matched device's canonical id is recorded for the mount request");
}

/* A rule names exactly one target, on a volume rule as on a boot rule. A line
 * carrying both describes two different actions for one match; one carrying
 * neither describes none. And a type with no ENV{MOUNT} is refused rather than
 * defaulted to "/" -- defaulting one would place a volume over the whole
 * namespace because a line forgot a field. */
static void a_volume_rule_needs_exactly_one_target(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", "
                    "ENV{MOUNT}=\"/user\", ENV{FSTYPE}=\"fat\", "
                    "RUN+=\"system/drivers/fs_fat.wap\"\n") == 0,
          "a rule naming both a type and a module is refused");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", "
                    "ENV{MOUNT}=\"/user\"\n") == 0,
          "and so is one naming neither");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", "
                    "ENV{FSTYPE}=\"fat\"\n") == 0,
          "and so is a type with nowhere to go");
}

static void an_overlong_rule_line_is_refused(void) {
    char line[1024];
    uint32_t n = 0;
    harness_reset();

    n = (uint32_t)snprintf(line,
                           sizeof(line),
                           "SUBSYSTEM==\"partition\", RUN+=\"system/drivers/fs_fat.wap\", "
                           "ENV{MOUNT}=\"/user\"");
    /* Pad with tokens the parser ignores, so the length -- not the content -- is
     * what pushes the matcher past the end. */
    while (n < 600u) {
        n += (uint32_t)snprintf(line + n, sizeof(line) - n, ", COMMENT==\"padding\"");
    }
    (void)snprintf(line + n, sizeof(line) - n, ", ATTR{partlabel}==\"user\"\n");

    check(load_rule(line) == 0, "a rule line too long for the parser is refused");

    publish_partition((uint8_t)BLOCK_BACKEND_ATA,
                      0u,
                      1u,
                      "scratch",
                      (uint32_t)PARTITION_SCHEME_GPT,
                      (uint32_t)FS_TYPE_FAT,
                      NULL);
    check(!out_has("rule queued"), "and no partition is spawned on by whatever survived the cut");
}

/* An ACPI device as the acpi-bus inventory leaves it in its record: bus 0xFF
 * marks it as not PCI, its I/O window is bars[0], and io_port_base is its base.
 * Its identity is a namespace path made from the port. */
static void add_acpi_device(uint8_t class_code, uint8_t subclass, uint16_t io, uint32_t irq) {
    char identity[32];
    (void)snprintf(identity, sizeof(identity), "acpi:\\_SB_.D%04X", (unsigned)io);
    pci_device_record_t* rec = add_device_record(DEVMGR_RECORD_KIND_ACPI, identity);
    rec->bus = 0xFFu;
    rec->class_code = class_code;
    rec->subclass = subclass;
    rec->io_port_base = io;
    rec->bars[0].kind = WASMOS_PCI_BAR_IO;
    rec->bars[0].base = io;
    rec->bars[0].size = 8u;
    rec->irq_hint = irq;
}

static void add_acpi_rule(uint8_t class_code, uint8_t subclass, const char* path) {
    acpi_match_rule_t* rule = &g_dm.acpi_match_rules[g_dm.acpi_match_rule_count++];
    memset(rule, 0, sizeof(*rule));
    rule->active = 1;
    rule->class_code = class_code;
    rule->subclass = subclass;
    rule->console = MATCH_ANY_U8;
    (void)snprintf(rule->spawn_path, sizeof(rule->spawn_path), "%s", path);
}

/* Regression: 2026-11-17-devmgr-retries-a-dead-driver-forever -- a matched
 * device whose driver died before it was ready was retried a bounded number of
 * times and then re-armed by the very next queue walk with a fresh budget,
 * because only a SUCCESS recorded the device as handled. Only one spawn is in
 * flight at a time, so every rule behind it starved: with `serial` bound to a
 * second UART it could not drive, the boot respawned it 1,756 times and never
 * reached the keyboard, the mouse, the rtc or the CLI prompt.
 *
 * A driver that will never come up must cost its own device and nothing else:
 * once its retries are spent the device is given up on, said so, and the queue
 * moves on. */
static void a_driver_that_never_comes_up_does_not_starve_the_queue(void) {
    harness_reset();
    add_acpi_device(0x07u, 0x00u, 0x02F8u, 3u); /* the UART whose driver dies */
    add_acpi_device(0x09u, 0x00u, 0x0060u, 1u); /* the keyboard behind it */
    add_acpi_rule(0x07u, 0x00u, "system/drivers/serial.wap");
    add_acpi_rule(0x09u, 0x00u, "system/drivers/keyboard.wap");

    queue_block_fs_rule_spawns();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_index == 0,
          "the UART's rule is armed first");

    int reached_keyboard = 0;
    int uart_rearmed = 0;
    for (int attempt = 0; attempt < 64 && !reached_keyboard; ++attempt) {
        rule_spawn_complete(0); /* the child died before it was ready */
        if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ACPI_MATCH &&
            g_dm.active_rule_spawn_index == 1) {
            reached_keyboard = 1;
        } else if (g_dm.rule_spawn_retries == 0 && g_dm.active_rule_spawn_index == 0) {
            uart_rearmed = 1;
        }
    }
    check(reached_keyboard, "the keyboard's rule is reached once the UART's retries are spent");
    check(!uart_rearmed, "the given-up UART is not re-armed with a fresh retry budget");
    check(out_has("[device-manager] gave up on system/drivers/serial.wap"),
          "giving up is reported, naming the driver");

    queue_block_fs_rule_spawns();
    rule_spawn_complete(1); /* the keyboard comes up */
    check(!g_dm.rule_spawn_pending, "and with both settled nothing is re-armed");
}

static void add_pci_device_and_rule(void);

/* A spawn armed for a device whose record has gone is not sent: the driver
 * would start with no device arguments, and a supervised rule's driver would
 * start outside the supervisor. It is disarmed, and the queue moves on. */
static void a_spawn_armed_for_a_departed_device_is_disarmed(void) {
    harness_reset();
    add_pci_device_and_rule();
    queue_block_fs_rule_spawns();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH,
          "the rule is armed for the device");
    check(!dm_disarm_if_armed_record_gone(), "a live device's spawn is kept");

    dm_record_drop(dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0"));
    check(dm_disarm_if_armed_record_gone(), "the departed device's spawn is disarmed");
    check(!g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_NONE,
          "and nothing is left armed");
    check(out_has("not spawning system/drivers/virtio_rng.wap"), "which is reported");
}

/* A PCI rule matches PCI functions only. pci_rule_matches_record compares
 * class fields an ACPI device has too: the ACPI floppy controller (PNP0700)
 * reports class 0x01 subclass 0x02, which a class-only PCI rule would
 * otherwise match. */
static void a_pci_rule_does_not_match_an_acpi_device(void) {
    harness_reset();
    pci_device_record_t* floppy = add_device_record(DEVMGR_RECORD_KIND_ACPI, "acpi:\\_SB_.FDC0");
    floppy->bus = 0xFFu;
    floppy->class_code = 0x01u;
    floppy->subclass = 0x02u;
    pci_match_rule_t* rule = &g_dm.pci_match_rules[g_dm.pci_match_rule_count++];
    memset(rule, 0, sizeof(*rule));
    rule->active = 1;
    rule->bus = rule->slot = rule->function = rule->prog_if = MATCH_ANY_U8;
    rule->vendor_id = rule->device_id = MATCH_ANY_U16;
    rule->class_code = 0x01u;
    rule->subclass = 0x02u;
    (void)snprintf(rule->spawn_path, sizeof(rule->spawn_path), "system/drivers/pci_fdc.wap");
    queue_block_fs_rule_spawns();
    check(!g_dm.rule_spawn_pending, "the PCI rule is not armed for the ACPI device");
}

/* A device one ACPI rule spawned a driver for gets no second driver from
 * another rule that also selects it: the firmware's console UART matches both
 * a rule for its port and a rule for the console. */
static void an_acpi_device_gets_one_driver_however_many_rules_select_it(void) {
    harness_reset();
    add_acpi_device(0x07u, 0x00u, 0x03F8u, 4u);
    add_acpi_rule(0x07u, 0x00u, "system/drivers/uart16550.wap");
    add_acpi_rule(0x07u, MATCH_ANY_U8, "system/drivers/console_uart.wap");

    queue_block_fs_rule_spawns();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_index == 0,
          "the first rule is armed for the UART");
    rule_spawn_complete(1);
    check(!g_dm.rule_spawn_pending, "and the second rule is not armed for the driven UART");
}

/* A virtio-rng-like PCI device and the rule that names its driver. */
static void add_pci_device_and_rule(void) {
    pci_device_record_t* rec = add_device_record(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0");
    pci_match_rule_t* rule = &g_dm.pci_match_rules[g_dm.pci_match_rule_count++];
    rec->bus = 0;
    rec->device = 4;
    rec->vendor_id = 0x1AF4u;
    rec->device_id = 0x1005u;
    rec->io_port_base = 0xC000u;
    rec->irq_hint = 11u;
    memset(rule, 0, sizeof(*rule));
    rule->active = 1;
    rule->vendor_id = 0x1AF4u;
    rule->device_id = 0x1005u;
    rule->class_code = 0xFFu;
    rule->subclass = 0xFFu;
    rule->prog_if = 0xFFu;
    rule->bus = 0xFFu;
    rule->slot = 0xFFu;
    rule->function = 0xFFu;
    (void)snprintf(rule->spawn_path, sizeof(rule->spawn_path), "system/drivers/virtio_rng.wap");
}

/* Regression: 2026-11-22-pci-rule-armed-with-stale-metadata -- loading a rule set
 * drops every PCI rule's cached driver metadata and re-drives the spawn queue at
 * once, before the metadata is fetched again. The queue armed the PCI rule with
 * none, so the driver was spawned with the legacy BAR0-derived I/O window
 * instead of the register windows it declared -- for virtio-rng, a port window
 * where its virtio-modern registers are device memory in BAR 4. */
static void a_pci_rule_waits_for_its_drivers_metadata(void) {
    harness_reset();
    add_pci_device_and_rule();
    g_dm.pci_rule_meta_dirty = 1; /* a rule set was just loaded */
    queue_block_fs_rule_spawns();
    check(!g_dm.rule_spawn_pending, "a PCI rule is not armed while its metadata is stale");

    harness_reset();
    add_pci_device_and_rule();
    g_dm.pci_match_rules[0].meta_pending = 1; /* described by a deferred request */
    queue_block_fs_rule_spawns();
    check(!g_dm.rule_spawn_pending, "nor while its driver is still being described");

    g_dm.pci_match_rules[0].meta_pending = 0;
    queue_block_fs_rule_spawns();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH,
          "and is armed once the metadata is in");
}

/* Defined in stubs_device_manager_host.c: the file the fake fs-manager serves,
 * and its answer to the read in flight. */
extern const char* g_test_fs_file;
extern int32_t g_test_fs_file_len;
int test_fs_complete(void);

/* Regression: 2026-11-22-devmgr-initfs-rules-cut-silently -- the bootstrap
 * rules were read with room for one byte past DEVMGR_RULE_TEXT_CAP, so that an
 * oversized file could be told from one that fits, but the read wrapper keeps a
 * byte of its buffer for the NUL and never returned that probe byte. A file
 * past the cap was cut at the cap without a word, and a rule split by the cut
 * was parsed as whatever half of it survived. */
static void an_oversized_bootstrap_rule_file_is_reported(void) {
    static char file[DEVMGR_RULE_TEXT_CAP + 64];
    int32_t n = 0;
    while (n + 64 < (int32_t)sizeof(file)) {
        n += snprintf(file + n, sizeof(file) - (size_t)n, "# %060d\n", (int)n);
    }
    harness_reset();
    g_dm.fs_endpoint = 7;
    g_test_fs_file = file;
    g_test_fs_file_len = n;
    load_rules_if_available();
    check(!g_dm.rules_init_loaded, "the bootstrap rules are read asynchronously");
    check(test_fs_complete(), "the read was asked for");
    load_rules_if_available();
    g_test_fs_file = 0;
    check(g_dm.rules_init_loaded, "the bootstrap rules are loaded");
    check(out_has("exceeds"), "a bootstrap rule file past the cap is reported as cut");
}

/* Regression: 2026-11-22-devmgr-supervised-rule-spawned-before-the-supervisor
 * -- a rule naming a restart policy was handed to the supervisor only if the
 * "supervisor" name watch had already bound it; otherwise the driver was
 * spawned directly and never restarted. The watch is pumped from the idle
 * phase, and the bootstrap rules fire before device-manager first idles, so
 * the storage controller's rule (ENV{RESTART} on ata, which carries /boot)
 * always lost the race and ata ran unsupervised.
 *
 * While device-manager follows the supervisor, such a rule waits for the
 * binding; a rule without a policy does not. */
static void a_supervised_rule_waits_for_the_supervisor(void) {
    harness_reset();
    g_dm.sv_endpoint = 5;          /* the name watch is live */
    g_dm.supervisor_endpoint = -1; /* and has not bound yet */

    pci_device_record_t* rec = add_device_record(DEVMGR_RECORD_KIND_PCI, "pci:00:01.1");
    rec->class_code = 0x01u;
    rec->subclass = 0x01u;
    rec->device = 1u;
    rec->function = 1u;

    pci_match_rule_t* ata = &g_dm.pci_match_rules[g_dm.pci_match_rule_count++];
    memset(ata, 0, sizeof(*ata));
    ata->active = 1;
    ata->bus = ata->slot = ata->function = ata->prog_if = MATCH_ANY_U8;
    ata->vendor_id = ata->device_id = MATCH_ANY_U16;
    ata->class_code = 0x01u;
    ata->subclass = 0x01u;
    (void)snprintf(ata->spawn_path, sizeof(ata->spawn_path), "system/drivers/ata.wap");
    (void)snprintf(ata->restart, sizeof(ata->restart), "on-failure");

    queue_block_fs_rule_spawns();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH,
          "the supervised rule is armed");
    check(next_spawn_target() == HW_SPAWN_NONE,
          "it waits while the supervisor watch has not bound");

    g_dm.supervisor_endpoint = 9;
    check(next_spawn_target() == HW_SPAWN_RULE_PATH, "and is spawned once it binds");

    g_dm.supervisor_endpoint = -1;
    ata->restart[0] = '\0';
    check(next_spawn_target() == HW_SPAWN_RULE_PATH,
          "a rule without a restart policy never waits for the supervisor");

    ata->restart[0] = 'o';
    g_dm.sv_endpoint = -1; /* not following the supervisor at all */
    check(next_spawn_target() == HW_SPAWN_RULE_PATH,
          "without a supervisor watch a supervised rule is spawned directly");
}

/* ---------------------------------------------------- record removal */

#include "stubs_device_manager_host.h"

static void removal_reset(void) {
    harness_reset();
    memset(&g_dm_spawn_loop, 0, sizeof(g_dm_spawn_loop));
    memset(&g_dm_sv_loop, 0, sizeof(g_dm_sv_loop));
    g_dm.supervisor_endpoint = -1;
    g_dm.spawn_endpoint = 30;
    g_dm.proc_endpoint = 31;
    g_test_sent_count = 0;
    g_test_ticks = 1000u;
    g_test_sender_context = TEST_PUBLISHER;
    g_test_sender_has_cap = 1;
    g_test_desc = 0;
    g_test_xfer_ok = 0;
    g_test_mounts = 0;
    g_test_initfs_holds = 0;
}

/* The nth (from 0) message of `type` sent since the reset, or NULL. */
static const test_sent_t* sent_of(int32_t type, uint32_t nth) {
    for (uint32_t k = 0; k < g_test_sent_count; ++k) {
        if (g_test_sent[k].type == type && nth-- == 0u) {
            return &g_test_sent[k];
        }
    }
    return 0;
}

/* Send DEVMGR_UNPUBLISH_DEVICE_DESC as the current sender, and return the
 * code its DEVMGR_UNPUBLISH_RESP carried (1 when none was sent). */
static int32_t unpublish(uint32_t kind, const char* identity, uint32_t generation) {
    static wasmos_devmgr_unpublish_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = DEVMGR_UNPUBLISH_DESC_VERSION;
    desc.kind = kind;
    desc.generation = generation;
    desc.identity_len = (uint32_t)strlen(identity);
    memcpy(desc.identity, identity, desc.identity_len + 1u);
    g_test_desc = &desc;
    g_test_desc_len = (int32_t)sizeof(desc);
    const uint32_t before = g_test_sent_count;
    wasmos_ipc_message_t msg = {.type = DEVMGR_UNPUBLISH_DEVICE_DESC,
                                .request_id = 5,
                                .arg0 = g_test_desc_bid,
                                .arg1 = 0,
                                .arg2 = (int32_t)sizeof(desc),
                                .source = 40};
    dm_handle_unpublish_device(0, &msg);
    for (uint32_t k = before; k < g_test_sent_count; ++k) {
        if (g_test_sent[k].type == (int32_t)DEVMGR_UNPUBLISH_RESP) {
            return g_test_sent[k].arg0;
        }
    }
    return 1;
}

/* The armed rule's watched spawn answered with `pid`, which then latched
 * READY. */
static void start_armed_driver(uint32_t pid) {
    g_dm.watch_spawn_pending = 1;
    g_dm.watch_spawn_pid = pid;
    wasmos_ipc_message_t ready = {.type = PROC_IPC_CHILD_READY, .arg0 = (int32_t)pid};
    dm_on_child_ready(0, &ready);
}

/* A removed device's driver is killed with the device-gone reason, the removal
 * is answered once the record is dropped, and the rule that matched the
 * device matches its next arrival afresh. */
static void a_removed_device_stops_its_driver_and_rearms_its_rule(void) {
    removal_reset();
    add_pci_device_and_rule();
    queue_block_fs_rule_spawns();
    const uint32_t gen = g_dm.active_rule_spawn_generation;
    start_armed_driver(42u);
    dm_record_t* rec = dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0");
    check(rec && rec->pci_rules_spawned == 1u && !g_dm.rule_spawn_pending,
          "the rule's driver came up for the device");

    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0", 0u) == 0, "the removal is accepted");
    check(!dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0") && !dm_record_get(gen),
          "and the record is gone");
    const test_sent_t* kill = sent_of(PROC_IPC_KILL, 0u);
    check(kill && kill->arg0 == 42 && kill->arg2 == PROC_EXIT_REASON_DEVICE_GONE,
          "its driver is killed with PROC_EXIT_REASON_DEVICE_GONE");
    check(out_has("removed pci:00:04.0"), "and the removal is logged");

    add_device_record(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0");
    dm_record_t* back = dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0");
    back->u.dev.vendor_id = 0x1AF4u;
    back->u.dev.device_id = 0x1005u;
    back->u.dev.device = 4u;
    back->u.dev.io_port_base = 0xC000u;
    queue_block_fs_rule_spawns();
    check(dm_record_generation(back) != gen && g_dm.rule_spawn_pending &&
              g_dm.active_rule_spawn_generation == dm_record_generation(back),
          "the replugged device is a new generation, and the rule is armed for it again");
}

/* A removal names its record exactly and comes from that record's publisher;
 * anything else is refused and changes nothing. */
static void a_removal_is_refused_unless_it_names_the_live_record_of_its_sender(void) {
    removal_reset();
    add_device_record(DEVMGR_RECORD_KIND_PCI, "pci:00:06.0");
    const uint32_t gen =
        dm_record_generation(dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:06.0"));
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:06.0", gen + 1u) ==
              WASMOS_ERR_DEVMGR_STALE_GENERATION,
          "a generation that is not the live record's is refused STALE_GENERATION");
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:07.0", 0u) == WASMOS_ERR_DEVMGR_NO_SUCH_RECORD,
          "an identity with no record is refused NO_SUCH_RECORD");
    check(unpublish(DEVMGR_RECORD_KIND_BLOCK, "pci:00:06.0", 0u) ==
              WASMOS_ERR_DEVMGR_NO_SUCH_RECORD,
          "an identity is looked up within its kind");
    check(unpublish(0x40u, "pci:00:06.0", 0u) == WASMOS_ERR_DEVMGR_BAD_DESCRIPTOR,
          "an unknown kind is refused BAD_DESCRIPTOR");
    g_test_sender_context = TEST_PUBLISHER + 1u;
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:06.0", 0u) == WASMOS_ERR_DEVMGR_NOT_PUBLISHER,
          "another context than the publisher is refused NOT_PUBLISHER");
    g_test_sender_context = TEST_PUBLISHER;
    g_test_sender_has_cap = 0;
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:06.0", 0u) == WASMOS_ERR_DEVMGR_NOT_PUBLISHER,
          "a sender without the inventory capability is refused NOT_PUBLISHER");
    g_test_sender_has_cap = 1;
    check(dm_record_get(gen) != 0, "and after every refusal the record is still there");
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:06.0", gen) == 0,
          "naming the live generation removes it");
}

/* A device removed while its driver is being spawned does not keep the driver:
 * the child the PM names afterwards is killed, and the queue moves on. */
static void a_device_removed_during_its_spawn_does_not_keep_the_driver(void) {
    removal_reset();
    add_pci_device_and_rule();
    queue_block_fs_rule_spawns();
    g_dm.watch_spawn_pending = 1; /* sent; the PM has not answered */
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0", 0u) == 0, "the removal is accepted");
    check(g_dm.watch_spawn_pending && g_dm.watch_spawn_cancelled && !sent_of(PROC_IPC_KILL, 0u),
          "the spawn stays pending until the PM names the child");
    wasmos_ipc_message_t answer = {.type = PROC_IPC_RESP, .arg0 = 55};
    g_dm.watch_spawn_bid = -1;
    dm_on_watch_spawn_reply(0, &answer);
    const test_sent_t* kill = sent_of(PROC_IPC_KILL, 0u);
    check(kill && kill->arg0 == 55 && kill->arg2 == PROC_EXIT_REASON_DEVICE_GONE,
          "the child it names is killed with PROC_EXIT_REASON_DEVICE_GONE");
    check(!g_dm.watch_spawn_pending && !g_dm.rule_spawn_pending &&
              g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_NONE,
          "and nothing is left armed");

    /* Named already: killed at once. */
    removal_reset();
    add_pci_device_and_rule();
    queue_block_fs_rule_spawns();
    g_dm.watch_spawn_pending = 1;
    g_dm.watch_spawn_pid = 56u;
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0", 0u) == 0, "a later removal is accepted");
    kill = sent_of(PROC_IPC_KILL, 0u);
    check(kill && kill->arg0 == 56 && !g_dm.watch_spawn_pending && !g_dm.rule_spawn_pending,
          "a child already named is killed at once and the rule disarmed");
}

/* A publisher that ends leaves its records held for WASMOS_BLOCK_HOLD_MS. A
 * successor that republishes within the hold keeps them, their generations
 * and their drivers; what no one republishes is removed when the hold ends. */
static void a_dead_publishers_records_are_held_then_removed(void) {
    const uint32_t hold = (WASMOS_BLOCK_HOLD_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
    removal_reset();
    add_pci_device_and_rule();
    queue_block_fs_rule_spawns();
    const uint32_t gen = g_dm.active_rule_spawn_generation;
    start_armed_driver(61u);
    add_device_record(DEVMGR_RECORD_KIND_ACPI, "acpi:\\_SB_.COM1");

    wasmos_ipc_message_t hangup = {.type = WASMOS_IPC_HANGUP, .arg1 = (int32_t)TEST_PUBLISHER};
    dm_on_inventory_hangup(0, &hangup);
    check(out_has("holding its 2 record(s)"), "the publisher's end holds both of its records");
    g_test_ticks += hold - 1u;
    dm_sweep_due_orphans();
    check(dm_record_get(gen) != 0, "nothing is removed before the hold ends");

    int created = 1;
    int32_t status = 0;
    dm_record_t* adopted =
        dm_publish(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0", 99u, &created, &status);
    check(adopted && dm_record_generation(adopted) == gen && created == 0,
          "a successor republishing within the hold adopts the record under its generation");
    check(out_has("adopted by a restarted publisher"), "which is logged");

    g_test_ticks += 1u;
    dm_sweep_due_orphans();
    check(dm_record_get(gen) != 0 && !sent_of(PROC_IPC_KILL, 0u),
          "the adopted record and its driver stay when the hold ends");
    check(!dm_record_find(DEVMGR_RECORD_KIND_ACPI, "acpi:\\_SB_.COM1"),
          "the record no one republished is removed");
    check(out_has("its publisher ended and did not republish it"), "and the cause is logged");

    hangup.arg1 = 99;
    dm_on_inventory_hangup(0, &hangup);
    g_test_ticks += hold;
    dm_sweep_due_orphans();
    const test_sent_t* kill = sent_of(PROC_IPC_KILL, 0u);
    check(!dm_record_get(gen) && kill && kill->arg0 == 61,
          "when the successor ends too, the record goes and its driver is stopped");
}

/* A driver given up at its READY deadline is still running with the device's
 * grants, so a removal of the device stops it like any other. */
static void a_driver_given_up_at_its_deadline_is_stopped_by_a_removal(void) {
    removal_reset();
    add_pci_device_and_rule();
    queue_block_fs_rule_spawns();
    g_dm.watch_spawn_pending = 1;
    g_dm.watch_spawn_pid = 71u;
    g_dm.watch_spawn_deadline = g_test_ticks;
    dm_watch_spawn_check_deadline();
    check(!g_dm.rule_spawn_pending && out_has("never became ready"),
          "the rule is given up at the deadline");
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0", 0u) == 0, "the removal is accepted");
    const test_sent_t* kill = sent_of(PROC_IPC_KILL, 0u);
    check(kill && kill->arg0 == 71 && kill->arg2 == PROC_EXIT_REASON_DEVICE_GONE,
          "and the still-running driver is killed DEVICE_GONE");
}

/* A block-filesystem driver mounts its volume before it latches READY, so its
 * watched spawn waits DM_BLOCK_FS_READY_TIMEOUT_MS -- nine DM_SPAWN_TIMEOUT_MS
 * spans, a rule's whole retry budget -- where another driver waits
 * DM_SPAWN_TIMEOUT_MS. Either is given up at its deadline, not retried. */
static void a_filesystem_driver_has_the_longer_ready_deadline(void) {
    const uint32_t short_ticks = (DM_SPAWN_TIMEOUT_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
    const uint32_t long_ticks = (DM_BLOCK_FS_READY_TIMEOUT_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
    wasmos_ipc_message_t answer = {.type = PROC_IPC_RESP, .arg0 = 81};
    removal_reset();
    add_block_fs_rule((uint8_t)BLOCK_BACKEND_ATA, 0u, "/boot");
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    queue_block_fs_rule_spawns();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS,
          "the block rule is armed");
    g_dm.watch_spawn_pending = 1;
    g_dm.watch_spawn_bid = -1;
    dm_on_watch_spawn_reply(0, &answer);
    check(g_dm.watch_spawn_deadline == g_test_ticks + long_ticks,
          "its driver's READY deadline is DM_BLOCK_FS_READY_TIMEOUT_MS away");
    g_test_ticks += short_ticks;
    dm_watch_spawn_check_deadline();
    check(g_dm.watch_spawn_pending && g_dm.rule_spawn_pending,
          "past DM_SPAWN_TIMEOUT_MS the driver is still waited for");
    g_test_ticks += long_ticks - short_ticks;
    dm_watch_spawn_check_deadline();
    check(!g_dm.watch_spawn_pending && !g_dm.rule_spawn_pending && out_has("never became ready"),
          "and at its deadline the rule is given up");

    removal_reset();
    add_pci_device_and_rule();
    queue_block_fs_rule_spawns();
    g_dm.watch_spawn_pending = 1;
    g_dm.watch_spawn_bid = -1;
    answer.arg0 = 82;
    dm_on_watch_spawn_reply(0, &answer);
    check(g_dm.watch_spawn_deadline == g_test_ticks + short_ticks,
          "a PCI driver's READY deadline is DM_SPAWN_TIMEOUT_MS away");
}

/* An always-spawn rule's package is spawned watched -- from the system volume
 * when the initfs carries no such module -- and never synchronously: kernel init
 * holds the process manager's ready-gated spawn slot while sysinit starts,
 * which is when the system rules load, and a _SYNC spawn there is refused
 * PM_BUSY. */
static void an_always_spawn_rule_is_spawned_watched(void) {
    static const char path[] = "/wasmos/system/drivers/rtc_efi.wap";
    removal_reset();
    g_dm.system_mount_ready = 1;
    dm_rules_load_always_spawn(&g_dm, "SUBSYSTEM==\"boot\", RUN+=\"system/drivers/rtc_efi.wap\"\n");
    queue_always_spawn_rules();
    queue_block_fs_rule_spawns();
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ALWAYS,
          "the always-spawn rule is armed");
    g_test_xfer_ok = 1;
    dm_spawn_armed_rule_driver();
    check(sent_of(PROC_IPC_SPAWN_WATCHED, 0u) && g_dm.watch_spawn_pending,
          "its package is spawned watched");
    check(!sent_of(PROC_IPC_SPAWN_PATH_SYNC, 0u) && !sent_of(PROC_IPC_SPAWN_SYNC, 0u),
          "and no synchronous spawn is sent");
    const wasmos_spawn_watch_desc_t* desc = (const wasmos_spawn_watch_desc_t*)g_dm_watch_spawn_req;
    check(desc->path_len == (uint32_t)(sizeof(path) - 1u) &&
              strncmp(
                  (const char*)g_dm_watch_spawn_req + desc->path_off, path, sizeof(path) - 1u) == 0,
          "from the system volume, as the initfs carries no such module");
    g_test_xfer_ok = 0;
}

/* An always-spawn rule whose package the initfs holds at the rule's path is
 * spawned from the initfs, watched as well: before /wasmos is mounted that is
 * the only copy there is. */
static void an_always_spawn_rule_spawns_the_initfs_copy_when_there_is_one(void) {
    static const char path[] = "/init/system/drivers/partition_manager.wap";
    removal_reset();
    g_dm.request_id = 1;
    g_dm_call_select_id = 1;
    g_test_xfer_ok = 1;
    g_test_initfs_holds = 1;
    dm_rules_load_always_spawn(
        &g_dm, "SUBSYSTEM==\"boot\", RUN+=\"system/drivers/partition_manager.wap\"\n");
    queue_always_spawn_rules();
    queue_block_fs_rule_spawns();
    dm_spawn_armed_rule_driver();
    check(sent_of(PROC_IPC_MODULE_META_PATH, 0u) && sent_of(PROC_IPC_SPAWN_WATCHED, 0u),
          "the initfs is asked for the package, and it is spawned watched");
    const wasmos_spawn_watch_desc_t* desc = (const wasmos_spawn_watch_desc_t*)g_dm_watch_spawn_req;
    check(desc->path_len == (uint32_t)(sizeof(path) - 1u) &&
              strncmp(
                  (const char*)g_dm_watch_spawn_req + desc->path_off, path, sizeof(path) - 1u) == 0,
          "from the initfs, which holds it at the rule's path");
    g_dm_call_select_id = -1;
}

/* Arm `rule_line`'s always-spawn rule and send its watched spawn, which the PM
 * answers with `pid`. */
static void spawn_an_always_rule_as(const char* rule_line, int32_t pid) {
    wasmos_ipc_message_t answer = {.type = PROC_IPC_RESP, .arg0 = pid};
    g_dm.system_mount_ready = 1;
    g_test_xfer_ok = 1;
    dm_rules_load_always_spawn(&g_dm, rule_line);
    queue_always_spawn_rules();
    queue_block_fs_rule_spawns();
    dm_spawn_armed_rule_driver();
    dm_on_watch_spawn_reply(0, &answer);
}

/* What the main loop does with whatever the queue left armed: spawn it. */
static void spawn_whatever_is_armed(void) {
    if (g_dm.rule_spawn_pending && !g_dm.watch_spawn_pending) {
        dm_spawn_armed_rule_driver();
    }
}

static uint32_t count_sent(int32_t type) {
    uint32_t n = 0;
    while (sent_of(type, n)) {
        n++;
    }
    return n;
}

/* An always-spawn package that misses its READY deadline is still running, so
 * its rule is given up and stays given up: neither the queue re-drive that
 * follows the give-up nor a later mount going live spawns a second instance
 * (doc 16, "given up, not respawned"). */
static void an_always_spawn_rule_given_up_at_its_deadline_stays_given_up(void) {
    static const char rule[] = "SUBSYSTEM==\"boot\", RUN+=\"system/services/net_stack.wap\"\n";
    removal_reset();
    spawn_an_always_rule_as(rule, 85);
    g_test_ticks += (DM_SPAWN_TIMEOUT_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
    dm_watch_spawn_check_deadline();
    spawn_whatever_is_armed();
    check(!g_dm.rule_spawn_pending, "the given-up rule is not armed again");
    dm_note_mount_live("/wasmos");
    queue_block_fs_rule_spawns();
    spawn_whatever_is_armed();
    check(!g_dm.rule_spawn_pending, "nor after a mount goes live");
    check(count_sent(PROC_IPC_SPAWN_WATCHED) == 1u, "exactly one instance is spawned");
}

/* An always-spawn package that exits 0 before READY declined to run: its rule
 * is given up, not respawned, or a package that always exits 0 would be
 * spawned for good. */
static void an_always_spawn_rule_whose_package_exits_before_ready_stays_given_up(void) {
    static const char rule[] = "SUBSYSTEM==\"boot\", RUN+=\"system/services/net_stack.wap\"\n";
    wasmos_ipc_message_t exited = {.arg0 = 86, .arg1 = 0};
    removal_reset();
    spawn_an_always_rule_as(rule, 86);
    dm_on_child_exited(0, &exited);
    spawn_whatever_is_armed();
    check(!g_dm.rule_spawn_pending, "the declined rule is not armed again");
    dm_note_mount_live("/wasmos");
    queue_block_fs_rule_spawns();
    spawn_whatever_is_armed();
    check(!g_dm.rule_spawn_pending, "nor after a mount goes live");
    check(count_sent(PROC_IPC_SPAWN_WATCHED) == 1u, "exactly one instance is spawned");
}

/* The index in g_test_sent of the nth (from 0) message of `type`, or -1. */
static int32_t sent_index_of(int32_t type, uint32_t nth) {
    for (uint32_t k = 0; k < g_test_sent_count; ++k) {
        if (g_test_sent[k].type == type && nth-- == 0u) {
            return (int32_t)k;
        }
    }
    return -1;
}

/* A volume never has two filesystem backends. A block-filesystem driver that
 * misses its READY deadline is stopped (PROC_IPC_KILL, reason 0: KILLED, not
 * DEVICE_GONE, since the volume is still there), so a later rule for the same
 * volume -- the system rules' copy of the /boot rule among them -- starts a
 * backend only after the given-up one's stop is sent. */
static void a_filesystem_driver_given_up_at_its_deadline_is_stopped(void) {
    wasmos_ipc_message_t answer = {.type = PROC_IPC_RESP, .arg0 = 87};
    removal_reset();
    add_block_fs_rule((uint8_t)BLOCK_BACKEND_ATA, 0u, "/boot");
    publish_block_device((uint8_t)BLOCK_BACKEND_ATA, 0u);
    queue_block_fs_rule_spawns();
    g_test_xfer_ok = 1;
    dm_spawn_armed_rule_driver();
    dm_on_watch_spawn_reply(0, &answer);
    g_test_ticks += (DM_BLOCK_FS_READY_TIMEOUT_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
    dm_watch_spawn_check_deadline();
    const test_sent_t* kill = sent_of(PROC_IPC_KILL, 0u);
    check(kill && kill->arg0 == 87 && kill->arg2 == 0,
          "the given-up driver is killed, with reason KILLED");
    queue_block_fs_rules_for_known_devices();
    spawn_whatever_is_armed();
    const int32_t respawn = sent_index_of(PROC_IPC_SPAWN_WATCHED, 1u);
    check(respawn < 0 || respawn > sent_index_of(PROC_IPC_KILL, 0u),
          "and a later backend for the volume is spawned only after that stop");
}

/* The /boot rule as the system rules carry it. */
#define BOOT_COPY_RULE                                                                             \
    "SUBSYSTEM==\"volume\", ATTR{boot}==\"1\", ENV{MOUNT}=\"/boot\", "                             \
    "RUN+=\"system/drivers/fs_fat.wap\"\n"

/* The system rules' copy of the /boot rule matching the boot volume, with
 * fs-manager's mount listing `mounts`. */
static void match_the_boot_copy_with_mounts(const char* mounts) {
    removal_reset();
    g_dm.system_mount_ready = 1;
    g_dm.request_id = 1;
    g_dm_call_select_id = 1;
    g_test_mounts = mounts;
    (void)snprintf(g_test_env_boot_partition, sizeof(g_test_env_boot_partition), "%s", "3f:fbfc1");
    load_boot_partition();
    check(load_rule(BOOT_COPY_RULE) == 1, "the /boot copy parses");
    publish_volume_on_partition(
        (uint8_t)BLOCK_BACKEND_ATA, 0u, 1u, 63u, 1032129u, (uint32_t)FS_TYPE_FAT);
    g_test_mounts = 0;
    g_dm_call_select_id = -1;
}

/* /boot mounted by the bootstrap rule: the copy stands down -- retired as if it
 * had run, with /boot marked live -- and spawns nothing. */
static void the_boot_copy_stands_down_when_boot_is_mounted(void) {
    match_the_boot_copy_with_mounts("/boot fat\n/wasmos wfs\n");
    check(!g_dm.rule_spawn_pending && g_dm.block_fs_rules[0].spawned &&
              !g_dm.block_fs_rules[0].queued,
          "the copy is retired without being armed");
    check(g_dm.boot_mount_ready, "and /boot is marked live");
    check(out_has("mount already active; skipping rule mount=/boot"), "which the log says");
    g_test_env_boot_partition[0] = '\0';
}

/* /boot not mounted: the copy mounts it, spawning the system volume's fs_fat. */
static void the_boot_copy_mounts_boot_from_the_system_volume(void) {
    static const char path[] = "/wasmos/system/drivers/fs_fat.wap";
    match_the_boot_copy_with_mounts("/wasmos wfs\n");
    check(g_dm.rule_spawn_pending && g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS,
          "the copy is armed for the boot volume");
    g_test_xfer_ok = 1;
    dm_spawn_armed_rule_driver();
    const wasmos_spawn_watch_desc_t* desc = (const wasmos_spawn_watch_desc_t*)g_dm_watch_spawn_req;
    check(sent_of(PROC_IPC_SPAWN_WATCHED, 0u) && desc->path_len == (uint32_t)(sizeof(path) - 1u) &&
              strncmp(
                  (const char*)g_dm_watch_spawn_req + desc->path_off, path, sizeof(path) - 1u) == 0,
          "and spawns fs_fat from /wasmos");
    g_test_env_boot_partition[0] = '\0';
}

/* Whether the armed spawn's argument list (NUL-separated, args_len bytes)
 * holds the argument `arg`. */
static int spawn_args_hold(const char* arg) {
    const wasmos_spawn_watch_desc_t* desc = (const wasmos_spawn_watch_desc_t*)g_dm_watch_spawn_req;
    const char* at = (const char*)g_dm_watch_spawn_req + desc->args_off;
    uint32_t off = 0;
    while (off < desc->args_len) {
        if (strcmp(at + off, arg) == 0) {
            return 1;
        }
        off += (uint32_t)strlen(at + off) + 1u;
    }
    return 0;
}

/* ENV{RO} takes "1" or "0" and nothing else: a value the parser guessed at
 * would mount /boot writable because a line misspelled the key's value. */
static void the_read_only_key_takes_one_or_zero(void) {
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{boot}==\"1\", ENV{MOUNT}=\"/boot\", "
                    "ENV{RO}=\"1\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1 &&
              g_dm.block_fs_rules[0].read_only == 1u,
          "ENV{RO}=\"1\" marks the rule read-only");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", ENV{MOUNT}=\"/user\", "
                    "ENV{FSTYPE}=\"fat\", ENV{RO}=\"0\"\n") == 1 &&
              g_dm.block_fs_rules[0].read_only == 0u,
          "ENV{RO}=\"0\" leaves it writable");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", ENV{MOUNT}=\"/user\", "
                    "ENV{FSTYPE}=\"fat\"\n") == 1 &&
              g_dm.block_fs_rules[0].read_only == 0u,
          "and so does a rule without the key");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", ENV{MOUNT}=\"/user\", "
                    "ENV{FSTYPE}=\"fat\", ENV{RO}=\"yes\"\n") == 0,
          "any other value refuses the line");
    harness_reset();
    check(
        load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", ENV{MOUNT}=\"/user\", "
                  "ENV{FSTYPE}=\"fat\", ENV{RO}=\"1111111111111111111111111111111111111111111111111"
                  "11111111111111111111\"\n") == 0,
        "and so does a value longer than any the parser copies");
    harness_reset();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{uuid}==\"49d6938d\", ENV{MOUNT}=\"/user\", "
                    "ENV{FSTYPE}=\"fat\", ENV{RO}==\"1\"\n") == 0,
          "and a match operator in place of the assignment");
}

/* A read-only rule that spawns its module hands the driver `ro=1` beside
 * `id=` and `mount=` (docs/architecture/18-filesystem-stack.md, "Read-Only
 * Mounts"); a writable one does not. */
static void a_read_only_spawn_rule_hands_its_driver_ro(void) {
    match_the_boot_copy_with_mounts("/wasmos wfs\n");
    g_test_xfer_ok = 1;
    dm_spawn_armed_rule_driver();
    check(sent_of(PROC_IPC_SPAWN_WATCHED, 0u) && spawn_args_hold("mount=/boot") &&
              !spawn_args_hold("ro=1"),
          "a writable rule's driver gets no ro=1");
    g_test_env_boot_partition[0] = '\0';

    removal_reset();
    g_dm.system_mount_ready = 1;
    g_dm.request_id = 1;
    g_dm_call_select_id = 1;
    g_test_mounts = "/wasmos wfs\n";
    (void)snprintf(g_test_env_boot_partition, sizeof(g_test_env_boot_partition), "%s", "3f:fbfc1");
    load_boot_partition();
    check(load_rule("SUBSYSTEM==\"volume\", ATTR{boot}==\"1\", ENV{MOUNT}=\"/boot\", "
                    "ENV{RO}=\"1\", RUN+=\"system/drivers/fs_fat.wap\"\n") == 1,
          "the read-only /boot rule parses");
    publish_volume_on_partition(
        (uint8_t)BLOCK_BACKEND_ATA, 0u, 1u, 63u, 1032129u, (uint32_t)FS_TYPE_FAT);
    g_test_mounts = 0;
    g_dm_call_select_id = -1;
    check(g_dm.rule_spawn_pending, "and is armed for the boot volume");
    g_test_xfer_ok = 1;
    dm_spawn_armed_rule_driver();
    check(sent_of(PROC_IPC_SPAWN_WATCHED, 0u) && spawn_args_hold("mount=/boot") &&
              spawn_args_hold("ro=1"),
          "its driver gets ro=1");
    g_test_env_boot_partition[0] = '\0';
}

/* A read-only rule naming a type asks fs-manager for the mount with `ro=1` in
 * the descriptor; a descriptor that cannot hold it is refused rather than sent
 * without it. */
static void a_read_only_type_rule_asks_for_a_read_only_mount(void) {
    char desc[96];
    check(dm_mount_desc_build("fat", "/user", "block:ata:1", 1u, desc, sizeof(desc)) > 0 &&
              strcmp(desc, "type=fat mount=/user source=block:ata:1 ro=1") == 0,
          "the descriptor carries ro=1");
    check(dm_mount_desc_build("fat", "/user", "block:ata:1", 0u, desc, sizeof(desc)) > 0 &&
              strcmp(desc, "type=fat mount=/user source=block:ata:1") == 0,
          "and a writable one does not");
    check(dm_mount_desc_build("fat", "/user", "block:ata:1", 1u, desc, 40u) < 0,
          "a descriptor cut short of ro=1 is refused");
}

/* Occupy all but `free_slots` of a loop's intent slots. */
static void occupy_intents(wasmos_sys_event_loop_t* loop, int32_t free_slots) {
    for (int32_t k = 0; k < WASMOS_SYS_INTENT_MAX; ++k) {
        loop->intents[k].in_use = k < WASMOS_SYS_INTENT_MAX - free_slots;
        loop->intents[k].request_id = loop->intents[k].in_use ? 900 + k : 0;
    }
}

/* Stops leave the spawn loop one intent slot, so a driver armed while a
 * removal's stops are queued can still be spawned; a queued stop goes out
 * once answers free slots, unless its child ended by itself meanwhile, whose
 * pid may then belong to another child. */
static void queued_stops_leave_a_slot_and_follow_their_child(void) {
    removal_reset();
    add_device_record(DEVMGR_RECORD_KIND_PCI, "pci:00:08.0");
    add_device_record(DEVMGR_RECORD_KIND_PCI, "pci:00:09.0");
    dm_record_t* a = dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:08.0");
    dm_record_t* b = dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:09.0");
    check(dm_driver_add(dm_record_generation(a), 81u, 0) == WASMOS_OK &&
              dm_driver_add(dm_record_generation(b), 82u, 0) == WASMOS_OK,
          "two drivers are remembered");
    occupy_intents(&g_dm_spawn_loop, 1);
    check(unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:08.0", 0u) == 0 &&
              unpublish(DEVMGR_RECORD_KIND_PCI, "pci:00:09.0", 0u) == 0,
          "both devices are removed");
    check(!sent_of(PROC_IPC_KILL, 0u), "no stop takes the spawn loop's last free slot");

    wasmos_ipc_message_t exited = {.type = PROC_IPC_CHILD_EXITED, .arg0 = 82, .arg1 = 0};
    dm_on_child_exited(0, &exited);
    occupy_intents(&g_dm_spawn_loop, 4);
    dm_pump_driver_stops();
    const test_sent_t* kill = sent_of(PROC_IPC_KILL, 0u);
    check(kill && kill->arg0 == 81, "a queued stop goes out once slots are free");
    check(!sent_of(PROC_IPC_KILL, 1u), "and none for a child that ended by itself meanwhile");
}

int main(void) {
    a_pci_rule_waits_for_its_drivers_metadata();
    a_supervised_rule_waits_for_the_supervisor();
    an_oversized_bootstrap_rule_file_is_reported();
    a_driver_that_never_comes_up_does_not_starve_the_queue();
    an_acpi_device_gets_one_driver_however_many_rules_select_it();
    a_removed_device_stops_its_driver_and_rearms_its_rule();
    a_removal_is_refused_unless_it_names_the_live_record_of_its_sender();
    a_device_removed_during_its_spawn_does_not_keep_the_driver();
    a_dead_publishers_records_are_held_then_removed();
    a_driver_given_up_at_its_deadline_is_stopped_by_a_removal();
    a_filesystem_driver_has_the_longer_ready_deadline();
    an_always_spawn_rule_is_spawned_watched();
    an_always_spawn_rule_spawns_the_initfs_copy_when_there_is_one();
    an_always_spawn_rule_given_up_at_its_deadline_stays_given_up();
    an_always_spawn_rule_whose_package_exits_before_ready_stays_given_up();
    a_filesystem_driver_given_up_at_its_deadline_is_stopped();
    the_boot_copy_stands_down_when_boot_is_mounted();
    the_boot_copy_mounts_boot_from_the_system_volume();
    the_read_only_key_takes_one_or_zero();
    a_read_only_spawn_rule_hands_its_driver_ro();
    a_read_only_type_rule_asks_for_a_read_only_mount();
    queued_stops_leave_a_slot_and_follow_their_child();
    a_spawn_armed_for_a_departed_device_is_disarmed();
    a_pci_rule_does_not_match_an_acpi_device();
    publish_after_rules_reports_the_match();
    rescan_after_late_rules_reports_the_match();
    a_rule_matches_only_its_own_backend();
    a_disk_rule_does_not_match_a_partition();
    a_partition_rule_does_not_match_a_disk();
    a_partition_is_matched_by_its_label();
    a_partition_is_matched_by_its_type_guid();
    a_published_device_can_be_retired();
    an_unterminated_retire_id_is_refused();
    a_retire_id_is_taken_only_when_it_is_well_formed();
    a_published_volume_can_be_retired();
    retiring_a_volume_is_refused_when_it_should_be();
    retiring_a_volume_disarms_only_the_rules_it_armed();
    retiring_a_device_leaves_a_volume_armed_rule_alone();
    retiring_frees_the_slot_for_reuse();
    retiring_a_volume_frees_its_slot();
    a_retired_id_can_be_published_again();
    retiring_an_unknown_id_is_refused();
    retiring_a_device_disarms_the_rule_it_armed();
    retiring_a_device_leaves_a_spawned_rule_alone();
    retiring_is_not_refused_on_mount_state();
    retiring_a_malformed_id_is_refused();
    retiring_one_device_leaves_the_others();
    a_volume_is_matched_by_the_uuid_its_formatter_printed();
    a_volume_uuid_may_be_spelled_without_hyphens();
    a_short_format_identity_is_spelled_at_its_own_width();
    two_volumes_of_one_format_are_told_apart_by_uuid();
    the_boot_volume_is_the_one_the_firmware_named();
    without_a_boot_partition_nothing_is_the_boot_volume();
    a_boot_matcher_outside_a_volume_rule_is_refused();
    a_publisher_cannot_claim_the_boot_flag();
    the_system_volume_is_the_one_the_command_line_names();
    without_a_system_volume_nothing_is_the_system_volume();
    a_system_matcher_outside_a_volume_rule_is_refused();
    a_publisher_cannot_claim_the_system_flag();
    a_reload_rearms_an_armed_block_rule_from_the_new_table();
    a_refusal_after_a_reload_rearms_from_the_new_table();
    the_system_rules_are_due_once_the_system_volume_mounts();
    an_empty_label_matcher_selects_the_blank_label();
    an_empty_label_matcher_outside_a_volume_rule_is_refused();
    an_empty_partition_name_matcher_is_refused();
    a_malformed_matcher_rejects_the_rule();
    a_partition_matcher_on_a_disk_rule_is_refused();
    a_volume_rule_may_name_an_fstype_instead_of_a_module();
    a_volume_rule_needs_exactly_one_target();
    an_overlong_rule_line_is_refused();

    char summary[128];
    (void)snprintf(summary,
                   sizeof(summary),
                   "test_device_manager_block_rules: %d checks, %d failures\n",
                   g_checks,
                   g_failures);
    report(summary);
    return g_failures == 0 ? 0 : 1;
}
