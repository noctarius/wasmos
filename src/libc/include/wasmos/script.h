/* script.h - simple .rc script engine for service startup sequencing */
#ifndef WASMOS_SCRIPT_H
#define WASMOS_SCRIPT_H

#include <stdint.h>
#include <stdio.h>

/* Interpreter limits. IF_DEPTH bounds only the else-once bookkeeping array (see
 * seen_else below), not how deep if-blocks may nest. The two ENV maxima and
 * LINE_MAX are buffer sizes INCLUDING the terminator, so they admit 32-, 255-
 * and 255-character values; anything longer is truncated by the snprintf that
 * stores it, or fails expansion when the expanded result no longer fits.
 * ENV_VAL_MAX is the CLI's CLI_ENV_VALUE_MAX (src/services/cli/cli_types.h):
 * `source` and `script` carry the shell's variables through this state and
 * back, so every value the shell holds survives the round trip. */
#define WASMOS_SCRIPT_IF_DEPTH 64
#define WASMOS_SCRIPT_ENV_NAME_MAX 33
#define WASMOS_SCRIPT_ENV_VAL_MAX 256
#define WASMOS_SCRIPT_LINE_MAX 256

/* One variable binding, stored by value (no pointers into the script text). */
typedef struct {
    char name[WASMOS_SCRIPT_ENV_NAME_MAX];
    char value[WASMOS_SCRIPT_ENV_VAL_MAX];
} wasmos_script_env_pair_t;

/* Singly-linked node of an environment chain; each node is a separate malloc
 * owned by the state that holds the chain and freed by
 * wasmos_script_state_dispose. Newly set variables are pushed at the head, so a
 * chain is in most-recently-created-first order. */
typedef struct wasmos_script_env_node {
    wasmos_script_env_pair_t pair;
    struct wasmos_script_env_node* next;
} wasmos_script_env_node_t;

/* Interpreter state: local and exported variable chains, last exit code, and the
 * if/else nesting tracker. A line runs only while exec_depth == total_depth. */
typedef struct {
    /* `set` bindings, visible to this script only. Looked up before exports. */
    wasmos_script_env_node_t* locals;
    /* `export` bindings, published through on_export and copied into a child
     * state by wasmos_script_state_init_child. */
    wasmos_script_env_node_t* exports;
    /* Exit code of the last `exec`, or -1 when a nested script failed; this is
     * what ${?} expands to. */
    int32_t last_exit_code;
    int32_t exec_depth;  /* open if-blocks whose branch is being executed */
    int32_t total_depth; /* open if-blocks, executed or skipped */
    /* Per-open-block flag: an `else` was already taken at that depth. Only the
     * first WASMOS_SCRIPT_IF_DEPTH levels are tracked; deeper nesting still
     * parses but its else-once rule is not enforced. */
    uint8_t seen_else[WASMOS_SCRIPT_IF_DEPTH];
} wasmos_script_state_t;

/* Host hooks the interpreter calls for every effectful command; `user` is passed
 * back to each unchanged. on_start, on_spawn, on_exec and on_wait_svc are
 * invoked WITHOUT a NULL check, so a host must supply every hook whose command
 * can appear in the scripts it runs. on_export is optional. on_echo_ex takes
 * precedence over on_echo when both are set, and only on_echo_ex is told whether
 * a trailing newline was requested. All the string arguments are borrowed stack
 * buffers valid only for the duration of the call -- a hook that completes later
 * must copy what it needs.
 *
 * on_start, on_spawn, on_exec and on_wait_svc may instead return
 * WASMOS_SCRIPT_HOOK_PENDING: the command has been started and will be
 * finished by wasmos_script_runner_complete(). Only a host driving a runner
 * (wasmos_script_runner_step) may do that; wasmos_script_run fails the script
 * when a hook goes pending, because nothing could complete it. An on_exec that
 * goes pending reports its exit code through complete(), not *out_exit_code. */
