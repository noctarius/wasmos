/* hostcall_refused - a host call whose guest pointer the runtime refuses fails;
 * it does not take the kernel down.
 *
 * console_write is handed a buffer pointer past the end of linear memory. The
 * host call answers WASMOS_ERR_KERNEL_BAD_POINTER. Its status is printed, then
 * "done": a run that reaches "done" proves the kernel survived the request,
 * and the status says how it was refused.
 *
 * Regression: #416 -- under WARP the runtime refuses such a range by throwing,
 * and a ring-3 host call had no exception checkpoint armed, so the throw
 * panicked the kernel (uncaught_cpp_exception): any guest could crash the
 * system with one bad pointer. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/api.h"

/* A guest offset in the top page of the 32-bit space, past any linear memory
 * this module can have (its maximum is 4 MiB). */
#define FAR_OFFSET ((int32_t)0xFFFFF000u)

int main(void) {
    const int32_t wrote = wasmos_console_write(FAR_OFFSET, 16);
    printf("[test] hostcall refused console_write: %d %s\n",
           (int)wrote,
           wrote == WASMOS_ERR_KERNEL_BAD_POINTER ? "BAD_POINTER" : "unexpected");
    printf("[test] hostcall refused done\n");
    return 0;
}
