#ifndef APPREG_NAMES_H
#define APPREG_NAMES_H

/* appreg_names.h - the app registry's naming rule (docs/architecture/23-cli-
 * and-user-space.md, "App Registry"): an unverified package never shows under
 * a verified app's name or with a verified app's icon.
 *
 * Pure: it reads and changes the entries and document records of a catalog
 * whose `trust` the registry has filled in, and does no I/O. */

#include "app_catalog.h"

/* A package is verified when a trusted key verified it: trust
 * APP_TRUST_SYSTEM or APP_TRUST_PUBLISHER. A verified name is the name of an
 * entry, or the app name of a document record, of a verified package; ASCII
 * case is ignored, since names a reader cannot tell apart count as one.
 *
 * Every entry and every document record of an unverified package whose name
 * is a verified name gets the package's file name without ".wap" -- or the
 * package's whole path when the file name is a verified name too -- and is
 * marked WASMOS_APPREG_ENTRY_RENAMED. A name that cannot be allocated stays,
 * and the record is marked all the same, so a client still shows it as not
 * the verified app.
 *
 * An entry of an unverified package loses its icon, and is marked
 * WASMOS_APPREG_ENTRY_ICON_WITHHELD, when it is RENAMED or when its icon is
 * byte for byte the icon of an entry of a verified package. */
void appreg_naming_rule(app_catalog_t* catalog);

/* The same rule for one entry `e` that is not in `listing`: against the
 * verified names and icons of `listing` (APPREG_IPC_DESCRIBE_REQ). An entry of
 * a verified package is left as it is. */
void appreg_naming_rule_entry(const app_catalog_t* listing, app_entry_t* e);

/* Free the icon of every entry whose icon is larger than `max` bytes and mark
 * it WASMOS_APPREG_ENTRY_ICON_TOO_LARGE. */
void appreg_icon_cap(app_catalog_t* catalog, uint32_t max);

#endif /* APPREG_NAMES_H */
