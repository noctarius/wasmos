/* test_device_manager_records.c - the device manager's record table
 * (device_manager_records.h) and the sysfs tokens that name its records
 * (device_manager_sysfs.h, dm_sysfs_token / dm_sysfs_render).
 *
 * Linked with device_manager_records.c, device_manager_sysfs.c and the shared
 * idtable/list containers over the libc heap. Nothing registers with a sysfs:
 * dm_sysfs_init is never called, so the owner helper it would use is dead code
 * the link strips, and only the render path -- a pure function of the token
 * and the table -- runs.
 *
 * The cases follow doc 43 ("Device Records", "sysfs"): an arrival is stamped
 * with a new generation, a republication keeps it, a departure ends it, and a
 * reference that names an ended generation finds nothing -- never the record
 * that arrived at the same place afterwards.
 *
 * No system header here: the compile line routes "string.h" and "stdio.h" to
 * the project's libc (as test_device_manager_block_rules does), and the host
 * libc supplies the definitions at link time. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "device_manager_records.h"
#include "device_manager_sysfs.h"

static int g_failures;

static void check(int cond, const char* what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        g_failures++;
    }
}

#define PUBLISHER_A 11u
#define PUBLISHER_B 12u

static dm_record_t* publish(uint32_t kind, const char* identity, uint32_t publisher, int* created) {
    int32_t status = 0;
    int ignored = 0;
    return dm_record_publish(kind, identity, publisher, created ? created : &ignored, &status);
}

static dm_record_t* publish_block(const char* id) {
    dm_record_t* rec = publish(DEVMGR_RECORD_KIND_BLOCK, id, PUBLISHER_A, 0);
    if (rec) {
        memset(&rec->u.block, 0, sizeof(rec->u.block));
        (void)snprintf(
            rec->u.block.desc.canonical_id, sizeof(rec->u.block.desc.canonical_id), "%s", id);
        rec->u.block.desc.sector_bytes = 512u;
        rec->u.block.desc.lba_count = 8u;
    }
    return rec;
}

static void an_arrival_is_stamped_with_a_new_generation(void) {
    int created = 0;
    (void)dm_records_init();
    dm_record_t* a = publish(DEVMGR_RECORD_KIND_PCI, "pci:00:03.0", PUBLISHER_A, &created);
    check(a && created, "a new identity creates a record");
    dm_record_t* b = publish(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0", PUBLISHER_A, &created);
    check(b && created, "a second identity creates a second record");
    check(a && b && dm_record_generation(a) != 0u, "a generation is never 0");
    check(a && b && dm_record_generation(b) > dm_record_generation(a),
          "a later arrival has a later generation");
    check(a && dm_record_get(dm_record_generation(a)) == a, "a record is found by its generation");
    check(dm_record_get(0u) == 0, "generation 0 names no record");
}

static void a_republication_keeps_the_record_and_its_generation(void) {
    int created = 1;
    (void)dm_records_init();
    dm_record_t* first = publish(DEVMGR_RECORD_KIND_ACPI, "acpi:\\_SB_.COM1", PUBLISHER_A, 0);
    uint32_t gen = first ? dm_record_generation(first) : 0u;
    dm_record_t* again =
        publish(DEVMGR_RECORD_KIND_ACPI, "acpi:\\_SB_.COM1", PUBLISHER_A, &created);
    check(again == first && !created, "publishing the same identity again is a republication");
    check(again && dm_record_generation(again) == gen, "and its generation is unchanged");
    check(dm_record_count(DEVMGR_RECORD_KIND_ACPI) == 1u, "and no second record exists");
}

static void a_replug_is_a_new_generation_and_the_old_one_is_stale(void) {
    (void)dm_records_init();
    dm_record_t* old = publish(DEVMGR_RECORD_KIND_PCI, "pci:00:05.0", PUBLISHER_A, 0);
    uint32_t old_gen = old ? dm_record_generation(old) : 0u;
    dm_record_drop(old);
    check(dm_record_get(old_gen) == 0, "a dropped record's generation finds nothing");
    check(dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:05.0") == 0,
          "and its identity names no live record");

    int created = 0;
    dm_record_t* replug = publish(DEVMGR_RECORD_KIND_PCI, "pci:00:05.0", PUBLISHER_A, &created);
    check(replug && created, "the same identity arriving again is a new record");
    check(replug && dm_record_generation(replug) > old_gen, "under a later generation");
    check(dm_record_get(old_gen) == 0, "and the old generation still finds nothing");
}

static void identities_are_scoped_by_kind(void) {
    (void)dm_records_init();
    dm_record_t* blk = publish(DEVMGR_RECORD_KIND_BLOCK, "x", PUBLISHER_A, 0);
    dm_record_t* vol = publish(DEVMGR_RECORD_KIND_VOLUME, "x", PUBLISHER_A, 0);
    check(blk && vol && blk != vol, "one identity string under two kinds is two records");
    check(dm_record_find(DEVMGR_RECORD_KIND_BLOCK, "x") == blk &&
              dm_record_find(DEVMGR_RECORD_KIND_VOLUME, "x") == vol,
          "each found under its own kind");
}

static void an_unusable_identity_is_refused(void) {
    char overlong[DEVMGR_IDENTITY_MAX + 1];
    int created = 0;
    int32_t status = 0;
    (void)dm_records_init();
    memset(overlong, 'a', sizeof(overlong) - 1u);
    overlong[sizeof(overlong) - 1u] = '\0';
    check(dm_record_publish(DEVMGR_RECORD_KIND_PCI, "", PUBLISHER_A, &created, &status) == 0 &&
              status == WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "an empty identity is refused");
    check(dm_record_publish(DEVMGR_RECORD_KIND_PCI, overlong, PUBLISHER_A, &created, &status) ==
                  0 &&
              status == WASMOS_ERR_DEVMGR_BAD_RECORD_ID,
          "an identity that does not fit with its NUL is refused, not truncated");
    check(dm_record_count(DEVMGR_RECORD_KIND_PCI) == 0u, "and neither is recorded");
}

static void the_table_has_no_record_cap(void) {
    char id[32];
    (void)dm_records_init();
    for (uint32_t i = 0; i < 300u; ++i) {
        (void)snprintf(id, sizeof(id), "block:test:%u", (unsigned)i);
        check(publish(DEVMGR_RECORD_KIND_BLOCK, id, PUBLISHER_A, 0) != 0, "a record is created");
    }
    check(dm_record_count(DEVMGR_RECORD_KIND_BLOCK) == 300u,
          "300 records are held, past every former fixed table");
}

static void a_walk_is_in_publication_order_and_survives_a_drop(void) {
    const char* ids[] = {"pci:00:01.0", "pci:00:02.0", "pci:00:03.0", "pci:00:04.0"};
    (void)dm_records_init();
    for (uint32_t i = 0; i < 4u; ++i) {
        (void)publish(DEVMGR_RECORD_KIND_PCI, ids[i], PUBLISHER_A, 0);
    }
    /* A drop frees a slot the next creation reuses; the walk still follows
     * generations, not slots. */
    dm_record_drop(dm_record_find(DEVMGR_RECORD_KIND_PCI, "pci:00:02.0"));
    (void)publish(DEVMGR_RECORD_KIND_PCI, "pci:00:02.0", PUBLISHER_A, 0);
    (void)publish(DEVMGR_RECORD_KIND_ACPI, "acpi:\\_SB_.RTC_", PUBLISHER_A, 0);

    const char* expect[] = {"pci:00:01.0", "pci:00:03.0", "pci:00:04.0", "pci:00:02.0"};
    uint32_t n = 0;
    int order_ok = 1;
    uint32_t gen = 0;
    for (dm_record_t* r = dm_record_next(DEVMGR_RECORD_KIND_PCI, 0u); r;
         r = dm_record_next(DEVMGR_RECORD_KIND_PCI, gen)) {
        gen = dm_record_generation(r);
        order_ok = order_ok && n < 4u && strcmp(r->identity, expect[n]) == 0;
        if (strcmp(r->identity, "pci:00:03.0") == 0) {
            dm_record_drop(r);
        }
        n++;
    }
    check(n == 4u && order_ok, "the walk visits the PCI records in publication order");
    check(dm_record_count(DEVMGR_RECORD_KIND_PCI) == 3u,
          "and a record dropped during the walk is gone without ending it");
}