typedef struct {
    /* start <path> — spawn + wait for notify_ready. Return 0 on ok, -1 on fatal */
    int (*on_start)(void* user, const char* path);
    /* spawn <path> — fire-and-forget. Return 0 on ok, -1 ignored */
    int (*on_spawn)(void* user, const char* path);
    /* exec <path> [args] — spawn and wait for exit. Sets *out_exit_code. Return 0 or -1 */
    int (*on_exec)(void* user, const char* path, const char* args, int32_t* out_exit_code);
    /* wait-svc <name> — block until endpoint registered. Return 0 or -1 */
    int (*on_wait_svc)(void* user, const char* name);
    /* service <unit spec> — hand a unit to the supervisor (the spec grammar is
     * SUPERVISOR_IPC_SUBMIT_REQ's, abi/opcodes.yaml). Optional: a host without
     * it ignores the line. A failure does not fail the script. Return 0, -1 or
     * WASMOS_SCRIPT_HOOK_PENDING. */
    int (*on_service)(void* user, const char* spec);
    /* echo <text> — print expanded text */
    void (*on_echo)(void* user, const char* text);
    /* echo extended: print expanded text, newline=1 appends trailing newline */
    void (*on_echo_ex)(void* user, const char* text, int newline);
    /* export VAR=value — publish to kernel env store. Return 0 or -1 */
    int (*on_export)(void* user, const char* name, const char* value);
    void* user;
    /* Open the script file `path` for the runner (the top-level file and every
     * `script` / `source` / `.` it runs) and start reading it. Optional:
     * without it the runner reads each file itself through fopen/fgets, whose
     * libc file calls wait for fs-manager inside the step. A host with an
     * event loop supplies on_load, on_read and on_unload to read the file
     * through its own filesystem futures instead. on_load opens the file,
     * starts reading it, and returns WASMOS_SCRIPT_HOOK_PENDING; any other
     * return fails the script as a file that cannot be opened
     * (WASMOS_ERR_SCRIPT_CANNOT_OPEN). Only a runner host may supply it;
     * wasmos_script_run fails the script, as for any pending hook.
     *
     * The host hands the file's text to wasmos_script_runner_feed() as it
     * arrives, in pieces of any size, then its end. A line runs as soon as it
     * is whole -- a newline, WASMOS_SCRIPT_LINE_MAX - 1 bytes, or the rest
     * of the text once the end is fed -- so a source that never ends (a
     * terminal) runs each line as it is typed. */
    int (*on_load)(void* user, const char* path);
    /* Read more of the newest loaded file: the runner holds no whole line of
     * it and has been fed nothing since it last asked. Required with on_load.
     * Returns WASMOS_SCRIPT_HOOK_PENDING with the read started (its text, or
     * the end, follows through wasmos_script_runner_feed); any other return
     * fails the script with WASMOS_ERR_SCRIPT_CANNOT_OPEN. */
    int (*on_read)(void* user);
    /* The newest loaded file is closed: its text ended, or the script stopped
     * (a failure or wasmos_script_runner_abort). Every file whose on_load
     * returned WASMOS_SCRIPT_HOOK_PENDING is unloaded exactly once, newest
     * first, whether or not its text arrived; the host closes it, and a read
     * still in flight for it is the host's to discard. Optional. */
    void (*on_unload)(void* user);
} wasmos_script_ops_t;

/* Callback to resolve ${VAR} substitutions during echo expansion. Returns 0 with
 * a NUL-terminated value in out[] (an unknown name resolves to the empty
 * string); any non-zero return makes the reference expand to nothing. */
typedef int (*wasmos_script_echo_resolve_var_fn)(void* user, const char* name, int32_t name_len,
                                                 char* out, int32_t out_len);

