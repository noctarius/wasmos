/* device_manager_records.h - the device manager's record table
 * (docs/architecture/43-device-lifecycle.md, "Device Records").
 *
 * Every device the inventory holds -- a PCI function, an ACPI device, a block
 * device, a volume -- is one record, named by (identity, generation):
 *
 *   - the identity is the place the device occupies, a string its publisher
 *     derives from the bus (`pci:00:03.0`, `acpi:\_SB_.COM1`, a block or volume
 *     canonical id), unique within a kind;
 *   - the generation is this table's serial for one arrival at that place. It
 *     is the record's idtable id: assigned from 1 upward when the record is
 *     created and kept across republication, and not handed out again before
 *     the 32-bit counter wraps (idtable.h), which no boot reaches.
 *
 * The table grows on demand (no record cap); a publication it cannot record is
 * refused with the allocation's status. Records stay where they are created
 * until dropped, so a pointer to one -- or to its payload -- is valid until
 * dm_record_drop.
 *
 * Rule bookkeeping lives in the record and leaves with it: which PCI and ACPI
 * rules spawned a driver for it, and which gave up on it. A bit is a rule's
 * index in its table. So do the drivers started for it (dm_driver_t), which a
 * removal stops.
 *
 * A record's publisher is the context that published it. A publication of a
 * live identity by another context is refused, unless the record is orphaned:
 * its publisher ended, and the record is held for WASMOS_BLOCK_HOLD_MS in case
 * a restarted publisher republishes it (docs/architecture/43-device-lifecycle.md,
 * "Publication and Removal"). */
#ifndef DEVICE_MANAGER_RECORDS_H
#define DEVICE_MANAGER_RECORDS_H

#include <stdint.h>

#include "idtable.h"
#include "device_manager_types.h"

_Static_assert(PCI_MATCH_RULE_CAP <= 32 && ACPI_MATCH_RULE_CAP <= 32,
               "a record's rule bookkeeping is one uint32_t bit per rule");

typedef struct {
    idtable_header_t header; /* id: the generation; owner_context_id: the publisher */
    uint32_t kind;           /* one DEVMGR_RECORD_KIND_* bit */
    char identity[DEVMGR_IDENTITY_MAX];
    uint32_t pci_rules_spawned;
    uint32_t pci_rules_given_up;
    uint32_t acpi_rules_spawned;
    uint32_t acpi_rules_given_up;
    /* An ACPI device's ordinal among the live devices of its _HID, fixed when
     * the record is created; its sysfs name is `<HID>.<ordinal>`. */
    uint32_t acpi_ordinal;
    /* 1 from its publisher's end until a republication adopts it or the sweep
     * removes it at orphan_deadline (wasmos_sched_ticks). */
    uint32_t orphaned;
    uint32_t orphan_deadline;
    union {
        pci_device_record_t dev; /* DEVMGR_RECORD_KIND_PCI and _ACPI */
        block_device_record_t block;
        volume_record_t volume;
    } u;
} dm_record_t;

/* What a removal does to one driver started for a record. */
enum {
    DM_DRIVER_LIVE = 0,  /* running; nothing asked of it */
    DM_DRIVER_STOP_DUE,  /* its record was removed; the stop is not sent yet */
    DM_DRIVER_STOP_SENT, /* the kill or retraction is out; its answer forgets it */
};

/* A driver started for a record: a supervised unit (unit non-empty), which a
 * removal retracts, or a process this service spawned itself (pid), which a
 * removal kills with PROC_EXIT_REASON_DEVICE_GONE. Entries live in a table of
 * their own, keyed by their id, so they outlive the record they were started
 * for until their stop is answered.
 *
 * An `abandoned` entry is a block-filesystem driver given up on at its READY
 * deadline, recorded under generation 0 for no record: it is killed with reason
 * 0 (KILLED), since its volume is still there, so the volume never has two
 * backends (device_manager.c dm_stop_abandoned_driver). */
typedef struct {
    idtable_header_t header; /* id: the entry's handle */
    uint32_t generation;     /* the record it was started for */
    uint32_t pid;            /* 0 for a supervised unit */
    uint32_t state;          /* DM_DRIVER_* */
    int32_t stop_bid;        /* the retraction's transfer buffer while STOP_SENT, else -1 */
    uint32_t abandoned;      /* 1: killed KILLED, not DEVICE_GONE */
    char unit[SUPERVISOR_UNIT_NAME_MAX + 1];
} dm_driver_t;

