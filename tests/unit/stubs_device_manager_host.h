/* stubs_device_manager_host.h - what the device-manager host stubs
 * (stubs_device_manager_host.c) let a test control and observe. */
#ifndef WASMOS_TESTS_UNIT_STUBS_DEVICE_MANAGER_HOST_H
#define WASMOS_TESTS_UNIT_STUBS_DEVICE_MANAGER_HOST_H

#include <stdint.h>

/* One message the code under test sent, in wasmos_ipc_send's argument order. */
typedef struct {
    int32_t dest;
    int32_t type;
    int32_t request_id;
    int32_t arg0;
    int32_t arg1;
    int32_t arg2;
    int32_t arg3;
} test_sent_t;

#define TEST_SENT_MAX 64u

extern const char* g_test_fs_file;
extern int32_t g_test_fs_file_len;
/* Answer the fs request the stub took (a READ_PATH sent while g_test_fs_file
 * was set) with as much of g_test_fs_file as its result_max holds, running its
 * callback; 1 when one was waiting, 0 otherwise. */
int test_fs_complete(void);
extern uint32_t g_test_sender_context; /* every endpoint's owner */
extern int32_t g_test_sender_has_cap;  /* wasmos_ipc_endpoint_has_cap's answer */
extern uint32_t g_test_ticks;          /* wasmos_sched_ticks */
extern const void* g_test_desc;        /* read back from buffer g_test_desc_bid */
extern int32_t g_test_desc_len;
extern int32_t g_test_desc_bid;
extern test_sent_t g_test_sent[TEST_SENT_MAX];
/* Non-zero: transfer buffers succeed (TEST_XFER_BID) and a watched spawn's
 * send is taken. */
#define TEST_XFER_BID 90
extern int32_t g_test_xfer_ok;
/* Non-NULL: fs-manager's mount listing, one "/<name> ..." line per mount, and a
 * QUERY_MOUNTS call (is_mount_already_active) is answered with it. */
extern const char* g_test_mounts;
/* Non-zero: an initfs module lookup (PROC_IPC_MODULE_META_PATH, source
 * initfs) finds every path asked about, at TEST_INITFS_INDEX. Needs
 * g_test_xfer_ok for the request's buffer. */
#define TEST_INITFS_INDEX 5
extern int32_t g_test_initfs_holds;
extern uint32_t g_test_sent_count;

#endif
