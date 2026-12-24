/* cli.c - interactive shell service: a phase state machine over one event
 * loop, on which every reply, vt push and child lifecycle event arrives */
#include "wasmos/args.h"
#include <stdint.h>
#include "ctype.h"
#include "cli_ls_order.h"
#include "cli_path.h"
#include "fcntl.h"
#include "unistd.h"
#include "stdlib.h"
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/script.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"
#include "cli_types.h"

/*
 * The CLI is a small user-space shell used both for manual interaction and as a
 * regression target.  One command is in flight at a time, and every request the
 * shell makes -- to the vt, fs-manager and the process manager -- is an intent
 * on its one event loop (docs/architecture/09-process-and-ipc.md, "libsys Event
 * Loop"): the reply runs a callback that moves the phase on.  The shell never
 * blocks on one peer's reply, so while it waits for a reply or for a foreground
 * child it still dispatches vt pushes, the vt's hangup and liveness probes, and
 * an idle shell is parked in the loop's poll, so background processes keep the
 * CPU.
 *
 * Command grammar.  A line is matched case-insensitively against the built-ins
 * below, in this order; anything else is treated as a program name:
 *
 *   help                    print the built-in list
 *   ls                      list the current directory
 *   cd <path>               change directory.  The path travels in a transfer
 *                           buffer this shell owns and grants fs-manager, so
 *                           its length is not bounded by the request's argument
 *                           words; fs-manager owns the working directory and
 *                           reports the resolved path back
 *   kmaps [all]             dump kernel page mappings
 *   tty <0-3>               make that vt slot visible; exactly one digit
 *   tty -s <1-3>            bind the serial console to that slot; the visible
 *                           slot is unaffected (slot 0 is the GUI slot)
 *   script <file>           run a .rc script on a child scope
 *   source <file> | . <file>  run a .rc script on THIS shell's scope, so its
 *                           variable changes persist
 *   export VAR=<value>      set a variable exported to child processes
 *   set VAR=<value>         set a shell-local variable
 *   echo [-n] [-e|-E] [--] [text|${VAR}...]
 *   spawn <cmd> [args]      start a program detached; the shell does not wait
 *                           and $? is left unchanged
 *   halt | reboot           stop or restart the machine
 *
 * A non-built-in line is resolved to an executable path and spawned watched
 * (PROC_IPC_SPAWN_WATCHED), and the shell then WAITS for the child's exit event
 * and puts its exit code in $?.  The exception is a service or driver: the
 * shell waits for its READY event instead and sets $? to 0, or to the exit code
 * of one that ended before it was ready.  A command that cannot be resolved
 * prints "no such command found" when every probe reported the file is absent,
 * and "could not look up <cmd>: <domain>/<code>" when a probe failed for any
 * other reason -- the two are not the same diagnosis and must not read as if
 * they were.  Either way $? is left untouched.  The first whitespace run
 * separates the command from its arguments, which are passed on as an argument
 * list (wasmos/args.h).
 */

static cli_phase_t g_phase = CLI_PHASE_INIT;
static char g_line[128];
static int32_t g_line_len = 0;
/* The shell's one endpoint: every request is sent from it, and every reply, vt
 * push, service-name event and child lifecycle event arrives on it. */
static int32_t g_endpoint = -1;
static int32_t g_fs_endpoint = -1;
static int32_t g_devmgr_endpoint = -1;
static int32_t g_proc_endpoint = -1;
static int32_t g_vt_endpoint = -1;
/* The controlling slot this shell reads and registers on: a 32-bit vt slot
 * number (docs/architecture/19-virtual-terminal.md), sent over IPC as the bits
 * of an argument word. */
static uint32_t g_home_tty = 1;
/* The single receive pump over g_endpoint.  It matches replies to pending
 * requests by request id and sender, dispatches pushes to handlers by message
 * type, and routes anything unclaimed to the default handler.  Nothing else
 * receives from that endpoint: a private receive discards whatever is not the
 * reply it wanted, which loses VT_IPC_INPUT_NOTIFY pushes and replies carrying
 * typed characters. */
static wasmos_sys_event_loop_t g_loop;
/* Longest park of the loop once the shell is up, and so the precision of the
 * vt reply deadline and the interval of the input backstop read. */
#define CLI_IDLE_WAIT_MS 1000
/* Peers the shell needs before its first prompt (fs.vfs, devmgr.query, vt),
 * awaited by name subscription so the shell may start before them. One that is
 * not registered within CLI_PEER_AWAIT_MS stays unresolved (-1): fs and device
 * commands then fail, and without vt the shell prints but reads no input. */
#define CLI_PEER_AWAIT_MS 30000
/* Park bound while a name is awaited, and so the precision of its deadline. */
#define CLI_PEER_WAIT_MS 100
/* How long a vt request waits for its reply before the shell gives it up. */
#define CLI_VT_REPLY_MS 30000
/* How long a script's `wait-svc` waits for the name to be registered. */
#define CLI_WAIT_SVC_MS 5000
static wasmos_sys_svc_watch_set_t g_watch_set;
static wasmos_sys_svc_await_t g_await_fs;
static wasmos_sys_svc_await_t g_await_devmgr;
static wasmos_future_t* g_await_fs_future;
static wasmos_future_t* g_await_devmgr_future;
/* "vt" is followed with a watch, not awaited once: service names are never
 * removed, so a shell restarted with its vt can find the name still bound to
 * the killed vt's dead endpoint, and only a watch reports the successor's
 * binding when it arrives (docs/architecture/09, "Service Registry"). */
static wasmos_sys_svc_watch_t g_vt_watch;
static int32_t g_vt_bound = -1;     /* the latest endpoint reported, not yet found dead */
static int32_t g_vt_dead = -1;      /* the last binding found dead, reported once a vt is live */
static uint8_t g_vt_watch_failed;   /* the watch ended without a usable binding */
static uint32_t g_vt_deadline_tick; /* sched_ticks by which a live vt must be bound */
/* A VT_IPC_READ_REQ is owed: set on entering the read phase, by the vt's
 * VT_IPC_INPUT_NOTIFY, by a read that returned a character (the queue is
 * drained until it answers empty) and by the backstop; consumed when the read
 * is sent. */
static uint8_t g_read_due;
/* sched_ticks at which an idle read phase reads again without a notify. */
static uint32_t g_read_backstop_tick;
/* The working directory as the user walked it, symbolic links unresolved: the
 * prompt, `pwd`, $PWD and relative program paths use it, and `cd` joins onto it
 * lexically (cli_path_join), so `..` returns through a link the way it came.
 * fs-manager keeps the PHYSICAL directory, links resolved, and reports it after
 * every CHDIR into g_cwd_phys; `pwd -P` and `cd -P` use that one
 * (docs/architecture/18-filesystem-stack.md, "Symbolic Links"). */
static char g_cwd[CLI_PATH_MAX] = "/";
static char g_cwd_phys[CLI_PATH_MAX] = "/";
/* The logical directory a `cd` in flight moves to, committed when fs-manager
 * accepts it; empty for `cd -P`, which adopts the physical answer. */
static char g_cd_target[CLI_PATH_MAX];
/* The filesystem command in flight (PENDING_*), and the transfer buffer it
 * lends fs-manager, held until its last reply. */
static int32_t g_pending_kind = 0;
static int32_t g_fs_bid = -1;
/* `ls`: the grant on the listing buffer (g_fs_bid) and its size, kept for the
 * requests that fetch the rest of a listing that did not fit. */
static int32_t g_ls_grant = -1;
static int32_t g_ls_cap = 0;
/* `ls`: the sorted entry printed next; printing pauses at a symbolic link while
 * its target is asked for (PENDING_LS_LINK). */
static uint32_t g_ls_print_at = 0;
static char g_history[CLI_HISTORY_MAX][sizeof(g_line)];
static uint8_t g_history_len[CLI_HISTORY_MAX];
static uint8_t g_history_count = 0;
static uint8_t g_history_head = 0;
static int8_t g_history_nav = -1;
static char g_history_scratch[sizeof(g_line)];
static int32_t g_history_scratch_len = 0;
static uint8_t g_history_have_scratch = 0;
static uint8_t g_esc_state = 0;
static cli_env_var_t* g_env = 0;
static wasmos_script_state_t g_cli_script_state;

static void set_cwd_root(void);

static void cli_fs_release_buffer(void) {
    if (g_fs_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_fs_bid);
        g_fs_bid = -1;
    }
}

