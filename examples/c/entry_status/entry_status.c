/* entry_status - a module whose entry export returns a failure instead of
 * calling proc_exit (tests/test_entry_status.py).
 *
 * Its manifest names `initialize` as the entry, as a driver's does, and it
 * returns WASMOS_ERR_DRIVER_DEVICE_INIT at once, the way a driver whose
 * bring-up failed returns. That return is the process's exit status (#556): a
 * shell that waits for it sees the code in $?. No preconditions. */
#include <stdint.h>

#include "wasmos/imports.h"
#include "wasmos_driver_abi.h"

WASMOS_WASM_EXPORT int32_t initialize(void) {
    return WASMOS_ERR_DRIVER_DEVICE_INIT;
}
