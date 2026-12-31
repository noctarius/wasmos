/* cli_types.h - shared types and constants for the CLI service */
#ifndef WASMOS_CLI_TYPES_H
#define WASMOS_CLI_TYPES_H

#include <stdint.h>

/* Phases of the shell's state machine. The main loop runs the step of the
 * current phase and then polls the event loop; a phase that has no step waits
 * for a callback of the loop to move it on. */
typedef enum {
    CLI_PHASE_INIT = 0,
    CLI_PHASE_AWAIT_PEERS, /* READY sent; waiting for fs.vfs, devmgr.query and vt */
    CLI_PHASE_VT_SETUP,    /* writer registration and input mode requested from the vt */
    CLI_PHASE_PROMPT,
    CLI_PHASE_READ,
    CLI_PHASE_WAIT_IPC, /* a command's reply or its child's event is awaited */
    CLI_PHASE_SCRIPT,   /* `script` / `source`: one line of the file per step */
    CLI_PHASE_FAILED
} cli_phase_t;

/* Command-history ring depth: the number of past lines Up/Down can reach.  Each
 * slot is a full copy of the 128-byte input line, so this is a static cost. */
#define CLI_HISTORY_MAX 8
/* Capacities of one shell variable, including the NUL.  A `set`/assignment whose
 * name or value reaches the limit is refused, not truncated.  The value holds
 * the default PATH (cli_env_init_defaults), five /wasmos segments of 97 bytes. */
#define CLI_ENV_NAME_MAX 24
#define CLI_ENV_VALUE_MAX 256
/* Capacity of a working-directory path, NUL included: fs-manager's
 * FSMGR_PATH_MAX (src/services/fs_manager/fs_manager_types.h), the longest
 * working directory it keeps and reports. */
#define CLI_PATH_MAX 1024

/* How many times a request is sent again, a yield apart, while the peer's
 * queue is full, before the command it belongs to fails. */
#define CLI_REQ_SEND_RETRIES 8192

/* Linked-list node for shell environment variables. */
typedef struct cli_env_var {
    char name[CLI_ENV_NAME_MAX];
    char value[CLI_ENV_VALUE_MAX];
    uint8_t is_export; /* non-zero if variable is exported to child processes */
    struct cli_env_var* next;
} cli_env_var_t;

/* The filesystem command in flight. */
enum {
    PENDING_NONE = 0,
    PENDING_LIST,
    PENDING_CD,
    PENDING_LS_LINK, /* READLINK of one `ls` entry; the listing prints on after it */
};

#endif
