/* Unit test for the exit status of heap_native.c's default corruption hook.
 *
 * Links the same renamed allocator object as test_heap_native
 * (test_heap_native_alloc.o) but defines no heap_corruption_detected of its
 * own, so the weak definition runs. It ends the process through the driver
 * API's proc_exit; the status is what the process manager and the supervisor
 * record for the service, so it is a packed code from abi/errors.yaml
 * (AGENTS.md: no bare -1 across a subsystem boundary). The mock proc_exit
 * records the status and longjmps back, standing in for the kernel's
 * never-returning exit. */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos_native_driver.h"
#include "wasmos_status.h"

extern void wasmos_native_heap_init(wasmos_driver_api_t* api);
extern void* hn_malloc(size_t size);
extern void hn_free(void* ptr);

static jmp_buf g_exit_jump;
static int g_exit_calls = 0;
static int g_exit_status = 0;

static void* mock_vm_map(uint32_t size) {
    return malloc(size);
}
static void mock_vm_unmap(void* addr, uint32_t size) {
    (void)size;
    free(addr);
}
static int mock_console_write(const char* text, int length) {
    (void)text;
    return length;
}
/* Records the status and returns to main's setjmp: proc_exit never returns to
 * its caller, and neither does this. */
static void mock_proc_exit(int code) {
    g_exit_calls++;
    g_exit_status = code;
    longjmp(g_exit_jump, 1);
}

int main(void) {
    wasmos_driver_api_t api;
    memset(&api, 0, sizeof(api));
    api.vm_map = mock_vm_map;
    api.vm_unmap = mock_vm_unmap;
    api.console_write = mock_console_write;
    api.proc_exit = mock_proc_exit;
    wasmos_native_heap_init(&api);

    uint8_t* p = hn_malloc(64);
    if (p == NULL) {
        printf("test_heap_native_exit: malloc(64) returned NULL\n");
        return 1;
    }
    hn_free(p);
    if (setjmp(g_exit_jump) == 0) {
        hn_free(p); /* double free of a small block */
    }

    int failures = 0;
    if (g_exit_calls != 1) {
        printf("  [FAIL] a double free ends the process once (proc_exit calls: %d)\n",
               g_exit_calls);
        failures++;
    }
    if (g_exit_status != WASMOS_ERR_LIBSYS_HEAP_CORRUPT) {
        printf("  [FAIL] exit status is WASMOS_ERR_LIBSYS_HEAP_CORRUPT (0x%08x), got %d\n",
               (unsigned)WASMOS_ERR_LIBSYS_HEAP_CORRUPT,
               g_exit_status);
        failures++;
    }
    if (failures != 0) {
        printf("test_heap_native_exit: %d FAILED\n", failures);
        return 1;
    }
    printf("test_heap_native_exit: OK\n");
    return 0;
}