/* sched_ticks `ms` from now, rounded up to a whole tick. */
static uint32_t cli_ticks_after(uint32_t ms) {
    return (uint32_t)wasmos_sched_ticks() + (ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u;
}

static int cli_tick_reached(uint32_t tick) {
    return (int32_t)((uint32_t)wasmos_sched_ticks() - tick) >= 0;
}

static char to_lower(char c) {
    return wasmos_sys_to_lower(c);
}

/* Case-insensitive exact match of g_line against s. */
static int line_eq_ci(const char* s) {
    int32_t i = 0;
    if (!s) {
        return 0;
    }
    while (s[i]) {
        if (i >= g_line_len || to_lower(g_line[i]) != to_lower(s[i])) {
            return 0;
        }
        i++;
    }
    return i == g_line_len;
}

/* Case-insensitive prefix match of g_line against s. */
static int line_starts_with_ci(const char* s) {
    int32_t i = 0;
    if (!s) {
        return 0;
    }
    while (s[i]) {
        if (i >= g_line_len || to_lower(g_line[i]) != to_lower(s[i])) {
            return 0;
        }
        i++;
    }
    return 1;
}

static int str_ends_with(const char* s, const char* suffix) {
    int32_t slen = 0;
    int32_t xlen = 0;
    if (!s || !suffix) {
        return 0;
    }
    while (s[slen]) {
        slen++;
    }
    while (suffix[xlen]) {
        xlen++;
    }
    if (slen < xlen) {
        return 0;
    }
    return wasmos_sys_strcmp(s + (slen - xlen), suffix) == 0;
}

static int str_starts_with_ci(const char* s, const char* prefix) {
    int32_t i = 0;
    if (!s || !prefix) {
        return 0;
    }
    while (prefix[i]) {
        if (!s[i] || to_lower(s[i]) != to_lower(prefix[i])) {
            return 0;
        }
        i++;
    }
    return 1;
}

static void console_write(const char* s);

static int str_find_char(const char* s, char ch) {
    int32_t i = 0;
    if (!s) {
        return -1;
    }
    while (s[i]) {
        if (s[i] == ch) {
            return i;
        }
        i++;
    }
    return -1;
}

/* Find a shell variable by name; is_export selects the exported vs local list. */
static cli_env_var_t* cli_env_find(const char* name, int is_export) {
    cli_env_var_t* it = g_env;
    if (!name || !name[0]) {
        return 0;
    }
    while (it) {
        if (it->is_export == (uint8_t)(is_export ? 1 : 0) && wasmos_sys_streq(it->name, name)) {
            return it;
        }
        it = it->next;
    }
    return 0;
}

static const char* cli_env_get(const char* name) {
    cli_env_var_t* var = cli_env_find(name, 0);
    if (var) {
        return var->value;
    }
    var = cli_env_find(name, 1);
    return var ? var->value : 0;
}

static void cli_env_clear(void) {
    cli_env_var_t* it = g_env;
    while (it) {
        cli_env_var_t* next = it->next;
        free(it);
        it = next;
    }
    g_env = 0;
}

/* Create or update a shell variable; passing NULL/empty value removes it. */
static int cli_env_set(const char* name, const char* value, int is_export) {
    cli_env_var_t* it = 0;
    cli_env_var_t* prev = 0;
    if (!name || !name[0]) {
        return -1;
    }
    if (wasmos_sys_strlen(name) >= CLI_ENV_NAME_MAX) {
        return -1;
    }
    for (it = g_env; it; prev = it, it = it->next) {
        if (it->is_export == (uint8_t)(is_export ? 1 : 0) && wasmos_sys_streq(it->name, name)) {
            break;
        }
    }
    if (!value || value[0] == '\0') {
        if (it) {
            if (prev) {
                prev->next = it->next;
            } else {
                g_env = it->next;
            }
            free(it);
        }
        return 0;
    }
    if (wasmos_sys_strlen(value) >= CLI_ENV_VALUE_MAX) {
        return -1;
    }
    if (!it) {
        it = (cli_env_var_t*)malloc(sizeof(*it));
        if (!it) {
            return -1;
        }
        memset(it, 0, sizeof(*it));
        it->is_export = is_export ? 1 : 0;
        it->next = g_env;
        g_env = it;
    }
    it->is_export = is_export ? 1 : 0;
    (void)snprintf(it->name, sizeof(it->name), "%s", name);
    (void)snprintf(it->value, sizeof(it->value), "%s", value);
    return 0;
}

static void cli_env_init_defaults(void) {
    cli_env_clear();
    (void)cli_env_set("PATH",
                      "/boot/apps:/boot/examples:/boot/system/services:/boot/system/drivers:"
                      "/boot/system/utils",
                      1);
    (void)cli_env_set("?", "0", 0);
}

/* Adopt `logical` as the working directory the shell shows and `physical` as
 * the one fs-manager settled on, and export the logical one as PWD. A path
 * longer than CLI_ENV_VALUE_MAX leaves PWD unset rather than stale. */
static void cli_cwd_commit(const char* logical, const char* physical) {
    (void)snprintf(g_cwd, sizeof(g_cwd), "%s", logical);
    (void)snprintf(g_cwd_phys, sizeof(g_cwd_phys), "%s", physical);
    if (cli_env_set("PWD", g_cwd, 1) != 0) {
        (void)cli_env_set("PWD", NULL, 1);
    }
}

static void set_cwd_root(void) {
    cli_cwd_commit("/", "/");
}

static int cli_parse_name_value(const char* line, char* name, int name_cap, char* value,
                                int val_cap, int32_t* out_nlen, int32_t* out_vlen) {
    int32_t start = 0;
    int32_t eq = -1;
    int32_t nlen = 0;
    int32_t vlen = 0;
    if (!line) {
        return -1;
    }
    while (line[start] == ' ' || line[start] == '\t') {
        start++;
    }
    eq = str_find_char(&line[start], '=');
    if (eq <= 0) {
        return -1;
    }
    nlen = eq;
    while (nlen > 0 && (line[start + nlen - 1] == ' ' || line[start + nlen - 1] == '\t' ||
                        line[start + nlen - 1] == '\r' || line[start + nlen - 1] == '\n')) {
        nlen--;
    }
    if (nlen <= 0 || nlen >= name_cap) {
        return -1;
    }
    for (int32_t i = 0; i < nlen; ++i) {
        name[i] = line[start + i];
    }
    name[nlen] = '\0';

    int32_t value_start = start + eq + 1;
    while (line[value_start] == ' ' || line[value_start] == '\t') {
        value_start++;
    }
    while (line[value_start + vlen] && vlen + 1 < val_cap) {
        value[vlen] = line[value_start + vlen];
        vlen++;
    }
    value[vlen] = '\0';
    while (vlen > 0 && (value[vlen - 1] == ' ' || value[vlen - 1] == '\t' ||
                        value[vlen - 1] == '\r' || value[vlen - 1] == '\n')) {
        value[vlen - 1] = '\0';
        vlen--;
    }

    if (out_nlen) {
        *out_nlen = nlen;
    }
    if (out_vlen) {
        *out_vlen = vlen;
    }
    return 0;
}

static int cli_env_apply_export_line(const char* line) {
    char name[CLI_ENV_NAME_MAX];
    char value[CLI_ENV_VALUE_MAX];
    int32_t nlen = 0;
    int32_t vlen = 0;
    if (cli_parse_name_value(
            line, name, (int)sizeof(name), value, (int)sizeof(value), &nlen, &vlen) != 0) {
        return -1;
    }
    (void)nlen;
    (void)vlen;
    return cli_env_set(name, value, 1);
}

static int cli_env_set_local_line(const char* line) {
    char name[CLI_ENV_NAME_MAX];
    char value[CLI_ENV_VALUE_MAX];
    if (cli_parse_name_value(line, name, (int)sizeof(name), value, (int)sizeof(value), 0, 0) != 0) {
        return -1;
    }
    return cli_env_set(name, value, 0);
}

static int cli_echo_env_expr(const char* expr) {
    char out[512];
    char expanded_expr[512];
    uint32_t expanded_len = 0;
    uint32_t out_len = 0;
    int32_t i = 0;
    int no_newline = 0;
    int escape_mode = 0;
    int parse_flags = 1;
    int wrote_any = 0;
    if (!expr) {
        return -1;
    }
    while (expr[i] && expanded_len + 1u < sizeof(expanded_expr)) {
        if (expr[i] == '$' && expr[i + 1] == '{') {
            char name[CLI_ENV_NAME_MAX];
            const char* val = 0;
            int32_t nlen = 0;
            int32_t j = i + 2;
            while (expr[j] && expr[j] != '}' && nlen + 1 < (int32_t)sizeof(name)) {
                name[nlen++] = expr[j++];
            }
            if (expr[j] == '}') {
                name[nlen] = '\0';
                if (nlen > 0) {
                    val = cli_env_get(name);
                    if (val) {
                        for (int32_t vi = 0; val[vi] && expanded_len + 1u < sizeof(expanded_expr);
                             ++vi) {
                            expanded_expr[expanded_len++] = val[vi];
                        }
                    }
                }
                i = j + 1;
                continue;
            }
        }
        expanded_expr[expanded_len++] = expr[i++];
    }
    expanded_expr[expanded_len] = '\0';
    expr = expanded_expr;
    i = 0;

    while (expr[i] == ' ' || expr[i] == '\t') {
        i++;
    }

    while (parse_flags) {
        int32_t j = i;
        int flag_ok = 1;
        while (expr[j] == ' ' || expr[j] == '\t') {
            j++;
        }
        if (expr[j] == '\0') {
            i = j;
            break;
        }
        if (expr[j] == '-' && expr[j + 1] == '-') {
            int32_t k = j + 2;
            while (expr[k] == ' ' || expr[k] == '\t') {
                k++;
            }
            i = k;
            break;
        }
        if (expr[j] != '-' || expr[j + 1] == '\0') {
            i = j;
            break;
        }
        for (int32_t k = j + 1; expr[k] && expr[k] != ' ' && expr[k] != '\t'; ++k) {
            if (expr[k] == 'n') {
                no_newline = 1;
            } else if (expr[k] == 'e') {
                escape_mode = 1;
            } else if (expr[k] == 'E') {
                escape_mode = 0;
            } else {
                flag_ok = 0;
                break;
            }
            j = k + 1;
        }
        if (!flag_ok) {
            break;
        }
        i = j;
    }

    while (expr[i]) {
        int in_single = 0;
        int in_double = 0;
        int token_started = 0;
        int token_emitted = 0;
        while (expr[i] == ' ' || expr[i] == '\t') {
            i++;
        }
        if (expr[i] == '\0') {
            break;
        }
        if (wrote_any && out_len + 1u < sizeof(out)) {
            out[out_len++] = ' ';
        }
        token_emitted = 1;
        while (expr[i]) {
            char c = expr[i];
            if (!in_single && !in_double && (c == ' ' || c == '\t')) {
                break;
            }
            if (!in_double && c == '\'') {
                in_single = !in_single;
                token_started = 1;
                i++;
                continue;
            }
            if (!in_single && c == '"') {
                in_double = !in_double;
                token_started = 1;
                i++;
                continue;
            }
            if (c == '\\') {
                char next = expr[i + 1];
                token_started = 1;
                if (next == '\0') {
                    i++;
                    continue;
                }
                if (!in_single) {
                    char emit = next;
                    if (escape_mode) {
                        if (next == 'n') {
                            emit = '\n';
                        } else if (next == 't') {
                            emit = '\t';
                        } else if (next == 'r') {
                            emit = '\r';
                        } else if (next == '0') {
                            emit = '\0';
                        } else if (next == 'a') {
                            emit = '\a';
                        } else if (next == 'b') {
                            emit = '\b';
                        } else if (next == 'f') {
                            emit = '\f';
                        } else if (next == 'v') {
                            emit = '\v';
                        }
                    }
                    if (emit != '\0' && out_len + 1u < sizeof(out)) {
                        out[out_len++] = emit;
                    }
                    i += 2;
                    continue;
                }
            }
            if (!in_single && c == '$' && expr[i + 1] == '{') {
                char name[CLI_ENV_NAME_MAX];
                int32_t nlen = 0;
                const char* val = 0;
                i += 2;
                while (expr[i] && expr[i] != '}' && nlen + 1 < (int32_t)sizeof(name)) {
                    name[nlen++] = expr[i++];
                }
                if (expr[i] == '}') {
                    name[nlen] = '\0';
                    i++;
                    token_started = 1;
                    if (nlen > 0) {
                        val = cli_env_get(name);
                        if (val) {
                            for (int32_t vi = 0; val[vi] && out_len + 1u < sizeof(out); ++vi) {
                                out[out_len++] = val[vi];
                            }
                        }
                    }
                    continue;
                }
                if (out_len + 2u < sizeof(out)) {
                    out[out_len++] = '$';
                    out[out_len++] = '{';
                }
                for (int32_t ni = 0; ni < nlen && out_len + 1u < sizeof(out); ++ni) {
                    out[out_len++] = name[ni];
                }
                continue;
            }
            token_started = 1;
            if (out_len + 1u < sizeof(out)) {
                out[out_len++] = c;
            }
            i++;
        }
        if (in_single || in_double) {
            return -1;
        }
        if (token_emitted && token_started) {
            wrote_any = 1;
        }
    }

    out[out_len] = '\0';
    console_write(out);
    if (!no_newline) {
        console_write("\n");
    }
    return 0;
}

/* --- Filesystem jobs. ---
 *
 * The shell reads files -- a command's PATH candidates, a script -- through
 * the libsys FS futures on its own loop (wasmos_sys_wasm_fs_*_async,
 * docs/architecture/32-coroutines-futures-promises.md, section 51), never
 * through a libc file call, so the loop keeps serving the vt, the process
 * manager and its children while fs-manager answers. One job runs at a time,
 * as the shell runs one command at a time and a command needs one file at a
 * time. A job opens the file, reads it to its end when its text is wanted, and
 * closes it; cli_file_step advances it from the main loop as each future
 * settles, and its `done` runs from there, never from cli_file_start. */
#define CLI_FILE_CHUNK 1024 /* bytes asked for by one READ */

typedef enum {
    CLI_FILE_IDLE = 0,
    CLI_FILE_OPENING,
    CLI_FILE_READING,
    CLI_FILE_CLOSING,
} cli_file_stage_t;

/* A job ended: `status` is 0 or the packed reason it failed (the open's, or the
 * first read's), and `text` the file's `len` bytes, NUL-terminated and
 * malloc'd, handed to the callee, when the job read the file and succeeded;
 * NULL otherwise. */
typedef void (*cli_file_done_fn)(int32_t status, char* text, uint32_t len);

static struct {
    wasmos_sys_wasm_fs_operation_t op;
    wasmos_future_t* future; /* the stage's request */
    cli_file_done_fn done;
    char* text;
    uint32_t len;
    uint32_t cap;
    int32_t fd;
    int32_t status;
    uint8_t stage;     /* cli_file_stage_t */
    uint8_t read_text; /* read the file to its end, else only open and close it */
} g_file;

static void cli_file_end(int32_t status) {
    const cli_file_done_fn done = g_file.done;
    char* text = g_file.text;
    const uint32_t len = g_file.len;

    g_file.stage = CLI_FILE_IDLE;
    g_file.future = 0;
    g_file.done = 0;
    g_file.text = 0;
    if (status != 0 || !g_file.read_text) {
        free(text);
        text = 0;
    }
    done(status, text, status == 0 ? len : 0u);
}

/* Close the job's descriptor. A close that cannot be sent ends the job at
 * once: the descriptor is fs-manager's to reclaim with the shell's client. */
static void cli_file_close(void) {
    g_file.future = wasmos_sys_wasm_fs_close_async(
        &g_loop, &g_file.op, g_fs_endpoint, g_endpoint, g_file.fd, 0);
    if (!g_file.future) {
        cli_file_end(g_file.status);
        return;
    }
    g_file.stage = CLI_FILE_CLOSING;
}

/* Ask for the next chunk, with room for it and the terminating NUL. */
static void cli_file_read_next(void) {
    if (g_file.cap - g_file.len < (uint32_t)CLI_FILE_CHUNK + 1u) {
        const uint32_t cap = g_file.cap ? g_file.cap * 2u : (uint32_t)CLI_FILE_CHUNK * 4u;
        char* grown = realloc(g_file.text, cap);
        if (!grown) {
            g_file.status = WASMOS_NOMEM;
            cli_file_close();
            return;
        }
        g_file.text = grown;
        g_file.cap = cap;
    }
    g_file.future = wasmos_sys_wasm_fs_read_async(&g_loop,
                                                  &g_file.op,
                                                  g_fs_endpoint,
                                                  g_endpoint,
                                                  g_file.fd,
                                                  g_file.text + g_file.len,
                                                  CLI_FILE_CHUNK,
                                                  0);
    if (!g_file.future) {
        g_file.status = WASMOS_ERR_FS_BUFFER;
        cli_file_close();
        return;
    }
    g_file.stage = CLI_FILE_READING;
}

/* Start a job on `path` (read to its end when `read_text`). Returns 0 once the
 * open is in flight -- `done` then runs exactly once, from cli_file_step -- or,
 * with nothing in flight and `done` not run, WASMOS_AGAIN while another job
 * runs, WASMOS_ERR_FS_NOT_READY before fs-manager is bound, or
 * WASMOS_ERR_FS_BUFFER when the path's transfer buffer cannot be set up. */
static int32_t cli_file_start(const char* path, int read_text, cli_file_done_fn done) {
    if (g_file.stage != CLI_FILE_IDLE) {
        return WASMOS_AGAIN;
    }
    if (g_fs_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    g_file.future = wasmos_sys_wasm_fs_open_async(
        &g_loop, &g_file.op, g_fs_endpoint, g_endpoint, path, O_RDONLY, 0);
    if (!g_file.future) {
        return WASMOS_ERR_FS_BUFFER;
    }
    g_file.done = done;
    g_file.text = 0;
    g_file.len = 0;
    g_file.cap = 0;
    g_file.fd = -1;
    g_file.status = 0;
    g_file.read_text = read_text ? 1u : 0u;
    g_file.stage = CLI_FILE_OPENING;
    return 0;
}

/* fs-manager ended: the request in flight is rejected with `code`, and the
 * job ends from the next cli_file_step. */
static void cli_file_cancel(int32_t code) {
    if (g_file.stage != CLI_FILE_IDLE) {
        wasmos_sys_wasm_ipc_future_cancel(&g_file.op.request.ipc, code);
    }
}

/* Advance the job past the future of its stage once it has settled. Returns 1
 * when the job moved, so the shell steps again before it parks, 0 while it
 * waits for a reply or is idle. */
static int cli_file_step(void) {
    int32_t status = 0;
    uintptr_t value = 0;
    int32_t result;

    if (g_file.stage == CLI_FILE_IDLE || !wasmos_future_poll(g_file.future, &status, &value)) {
        return 0;
    }
    switch (g_file.stage) {
    case CLI_FILE_OPENING:
        result = wasmos_sys_wasm_fs_operation_finish(&g_file.op, 0, 0, 0);
        if (result < 0) {
            cli_file_end(result);
        } else {
            g_file.fd = result;
            if (g_file.read_text) {
                cli_file_read_next();
            } else {
                cli_file_close();
            }
        }
        break;
    case CLI_FILE_READING:
        result = wasmos_sys_wasm_fs_operation_finish(
            &g_file.op, g_file.text + g_file.len, CLI_FILE_CHUNK, 0);
        if (result < 0 || result > CLI_FILE_CHUNK) {
            g_file.status = result < 0 ? result : WASMOS_ERR_FS_BACKEND_IPC;
            cli_file_close();
        } else if (result == 0) {
            g_file.text[g_file.len] = '\0';
            cli_file_close();
        } else {
            g_file.len += (uint32_t)result;
            cli_file_read_next();
        }
        break;
    case CLI_FILE_CLOSING:
        /* What the close answered changes nothing the job reports. */
        (void)wasmos_sys_wasm_fs_operation_finish(&g_file.op, 0, 0, 0);
        cli_file_end(g_file.status);
        break;
    default:
        break;
    }
    return 1;
}

/* Emit a string to the console.  The kernel routes it to the CLI's controlling
 * slot (the one it was spawned for), where the vt renders it and, while that
 * slot is serial-bound, puts it on serial; before the vt is up it goes straight
 * to serial. */
static void console_write(const char* s) {
    if (!s) {
        return;
    }
    uint32_t len = (uint32_t)wasmos_sys_strlen(s);
    if (len == 0) {
        return;
    }
    putsn(s, len);
}

static void cli_on_input_notify(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
    g_read_due = 1;
}

/* A peer has ended (WASMOS_IPC_HANGUP, arg0 = its endpoint). fs-manager's end
 * rejects the file job's request with WASMOS_PEER_GONE. The vt this shell
 * writes to and reads from ending is the session's end: its session -- the writer
 * registration, raw input mode -- went with it, and the shell holds no way to
 * rebuild it in place, so it exits, as a failure: the supervisor (cli@tty1,
 * restart=always) or the vt that spawned it starts a fresh shell, which awaits
 * the vt's successor like any shell at bring-up. A hangup from any other peer is
 * not the terminal's and changes nothing here. */
static void cli_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!msg) {
        return;
    }
    if (g_fs_endpoint >= 0 && (int32_t)msg->arg0 == g_fs_endpoint) {
        /* fs-manager ended: the file job's request cannot be answered. */
        cli_file_cancel(WASMOS_PEER_GONE);
        return;
    }
    if (g_vt_endpoint < 0 || msg->arg0 != g_vt_endpoint) {
        return;
    }
    (void)wasmos_proc_exit(WASMOS_PEER_GONE);
}

