/* msi_bindings.c - see msi_bindings.h.
 *
 * Records are allocated one at a time and never move, so a pointer handed out
 * stays valid while the table grows; the table of pointers doubles when full.
 * Released records are kept for reuse. Allocation failure is the only refusal. */
#include "msi_bindings.h"

#include <stdlib.h>

static msi_binding_t** g_bindings;
static uint32_t g_count;
static uint32_t g_capacity;

msi_binding_t* msi_binding_find(uint16_t bdf) {
    for (uint32_t i = 0; i < g_count; ++i) {
        if (g_bindings[i]->in_use && g_bindings[i]->bdf == bdf) {
            return g_bindings[i];
        }
    }
    return 0;
}

static msi_binding_t* binding_slot(void) {
    for (uint32_t i = 0; i < g_count; ++i) {
        if (!g_bindings[i]->in_use) {
            return g_bindings[i];
        }
    }
    if (g_count == g_capacity) {
        uint32_t capacity = g_capacity ? g_capacity * 2u : 8u;
        msi_binding_t** grown =
            (msi_binding_t**)realloc(g_bindings, (size_t)capacity * sizeof(*grown));
        if (!grown) {
            return 0;
        }
        g_bindings = grown;
        g_capacity = capacity;
    }
    msi_binding_t* b = (msi_binding_t*)malloc(sizeof(*b));
    if (!b) {
        return 0;
    }
    g_bindings[g_count++] = b;
    return b;
}

msi_binding_t* msi_binding_claim(uint16_t bdf, uint8_t kind, uint8_t cap, int32_t owner) {
    msi_binding_t* b = binding_slot();
    if (!b) {
        return 0;
    }
    b->in_use = 1;
    b->bdf = bdf;
    b->kind = kind;
    b->cap_offset = cap;
    b->owner_endpoint = owner;
    b->bound_mask = 0;
    return b;
}

void msi_binding_release(msi_binding_t* binding) {
    binding->in_use = 0;
}
