/* cli_types.h - shared types and constants for the CLI service */
#ifndef WASMOS_CLI_TYPES_H
#define WASMOS_CLI_TYPES_H

#include <stdint.h>

/* State-machine phases of the interactive CLI event loop. */
typedef enum {
    CLI_PHASE_INIT = 0,
    CLI_PHASE_AWAIT_PEERS, /* READY sent; waiting for fs.vfs, devmgr.query and vt */
    CLI_PHASE_PROMPT,
    CLI_PHASE_READ,
    CLI_PHASE_WAIT_IPC, /* blocked waiting for an IPC response */
    CLI_PHASE_FAILED
} cli_phase_t;

/* Command-history ring depth: the number of past lines Up/Down can reach.  Each
 * slot is a full copy of the 128-byte input line, so this is a static cost. */
#define CLI_HISTORY_MAX 8
/* Capacities of one shell variable, including the NUL.  A `set`/assignment whose
 * name or value reaches the limit is refused, not truncated. */
#define CLI_ENV_NAME_MAX 24
#define CLI_ENV_VALUE_MAX 96
/* Capacity of a working-directory path, NUL included: fs-manager's
 * FSMGR_PATH_MAX (src/services/fs_manager/fs_manager_types.h), the longest
 * working directory it keeps and reports. */
#define CLI_PATH_MAX 1024

/* Retry budgets, in yield-and-retry rounds, for the send/receive helpers.  Each
 * round yields the CPU, so these bound how long a full peer mailbox is
 * tolerated before the operation is abandoned rather than how long in wall time.
 * The VT send budget is the largest because dropping console output loses user
 * -visible text, while a dropped request only fails one command.
 * CLI_VT_RESP_RETRIES bounds the wait for a VT reply (switch/query). */
#define CLI_VT_SEND_RETRIES 16384
#define CLI_REQ_SEND_RETRIES 8192
#define CLI_VT_RESP_RETRIES 4096

/* Linked-list node for shell environment variables. */
typedef struct cli_env_var {
    char name[CLI_ENV_NAME_MAX];
    char value[CLI_ENV_VALUE_MAX];
    uint8_t is_export; /* non-zero if variable is exported to child processes */
    struct cli_env_var* next;
} cli_env_var_t;

/* Tag for the asynchronous operation that is currently in flight. */
enum {
    PENDING_NONE = 0,
    PENDING_LIST,
    PENDING_CD,
    PENDING_EXEC,
    PENDING_WAIT,
    PENDING_SPAWN,
    PENDING_LS_LINK, /* READLINK of one `ls` entry; the listing prints on after it */
};

#endif