/* Anything the pump cannot match to a pending request or a registered push is
 * reported rather than dropped, so lost input is visible instead of silent.
 * One line per message, and only the first 8 are printed. */
static void cli_on_unclaimed(void* user, const wasmos_ipc_message_t* msg) {
    static int32_t reported = 0;
    (void)user;
    if (!msg || reported >= 8) {
        return;
    }
    reported++;
    printf("[cli] unclaimed ipc type=0x%x req=%d src=%d\n",
           (unsigned)msg->type,
           (int)msg->request_id,
           (int)msg->source);
}

/* Send a request from the shell's endpoint as an intent on its loop: the reply
 * runs `on_resolve` from a later poll, never from here. A full destination
 * queue is retried, a yield apart, CLI_REQ_SEND_RETRIES times. Returns 0 with
 * the request id in *out_request_id (optional), or the code the send failed
 * with (WASMOS_FULL once the retries are used up, WASMOS_NOENT for an endpoint
 * that no longer exists, a WASMOS_ERR_LIBSYS_* refusal of the loop); nothing is
 * pending then and no callback runs. */
static int32_t cli_intent_send(int32_t destination, int32_t type, int32_t arg0, int32_t arg1,
                               int32_t arg2, int32_t arg3,
                               void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg),
                               int32_t* out_request_id) {
    for (int32_t tries = 0;;) {
        int32_t rc = wasmos_sys_intent_send(&g_loop,
                                            destination,
                                            g_endpoint,
                                            type,
                                            arg0,
                                            arg1,
                                            arg2,
                                            arg3,
                                            on_resolve,
                                            0,
                                            out_request_id);
        if (rc != WASMOS_FULL || ++tries >= CLI_REQ_SEND_RETRIES) {
            return rc;
        }
        (void)wasmos_sched_yield();
    }
}

/* The vt request in flight. The shell makes one at a time: a read while it
 * reads a line, a switch or bind while that command runs, the registration and
 * the mode request during bring-up. on_reply runs with the vt's answer; on_lost
 * runs with WASMOS_ERR_LIBSYS_NO_REPLY when none came within CLI_VT_REPLY_MS
 * and the request was given up (cli_tick), so a lost reply cannot wedge the
 * shell. A reply that arrives after that matches no intent and is reported by
 * cli_on_unclaimed. */
typedef void (*cli_vt_reply_fn)(const wasmos_ipc_message_t* reply);
typedef void (*cli_vt_lost_fn)(int32_t code);
static struct {
    int32_t request_id; /* 0 when no request is in flight */
    uint32_t deadline_tick;
    cli_vt_reply_fn on_reply;
    cli_vt_lost_fn on_lost;
} g_vt_req;

static void cli_on_vt_reply(void* user, const wasmos_ipc_message_t* msg) {
    cli_vt_reply_fn on_reply = g_vt_req.on_reply;
    (void)user;
    /* Cleared first: the callback may send the next vt request. */
    g_vt_req.request_id = 0;
    on_reply(msg);
}

/* Send `type` with `arg0` to the vt. Returns 0 once the request is in flight,
 * WASMOS_AGAIN while another one is, or cli_intent_send's code; a caller checks
 * g_vt_endpoint first, so WASMOS_NOENT here means the endpoint it names is
 * gone. */
static int32_t cli_vt_request(int32_t type, int32_t arg0, cli_vt_reply_fn on_reply,
                              cli_vt_lost_fn on_lost) {
    int32_t request_id = 0;
    int32_t rc;
    if (g_vt_req.request_id != 0) {
        return WASMOS_AGAIN;
    }
    rc = cli_intent_send(g_vt_endpoint, type, arg0, 0, 0, 0, cli_on_vt_reply, &request_id);
    if (rc != 0) {
        return rc;
    }
    g_vt_req.request_id = request_id;
    g_vt_req.deadline_tick = cli_ticks_after(CLI_VT_REPLY_MS);
    g_vt_req.on_reply = on_reply;
    g_vt_req.on_lost = on_lost;
    return 0;
}

/* What a vt reply says: 0 for VT_IPC_RESP, the packed vt code a VT_IPC_ERROR
 * carries, WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY for anything else. */