static void a_rule_reload_clears_the_bookkeeping_of_its_kind(void) {
    (void)dm_records_init();
    dm_record_t* r = publish(DEVMGR_RECORD_KIND_ACPI, "acpi:\\_SB_.KBD_", PUBLISHER_A, 0);
    if (!r) {
        check(0, "the record is created");
        return;
    }
    r->pci_rules_spawned = 1u;
    r->acpi_rules_spawned = 2u;
    r->acpi_rules_given_up = 4u;
    dm_records_clear_rule_state(0, 1);
    check(r->acpi_rules_spawned == 0u && r->acpi_rules_given_up == 0u,
          "reloading the ACPI rules clears the ACPI bookkeeping");
    check(r->pci_rules_spawned == 1u, "and leaves the PCI bookkeeping alone");
}

static void a_sysfs_token_of_a_departed_record_renders_node_gone(void) {
    char out[64];
    (void)dm_records_init();
    dm_record_t* old = publish_block("block:ata:0");
    if (!old) {
        check(0, "the record is created");
        return;
    }
    uint64_t old_size = dm_sysfs_token(old, 1u); /* devices/block/<id>/size */
    int32_t n = dm_sysfs_render(old_size, out, sizeof(out));
    check(n > 0 && strncmp(out, "4096\n", (size_t)n) == 0, "a live record's size renders");

    dm_record_drop(old);
    dm_record_t* replug = publish_block("block:ata:0");
    check(dm_sysfs_render(old_size, out, sizeof(out)) == WASMOS_ERR_SYSFS_NODE_GONE,
          "the departed record's token answers node gone, not the record at its place");
    n = replug ? dm_sysfs_render(dm_sysfs_token(replug, 1u), out, sizeof(out)) : -1;
    check(n > 0, "while the new record's own token renders");
    check(dm_sysfs_render(dm_sysfs_token(replug, 0u), out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "a directory token renders nothing");
}

/* Another live publisher's identity is refused, and the record is left as it
 * was: a second driver claiming a device that one already drives is a fault,
 * not a takeover (docs/architecture/43-device-lifecycle.md, "Publication"). */
static void another_live_publishers_identity_is_refused(void) {
    int32_t status = 0;
    int created = 0;
    dm_records_init();
    dm_record_t* r = publish(DEVMGR_RECORD_KIND_BLOCK, "block:ata:0", PUBLISHER_A, 0);
    dm_record_t* again =
        dm_record_publish(DEVMGR_RECORD_KIND_BLOCK, "block:ata:0", PUBLISHER_B, &created, &status);
    check(r && !again && status == WASMOS_ERR_DEVMGR_IDENTITY_TAKEN,
          "a publication of another live publisher's identity is refused IDENTITY_TAKEN");
    check(r && r->header.owner_context_id == PUBLISHER_A && !r->orphaned,
          "and the record keeps its publisher");
}

/* A publisher that ends orphans its records; a restarted publisher
 * republishing one within the hold adopts it under the same generation. */
static void a_restarted_publisher_adopts_its_predecessors_record(void) {
    int created = 1;
    dm_records_init();
    dm_record_t* disk = publish(DEVMGR_RECORD_KIND_BLOCK, "block:virtio:1", PUBLISHER_A, 0);
    dm_record_t* other = publish(DEVMGR_RECORD_KIND_PCI, "pci:00:02.0", PUBLISHER_B, 0);
    const uint32_t gen = disk ? dm_record_generation(disk) : 0u;
    check(dm_records_orphan(PUBLISHER_A, 100u) == 1u,
          "the ended publisher's one record is orphaned");
    check(dm_records_orphan(PUBLISHER_A, 900u) == 0u,
          "a second hangup of the same context orphans nothing more");
    check(disk && disk->orphaned && disk->orphan_deadline == 100u, "and keeps the first deadline");
    check(other && !other->orphaned, "another publisher's record is untouched");
    dm_record_t* back = publish(DEVMGR_RECORD_KIND_BLOCK, "block:virtio:1", PUBLISHER_B, &created);
    check(back && back == disk && created == 0 && dm_record_generation(back) == gen,
          "the restarted publisher adopts the record under its generation");
    check(back && back->header.owner_context_id == PUBLISHER_B && !back->orphaned,
          "and becomes its publisher; the record is no longer orphaned");
    uint32_t deadline = 0;
    check(!dm_records_orphan_deadline(&deadline), "no hold is left");
}

/* An orphan is due once its hold has passed, measured across the tick
 * counter's wrap, and dead publishers' records unwind deepest first: a volume,
 * then a partition, then the disk, then the device beneath. */
static void due_orphans_unwind_deepest_first(void) {
    dm_records_init();
    dm_record_t* pci = publish(DEVMGR_RECORD_KIND_PCI, "pci:00:04.0", PUBLISHER_A, 0);
    dm_record_t* disk = publish(DEVMGR_RECORD_KIND_BLOCK, "block:virtio:0", PUBLISHER_A, 0);
    dm_record_t* part = publish(DEVMGR_RECORD_KIND_BLOCK, "block:virtio:0:p1", PUBLISHER_A, 0);
    dm_record_t* vol = publish(DEVMGR_RECORD_KIND_VOLUME, "volume:uuid", PUBLISHER_A, 0);
    if (!pci || !disk || !part || !vol) {
        check(0, "four records are published");
        return;
    }
    part->u.block.desc.partition = 1u;
    const uint32_t deadline = 0xFFFFFFF0u;
    check(dm_records_orphan(PUBLISHER_A, deadline) == 4u, "all four are orphaned");
    uint32_t earliest = 0;
    check(dm_records_orphan_deadline(&earliest) && earliest == deadline,
          "the hold ends at the deadline");
    check(!dm_record_next_due_orphan(deadline - 1u), "nothing is due before the deadline");
    const char* expect[] = {"volume:uuid", "block:virtio:0:p1", "block:virtio:0", "pci:00:04.0"};
    for (uint32_t k = 0; k < 4u; ++k) {
        dm_record_t* due = dm_record_next_due_orphan(deadline + 0x20u); /* past the wrap */
        check(due && strcmp(due->identity, expect[k]) == 0, expect[k]);
        if (due) {
            dm_record_drop(due);
        }
    }
    check(!dm_record_next_due_orphan(deadline + 0x20u), "and then none is left");
}

/* A record's drivers are remembered until their stop is answered, which can
 * outlive the record; a driver that ended by itself is forgotten, and dropping
 * a record forgets the drivers no removal asked to stop. */
static void driver_entries_follow_their_stop_not_their_record(void) {
    dm_records_init();
    dm_record_t* rec = publish(DEVMGR_RECORD_KIND_PCI, "pci:00:05.0", PUBLISHER_A, 0);
    const uint32_t gen = rec ? dm_record_generation(rec) : 0u;
    check(dm_driver_add(gen, 0u, 0) == WASMOS_INVAL, "a driver needs a pid or a unit");
    check(dm_driver_add(gen, 7u, "virtio_net@pci:00:05.0") == WASMOS_INVAL, "and not both");
    check(dm_driver_add(gen, 7u, 0) == WASMOS_OK &&
              dm_driver_add(gen, 0u, "virtio_net@x") == WASMOS_OK &&
              dm_driver_add(gen, 9u, 0) == WASMOS_OK,
          "a pid and a unit are remembered");
    dm_driver_forget_pid(9u);
    dm_driver_t* first = dm_driver_next(gen, DM_DRIVER_LIVE, 0u);
    dm_driver_t* second = first ? dm_driver_next(gen, DM_DRIVER_LIVE, first->header.id) : 0;
    check(first && first->pid == 7u && second && strcmp(second->unit, "virtio_net@x") == 0 &&
              !dm_driver_next(gen, DM_DRIVER_LIVE, second->header.id),
          "a child that ended by itself is forgotten");
    if (first) {
        first->state = DM_DRIVER_STOP_SENT;
    }
    dm_record_drop(rec);
    check(!dm_driver_next(gen, DM_DRIVER_LIVE, 0u), "dropping the record forgets its live drivers");
    dm_driver_t* stopping = dm_driver_next(gen, DM_DRIVER_STOP_SENT, 0u);
    check(stopping && stopping->pid == 7u, "while a stop in flight outlives it");
    dm_driver_forget(stopping);
    check(!dm_driver_next(0u, DM_DRIVER_STOP_SENT, 0u), "until its answer forgets it");
}

int main(void) {
    an_arrival_is_stamped_with_a_new_generation();
    a_republication_keeps_the_record_and_its_generation();
    a_replug_is_a_new_generation_and_the_old_one_is_stale();
    identities_are_scoped_by_kind();
    an_unusable_identity_is_refused();
    the_table_has_no_record_cap();
    a_walk_is_in_publication_order_and_survives_a_drop();
    a_rule_reload_clears_the_bookkeeping_of_its_kind();
    a_sysfs_token_of_a_departed_record_renders_node_gone();
    another_live_publishers_identity_is_refused();
    a_restarted_publisher_adopts_its_predecessors_record();
    due_orphans_unwind_deepest_first();
    driver_entries_follow_their_stop_not_their_record();
    if (g_failures != 0) {
        printf("test_device_manager_records: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_device_manager_records: ok\n");
    return 0;
}