/* Expand ${VAR} references, quotes and backslash escapes in expr, consuming
 * leading -n/-e/-E flags (-n clears *out_newline, -e decodes \n \t \r \a \b
 * \f \v and \e, ESC; any other backslash yields the character after it).
 * Returns 0 on success, WASMOS_ERR_SCRIPT_BAD_ARGS for a NULL expr, out or
 * out_newline or an out_len of 0 or less, or WASMOS_ERR_SCRIPT_EXPAND for an
 * unterminated quote or an out[] too small for the result. */
int wasmos_script_echo_expand(const char* expr, wasmos_script_echo_resolve_var_fn resolve_var,
                              void* resolve_user, char* out, int32_t out_len, int* out_newline);

/* Zero a state before its first run. Does not free anything, so a state that
 * already holds variables must be disposed first. `state` must not be NULL. */
void wasmos_script_state_init(wasmos_script_state_t* state);
/* Free both variable chains and reset the if-nesting counters, leaving the
 * state reusable. Idempotent, and a NULL `state` is a no-op. */
void wasmos_script_state_dispose(wasmos_script_state_t* state);
/* Inherit exported variables from parent into a child state for nested runs.
 * The child starts empty except for a deep copy of the parent's exports and its
 * last exit code; locals are not inherited and nothing the child changes flows
 * back. The copy is dropped when it cannot be completed, so the child may end up
 * with fewer exports rather than a partial chain. A NULL `parent` just zeroes
 * the child; the child must later be disposed. */
void wasmos_script_state_init_child(wasmos_script_state_t* child,
                                    const wasmos_script_state_t* parent);
/* Returned by a hook whose command completes later; see wasmos_script_ops_t. */
#define WASMOS_SCRIPT_HOOK_PENDING 1

/* Deepest nesting of `script` / `source` / `.` files; a deeper one fails the
 * script. */
#define WASMOS_SCRIPT_NEST_MAX 8

/* Results of wasmos_script_runner_step(). */
enum {
    WASMOS_SCRIPT_STEP_ERROR = -1,  /* the script failed; the runner is aborted */
    WASMOS_SCRIPT_STEP_DONE = 0,    /* the top-level file ended; the runner is idle */
    WASMOS_SCRIPT_STEP_PENDING = 1, /* a hook went pending; complete() it first */
    WASMOS_SCRIPT_STEP_MORE = 2,    /* one line ran; step again */
};

/* One open file. A `script` frame runs on its own child state (`child`); a
 * `source` / `.` frame runs on its parent's, so `state` points either at
 * `child` or at the state of the frame below. The frame reads its lines from
 * `file`, or, for a host that loads files (on_load, `host` set), from `text`:
 * the fed text not yet run (malloc'd, owned by the frame, `text_cap` bytes,
 * `text_len` of them fed, read up to `text_pos`). The runner asks for text only
 * while the frame holds no whole line, so `text` stays within one line plus
 * the piece last fed. `ended` is set once the end of the text, or a failure,
 * has been fed. */
typedef struct {
    FILE* file;
    char* text;
    uint32_t text_len;
    uint32_t text_pos;
    uint32_t text_cap;
    wasmos_script_state_t* state;
    wasmos_script_state_t child;
    uint8_t owns_child;
    uint8_t host;
    uint8_t ended;
} wasmos_script_frame_t;

/* A script interpreted one line per step, so a host can wait for a command
 * without blocking: the recursion of nested files is an explicit frame stack.
 * Caller-owned and large (one state per frame), so it belongs in static
 * storage rather than on a small stack. Runtime state; set up by
 * wasmos_script_runner_start(). `pending` is the command (an internal tag)
 * or the text (an internal tag) awaiting wasmos_script_runner_complete() or
 * wasmos_script_runner_feed(), 0 when none; `failed` records a failure the
 * next step reports. `error` is the packed code of the failure the last
 * WASMOS_SCRIPT_STEP_ERROR reported. */
typedef struct {
    const wasmos_script_ops_t* ops;
    wasmos_script_frame_t frames[WASMOS_SCRIPT_NEST_MAX];
    int32_t depth;
    int32_t pending;
    int32_t error;
    uint8_t failed;
} wasmos_script_runner_t;

