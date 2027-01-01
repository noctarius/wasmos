/* backtrace_aarch64.c - the unlinked return address of interrupted aarch64 code
 * (backtrace.h).
 *
 * TODO(#1310): an aarch64 function that has not linked its frame record keeps
 * its return address in x30 (LR), not on the stack, and the interrupted state
 * the diagnosis and panic paths pass carries no LR, so a backtrace taken in
 * such a window starts at the caller's caller and omits the caller. */
#include "backtrace.h"

int arch_backtrace_unlinked_return(uint64_t sp, uint64_t fp, uint64_t* ret) {
    (void)sp;
    (void)fp;
    (void)ret;
    return 0;
}