static int32_t cli_vt_reply_code(const wasmos_ipc_message_t* reply) {
    if (reply->type == VT_IPC_RESP) {
        return 0;
    }
    if (reply->type == VT_IPC_ERROR && (int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    return WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY;
}

static void console_prompt(void) {
    /* Build the full prompt in one buffer so it is emitted as a single
     * console_write call.  Multiple separate calls release the serial spinlock
     * between them; another process can log a '\n' in the gap, causing a
     * scroll that splits the prompt across rows. */
    char buf[80];
    int32_t pos = 0;
    if (g_cwd[0]) {
        int32_t cwd_len = wasmos_sys_strlen(g_cwd);
        if (cwd_len > (int32_t)(sizeof(buf) - 9)) {
            cwd_len = (int32_t)(sizeof(buf) - 9);
        }
        for (int32_t i = 0; i < cwd_len; ++i) {
            buf[pos++] = g_cwd[i];
        }
        buf[pos++] = ' ';
    }
    const char* suffix = "wamos> ";
    for (int32_t i = 0; suffix[i]; ++i) {
        buf[pos++] = suffix[i];
    }
    buf[pos] = '\0';
    console_write(buf);
}

static void console_write_num(const char* label, int32_t value) {
    char buf[32];
    int pos = 0;
    if (label) {
        console_write(label);
    }
    uint32_t uv = 0;
    if (value < 0) {
        buf[pos++] = '-';
        uv = (uint32_t)(-(int64_t)value);
    } else {
        uv = (uint32_t)value;
    }
    if (uv == 0) {
        buf[pos++] = '0';
    } else {
        char tmp[16];
        int tpos = 0;
        while (uv > 0 && tpos < (int)sizeof(tmp)) {
            tmp[tpos++] = (char)('0' + (uv % 10u));
            uv /= 10u;
        }
        for (int i = tpos - 1; i >= 0; --i) {
            buf[pos++] = tmp[i];
        }
    }
    buf[pos++] = '\n';
    buf[pos] = '\0';
    console_write(buf);
}

static void console_write_u32(uint32_t value) {
    char buf[16];
    int pos = 0;
    if (value == 0) {
        buf[pos++] = '0';
    } else {
        uint32_t v = value;
        char tmp[16];
        int tpos = 0;
        while (v > 0 && tpos < (int)sizeof(tmp)) {
            tmp[tpos++] = (char)('0' + (v % 10));
            v /= 10;
        }
        for (int i = tpos - 1; i >= 0; --i) {
            buf[pos++] = tmp[i];
        }
    }
    buf[pos] = '\0';
    console_write(buf);
}

static int cli_bytes_equal(const char* a, const char* b, int32_t len) {
    if (!a || !b || len < 0) {
        return 0;
    }
    for (int32_t i = 0; i < len; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static void cli_replace_line(const char* line, int32_t len) {
    if (!line || len < 0) {
        return;
    }
    if (len > (int32_t)(sizeof(g_line) - 1)) {
        len = (int32_t)(sizeof(g_line) - 1);
    }
    while (g_line_len > 0) {
        g_line_len--;
        console_write("\b \b");
    }
    for (int32_t i = 0; i < len; ++i) {
        g_line[i] = line[i];
        char echo_buf[2] = {line[i], '\0'};
        console_write(echo_buf);
    }
    g_line_len = len;
}

static void cli_history_store_current(void) {
    if (g_line_len <= 0) {
        return;
    }
    uint8_t newest = (uint8_t)((g_history_head + CLI_HISTORY_MAX - 1u) % CLI_HISTORY_MAX);
    if (g_history_count > 0 && g_history_len[newest] == (uint8_t)g_line_len &&
        cli_bytes_equal(g_history[newest], g_line, g_line_len)) {
        return;
    }
    uint8_t slot = g_history_head;
    for (int32_t i = 0; i < g_line_len; ++i) {
        g_history[slot][i] = g_line[i];
    }
    g_history[slot][g_line_len] = '\0';
    g_history_len[slot] = (uint8_t)g_line_len;
    g_history_head = (uint8_t)((g_history_head + 1u) % CLI_HISTORY_MAX);
    if (g_history_count < CLI_HISTORY_MAX) {
        g_history_count++;
    }
}

static void cli_history_reset_nav(void) {
    g_history_nav = -1;
    g_history_have_scratch = 0;
    g_history_scratch_len = 0;
}

static void cli_history_nav(int older) {
    if (g_history_count == 0) {
        return;
    }

    if (older) {
        if (g_history_nav < 0) {
            g_history_scratch_len = g_line_len;
            for (int32_t i = 0; i < g_line_len; ++i) {
                g_history_scratch[i] = g_line[i];
            }
            g_history_scratch[g_line_len] = '\0';
            g_history_have_scratch = 1;
            g_history_nav = 0;
        } else if (g_history_nav + 1 < (int8_t)g_history_count) {
            g_history_nav++;
        }
    } else {
        if (g_history_nav < 0) {
            return;
        }
        if (g_history_nav == 0) {
            if (g_history_have_scratch) {
                cli_replace_line(g_history_scratch, g_history_scratch_len);
            } else {
                cli_replace_line("", 0);
            }
            cli_history_reset_nav();
            return;
        }
        g_history_nav--;
    }

    uint8_t slot = (uint8_t)((g_history_head + CLI_HISTORY_MAX - 1u - (uint8_t)g_history_nav) %
                             CLI_HISTORY_MAX);
    cli_replace_line(g_history[slot], g_history_len[slot]);
}

static void cli_pack_name(const char* name, uint32_t out[4]) {
    int32_t packed[4] = {0, 0, 0, 0};
    if (!out) {
        return;
    }
    wasmos_sys_ipc_pack_name16(name, packed);
    out[0] = (uint32_t)packed[0];
    out[1] = (uint32_t)packed[1];
    out[2] = (uint32_t)packed[2];
    out[3] = (uint32_t)packed[3];
}

static void cli_on_fs_reply(void* user, const wasmos_ipc_message_t* reply);

/* Send one request to fs-manager; cli_on_fs_reply continues the command with
 * the answer. The shell has one filesystem command in flight at a time, which
 * keeps the state machine small and makes the Python QEMU tests deterministic.
 * Returns 0, WASMOS_ERR_FS_NOT_READY when fs.vfs was never resolved, or
 * cli_intent_send's code. */
static int32_t cli_send_fs(int32_t type, uint32_t arg0, uint32_t arg1, uint32_t arg2,
                           uint32_t arg3) {
    if (g_fs_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    return cli_intent_send(g_fs_endpoint,
                           type,
                           (int32_t)arg0,
                           (int32_t)arg1,
                           (int32_t)arg2,
                           (int32_t)arg3,
                           cli_on_fs_reply,
                           0);
}

static void cli_trim_name(char* name) {
    if (!name) {
        return;
    }
    uint32_t len = 0;
    while (name[len]) {
        len++;
    }
    while (len > 0 && (name[len - 1] == ' ' || name[len - 1] == '\t')) {
        name[len - 1] = '\0';
        len--;
    }
}

static void cli_extract_exec_path(const char* input, char* out, uint32_t out_len) {
    uint32_t start = 0;
    uint32_t end = 0;
    if (!input || !out || out_len == 0) {
        return;
    }
    while (input[start] == ' ' || input[start] == '\t') {
        start++;
    }
    end = start;
    while (input[end] && input[end] != ' ' && input[end] != '\t') {
        end++;
    }
    uint32_t len = 0u;
    for (uint32_t i = start; i < end && len + 1u < out_len; ++i) {
        char c = input[i];
        out[len++] = (c == '\\') ? '/' : c;
    }
    out[len] = '\0';
    cli_trim_name(out);
    if (out[0] == '\0') {
        return;
    }
    if (!str_ends_with(out, ".wap")) {
        uint32_t n = (uint32_t)wasmos_sys_strlen(out);
        if (n + 4u + 1u < out_len) {
            out[n++] = '.';
            out[n++] = 'w';
            out[n++] = 'a';
            out[n++] = 'p';
            out[n] = '\0';
        }
    }
}

/* cli_resolve_exec_path's answer for a bare name: it is looked up on PATH. */
#define CLI_RESOLVE_LOOKUP 1

/* Resolve a command word to an absolute path, as far as its text allows. An
 * absolute word is the path; a word with a slash is relative to the shell's
 * cwd. Returns 0 with that path in `resolved`, CLI_RESOLVE_LOOKUP with the
 * program's file name in `resolved` for a bare name, which only probing the
 * filesystem resolves (cli_lookup_start), or -1 for a word that names no path
 * or one too long for `resolved`. */
static int cli_resolve_exec_path(const char* input, char* resolved, uint32_t resolved_len) {
    int n = 0;
    char path[96];
    path[0] = '\0';
    if (!input || !resolved || resolved_len == 0) {
        return -1;
    }
    resolved[0] = '\0';
    cli_extract_exec_path(input, path, sizeof(path));
    if (path[0] == '\0') {
        return -1;
    }
    if (path[0] == '/') {
        n = snprintf(resolved, resolved_len, "%s", path);
        if (n < 0 || (uint32_t)n >= resolved_len) {
            return -1;
        }
    } else if (str_find_char(path, '/') < 0) {
        n = snprintf(resolved, resolved_len, "%s", path);
        return n < 0 || (uint32_t)n >= resolved_len ? -1 : CLI_RESOLVE_LOOKUP;
    } else if (g_cwd[0] == '/' && g_cwd[1] == '\0') {
        n = snprintf(resolved, resolved_len, "/%s", path);
        if (n < 0 || (uint32_t)n >= resolved_len) {
            return -1;
        }
    } else {
        n = snprintf(resolved, resolved_len, "%s/%s", g_cwd, path);
        if (n < 0 || (uint32_t)n >= resolved_len) {
            return -1;
        }
    }

    uint32_t path_len = (uint32_t)wasmos_sys_strlen(resolved);
    if (path_len == 0u || path_len >= resolved_len) {
        return -1;
    }

    return 0;
}

/* Report a command word that could not be resolved.
 *
 * `reason` is 0 when every probe said the file is not there (or the word names
 * no path), and otherwise the packed code from the probe that failed for
 * another cause -- a filesystem
 * error, a backend that is not ready, an exhausted descriptor table. Those are
 * NOT "no such command": the file can be present and the mount healthy, and
 * saying otherwise points the reader at a bring-up that already succeeded. */
static void cli_report_unresolved(const char* cmd_name, int32_t reason) {
    char msg[160];
    int n;
    if (reason == 0) {
        n = snprintf(msg, sizeof(msg), "no such command found: %s\n", cmd_name);
    } else {
        n = snprintf(msg,
                     sizeof(msg),
                     "could not look up %s: %s/%s\n",
                     cmd_name,
                     wasmos_error_domain_name(WASMOS_ERR_DOMAIN_OF(reason)),
                     wasmos_error_code_name(reason));
    }
    if (n > 0) {
        console_write(msg);
    } else {
        console_write("no such command found\n");
    }
}

/* Room for a command line as an argument list: the process manager takes at
 * most 255 bytes of arguments, and the command word is in the list too. */
#define CLI_ARG_LIST_MAX 352u

/* A command line split the way the spawned process receives it: `list` holds
 * the line as an argument list (wasmos/args.h -- quotes and escapes honoured),
 * its first argument the command; *out_args and *out_args_len are the rest,
 * the list the process gets. Returns 0, or a packed WASMOS_ERR_ARGS_* code
 * after telling the user why the line cannot run; an empty line is
 * WASMOS_INVAL. */
static int32_t cli_split_command(const char* line, char* list, uint32_t cap, const char** out_args,
                                 uint32_t* out_args_len) {
    int32_t n = wasmos_args_from_text(line, list, cap);
    uint32_t cmd_len;
    if (n == WASMOS_ERR_ARGS_UNTERMINATED_QUOTE) {
        console_write("a quote is not closed\n");
        return n;
    }
    if (n < 0) {
        console_write("the arguments are too long\n");
        return n;
    }
    if (n == 0) {
        return WASMOS_INVAL;
    }
    cmd_len = (uint32_t)wasmos_sys_strlen(list);
    *out_args = &list[cmd_len + 1u];
    *out_args_len = (uint32_t)n - (cmd_len + 1u);
    return 0;
}

/* The command in flight has ended: the next step prints the prompt. */
static void cli_command_done(void) {
    g_phase = CLI_PHASE_PROMPT;
}

/* --- Spawning. ---
 *
 * Every program the shell starts is a watched spawn (PROC_IPC_SPAWN_WATCHED,
 * docs/architecture/09-process-and-ipc.md, "Watched Spawn"): the request is a
 * wasmos_spawn_watch_desc_t, followed by the path and the argument list, in a
 * transfer buffer the shell owns and lends the process manager READ|WRITE for
 * that one request (docs/architecture/12-dma-transfers.md; the client owns the
 * buffer). The child's READY and its exit arrive as PROC_IPC_CHILD_READY and
 * PROC_IPC_CHILD_EXITED on the shell's endpoint, behind the spawn's reply, and
 * the process manager reaps the child, so the shell sends no PROC_IPC_WAIT and
 * blocks on nothing while a child runs. One spawn is in flight at a time. */

/* What ends a spawn for the shell. */
typedef enum {
    CLI_SPAWN_DETACHED = 0, /* the process manager's reply */
    CLI_SPAWN_START,        /* a service's or driver's READY; the reply for an app */
    CLI_SPAWN_FOREGROUND,   /* an app's exit; a service's or driver's READY */
    CLI_SPAWN_WAIT_EXIT,    /* the child's exit, whatever its kind */
} cli_spawn_mode_t;

/* Runs once when the spawn in flight ends. `code` is 0, or the packed code the
 * spawn failed with: the process manager's refusal, or the code of the shell's
 * own step that failed. `status` is the exit status of a child whose exit ended
 * a FOREGROUND or WAIT_EXIT spawn, and 0 for a service or driver that became
 * ready and for every other mode. */
typedef void (*cli_spawn_done_fn)(int32_t code, int32_t status);

/* The child event a spawn waits for after its reply. */
enum { CLI_CHILD_NONE = 0, CLI_CHILD_READY, CLI_CHILD_EXIT };

static struct {
    cli_spawn_done_fn done; /* NULL when no spawn is in flight */
    int32_t buffer_id;      /* the request's buffer, held until the reply; -1 when none */
    int32_t pid;            /* the child, once the process manager answered */
    uint8_t mode;           /* cli_spawn_mode_t */
    uint8_t awaiting;       /* CLI_CHILD_* */
} g_spawn = {.buffer_id = -1};

static void cli_spawn_finish(int32_t code, int32_t status) {
    cli_spawn_done_fn done = g_spawn.done;
    if (g_spawn.buffer_id >= 0) {
        (void)wasmos_xfer_buffer_release(g_spawn.buffer_id);
        g_spawn.buffer_id = -1;
    }
    g_spawn.done = 0;
    g_spawn.pid = 0;
    g_spawn.awaiting = CLI_CHILD_NONE;
    done(code, status);
}

/* The process manager's answer to the spawn in flight. On any one endpoint it
 * precedes every event of the child, so the pid is known before
 * cli_on_child_ready or cli_on_child_exited can see it. */
static void cli_on_spawn_reply(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    /* The release revokes the process manager's grant with it. */
    (void)wasmos_xfer_buffer_release(g_spawn.buffer_id);
    g_spawn.buffer_id = -1;
    if (reply->type != PROC_IPC_RESP || (int32_t)reply->arg0 <= 0) {
        cli_spawn_finish(reply->type == PROC_IPC_ERROR && (int32_t)reply->arg1 < 0
                             ? (int32_t)reply->arg1
                             : WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY,
                         0);
        return;
    }
    /* A service or driver is taken to owe an explicit READY. That is the
     * process manager's rule for the two built-in subsystems
     * (wasmos_app_requires_explicit_ready, gates_ready_for_services), and the
     * reply carries the package's flags (arg1), not the rule's verdict.
     * TODO(#791): the watched spawn's reply does not say whether the child's
     * subsystem gates READY, so a service of a subsystem that does not is
     * waited for until it sends READY anyway or exits; a START or FOREGROUND
     * spawn of one that does neither never ends. */
    const int gates_ready =
        (reply->arg1 & (WASMOS_SPAWN_FLAG_SERVICE | WASMOS_SPAWN_FLAG_DRIVER)) != 0u;
    if (g_spawn.mode == CLI_SPAWN_DETACHED || (g_spawn.mode == CLI_SPAWN_START && !gates_ready)) {
        cli_spawn_finish(0, 0);
        return;
    }
    g_spawn.pid = (int32_t)reply->arg0;
    g_spawn.awaiting =
        (gates_ready && g_spawn.mode != CLI_SPAWN_WAIT_EXIT) ? CLI_CHILD_READY : CLI_CHILD_EXIT;
}

/* PROC_IPC_CHILD_READY (arg0 = pid). One for a child nobody waits for -- a
 * detached spawn, an app that announces itself -- and one for a child whose
 * exit is awaited is dropped.
 * TODO(#790): a spawn whose reply never arrives has no deadline, and its
 * child's events are dropped because no pid is known, so the shell stays in
 * that command for good. */
static void cli_on_child_ready(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_spawn.awaiting == CLI_CHILD_READY && (int32_t)msg->arg0 == g_spawn.pid) {
        cli_spawn_finish(0, 0);
    }
}

/* PROC_IPC_CHILD_EXITED (arg0 = pid, arg1 = exit status). It ends a wait for
 * the child's READY too: a service that exits before it is ready has ended, and
 * its status is the foreground command's.
 * TODO(#790): the exit of a child whose spawn reply never arrived is dropped
 * (no pid is known), so that spawn never ends; see cli_on_child_ready. */
static void cli_on_child_exited(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_spawn.awaiting != CLI_CHILD_NONE && (int32_t)msg->arg0 == g_spawn.pid) {
        cli_spawn_finish(0, g_spawn.mode == CLI_SPAWN_START ? 0 : (int32_t)msg->arg1);
    }
}

/* Send the watched spawn of `path` (absolute) with the argument list `args`
 * (`args_len` bytes, each argument with its NUL). Returns 0 once the request is
 * in flight -- `done` then runs exactly once, from the loop -- or the packed
 * code of the step that failed, with nothing in flight and `done` not run:
 * WASMOS_AGAIN while another spawn is in flight, WASMOS_ERR_PROC_SPAWN_BAD_PATH
 * for an empty path, WASMOS_ERR_FS_PATH_TOO_LONG or
 * WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG for a path or list a watched spawn does not
 * take, else the transfer buffer's or the send's own code. */
static int32_t cli_spawn_send(const char* path, const char* args, uint32_t args_len,
                              cli_spawn_mode_t mode, cli_spawn_done_fn done) {
    static wasmos_spawn_watch_desc_t desc;
    const uint32_t path_off = (uint32_t)sizeof(desc);
    const uint32_t path_len = (uint32_t)wasmos_sys_strlen(path);
    const uint32_t total = path_off + path_len + args_len;
    int32_t bid;
    int32_t rc;

    if (g_spawn.done) {
        return WASMOS_AGAIN;
    }
    if (path_len == 0u) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PATH;
    }
    if (path_len > SPAWN_WATCH_PATH_MAX) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    if (args_len > SPAWN_WATCH_ARGS_MAX) {
        return WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG;
    }
    memset(&desc, 0, sizeof(desc));
    desc.version = SPAWN_WATCH_DESC_VERSION;
    desc.notify_endpoint = (uint32_t)g_endpoint;
    desc.path_off = path_off;
    desc.path_len = path_len;
    desc.args_off = path_off + path_len;
    desc.args_len = args_len;
    bid = wasmos_xfer_buffer_acquire((int32_t)total);
    if (bid < 0) {
        return bid;
    }
    rc = wasmos_xfer_buffer_write(bid, &desc, (int32_t)sizeof(desc), 0);
    if (rc == 0) {
        rc = wasmos_xfer_buffer_write(bid, path, (int32_t)path_len, (int32_t)path_off);
    }
    if (rc == 0 && args_len > 0u) {
        rc = wasmos_xfer_buffer_write(bid, args, (int32_t)args_len, (int32_t)(path_off + path_len));
    }
    if (rc == 0) {
        /* READ|WRITE: the process manager writes the reply fields and a
         * refusal's cause chain back into the descriptor. */
        const int32_t lent = wasmos_xfer_buffer_borrow(
            g_proc_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        rc = lent < 0 ? lent : 0;
    }
    if (rc == 0) {
        rc = cli_intent_send(g_proc_endpoint,
                             PROC_IPC_SPAWN_WATCHED,
                             bid,
                             0,
                             (int32_t)total,
                             0,
                             cli_on_spawn_reply,
                             0);
    }
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return rc;
    }
    g_spawn.done = done;
    g_spawn.buffer_id = bid;
    g_spawn.pid = 0;
    g_spawn.mode = (uint8_t)mode;
    g_spawn.awaiting = CLI_CHILD_NONE;
    return 0;
}

/* The wording of a spawn failure: the shell's own for the codes a user meets,
 * else the code's generated description (abi/errors.yaml). */
static const char* cli_spawn_reason(int32_t code) {
    switch (code) {
    case WASMOS_ERR_PROC_SPAWN_BAD_ENDPOINT:
        return "bad request endpoint";
    case WASMOS_ERR_PROC_SPAWN_NO_CALLER:
        return "caller not found";
    case WASMOS_ERR_PROC_SPAWN_BAD_PATH:
        return "bad path";
    case WASMOS_ERR_PROC_SPAWN_CALLER_FSBUF:
    case WASMOS_ERR_FS_PATH_TOO_LONG:
        return "path too long";
    case WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG:
        return "args too long";
    case WASMOS_ERR_PROC_SPAWN_NO_PM_FSBUF:
        return "transfer buffer unavailable";
    case WASMOS_ERR_PROC_SPAWN_FS_READ:
        return "cannot read executable";
    case WASMOS_ERR_PROC_SPAWN_BROKER_IPC:
        return "broker plan IPC failed";
    case WASMOS_ERR_PROC_SPAWN_BROKER_PLAN:
        return "broker returned an invalid spawn plan";
    case WASMOS_ERR_PROC_SPAWN_BROKER_DEFERRED:
        return "broker plan validated but launch is not implemented yet";
    case WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED:
        /* Says what is known, not a guess at why: this code has several
         * causes, and the kernel reports the one it hit itself (a full process
         * table as "[process] table full"). */
        return "the process manager could not create the process";
    case WASMOS_ERR_PROC_SPAWN_UNTRUSTED:
        return "signed, but no trusted key verifies the package";
    case WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL:
        /* The kernel log names the import; the package's own name is what the
         * user typed. */
        return "imports a host call this kernel does not provide";
    case WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE:
        /* The kernel log names the capability and why it was refused. */
        return "declares a capability it cannot be given here (see the kernel log)";
    case WASMOS_ERR_PROC_SPAWN_TTY_NOT_OWNED:
        return "pinned to a terminal slot this shell does not own";
    default:
        return wasmos_strerror(code);
    }
}

static void cli_report_spawn_failure(const char* what, int32_t code) {
    console_write(what);
    console_write(" failed: ");
    console_write(cli_spawn_reason(code));
    console_write("\n");
}

/* --- Command lookup. ---
 *
 * A bare command name is looked for in each $PATH directory in order, then in
 * the shell's cwd, by opening each candidate (a filesystem job). The first
 * candidate that opens is spawned. The lookup reports why it came up empty:
 * 0 when every probe found the file simply not there, otherwise the FIRST
 * packed reason that was something else -- a lookup that reports "no such
 * command" on a transient FS error sends its reader after a missing mount that
 * is mounted. open() is the probe, not stat(): the spawn reads the file, so a
 * candidate that cannot be opened cannot be run. */
static struct {
    char word[64];      /* the command word, as typed, for the report */
    char prog[96];      /* the file name looked for */
    char candidate[96]; /* the path being probed */
    const char* args;   /* the argument list (cli_spawn_line's, static) */
    uint32_t args_len;
    cli_spawn_done_fn done;
    const char* what;
    int32_t path_pos; /* offset in $PATH of the next directory */
    int32_t reason;   /* the first probe failure other than FS_NOT_FOUND */
    uint8_t mode;     /* cli_spawn_mode_t */
    uint8_t active;
    uint8_t due;       /* the next probe is to be started by cli_lookup_pump */
    uint8_t tried_cwd; /* the cwd fallback was probed */
} g_lookup;

static void cli_lookup_next(void);

/* The lookup ended without a spawn in flight. A typed command reports a word
 * it could not resolve itself and ends; for a script, the spawn's `done` runs
 * with the reason (WASMOS_ERR_FS_NOT_FOUND when the command is absent). A
 * spawn that could not be sent ends through `done` as the spawn's failure. */
static void cli_lookup_fail(int32_t unresolved_reason, int32_t send_rc) {
    const cli_spawn_done_fn done = g_lookup.done;
    g_lookup.active = 0;
    if (send_rc != 0) {
        done(send_rc, 0);
        return;
    }
    if (g_lookup.what) {
        cli_report_unresolved(g_lookup.word, unresolved_reason);
        cli_command_done();
        return;
    }
    done(unresolved_reason != 0 ? unresolved_reason : WASMOS_ERR_FS_NOT_FOUND, 0);
}

/* A probe ended: the candidate opened, or `status` says why not. */
static void cli_lookup_probed(int32_t status, char* text, uint32_t len) {
    (void)len;
    free(text);
    if (status == 0) {
        const int32_t rc = cli_spawn_send(g_lookup.candidate,
                                          g_lookup.args,
                                          g_lookup.args_len,
                                          (cli_spawn_mode_t)g_lookup.mode,
                                          g_lookup.done);
        if (rc != 0) {
            cli_lookup_fail(0, rc);
        } else {
            g_lookup.active = 0;
        }
        return;
    }
    if (g_lookup.reason == 0 && status != WASMOS_ERR_FS_NOT_FOUND) {
        g_lookup.reason = status;
    }
    cli_lookup_next();
}

/* The next candidate into g_lookup.candidate: the next $PATH directory's, then
 * the cwd's. Returns 0, or -1 when none is left. A directory too long for a
 * candidate is skipped; a too-long cwd candidate ends the lookup. */
static int cli_lookup_candidate(void) {
    const char* path = cli_env_get("PATH");
    char* candidate = g_lookup.candidate;
    const int32_t cap = (int32_t)sizeof(g_lookup.candidate);
    int n;

    while (path && g_lookup.path_pos >= 0) {
        const int32_t seg_start = g_lookup.path_pos;
        int32_t i = seg_start;
        while (path[i] != ':' && path[i] != '\0') {
            i++;
        }
        g_lookup.path_pos = path[i] == '\0' ? -1 : i + 1;
        const int32_t seg_len = i - seg_start;
        if (seg_len > 0 && seg_len < cap) {
            int32_t pos = 0;
            for (int32_t j = 0; j < seg_len && pos + 1 < cap; ++j) {
                candidate[pos++] = path[seg_start + j];
            }
            if (pos > 0 && candidate[pos - 1] != '/' && pos + 1 < cap) {
                candidate[pos++] = '/';
            }
            for (int32_t j = 0; g_lookup.prog[j] && pos + 1 < cap; ++j) {
                candidate[pos++] = g_lookup.prog[j];
            }
            candidate[pos] = '\0';
            return 0;
        }
    }
    if (g_lookup.tried_cwd) {
        return -1;
    }
    g_lookup.tried_cwd = 1;
    if (g_cwd[0] == '/' && g_cwd[1] == '\0') {
        n = snprintf(candidate, (size_t)cap, "/%s", g_lookup.prog);
    } else {
        n = snprintf(candidate, (size_t)cap, "%s/%s", g_cwd, g_lookup.prog);
    }
    return n < 0 || n >= cap ? -1 : 0;
}

/* Probe the next candidate, or end the lookup when none is left. A probe that
 * cannot be started counts as that candidate's failure. */
static void cli_lookup_next(void) {
    for (;;) {
        int32_t rc;
        if (cli_lookup_candidate() != 0) {
            cli_lookup_fail(g_lookup.reason, 0);
            return;
        }
        rc = cli_file_start(g_lookup.candidate, 0, cli_lookup_probed);
        if (rc == 0) {
            return;
        }
        if (g_lookup.reason == 0) {
            g_lookup.reason = rc;
        }
    }
}

/* Look up the bare name `prog` (`word` as typed) and spawn what it finds;
 * cli_spawn_send's arguments otherwise. Returns 0 once the lookup is under
 * way -- `done` (or, for a typed command, the report and cli_command_done)
 * then runs exactly once, from the main loop -- or WASMOS_AGAIN while another
 * lookup or spawn is in flight. */
static int32_t cli_lookup_start(const char* word, const char* prog, const char* args,
                                uint32_t args_len, cli_spawn_mode_t mode, cli_spawn_done_fn done,
                                const char* what) {
    if (g_lookup.active || g_spawn.done) {
        return WASMOS_AGAIN;
    }
    (void)snprintf(g_lookup.word, sizeof(g_lookup.word), "%s", word);
    (void)snprintf(g_lookup.prog, sizeof(g_lookup.prog), "%s", prog);
    g_lookup.args = args;
    g_lookup.args_len = args_len;
    g_lookup.mode = (uint8_t)mode;
    g_lookup.done = done;
    g_lookup.what = what;
    g_lookup.path_pos = 0;
    g_lookup.reason = 0;
    g_lookup.tried_cwd = 0;
    g_lookup.active = 1;
    g_lookup.due = 1;
    return 0;
}

/* The shell's filesystem work, run from the main loop before it parks: a
 * lookup's first probe, and the file job's settled stages. Returns 1 when
 * anything moved. */
static int cli_fs_pump(void) {
    int moved = 0;
    if (g_lookup.due) {
        g_lookup.due = 0;
        cli_lookup_next();
        moved = 1;
    }
    return cli_file_step() || moved;
}

/* Split `line` into its command and arguments, resolve the command and send
 * its spawn. Returns 0 once the spawn, or the lookup of a bare command name,
 * is in flight (`done` runs later; see cli_lookup_fail for a lookup that finds
 * nothing), or the packed code the line failed with: WASMOS_AGAIN while a
 * lookup is in flight, cli_split_command's, WASMOS_ERR_FS_NOT_FOUND for a word
 * that names no path, or cli_spawn_send's. With `what` (the command's name in a
 * message, "exec" or "spawn") a line that cannot be resolved or sent is
 * reported to the user; an empty line is silent. */
static int32_t cli_spawn_line(const char* line, cli_spawn_mode_t mode, cli_spawn_done_fn done,
                              const char* what) {
    static char list[CLI_ARG_LIST_MAX];
    static char resolved[96];
    const char* args = 0;
    uint32_t args_len = 0;
    int32_t rc;
    if (g_lookup.active) {
        /* `list` is the lookup's argument list until it ends. */
        return WASMOS_AGAIN;
    }
    rc = cli_split_command(line, list, sizeof(list), &args, &args_len);
    if (rc != 0) {
        return rc;
    }
    /* list starts with the command word. */
    rc = cli_resolve_exec_path(list, resolved, sizeof(resolved));
    if (rc == CLI_RESOLVE_LOOKUP) {
        rc = cli_lookup_start(list, resolved, args, args_len, mode, done, what);
    } else if (rc != 0) {
        if (what) {
            cli_report_unresolved(list, 0);
        }
        return WASMOS_ERR_FS_NOT_FOUND;
    } else {
        rc = cli_spawn_send(resolved, args, args_len, mode, done);
    }
    if (rc != 0 && what) {
        cli_report_spawn_failure(what, rc);
    }
    return rc;
}

/* A foreground command ended: $? is its exit status, or 0 for a service or
 * driver that became ready. A spawn that failed leaves $? alone. */
static void cli_exec_done(int32_t code, int32_t status) {
    if (code != 0) {
        cli_report_spawn_failure("exec", code);
    } else {
        char ec_buf[12];
        (void)snprintf(ec_buf, sizeof(ec_buf), "%d", (int)status);
        (void)cli_env_set("?", ec_buf, 0);
    }
    cli_command_done();
}

/* `spawn` ended: the process manager accepted or refused it. $? is unchanged. */
static void cli_spawn_cmd_done(int32_t code, int32_t status) {
    (void)status;
    if (code != 0) {
        cli_report_spawn_failure("spawn", code);
    }
    cli_command_done();
}

/* --- Scripts. ---
 *
 * `script` and `source` run on the script runner (wasmos/script.h), stepped
 * from the shell's main loop one line at a time. A command that waits --
 * start, spawn, exec, wait-svc -- returns WASMOS_SCRIPT_HOOK_PENDING and is
 * finished by wasmos_script_runner_complete() when its reply or event arrives
 * on the loop, so nothing waits inside a hook. The runner serializes the
 * script, so one command is in flight. Each script file is read by the shell
 * (on_load) as a filesystem job and handed to the runner whole, so no step
 * waits for fs-manager either. */
static wasmos_script_runner_t g_runner;
static wasmos_script_ops_t g_script_ops;
static uint8_t g_script_source; /* the script in flight runs on the shell's scope */
static wasmos_sys_svc_watch_t g_script_watch;

static void cli_script_spawn_done(int32_t code, int32_t status) {
    (void)code;
    (void)status;
    wasmos_script_runner_complete(&g_runner, 0, 0);
}

/* An `exec` ended: ${?} is the child's exit status -- a service's or driver's
 * too, whose READY does not end an `exec` -- or the packed code its spawn
 * failed with. */
static void cli_script_exec_done(int32_t code, int32_t status) {
    wasmos_script_runner_complete(&g_runner, 0, code != 0 ? code : status);
}

static void cli_script_loaded(int32_t status, char* text, uint32_t len) {
    (void)status;
    wasmos_script_runner_loaded(&g_runner, text, len);
}

/* A script file the runner needs: read it whole as a filesystem job. A file
 * that cannot be read fails the script as one that cannot be opened. */
static int cli_script_on_load(void* user, const char* path) {
    (void)user;
    return cli_file_start(path, 1, cli_script_loaded) == 0 ? WASMOS_SCRIPT_HOOK_PENDING : -1;
}

/* Script `start`: spawn, and for a service or driver continue at its READY. A
 * start that fails does not fail the script. */
static int cli_script_on_start(void* user, const char* path) {
    (void)user;
    return cli_spawn_line(path, CLI_SPAWN_START, cli_script_spawn_done, 0) == 0
               ? WASMOS_SCRIPT_HOOK_PENDING
               : 0;
}

/* Script `spawn`: as `start` -- continue at a service's or driver's READY, and
 * once the process manager accepted the spawn of an app. */
static int cli_script_on_spawn(void* user, const char* path) {
    (void)user;
    return cli_spawn_line(path, CLI_SPAWN_START, cli_script_spawn_done, 0) == 0
               ? WASMOS_SCRIPT_HOOK_PENDING
               : 0;
}

/* Script `exec`: spawn `path` with `args` and continue at the child's exit. An
 * exec that cannot be started continues at once with the packed code as its
 * exit code. */
static int cli_script_on_exec(void* user, const char* path, const char* args,
                              int32_t* out_exit_code) {
    (void)user;
    char input[192];
    int pos = 0;
    int32_t rc;
    while (path[pos] && pos + 1 < (int)sizeof(input)) {
        input[pos] = path[pos];
        pos++;
    }
    if (args && args[0]) {
        if (pos + 1 < (int)sizeof(input)) {
            input[pos++] = ' ';
        }
        int ai = 0;
        while (args[ai] && pos + 1 < (int)sizeof(input)) {
            input[pos++] = args[ai++];
        }
    }
    input[pos] = '\0';
    rc = cli_spawn_line(input, CLI_SPAWN_WAIT_EXIT, cli_script_exec_done, 0);
    if (rc == 0) {
        return WASMOS_SCRIPT_HOOK_PENDING;
    }
    if (out_exit_code) {
        *out_exit_code = rc;
    }
    return 0;
}

static void cli_script_wait_svc_done(void) {
    g_loop.poll_timeout_ms = CLI_IDLE_WAIT_MS;
    wasmos_script_runner_complete(&g_runner, 0, 0);
}

static void cli_script_on_svc_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)endpoint;
    wasmos_sys_svc_watch_stop(watch);
    cli_script_wait_svc_done();
}

