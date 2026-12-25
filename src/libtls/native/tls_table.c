/* tls_table.c - the session table of libtls.wlp's TLS client (tls_table.h
 * states the contract). */
#include "tls_table.h"

#include <string.h>

#include "wasmos/nbridge.h"
#include "wasmos_status.h"

/* A slot's generation: 0 before its first session, then the generation the
 * ids of its current or next session carry (1 .. TLS_TABLE_GENERATION_LIMIT),
 * or TLS_TABLE_RETIRED once every generation has been handed out. */
#define TLS_TABLE_RETIRED (TLS_TABLE_GENERATION_LIMIT + 1u)

typedef struct {
    void* session; /* NULL for a slot without a session */
    uint32_t generation;
} tls_slot_t;

static tls_slot_t* g_slots;
static uint32_t g_slot_count;

/* The slot `id` names while its session lives, or NULL. */
static tls_slot_t* tls_table_slot(int32_t id) {
    if (id <= 0) {
        return NULL;
    }
    uint32_t index = ((uint32_t)id & TLS_TABLE_SLOT_LIMIT) - 1u;
    uint32_t generation = (uint32_t)id >> TLS_TABLE_SLOT_BITS;
    if (index >= g_slot_count || g_slots[index].session == NULL ||
        g_slots[index].generation != generation) {
        return NULL;
    }
    return &g_slots[index];
}

int32_t tls_table_take(void* session) {
    uint32_t index = 0;
    while (index < g_slot_count &&
           (g_slots[index].session != NULL || g_slots[index].generation == TLS_TABLE_RETIRED)) {
        ++index;
    }
    if (index == g_slot_count) {
        uint32_t count = g_slot_count ? g_slot_count * 2u : 8u;
        if (count > TLS_TABLE_SLOT_LIMIT) {
            count = TLS_TABLE_SLOT_LIMIT;
        }
        if (count <= g_slot_count) {
            return WASMOS_ERR_CRYPTO_NO_MEMORY;
        }
        tls_slot_t* slots = wasmos_nbridge_calloc(count, sizeof(*slots));
        if (slots == NULL) {
            return WASMOS_ERR_CRYPTO_NO_MEMORY;
        }
        if (g_slot_count) {
            memcpy(slots, g_slots, g_slot_count * sizeof(*slots));
        }
        wasmos_nbridge_free(g_slots);
        g_slots = slots;
        g_slot_count = count;
    }
    tls_slot_t* slot = &g_slots[index];
    if (slot->generation == 0u) {
        slot->generation = 1u;
    }
    slot->session = session;
    return (int32_t)((slot->generation << TLS_TABLE_SLOT_BITS) | (index + 1u));
}

void* tls_table_lookup(int32_t id) {
    tls_slot_t* slot = tls_table_slot(id);
    return slot ? slot->session : NULL;
}

void* tls_table_release(int32_t id) {
    tls_slot_t* slot = tls_table_slot(id);
    if (slot == NULL) {
        return NULL;
    }
    void* session = slot->session;
    slot->session = NULL;
    /* The last generation retires the slot: wrapping would hand out its first
     * id again. */
    slot->generation = slot->generation == TLS_TABLE_GENERATION_LIMIT ? TLS_TABLE_RETIRED
                                                                       : slot->generation + 1u;
    return session;
}
