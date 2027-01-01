/* backtrace.c - the return addresses of interrupted kernel code (backtrace.h). */
#include "backtrace.h"

uint32_t backtrace_interrupted(const backtrace_regs_t* regs, uint64_t* ret, uint32_t max) {
    uint32_t n = 0;
    uint64_t fp = regs->fp;
    uint64_t unlinked = 0;
    if (n < max && arch_backtrace_unlinked_return(regs, &unlinked)) {
        ret[n++] = unlinked;
    }
    while (n < max) {
        if (!backtrace_stack_ok(fp) || !backtrace_stack_ok(fp + sizeof(uint64_t))) {
            break;
        }
        const uint64_t* frame = ptr_cast(uint64_t, fp);
        uint64_t next = frame[0];
        if (frame[1] == 0u) {
            break; /* the outermost record: a thread's first frame links to 0 */
        }
        ret[n++] = frame[1];
        if (next <= fp) {
            break; /* the chain climbs toward the stack base */
        }
        fp = next;
    }
    return n;
}