static void cli_script_on_svc_missing(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    (void)status;
    cli_script_wait_svc_done();
}

/* Script `wait-svc`: continue once `name` is registered, or after
 * CLI_WAIT_SVC_MS; the script continues either way, and at once when the name
 * cannot be watched. The loop's park is bounded meanwhile, so cli_tick expires
 * the watch on time. */
static int cli_script_on_wait_svc(void* user, const char* name) {
    (void)user;
    if (wasmos_sys_svc_watch_start(&g_watch_set,
                                   &g_script_watch,
                                   name,
                                   CLI_WAIT_SVC_MS,
                                   cli_script_on_svc_bound,
                                   cli_script_on_svc_missing,
                                   0) != 0) {
        return 0;
    }
    g_loop.poll_timeout_ms = CLI_PEER_WAIT_MS;
    return WASMOS_SCRIPT_HOOK_PENDING;
}

static void cli_script_on_echo(void* user, const char* text) {
    (void)user;
    console_write(text);
    console_write("\n");
}

static void cli_script_on_echo_ex(void* user, const char* text, int newline) {
    (void)user;
    console_write(text);
    if (newline) {
        console_write("\n");
    }
}

static int cli_script_on_export(void* user, const char* name, const char* value) {
    (void)user;
    (void)name;
    (void)value;
    return 0;
}

