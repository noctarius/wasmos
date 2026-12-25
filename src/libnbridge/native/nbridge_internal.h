/* nbridge_internal.h - what the parts of the bridge runtime of a native
 * payload (src/libnbridge/native) share beyond wasmos/nbridge.h: the fiber
 * state the library heap (nbridge_heap.c) reads. nbridge.c defines both; the
 * heap's host unit test (tests/unit/test_nbridge_heap.c) defines its own. */
#ifndef WASMOS_NBRIDGE_INTERNAL_H
#define WASMOS_NBRIDGE_INTERNAL_H

#include <stdint.h>

/* The facade's linear-memory base, as the latest bridged call passed it: one
 * value for the life of the process. */
uint8_t* wasmos_nbridge_linmem(void);

/* Whether the caller runs on a fiber, where wasmos_nbridge_callback may
 * suspend it. */
int wasmos_nbridge_on_fiber(void);

#endif
