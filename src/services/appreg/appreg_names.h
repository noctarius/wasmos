#ifndef APPREG_NAMES_H
#define APPREG_NAMES_H

/* appreg_names.h - the app registry's naming rule (docs/architecture/23-cli-
 * and-user-space.md, "App Registry"): an unverified package never shows under
 * a verified app's name.
 *
 * Pure: it reads and renames the entries of a catalog whose `trust` the
 * registry has filled in, and does no I/O. */

#include "app_catalog.h"

/* Give every entry of a package no trusted key verified (trust neither
 * APP_TRUST_SYSTEM nor APP_TRUST_PUBLISHER) whose name is also the name of an
 * entry of a verified package, ASCII case ignored, the package's file name
 * without ".wap" -- or the package's whole path when the file name is such a
 * name too -- and mark it WASMOS_APPREG_ENTRY_RENAMED. An entry whose new
 * name cannot be allocated keeps its own name and is marked all the same, so
 * a client still shows it as not the verified app. */
void appreg_naming_rule(app_catalog_t* catalog);

#endif /* APPREG_NAMES_H */