static int cli_script_scope_put(wasmos_script_env_node_t** table, const char* name,
                                const char* value) {
    wasmos_script_env_node_t* it = 0;
    if (!table || !name || !name[0] || !value || !value[0]) {
        return -1;
    }
    for (it = *table; it; it = it->next) {
        if (wasmos_sys_streq(it->pair.name, name)) {
            (void)snprintf(it->pair.value, sizeof(it->pair.value), "%s", value);
            return 0;
        }
    }
    it = (wasmos_script_env_node_t*)malloc(sizeof(*it));
    if (!it) {
        return -1;
    }
    memset(it, 0, sizeof(*it));
    (void)snprintf(it->pair.name, sizeof(it->pair.name), "%s", name);
    (void)snprintf(it->pair.value, sizeof(it->pair.value), "%s", value);
    it->next = *table;
    *table = it;
    return 0;
}

static void cli_scope_to_script(wasmos_script_state_t* state, int include_locals) {
    if (!state) {
        return;
    }
    wasmos_script_state_dispose(state);
    wasmos_script_state_init(state);
    for (cli_env_var_t* it = g_env; it; it = it->next) {
        if (it->is_export) {
            (void)cli_script_scope_put(&state->exports, it->name, it->value);
        } else if (include_locals) {
            (void)cli_script_scope_put(&state->locals, it->name, it->value);
        }
    }
}

static void cli_scope_from_script(const wasmos_script_state_t* state) {
    if (!state) {
        return;
    }
    cli_env_clear();
    for (const wasmos_script_env_node_t* it = state->exports; it; it = it->next) {
        (void)cli_env_set(it->pair.name, it->pair.value, 1);
    }
    for (const wasmos_script_env_node_t* it = state->locals; it; it = it->next) {
        (void)cli_env_set(it->pair.name, it->pair.value, 0);
    }
}

/* Open `script_path` on the runner, on a child scope (`script`) or the shell's
 * own (`source`). Returns the phase the shell continues in: CLI_PHASE_SCRIPT,
 * where the runner waits for the file's text first, or CLI_PHASE_PROMPT when
 * its read cannot be started. */
static cli_phase_t cli_script_start(const char* script_path, int source_mode) {
    cli_scope_to_script(&g_cli_script_state, source_mode ? 1 : 0);
    g_script_ops.on_start = cli_script_on_start;
    g_script_ops.on_spawn = cli_script_on_spawn;
    g_script_ops.on_exec = cli_script_on_exec;
    g_script_ops.on_wait_svc = cli_script_on_wait_svc;
    g_script_ops.on_echo = cli_script_on_echo;
    g_script_ops.on_echo_ex = cli_script_on_echo_ex;
    g_script_ops.on_export = cli_script_on_export;
    g_script_ops.on_load = cli_script_on_load;
    g_script_ops.user = 0;
    if (wasmos_script_runner_start(&g_runner, &g_cli_script_state, &g_script_ops, script_path) !=
        0) {
        return CLI_PHASE_PROMPT;
    }
    g_script_source = source_mode ? 1 : 0;
    return CLI_PHASE_SCRIPT;
}

/* Run the script's next line. Returns 1 when the shell may step again at once,
 * 0 when a command of the script is in flight and the loop has to deliver its
 * reply first. A script that ends prints its "ok" line, a `source` hands its
 * variables to the shell, and a script that fails prints nothing; both return
 * to the prompt. */
static int cli_script_step(void) {
    const int step = wasmos_script_runner_step(&g_runner);
    if (step == WASMOS_SCRIPT_STEP_PENDING) {
        return 0;
    }
    if (step == WASMOS_SCRIPT_STEP_MORE) {
        return 1;
    }
    if (step == WASMOS_SCRIPT_STEP_DONE) {
        if (g_script_source) {
            cli_scope_from_script(&g_cli_script_state);
        }
        console_write(g_script_source ? "source ok\n" : "script ok\n");
    }
    cli_command_done();
    return 1;
}

/* `tty <n>` and `tty -s <n>`: the slot asked for, until the vt answers. */
static int32_t g_tty_target;

static void cli_on_switch_lost(int32_t code) {
    console_write_num("tty switch failed: ", code);
    cli_command_done();
}

static void cli_on_switch_reply(const wasmos_ipc_message_t* reply) {
    const int32_t code = cli_vt_reply_code(reply);
    if (code != 0) {
        cli_on_switch_lost(code);
        return;
    }
    if (g_tty_target == 0) {
        console_write("switched to tty0 (system console)\n");
    }
    cli_command_done();
}

static void cli_on_bind_lost(int32_t code) {
    console_write_num("tty serial bind failed: ", code);
    cli_command_done();
}

/* The serial-bound slot and the visible slot are separate selectors: a bind
 * changes which slot receives COM1 input and mirrors to it, and changes nothing
 * on screen. */
static void cli_on_bind_reply(const wasmos_ipc_message_t* reply) {
    const int32_t code = cli_vt_reply_code(reply);
    if (code != 0) {
        cli_on_bind_lost(code);
        return;
    }
    console_write_num("serial console bound to tty", g_tty_target);
    cli_command_done();
}

/* --- `ls` ordering. ---
 *
 * The filesystem streams directory entries in on-disk slot order, which is not
 * even insertion order: a freed slot is reused, so a file created after a
 * deletion appears in the hole. FAT specifies no ordering and POSIX readdir()
 * guarantees none, so ordering is the consumer's job -- and it has to be, since
 * sorting in the driver would mean buffering a whole directory before emitting
 * the first byte, in a component with one 8 KiB staging buffer.
 *
 * So `ls` collects the stream and sorts it. The buffer is bounded, and the
 * policy when a directory outgrows it is to print EVERYTHING unsorted with a
 * note rather than to drop entries or to emit a half-sorted list: a listing
 * that silently omits a file is worse than one in an awkward order. */
#define CLI_LS_POOL_BYTES 4096u
#define CLI_LS_MAX_ENTRIES 192u

static char g_ls_pool[CLI_LS_POOL_BYTES];
static uint32_t g_ls_pool_used; /* bytes of completed entries */
static uint32_t g_ls_line_len;  /* bytes of the entry being accumulated */
static uint16_t g_ls_off[CLI_LS_MAX_ENTRIES];
static uint32_t g_ls_count;
static uint8_t g_ls_passthrough; /* capacity exceeded: stream straight out */

static void cli_ls_reset(void) {
    g_ls_pool_used = 0;
    g_ls_line_len = 0;
    g_ls_count = 0;
    g_ls_passthrough = 0;
}

/* Print every collected entry in arrival order and switch to streaming. Used
 * when the directory outgrows the buffer: nothing is dropped, the order is just
 * the filesystem's. */
static void cli_ls_overflow(void) {
    uint32_t i;

    console_write("[ls] directory too large to sort; listing in on-disk order\n");
    for (i = 0; i < g_ls_count; ++i) {
        console_write(&g_ls_pool[g_ls_off[i]]);
        console_write("\n");
    }
    /* The partially accumulated entry has not been terminated yet; emit what
     * arrived so far so no bytes are lost. */
    if (g_ls_line_len > 0) {
        g_ls_pool[g_ls_pool_used + g_ls_line_len] = '\0';
        console_write(&g_ls_pool[g_ls_pool_used]);
    }
    g_ls_count = 0;
    g_ls_line_len = 0;
    g_ls_pool_used = 0;
    g_ls_passthrough = 1;
}

/* Accumulate one streamed byte of a listing. */
static void cli_ls_put(char c) {
    if (g_ls_passthrough) {
        char one[2];
        one[0] = c;
        one[1] = '\0';
        console_write(one);
        return;
    }
    if (c == '\n') {
        if (g_ls_count >= CLI_LS_MAX_ENTRIES) {
            cli_ls_overflow();
            console_write("\n");
            return;
        }
        g_ls_pool[g_ls_pool_used + g_ls_line_len] = '\0';
        g_ls_off[g_ls_count++] = (uint16_t)g_ls_pool_used;
        g_ls_pool_used += g_ls_line_len + 1u;
        g_ls_line_len = 0;
        return;
    }
    /* +1 for this byte, +1 for its NUL. */
    if (g_ls_pool_used + g_ls_line_len + 2u > CLI_LS_POOL_BYTES) {
        cli_ls_overflow();
        cli_ls_put(c);
        return;
    }
    g_ls_pool[g_ls_pool_used + g_ls_line_len] = c;
    g_ls_line_len++;
}

/* Ask fs-manager for the target of the link `name` (`len` bytes) through the
 * listing buffer and return 1; the answer resumes printing (PENDING_LS_LINK).
 * The buffer's grant is READ|WRITE, so READLINK can read the name from it and
 * write the target back. Returns 0 when the request could not be sent. */
static int cli_ls_ask_link(const char* name, uint32_t len) {
    static const char nul = '\0';

    if (len == 0u || (int32_t)len >= g_ls_cap ||
        wasmos_xfer_buffer_write(g_fs_bid, name, (int32_t)len, 0) != 0 ||
        wasmos_xfer_buffer_write(g_fs_bid, &nul, 1, (int32_t)len) != 0 ||
        cli_send_fs(FS_IPC_READLINK_REQ,
                    len,
                    (uint32_t)g_ls_cap,
                    (uint32_t)g_fs_bid,
                    (uint32_t)g_ls_grant) != 0) {
        return 0;
    }
    g_pending_kind = PENDING_LS_LINK;
    return 1;
}

/* Print the sorted entries from g_ls_print_at on. A listing line ending in
 * "/@" is a symbolic link (FS_IPC_READDIR_REQ); it prints as `name@ -> target`,
 * the marker rewritten in place since the line is not read again. Returns 1
 * when printing paused at a link whose target was asked for, 0 once every
 * entry is printed and the listing is reset. */
static int cli_ls_print(void) {
    while (g_ls_print_at < g_ls_count) {
        char* entry = &g_ls_pool[g_ls_off[g_ls_print_at++]];
        const uint32_t len = (uint32_t)wasmos_sys_strlen(entry);
        const int is_link = len > 2u && entry[len - 2u] == '/' && entry[len - 1u] == '@';
        if (is_link) {
            entry[len - 2u] = '@';
            entry[len - 1u] = '\0';
        }
        console_write(entry);
        if (is_link && cli_ls_ask_link(entry, len - 2u)) {
            return 1;
        }
        console_write("\n");
    }
    cli_ls_reset();
    return 0;
}

/* Sort what was collected and print it (ordering lives in cli_ls_order.c).
 * Returns 1 when printing paused at a link, as cli_ls_print. */
static int cli_ls_flush(void) {
    if (g_ls_passthrough) {
        cli_ls_reset();
        return 0;
    }
    if (g_ls_line_len > 0) {
        /* A final entry with no trailing newline. */
        if (g_ls_count < CLI_LS_MAX_ENTRIES) {
            g_ls_pool[g_ls_pool_used + g_ls_line_len] = '\0';
            g_ls_off[g_ls_count++] = (uint16_t)g_ls_pool_used;
        }
        g_ls_line_len = 0;
    }
    cli_ls_sort(g_ls_pool, g_ls_off, g_ls_count);
    g_ls_print_at = 0;
    return cli_ls_print();
}

/* Run the line in g_line. Returns the phase the shell continues in:
 * CLI_PHASE_PROMPT for a command that ended here, CLI_PHASE_WAIT_IPC or
 * CLI_PHASE_SCRIPT for one whose reply, child or script is still in flight. */
