/* native_enter.c - entering a ring-3 native image (native_driver_enter_ring3,
 * native_driver.h): the app_entry code the native subsystem's entry call
 * returns when process_enter_user refuses the entry. A file of its own so the
 * host tests of process.c link it with the real process_enter_user
 * (tests/unit/test_process_lifecycle.c). */
#include "native_driver.h"

#include "klog.h"
#include "process.h"
#include "wasmos_status.h"

/* Contract on the declaration in native_driver.h. */
int32_t native_driver_enter_ring3(uint64_t entry_pc, uint64_t stack_top) {
    const int32_t rc = process_enter_user(entry_pc, stack_top, 0u);
    klog_printf("[native-driver] ring-3 entry refused: %d\n", (int)rc);
    return WASMOS_ERR_APP_ENTRY_START_FUNCTION;
}