/* Open `path` as the top-level file, run on `state`. Returns 0, or
 * WASMOS_ERR_SCRIPT_BAD_ARGS for a NULL argument or an on_load without an
 * on_read, or WASMOS_ERR_SCRIPT_CANNOT_OPEN when the file cannot be opened or
 * on_load refuses it. With an on_load hook the runner starts out waiting for
 * the file's text (steps return PENDING until wasmos_script_runner_feed). */
int wasmos_script_runner_start(wasmos_script_runner_t* runner, wasmos_script_state_t* state,
                               const wasmos_script_ops_t* ops, const char* path);

/* Run the next line. Returns a WASMOS_SCRIPT_STEP_* value. Stepping a runner
 * that is PENDING returns PENDING again without running anything; stepping an
 * idle one returns DONE. After ERROR, runner->error names the failure: the
 * WASMOS_ERR_SCRIPT_* code of a failed command, a nesting limit or a file that
 * cannot be opened, or the code a failed read was fed with. */
int wasmos_script_runner_step(wasmos_script_runner_t* runner);

/* Finish the pending command: `rc` is what its hook would have returned
 * synchronously (0, or nonzero for a failed `start`, which fails the script
 * with WASMOS_ERR_SCRIPT_COMMAND_FAILED on the next step) and `exit_code` an
 * `exec`'s exit status (ignored for the other commands). A runner with no
 * command pending -- idle, or waiting for a file's text -- ignores the call. */
void wasmos_script_runner_complete(wasmos_script_runner_t* runner, int32_t rc, int32_t exit_code);

/* Hand the runner text of the newest loaded file (on_load), which ends a wait
 * for it: `len` > 0 bytes at `data` (copied), 0 for the end of the file, or a
 * negative packed code for a read that failed, which fails the script with
 * that code. Returns 0; WASMOS_ERR_SCRIPT_BAD_ARGS for a NULL runner, or NULL
 * data with `len` > 0; WASMOS_ERR_SCRIPT_NOT_LOADING when the newest open
 * file is not host-loaded or its end was already fed, or no file is open; or
 * WASMOS_NOMEM when the text cannot be kept, which fails the script. */
int32_t wasmos_script_runner_feed(wasmos_script_runner_t* runner, const char* data, int32_t len);

/* Close every open file and dispose every child state, leaving the runner
 * idle. Idempotent. */
void wasmos_script_runner_abort(wasmos_script_runner_t* runner);

/* Read and interpret the .rc file at path; returns 0 on success or a packed
 * script-domain code (abi/errors.yaml) on failure.
 *
 * Lines are trimmed, blank lines and #-comments skipped, and each remaining line
 * dispatched to one command; an unrecognised line is ignored rather than being
 * an error. The run fails, and interpretation stops there, with
 * WASMOS_ERR_SCRIPT_BAD_ARGS for a NULL argument, WASMOS_ERR_SCRIPT_CANNOT_OPEN
 * for a file (top-level or nested) that cannot be opened,
 * WASMOS_ERR_SCRIPT_NEST_TOO_DEEP past WASMOS_SCRIPT_NEST_MAX nested files,
 * WASMOS_ERR_SCRIPT_COMMAND_FAILED for a failing `start` or a `start`,
 * `script` or `source` path that does not expand, or
 * WASMOS_ERR_SCRIPT_HOOK_PENDING for a hook returning
 * WASMOS_SCRIPT_HOOK_PENDING (nothing on this path can complete it). Most
 * other command failures only set last_exit_code. `if` blocks left unclosed at
 * end of file are not reported. Runs synchronously over a runner and blocks for
 * as long as the host's hooks do. */
int wasmos_script_run(wasmos_script_state_t* state, const wasmos_script_ops_t* ops,
                      const char* path);

#endif