static cli_phase_t cli_handle_line(void) {
    g_line[g_line_len] = '\0';
    if (g_line_len == 0) {
        return CLI_PHASE_PROMPT;
    }
    if (line_eq_ci("help")) {
        console_write("commands: help, kmaps [all], ls, cd [-L|-P] <path>, pwd [-L|-P], script "
                      "<file>, source "
                      "<file>, spawn <cmd>, export VAR=<value>, set VAR=<value>, echo [-n] [-e|-E] "
                      "[--] [text|${VAR}...], tty <0-3>, tty -s <1-3>, exit, halt, reboot\n");
        return CLI_PHASE_PROMPT;
    }
    /* The dump itself goes to the KERNEL LOG, never to this console, so the reply
     * names its destination -- "dumped" alone reads as "printed here" and sent a
     * reader looking for output that was never going to appear at the prompt. */
    if (line_eq_ci("kmaps")) {
        int32_t rc = wasmos_kmap_dump();
        if (rc == 0) {
            console_write("kmaps: dumped to kernel log\n");
        } else {
            console_write("kmaps: ");
            console_write(wasmos_strerror((wasmos_error_code_t)rc));
            console_write("\n");
        }
        return CLI_PHASE_PROMPT;
    }
    if (line_eq_ci("kmaps all")) {
        int32_t rc = wasmos_kmap_dump_all();
        if (rc == 0) {
            console_write("kmaps all: dumped to kernel log\n");
        } else {
            console_write("kmaps all: ");
            console_write(wasmos_strerror((wasmos_error_code_t)rc));
            console_write("\n");
        }
        return CLI_PHASE_PROMPT;
    }
    if (g_line_len > 7 && line_starts_with_ci("tty -s ")) {
        /* Retarget the serial console, not the screen. */
        if (g_line[7] < '0' || g_line[7] > '3' || g_line[8] != '\0') {
            console_write("tty usage: tty -s <1-3>\n");
            return CLI_PHASE_PROMPT;
        }
        int32_t tty = (int32_t)(g_line[7] - '0');
        if (g_vt_endpoint < 0) {
            console_write("tty bind unavailable\n");
            return CLI_PHASE_PROMPT;
        }
        g_tty_target = tty;
        const int32_t bind_rc =
            cli_vt_request(VT_IPC_BIND_SERIAL_REQ, tty, cli_on_bind_reply, cli_on_bind_lost);
        if (bind_rc != 0) {
            console_write_num("tty serial bind failed: ", bind_rc);
            return CLI_PHASE_PROMPT;
        }
        return CLI_PHASE_WAIT_IPC;
    }
    if (g_line_len > 4 && line_starts_with_ci("tty ")) {
        int32_t tty = (int32_t)(g_line[4] - '0');
        if (g_line[4] < '0' || g_line[4] > '3' || g_line[5] != '\0') {
            console_write("tty usage: tty <0-3>\n");
            return CLI_PHASE_PROMPT;
        }
        if (g_vt_endpoint < 0) {
            console_write("tty switch unavailable\n");
            return CLI_PHASE_PROMPT;
        }
        g_tty_target = tty;
        const int32_t switch_rc =
            cli_vt_request(VT_IPC_SWITCH_TTY, tty, cli_on_switch_reply, cli_on_switch_lost);
        if (switch_rc != 0) {
            console_write_num("tty switch failed: ", switch_rc);
            return CLI_PHASE_PROMPT;
        }
        return CLI_PHASE_WAIT_IPC;
    }
    if (line_eq_ci("pwd") || line_eq_ci("pwd -L") || line_eq_ci("pwd -P")) {
        console_write(line_eq_ci("pwd -P") ? g_cwd_phys : g_cwd);
        console_write("\n");
        return CLI_PHASE_PROMPT;
    }
    if (g_line_len > 3 && line_starts_with_ci("cd ")) {
        const char* path = &g_line[3];
        int physical = 0;
        /* `cd -P` moves to the path as fs-manager resolves it from the physical
         * directory and shows the result; `cd` and `cd -L` join it lexically
         * onto the logical directory first, so `..` undoes the last component
         * as typed rather than leaving where a link led. */
        if (line_starts_with_ci("cd -P ") || line_starts_with_ci("cd -L ")) {
            physical = line_starts_with_ci("cd -P ");
            path = &g_line[6];
        }
        while (*path == ' ') {
            path++;
        }
        if (physical) {
            g_cd_target[0] = '\0';
        } else if (cli_path_join(g_cwd, path, g_cd_target, sizeof(g_cd_target)) != 0) {
            console_write("cd failed: ");
            console_write(wasmos_strerror(WASMOS_ERR_FS_PATH_TOO_LONG));
            console_write("\n");
            return CLI_PHASE_PROMPT;
        } else {
            path = g_cd_target;
        }
        /* One request, whatever the path: the target travels in a transfer
         * buffer, so depth and component length are bounded by the buffer rather
         * than by what fits in the request arguments. fs-manager resolves a
         * relative path against this client's physical working directory. */
        uint32_t len = (uint32_t)wasmos_sys_strlen(path);
        int32_t fs_buf_size = wasmos_xfer_buffer_size();
        int32_t bid;
        int32_t b1;

        if (len == 0u || fs_buf_size <= 0 || (int32_t)len >= fs_buf_size ||
            len >= (uint32_t)sizeof(g_cwd)) {
            console_write("cd failed\n");
            return CLI_PHASE_PROMPT;
        }
        /* Sized for the ANSWER, not the request: fs-manager writes the resolved
         * working directory back into this buffer. */
        bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(g_cwd_phys));
        if (bid < 0) {
            console_write("cd failed\n");
            return CLI_PHASE_PROMPT;
        }
        if (wasmos_xfer_buffer_write(bid, path, (int32_t)len, 0) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("cd failed\n");
            return CLI_PHASE_PROMPT;
        }
        b1 = wasmos_xfer_buffer_borrow(
            g_fs_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        if (b1 < 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("cd failed\n");
            return CLI_PHASE_PROMPT;
        }
        if (cli_send_fs(FS_IPC_CHDIR_REQ, (int32_t)len, 0, bid, b1) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("cd failed\n");
            return CLI_PHASE_PROMPT;
        }
        /* Held until the reply lands: fs-manager reads the path through the
         * grant, and releasing early would revoke it mid-request. */
        g_fs_bid = bid;
        g_pending_kind = PENDING_CD;
        return CLI_PHASE_WAIT_IPC;
    }
    if (g_line_len > 7 && line_starts_with_ci("script ")) {
        const char* path = &g_line[7];
        while (*path == ' ' || *path == '\t') {
            path++;
        }
        if (*path == '\0') {
            console_write("script failed\n");
            return CLI_PHASE_PROMPT;
        }
        return cli_script_start(path, 0);
    }
    if ((g_line_len > 7 && line_starts_with_ci("source ")) ||
        (g_line_len > 2 && g_line[0] == '.' && g_line[1] == ' ')) {
        const char* path = line_starts_with_ci("source ") ? &g_line[7] : &g_line[2];
        while (*path == ' ' || *path == '\t') {
            path++;
        }
        if (*path == '\0') {
            console_write("source failed\n");
            return CLI_PHASE_PROMPT;
        }
        return cli_script_start(path, 1);
    }
    if (g_line_len > 7 && line_starts_with_ci("export ")) {
        if (cli_env_apply_export_line(&g_line[7]) != 0) {
            console_write("export usage: export VAR=<value>\n");
        }
        return CLI_PHASE_PROMPT;
    }
    if (g_line_len > 4 && line_starts_with_ci("set ")) {
        if (cli_env_set_local_line(&g_line[4]) != 0) {
            console_write("set usage: set VAR=<value>\n");
        }
        return CLI_PHASE_PROMPT;
    }
    if (g_line_len > 5 && line_starts_with_ci("echo ")) {
        if (cli_echo_env_expr(&g_line[5]) != 0) {
            console_write("echo usage: echo [-n] [-e|-E] [--] [text|${VAR}...]\n");
        }
        return CLI_PHASE_PROMPT;
    }
    if (line_eq_ci("exit")) {
        /* A fixed slot's console is not a session to end: the vt spawns a
         * text slot's shell once (vt_spawn_cli_for_slot keeps cli_spawned
         * set), so on vt-2/vt-3 exiting would leave the console without a
         * shell. A pseudo slot's shell ends its session; its master closes
         * the slot when it hears the exit (doc 19, "Pseudo Slots"). */
        if (g_home_tty < VT_CONSOLE_FIXED_SLOTS) {
            console_write("exit: this console has no other shell; use halt or reboot\n");
            return CLI_PHASE_PROMPT;
        }
        (void)wasmos_proc_exit(0);
        return CLI_PHASE_PROMPT;
    }
    if (line_eq_ci("halt")) {
        wasmos_system_halt();
        return CLI_PHASE_PROMPT;
    }
    if (line_eq_ci("reboot")) {
        wasmos_system_reboot();
        return CLI_PHASE_PROMPT;
    }
    if (line_eq_ci("ls")) {
        /* The listing comes back in a buffer this CLI owns and lends
         * fs-manager, a chunk per request (FS_IPC_READDIR_REQ); the buffer is
         * held until the last chunk has been read. */
        const int32_t cap = wasmos_xfer_buffer_size();
        const int32_t bid = cap > 0 ? wasmos_xfer_buffer_acquire(cap) : -1;
        /* READ as well as WRITE: a link's name goes back out through it to ask
         * for the target (cli_ls_ask_link). */
        const int32_t grant =
            bid >= 0 ? wasmos_xfer_buffer_borrow(
                           g_fs_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE)
                     : -1;
        if (grant < 0 || cli_send_fs(FS_IPC_READDIR_REQ, 0, (uint32_t)cap, bid, grant) != 0) {
            if (bid >= 0) {
                (void)wasmos_xfer_buffer_release(bid);
            }
            console_write("ls failed\n");
            return CLI_PHASE_PROMPT;
        }
        cli_ls_reset();
        g_fs_bid = bid;
        g_ls_grant = grant;
        g_ls_cap = cap;
        g_pending_kind = PENDING_LIST;
        return CLI_PHASE_WAIT_IPC;
    }
    if (g_line_len > 6 && line_starts_with_ci("spawn ")) {
        return cli_spawn_line(&g_line[6], CLI_SPAWN_DETACHED, cli_spawn_cmd_done, "spawn") == 0
                   ? CLI_PHASE_WAIT_IPC
                   : CLI_PHASE_PROMPT;
    }
    return cli_spawn_line(g_line, CLI_SPAWN_FOREGROUND, cli_exec_done, "exec") == 0
               ? CLI_PHASE_WAIT_IPC
               : CLI_PHASE_PROMPT;
}

/* Consumes the process manager's acknowledgement of NOTIFY_READY. */
static void cli_on_ready_ack(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static void cli_fail_and_stall(const char* msg) {
    g_phase = CLI_PHASE_FAILED;
    console_write(msg);
    wasmos_sys_ipc_recv_loop();
}

/* fs-manager's answer to the filesystem command in flight (g_pending_kind): a
 * chunk of a listing, a link's target, or the directory a `cd` settled on. A
 * listing asks for its next chunk or link target from here and stays in flight;
 * everything else ends the command. */
static void cli_on_fs_reply(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    const int32_t resp_type = (int32_t)reply->type;
    const int32_t resp_status = (int32_t)reply->arg0;
    if (g_pending_kind == PENDING_LS_LINK) {
        /* A link's target, arg0 bytes at the start of the listing buffer. A
         * refused READLINK prints the entry without one. */
        if (resp_type == FS_IPC_RESP && resp_status > 0 && resp_status <= g_ls_cap) {
            char chunk[65];
            console_write(" -> ");
            for (int32_t off = 0; off < resp_status;) {
                const int32_t n = (resp_status - off) < 64 ? (resp_status - off) : 64;
                if (wasmos_xfer_buffer_read(g_fs_bid, chunk, n, off) != 0) {
                    break;
                }
                chunk[n] = '\0';
                console_write(chunk);
                off += n;
            }
        }
        console_write("\n");
        if (cli_ls_print()) {
            return;
        }
        cli_fs_release_buffer();
        g_pending_kind = PENDING_NONE;
        cli_command_done();
        return;
    }
    if (g_pending_kind == PENDING_LIST && resp_type == FS_IPC_RESP && resp_status == 0) {
        /* A chunk of the listing: arg1 bytes in the buffer, and arg3 the
         * cursor of the next chunk, 0 once there is none. Entries are
         * collected and sorted when the listing is complete. */
        const int32_t bytes = (int32_t)reply->arg1;
        const int32_t next = (int32_t)reply->arg3;
        char chunk[64];
        int read_failed = bytes < 0 || bytes > g_ls_cap;
        for (int32_t off = 0; !read_failed && off < bytes;) {
            const int32_t n =
                (bytes - off) < (int32_t)sizeof(chunk) ? (bytes - off) : (int32_t)sizeof(chunk);
            if (wasmos_xfer_buffer_read(g_fs_bid, chunk, n, off) != 0) {
                read_failed = 1;
                break;
            }
            for (int32_t i = 0; i < n; ++i) {
                cli_ls_put(chunk[i]);
            }
            off += n;
        }
        if (read_failed) {
            /* Bytes that could not be read are not skipped over: the listing
             * ends here, reported as incomplete. */
            console_write("ls: the listing could not be read in full\n");
        } else if (next > 0) {
            if (cli_send_fs(FS_IPC_READDIR_REQ,
                            (uint32_t)next,
                            (uint32_t)g_ls_cap,
                            (uint32_t)g_fs_bid,
                            (uint32_t)g_ls_grant) == 0) {
                return;
            }
            console_write("ls: the rest of the listing could not be asked for\n");
        }
    }
    if (resp_type == FS_IPC_ERROR || (resp_type == FS_IPC_RESP && resp_status != 0)) {
        /* The reply carries a packed code from abi/errors.yaml, which says
         * WHICH failure: "no such file", "the backend does not implement this"
         * and "the volume is corrupt" send a reader to three different places. */
        console_write("fs failed: ");
        console_write(wasmos_strerror(resp_status));
        console_write("\n");
    } else if (resp_type != FS_IPC_RESP) {
        console_write("fs failed: ");
        console_write(wasmos_strerror(WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY));
        console_write("\n");
    } else if (g_pending_kind == PENDING_CD) {
        /* fs-manager reports the physical working directory it settled on in
         * arg1 + the granted buffer. The logical one is what the shell joined,
         * now known to lead somewhere fs-manager accepted; `cd -P` shows the
         * physical one. An answer that cannot be read leaves the shell at the
         * root rather than claiming a directory fs-manager does not agree with. */
        static char physical[CLI_PATH_MAX];
        const int32_t cwd_len = (int32_t)reply->arg1;
        if (cwd_len > 0 && cwd_len < (int32_t)sizeof(physical) && g_fs_bid >= 0 &&
            wasmos_xfer_buffer_read(g_fs_bid, physical, cwd_len, 0) == 0) {
            physical[cwd_len] = '\0';
            cli_cwd_commit(g_cd_target[0] ? g_cd_target : physical, physical);
        } else {
            set_cwd_root();
        }
    }
    if (g_pending_kind == PENDING_LIST && cli_ls_flush()) {
        return;
    }
    cli_fs_release_buffer();
    g_pending_kind = PENDING_NONE;
    cli_command_done();
}

/* The vt watch's bind: "vt" now names `endpoint`, which may still be a dead
 * vt's until its successor registers. */
static void cli_on_vt_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_vt_bound = endpoint;
}

/* The vt watch ended before any binding: its deadline passed or a request to
 * the process manager failed. */
static void cli_on_vt_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    printf("[cli] vt watch ended (%d)\n", (int)status);
    g_vt_watch_failed = 1;
}

