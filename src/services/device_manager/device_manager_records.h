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
 * index in its table. */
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
    union {
        pci_device_record_t dev; /* DEVMGR_RECORD_KIND_PCI and _ACPI */
        block_device_record_t block;
        volume_record_t volume;
    } u;
} dm_record_t;

/* Empty the table, dropping every record. WASMOS_OK, or WASMOS_NOMEM when its
 * store cannot be created (every publication is then refused). */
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
 * Returns NULL with *status = WASMOS_ERR_DEVMGR_BAD_RECORD_ID (a packed code)
 * for an identity that is empty or does not fit DEVMGR_IDENTITY_MAX with its
 * NUL, or with a transport status (WASMOS_FULL, WASMOS_NOMEM) when the table
 * cannot grow. *status is WASMOS_OK on success.
 *
 * TODO(#717): a republication from another publisher is accepted and makes it
 * the record's publisher. Doc 43 refuses it (WASMOS_ERR_DEVMGR_IDENTITY_TAKEN);
 * that needs the publisher-death sweep first, or a restarted publisher could
 * never publish its devices again. */
dm_record_t* dm_record_publish(uint32_t kind, const char* identity, uint32_t publisher,
                               int* created, int32_t* status);

/* Drop a record. Its pointer and payload are invalid afterwards. */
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

#endif