/* Empty the table, dropping every record and driver entry. WASMOS_OK, or
 * WASMOS_NOMEM when a store cannot be created (every publication is then
 * refused). */
int dm_records_init(void);

/* A record's generation. */
static inline uint32_t dm_record_generation(const dm_record_t* rec) {
    return rec->header.id;
}

/* The live record of `kind` at `identity`, or NULL. */
dm_record_t* dm_record_find(uint32_t kind, const char* identity);

/* The live record of this generation, or NULL: 0 and a generation whose record
 * was dropped both find nothing. */
dm_record_t* dm_record_get(uint32_t generation);

/* Accept a publication of `kind` at `identity` from context `publisher`.
 *
 * The live record of that identity is a republication: it is returned with
 * *created = 0 and its generation unchanged. Otherwise a zeroed record with the
 * next generation is returned with *created = 1, kind and identity filled in.
 *
 * The live record of that identity is a republication when `publisher`
 * published it, or when it is orphaned: an orphan is adopted, `publisher`
 * becoming its publisher, and is no longer orphaned. Either is returned with
 * *created = 0 and its generation unchanged.
 *
 * Returns NULL with *status = WASMOS_ERR_DEVMGR_IDENTITY_TAKEN when another
 * live publisher holds the identity, WASMOS_ERR_DEVMGR_BAD_RECORD_ID (packed
 * codes) for an identity that is empty or does not fit DEVMGR_IDENTITY_MAX
 * with its NUL, or with a transport status (WASMOS_FULL, WASMOS_NOMEM) when the
 * table cannot grow. *status is WASMOS_OK on success. */
dm_record_t* dm_record_publish(uint32_t kind, const char* identity, uint32_t publisher,
                               int* created, int32_t* status);

/* Drop a record, and every driver entry still LIVE for it. Its pointer and
 * payload are invalid afterwards. */
void dm_record_drop(dm_record_t* rec);

/* The live record of a kind in `kind_mask` with the smallest generation above
 * `after` (0 to start), or NULL. Walking with each returned record's
 * generation visits the records in publication order. A walk that drops the
 * record it was given takes that record's generation before the drop and
 * continues from it: a dropped record's generation is cleared, and a record
 * must not be read once dropped. */
dm_record_t* dm_record_next(uint32_t kind_mask, uint32_t after);

/* How many live records have a kind in `kind_mask`. */
uint32_t dm_record_count(uint32_t kind_mask);

/* Clear every record's PCI (`pci` non-zero) and/or ACPI rule bookkeeping: a
 * reloaded rule set matches every device afresh. */
void dm_records_clear_rule_state(int pci, int acpi);

/* Orphan every live record `publisher` published and that is not already
 * orphaned, to be removed at `deadline` (wasmos_sched_ticks) unless adopted.
 * A context that ends is reported once per endpoint it used, so a record
 * already orphaned keeps its first deadline. Returns how many it orphaned. */
uint32_t dm_records_orphan(uint32_t publisher, uint32_t deadline);

/* The orphan to remove first at `now`, or NULL when none is due: the deepest
 * due orphan -- a volume, then a partition, then a whole disk, then a PCI or
 * ACPI device -- and among equals the one published first. Removing it and
 * asking again unwinds a dead publisher's records deepest first. */
dm_record_t* dm_record_next_due_orphan(uint32_t now);

/* 1 with *deadline set to the earliest orphan deadline, or 0 when no record is
 * orphaned. */
int dm_records_orphan_deadline(uint32_t* deadline);

/* Remember a driver started for the record of `generation`: `pid` for one this
 * service spawned, or `unit` (non-empty) for a supervised one. WASMOS_OK, the
 * table's status when it cannot grow, or WASMOS_INVAL for neither. */
int dm_driver_add(uint32_t generation, uint32_t pid, const char* unit);

/* The driver entry with this id, or NULL. */
dm_driver_t* dm_driver_get(uint32_t id);

/* The first entry (lowest id) above `after` in `state`, for `generation` when it
 * is non-zero, or NULL. */
dm_driver_t* dm_driver_next(uint32_t generation, uint32_t state, uint32_t after);

/* Forget a driver entry. */
void dm_driver_forget(dm_driver_t* drv);

/* Forget the entry of a process that ended by itself, LIVE or with its stop
 * still due: nothing is left to stop, and its pid may be handed out again. An
 * entry whose kill is out stays until that answer arrives. */
void dm_driver_forget_pid(uint32_t pid);

#endif