static void cli_phase_init_step(int32_t proc_endpoint, int32_t home_tty_arg) {
    cli_env_init_defaults();
    set_cwd_root();
    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_endpoint < 0) {
        cli_fail_and_stall("[cli] failed to create its endpoint\n");
    }
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, 0xC000);
    if (g_loop.select_id <= 0) {
        /* Without its select set the loop's poll does not park, and the main
         * loop would spin on it. */
        cli_fail_and_stall("[cli] failed to create the loop's select set\n");
    }
    (void)wasmos_sys_event_register(&g_loop, VT_IPC_INPUT_NOTIFY, cli_on_input_notify, 0);
    (void)wasmos_sys_event_register(&g_loop, WASMOS_IPC_HANGUP, cli_on_hangup, 0);
    (void)wasmos_sys_event_register(&g_loop, PROC_IPC_CHILD_READY, cli_on_child_ready, 0);
    (void)wasmos_sys_event_register(&g_loop, PROC_IPC_CHILD_EXITED, cli_on_child_exited, 0);
    (void)wasmos_sys_event_set_default(&g_loop, cli_on_unclaimed, 0);
    g_proc_endpoint = proc_endpoint;
    /* The shell's slot is whatever the spawn-info names: a fixed text slot or a
     * pseudo slot the vt allocated later, so there is no upper bound. Slot 0 is
     * the GUI slot and has no text input; a shell handed it, or no slot at all,
     * runs on the system console. */
    if ((uint32_t)home_tty_arg != 0u) {
        g_home_tty = (uint32_t)home_tty_arg;
    } else {
        g_home_tty = 1;
    }
    /* READY means the shell's endpoint exists; it is sent before any peer is
     * awaited, because a spawner that waits for it (sysinit `start`) may be
     * what is about to start that peer. */
    if (cli_intent_send(g_proc_endpoint, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, cli_on_ready_ack, 0) !=
        0) {
        console_write("[cli] ready notification failed\n");
    }
    if (wasmos_sys_svc_watch_set_init(&g_watch_set, &g_loop, g_proc_endpoint) != 0) {
        cli_fail_and_stall("[cli] failed to set up peer awaits\n");
    }
    /* The loop parks on its own select set when its queue is empty; bounded
     * while awaiting, so the await deadlines are checked even if no peer ever
     * registers. */
    g_loop.poll_timeout_ms = CLI_PEER_WAIT_MS;
    g_await_fs_future =
        wasmos_sys_svc_await_start(&g_watch_set, &g_await_fs, "fs.vfs", CLI_PEER_AWAIT_MS);
    g_await_devmgr_future = wasmos_sys_svc_await_start(
        &g_watch_set, &g_await_devmgr, "devmgr.query", CLI_PEER_AWAIT_MS);
    g_vt_deadline_tick = cli_ticks_after(CLI_PEER_AWAIT_MS);
    memset(&g_vt_watch, 0, sizeof(g_vt_watch));
    if (wasmos_sys_svc_watch_start(&g_watch_set,
                                   &g_vt_watch,
                                   "vt",
                                   CLI_PEER_AWAIT_MS,
                                   cli_on_vt_bound,
                                   cli_on_vt_watch_failed,
                                   0) != 0) {
        g_vt_watch_failed = 1;
    }
    g_phase = CLI_PHASE_AWAIT_PEERS;
}

/* Settled endpoint of a peer await: the endpoint, or -1 (logged) when the name
 * was not registered in time or the await could not be started. */
static int32_t cli_peer_endpoint(const wasmos_future_t* future, const char* name) {
    int32_t status = WASMOS_ERR_LIBSYS_BAD_ARGS;
    uintptr_t value = 0;
    if (future && wasmos_future_poll(future, &status, &value) && status == 0) {
        return (int32_t)value;
    }
    printf("[cli] %s unavailable (%d)\n", name, (int)status);
    return -1;
}

/* A vt binding is known, the watch ended, or the deadline passed. A binding
 * found dead is cleared, so it does not settle this: its successor is awaited. */
static int cli_vt_settled(void) {
    if (g_vt_watch_failed || g_vt_bound >= 0) {
        return 1;
    }
    return cli_tick_reached(g_vt_deadline_tick);
}

static int cli_peer_settled(const wasmos_future_t* future) {
    int32_t status = 0;
    uintptr_t value = 0;
    return !future || wasmos_future_poll(future, &status, &value);
}

/* The last step of bring-up, with or without a vt: adopt the awaited peers,
 * announce the shell and show the first prompt. */
static void cli_bringup_finish(void) {
    wasmos_sys_svc_watch_stop(&g_vt_watch);
    g_loop.poll_timeout_ms = CLI_IDLE_WAIT_MS;
    g_fs_endpoint = cli_peer_endpoint(g_await_fs_future, "fs.vfs");
    if (g_fs_endpoint >= 0) {
        /* fs-manager's end is reported to the shell's endpoint even before it
         * has answered anything there (docs/architecture/09, "Peer Hangup"). */
        (void)wasmos_ipc_peer_await(g_endpoint, g_fs_endpoint);
    }
    g_devmgr_endpoint = cli_peer_endpoint(g_await_devmgr_future, "devmgr.query");
    /* The CLI does NOT force the visible slot: the compositor owns framebuffer
     * visibility (vt-0), and the CLI reads/writes its own slot (vt-1) regardless
     * of which slot is on screen.  Forcing a switch here fights the compositor
     * and can wedge the VT's switch path while the gfx overlay is locked. */
    /* Every shell announces itself, whichever slot it was spawned for: a shell
     * created for a slot the user just switched or bound to is otherwise
     * invisible until it happens to be asked something. */
    if (g_vt_dead >= 0 && g_vt_endpoint >= 0) {
        printf("[cli] vt endpoint %d was gone; registered with its successor %d\n",
               (int)g_vt_dead,
               (int)g_vt_endpoint);
    }
    console_write("WAMOS CLI\ncommands: help, kmaps [all], ls, cd <path>, script "
                  "<file>, source <file>, spawn <cmd>, export VAR=<value>, set VAR=<value>, "
                  "echo [-n] [-e|-E] [--] [text|${VAR}...], tty <0-3>, tty -s <1-3>, exit, "
                  "halt, reboot\n");
    g_phase = CLI_PHASE_PROMPT;
}

/* The shell runs without the vt: it prints, but reads no input. `code` is why
 * the registration or the mode request failed. */
static void cli_vt_setup_failed(const char* what, int32_t code) {
    printf("[cli] vt %s failed (%s/%s); no input\n",
           what,
           wasmos_error_domain_name(WASMOS_ERR_DOMAIN_OF(code)),
           wasmos_error_code_name(code));
    g_vt_endpoint = -1;
    cli_bringup_finish();
}

static void cli_on_vt_mode_lost(int32_t code) {
    cli_vt_setup_failed("mode set", code);
}

/* The vt's answer to VT_IPC_SET_MODE_REQ, the last request of bring-up. */
static void cli_on_vt_mode_reply(const wasmos_ipc_message_t* reply) {
    const int32_t code = cli_vt_reply_code(reply);
    if (code != 0) {
        cli_on_vt_mode_lost(code);
        return;
    }
    cli_bringup_finish();
}

static void cli_on_vt_register_lost(int32_t code) {
    cli_vt_setup_failed("writer register", code);
}

/* The vt's answer to VT_IPC_REGISTER_WRITER. The mode request is sent only
 * once the shell is the slot's writer, which the vt requires of its sender
 * (docs/architecture/19-virtual-terminal.md, "VT Public IPC Interface"). */
static void cli_on_vt_register_reply(const wasmos_ipc_message_t* reply) {
    int32_t code = cli_vt_reply_code(reply);
    if (code == 0) {
        code = cli_vt_request(VT_IPC_SET_MODE_REQ,
                              (int32_t)VT_INPUT_MODE_RAW,
                              cli_on_vt_mode_reply,
                              cli_on_vt_mode_lost);
        if (code == 0) {
            return;
        }
        cli_on_vt_mode_lost(code);
        return;
    }
    cli_on_vt_register_lost(code);
}

/* Wait for the peer awaits, then register with the vt. The main loop's poll
 * dispatches what arrives (parking for at most CLI_PEER_WAIT_MS on an empty
 * queue) and cli_tick expires awaits past their deadline. With a vt bound the
 * step sends VT_IPC_REGISTER_WRITER and bring-up continues from its reply
 * (CLI_PHASE_VT_SETUP); without one it finishes at once. */
static void cli_phase_await_peers_step(void) {
    if (!cli_peer_settled(g_await_fs_future) || !cli_peer_settled(g_await_devmgr_future) ||
        !cli_vt_settled()) {
        return;
    }
    if (g_vt_watch_failed || g_vt_bound < 0) {
        printf("[cli] vt unavailable\n");
        g_vt_endpoint = -1;
        cli_bringup_finish();
        return;
    }
    g_vt_endpoint = g_vt_bound;
    const int32_t rc = cli_vt_request(VT_IPC_REGISTER_WRITER,
                                      (int32_t)g_home_tty,
                                      cli_on_vt_register_reply,
                                      cli_on_vt_register_lost);
    if (rc == WASMOS_NOENT) {
        /* The name still names a dead vt: the endpoint no longer exists, which
         * is how a stale service binding is learned of. Forgetting it makes
         * the watch report the next binding even if the successor reuses the
         * endpoint id (wasmos_sys_svc_watch_forget). Nothing is printed here:
         * this shell's console output goes to its slot through the vt that
         * just proved dead. */
        g_vt_dead = g_vt_endpoint;
        wasmos_sys_svc_watch_forget(&g_vt_watch);
        g_vt_bound = -1;
        g_vt_endpoint = -1;
        return;
    }
    if (rc != 0) {
        cli_on_vt_register_lost(rc);
        return;
    }
    g_phase = CLI_PHASE_VT_SETUP;
}

static void cli_phase_prompt_step(void) {
    /* The prompt goes to the shell's controlling slot whether or not that slot
     * is visible: the vt decides where a slot's output shows. */
    console_prompt();
    g_line_len = 0;
    g_esc_state = 0;
    cli_history_reset_nav();
    g_read_due = 1;
    g_phase = CLI_PHASE_READ;
}

/* One character of input: line editing, history, and on Enter the command,
 * whose phase the shell continues in. */
static void cli_input_char(char ch) {
    if (g_esc_state == 1) {
        g_esc_state = (ch == '[') ? 2 : 0;
        return;
    }
    if (g_esc_state == 2) {
        if (ch == 'A') {
            cli_history_nav(1);
        } else if (ch == 'B') {
            cli_history_nav(0);
        }
        g_esc_state = 0;
        return;
    }
    if ((uint8_t)ch == 0x1B) {
        g_esc_state = 1;
        return;
    }
    if (ch == '\r' || ch == '\n') {
        console_write("\n");
        cli_history_store_current();
        cli_history_reset_nav();
        g_phase = cli_handle_line();
        return;
    }
    if (ch == '\b' || ch == 0x7F) {
        if (g_line_len > 0) {
            g_line_len--;
            console_write("\b \b");
        }
        cli_history_reset_nav();
        return;
    }
    g_line[g_line_len++] = ch;
    cli_history_reset_nav();
    char echo_buf[2] = {ch, '\0'};
    console_write(echo_buf);
    if (g_line_len >= (int32_t)(sizeof(g_line) - 1)) {
        /* A line that fills the buffer is discarded. */
        console_write("\n");
        g_phase = CLI_PHASE_PROMPT;
    }
}

/* A read given up for want of a reply is sent again. */
static void cli_on_read_lost(int32_t code) {
    (void)code;
    g_read_due = 1;
}

/* The vt's answer to a VT_IPC_READ_REQ (docs/architecture/19, "VT_IPC_READ_REQ
 * Response"): a character, or an empty queue. After a character the queue is
 * read again until it answers empty; after that, and after a read the vt
 * refused, the next read waits for VT_IPC_INPUT_NOTIFY or the backstop. */
static void cli_on_read_reply(const wasmos_ipc_message_t* reply) {
    const int32_t code = cli_vt_reply_code(reply);
    if (code == WASMOS_ERR_VT_BAD_TTY_ID) {
        /* The home slot no longer exists: its pseudo slot was closed, which is
         * this session's hangup (doc 19, "Pseudo Slots"). Slot numbers are
         * never reused and the fixed slots are never freed. Nothing can reach
         * this session any more; anything it started keeps running, and its
         * output is dropped by the vt. */
        exit(0);
    }
    if (code != 0 || reply->arg0 != 0u) {
        return;
    }
    g_read_due = 1;
    cli_input_char((char)(reply->arg1 & 0xFFu));
}

/* Send the read that is due. All input arrives through the vt, which queues
 * serial bytes on the serial-bound slot and keys on the visible one, so the
 * shell reads its slot whether or not it is visible. A read that cannot be
 * sent is tried again at the backstop. */
static void cli_phase_read_step(void) {
    if (g_vt_endpoint < 0 || !g_read_due || g_vt_req.request_id != 0) {
        return;
    }
    g_read_due = 0;
    g_read_backstop_tick = cli_ticks_after(CLI_IDLE_WAIT_MS);
    (void)cli_vt_request(VT_IPC_READ_REQ, (int32_t)g_home_tty, cli_on_read_reply, cli_on_read_lost);
}

/* The shell's clock, run after every poll of the loop: gives up a vt request
 * past its deadline, expires name awaits past theirs, and makes an idle read
 * phase read again every CLI_IDLE_WAIT_MS, so a missed VT_IPC_INPUT_NOTIFY
 * delays input instead of losing it. */
static void cli_tick(void) {
    if (g_vt_req.request_id != 0 && cli_tick_reached(g_vt_req.deadline_tick)) {
        cli_vt_lost_fn on_lost = g_vt_req.on_lost;
        wasmos_sys_intent_cancel(&g_loop, g_vt_req.request_id);
        g_vt_req.request_id = 0;
        on_lost(WASMOS_ERR_LIBSYS_NO_REPLY);
    }
    wasmos_sys_svc_watch_set_expire(&g_watch_set);
    if (g_phase == CLI_PHASE_READ && cli_tick_reached(g_read_backstop_tick)) {
        g_read_due = 1;
    }
}

/* Service entry point. The proc endpoint and the controlling TTY come from the
 * spawn-info contract. Runs the phase state machine forever and never returns:
 * each pass runs the step of the current phase, and when that leaves the phase
 * unchanged it polls the loop, which parks until a message arrives or its
 * timeout passes and runs the callbacks that move the phase on. A fatal error
 * parks in wasmos_sys_ipc_recv_loop instead. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();
    int32_t home_tty_arg = wasmos_startup_tty();
    g_phase = CLI_PHASE_INIT;

    for (;;) {
        const cli_phase_t phase = g_phase;
        switch (phase) {
        case CLI_PHASE_INIT:
            cli_phase_init_step(proc_endpoint, home_tty_arg);
            break;
        case CLI_PHASE_AWAIT_PEERS:
            cli_phase_await_peers_step();
            break;
        case CLI_PHASE_PROMPT:
            cli_phase_prompt_step();
            break;
        case CLI_PHASE_READ:
            cli_phase_read_step();
            break;
        case CLI_PHASE_SCRIPT:
            if (cli_script_step()) {
                /* Between two lines only what is already queued is delivered:
                 * the script goes on without parking. */
                (void)wasmos_sys_event_loop_drain(&g_loop, 4);
                continue;
            }
            break;
        case CLI_PHASE_VT_SETUP:
        case CLI_PHASE_WAIT_IPC:
            /* A reply or an event on the loop moves the phase on. */
            break;
        default:
            console_write("[cli] failed\n");
            wasmos_sys_ipc_recv_loop();
        }
        if (g_phase != phase) {
            continue;
        }
        /* A settled filesystem future is acted on before the loop parks: one
         * that settled without a message (a send that failed) wakes nothing. */
        if (cli_fs_pump()) {
            continue;
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 4);
        cli_tick();
    }
}
