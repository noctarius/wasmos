#ifndef WASMOS_LIBTLS_TLS_TABLE_H
#define WASMOS_LIBTLS_TLS_TABLE_H

/* tls_table.h - the session table of libtls.wlp's TLS client: what maps the
 * ids the caller holds to the payload's session state (wasmos/tls.h;
 * docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries").
 *
 * An id is (generation << 16) | (slot index + 1), positive. A slot's
 * generation advances each time its session is released, so an id stays
 * refused once its session is gone; a slot whose generation reaches
 * TLS_TABLE_GENERATION_LIMIT is retired at that release and never holds a
 * session again, so no id is ever handed out twice in a process. The table
 * lives in the bridge heap (wasmos_nbridge_calloc) and doubles when every
 * usable slot is taken, up to TLS_TABLE_SLOT_LIMIT slots. */

#include <stdint.h>

#define TLS_TABLE_SLOT_BITS 16u
#define TLS_TABLE_SLOT_LIMIT 0xFFFFu
#define TLS_TABLE_GENERATION_LIMIT 0x7FFFu

/* Puts `session` (not NULL) in a usable slot, growing the table when none is.
 * Returns its id (> 0), or WASMOS_ERR_CRYPTO_NO_MEMORY when the heap cannot
 * grow the table or every slot of a full-size table is taken or retired. */
int32_t tls_table_take(void* session);

/* The session `id` names, or NULL when it names none. */
void* tls_table_lookup(int32_t id);

/* Forgets `id` and returns the session it named, or NULL when it names none. */
void* tls_table_release(int32_t id);

#endif
