/* cli.c - interactive shell service; dispatches IPC via a phase state machine
 * and routes console output to the VT service or serial depending on TTY focus */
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
 * regression target.  One command is in flight at a time (see cli_send_fs), and
 * an idle CLI parks blocked on a select set over its own endpoints rather than
 * spinning, so background processes keep the CPU.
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
 *   script <file>           run a .rc script in a child interpreter
 *   source <file> | . <file>  run a .rc script in THIS shell, so its variable
 *                           and directory changes persist
 *   export VAR=<value>      set a variable exported to child processes
 *   set VAR=<value>         set a shell-local variable
 *   echo [-n] [-e|-E] [--] [text|${VAR}...]
 *   spawn <cmd> [args]      start a program detached; the shell does not wait
 *                           and $? is left unchanged
 *   halt | reboot           stop or restart the machine
 *
 * A non-built-in line is resolved to an executable path and spawned, and the
 * shell then WAITS for it and puts its exit code in $?.  The exception is a
 * process the process manager spawns as a service or driver: PM has already
 * waited for its readiness signal, so the shell does not wait again and sets
 * $? to 0.  A command that cannot be resolved prints "no such command found"
 * when every probe reported the file is absent, and "could not look up <cmd>:
 * <domain>/<code>" when a probe failed for any other reason -- the two are not
 * the same diagnosis and must not read as if they were.  Either way $? is left
 * untouched.  The first whitespace run separates the command from
 * its arguments, which are passed on as a single unsplit string.
 */

static cli_phase_t g_phase = CLI_PHASE_INIT;
static char g_line[128];
static int32_t g_line_len = 0;
static int32_t g_reply_endpoint = -1;
static int32_t g_vt_client_endpoint = -1;
static int32_t g_fs_endpoint = -1;
static int32_t g_devmgr_endpoint = -1;
static int32_t g_proc_endpoint = -1;
static int32_t g_vt_endpoint = -1;
/* The controlling slot this shell reads and registers on: a 32-bit vt slot
 * number (docs/architecture/19-virtual-terminal.md), sent over IPC as the bits
 * of an argument word. */
static uint32_t g_home_tty = 1;
static int32_t g_request_id = 1;
/* Select set over the CLI's own endpoints, used to park when idle instead of
 * yield-spinning.  Input arrives as a VT_IPC_INPUT_NOTIFY push on the CLI's VT
 * client endpoint (in this set), so the wait wakes immediately on input; the
 * timeout is only a liveness/foreground-refresh backstop. */
static int32_t g_idle_select = -1;
/* Select set holding g_vt_client_endpoint alone, so a wait for a VT reply can
 * PARK instead of polling. Separate from g_idle_select because it is created as
 * soon as the endpoint exists, before the idle set, and the VT handshake runs in
 * that window. */
static int32_t g_vt_select = -1;
/* Longest a single park waits for a VT reply. The retry budget multiplies this,
 * so it bounds the total wait without turning the loop into a poll. */
#define CLI_VT_WAIT_MS 20
/* Latches the first failed idle wait, so the report below is made once. */
static uint8_t g_idle_wait_failed = 0;
#define CLI_IDLE_WAIT_MS 1000

/* The single receive pump over g_vt_client_endpoint.  It matches replies to
 * pending requests by request id, dispatches pushes to handlers by message type,
 * and routes anything unclaimed to the default handler.  Nothing else may drain
 * that endpoint: a private drain loop discards whatever is not the reply it
 * wanted, which loses VT_IPC_INPUT_NOTIFY pushes and replies carrying typed
 * characters. */
static wasmos_sys_event_loop_t g_loop;
/* Peers the shell needs before its first prompt (fs.vfs, devmgr.query, vt),
 * awaited by name subscription so the shell may start before them. One that is
 * not registered within CLI_PEER_AWAIT_MS stays unresolved (-1): fs and device
 * commands then fail, and without vt the shell runs on serial. */
#define CLI_PEER_AWAIT_MS 30000
/* Park bound while awaiting, and so the precision of the await deadlines. */
#define CLI_PEER_WAIT_MS 100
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
/* Set by the INPUT_NOTIFY handler; the read path consumes it. */
static int32_t g_input_notified = 0;
static int32_t g_pending_req = -1;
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
static int32_t g_pending_kind = 0;
static int32_t g_pending_exec_pid = -1;
static int32_t g_pending_spawn_bid = -1;
/* `ls`: the grant on the listing buffer (g_pending_spawn_bid) and its size,
 * kept for the requests that fetch the rest of a listing that did not fit. */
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

static void cli_release_pending_spawn_bid(void) {
    if (g_pending_spawn_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_pending_spawn_bid);
        g_pending_spawn_bid = -1;
    }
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

/* Probe one PATH candidate for an executable.
 *
 * Uses open() rather than fopen(): fopen collapses open()'s packed reason into
 * a bare NULL, and the difference between "absent" and "the filesystem failed"
 * is the whole point of this probe. It also costs no FILE stream, of which
 * there are eight per process.
 *
 * Returns 0 when the candidate exists. On failure returns -1 and stores the
 * packed reason (already negative, from abi/errors.yaml) in *out_reason. */
static int cli_probe_exec_candidate(const char* candidate, int32_t* out_reason) {
    int fd = open(candidate, O_RDONLY);
    if (fd < 0) {
        *out_reason = (int32_t)fd;
        return -1;
    }
    (void)close(fd);
    *out_reason = 0;
    return 0;
}

/* Resolve a bare program name against $PATH.
 *
 * *out_reason carries why the search came up empty: 0 when every segment
 * reported the file simply is not there, otherwise the FIRST packed reason that
 * was something else. A caller that reports "no such command" on a transient
 * FS error sends its reader after a missing mount that is mounted -- which is
 * exactly what one CI triage spent a run on. */
static int cli_resolve_path_from_pathvar(const char* prog, char* resolved, uint32_t resolved_len,
                                         int32_t* out_reason) {
    char candidate[96];
    const char* path = cli_env_get("PATH");
    int32_t i = 0;
    int32_t seg_start = 0;
    int32_t first_hard_reason = 0;
    *out_reason = 0;
    if (!path || !prog || !prog[0]) {
        return -1;
    }
    while (1) {
        if (path[i] == ':' || path[i] == '\0') {
            int32_t seg_len = i - seg_start;
            if (seg_len > 0 && seg_len < (int32_t)sizeof(candidate)) {
                int32_t pos = 0;
                int32_t reason = 0;
                for (int32_t j = 0; j < seg_len && pos + 1 < (int32_t)sizeof(candidate); ++j) {
                    candidate[pos++] = path[seg_start + j];
                }
                if (pos > 0 && candidate[pos - 1] != '/' && pos + 1 < (int32_t)sizeof(candidate)) {
                    candidate[pos++] = '/';
                }
                for (int32_t j = 0; prog[j] && pos + 1 < (int32_t)sizeof(candidate); ++j) {
                    candidate[pos++] = prog[j];
                }
                candidate[pos] = '\0';
                if (cli_probe_exec_candidate(candidate, &reason) == 0) {
                    (void)snprintf(resolved, resolved_len, "%s", candidate);
                    return 0;
                }
                if (first_hard_reason == 0 && reason != WASMOS_ERR_FS_NOT_FOUND) {
                    first_hard_reason = reason;
                }
            }
            if (path[i] == '\0') {
                break;
            }
            seg_start = i + 1;
        }
        i++;
    }
    *out_reason = first_hard_reason;
    return -1;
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
    g_input_notified = 1;
}

/* The vt this shell writes to and reads from has ended. Its session -- the writer
 * registration, raw input mode -- went with it, and the shell holds no way to
 * rebuild it in place, so it exits, as a failure: the supervisor (cli@tty1,
 * restart=always) or the vt that spawned it starts a fresh shell, which awaits
 * the vt's successor like any shell at bring-up. A hangup from any other peer is
 * not the terminal's and changes nothing here. */
static void cli_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!msg || g_vt_endpoint < 0 || msg->arg0 != g_vt_endpoint) {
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

static int32_t cli_reply_status(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
    /* Every reply settles the future; the caller inspects type/args itself. */
    return 0;
}

/* Send one request to the VT and pump the loop until its reply lands.
 *
 * The pump owns the endpoint, so while this call waits, INPUT_NOTIFY pushes and
 * any other reply are dispatched instead of being consumed-and-discarded.
 * Returns 0 and fills *out_reply on success, -1 on send failure or budget
 * exhaustion.  `budget` bounds the pump iterations so a lost reply cannot wedge
 * the CLI. */
static int cli_vt_call(int32_t msg_type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
                       wasmos_ipc_message_t* out_reply, int32_t budget) {
    if (g_vt_endpoint < 0 || g_vt_client_endpoint < 0) {
        return -1;
    }
    wasmos_sys_wasm_ipc_future_t op;
    wasmos_sys_wasm_ipc_future_init(&op, cli_reply_status, 0);
    int32_t req_id = 0;
    wasmos_future_t* future = wasmos_sys_wasm_ipc_future_send(&g_loop,
                                                              &op,
                                                              g_vt_endpoint,
                                                              g_vt_client_endpoint,
                                                              msg_type,
                                                              arg0,
                                                              arg1,
                                                              arg2,
                                                              arg3,
                                                              &req_id);
    if (!future) {
        return -1;
    }
    for (int32_t i = 0; i < budget; ++i) {
        int32_t status = 0;
        uintptr_t value = 0;
        if (wasmos_future_poll(future, &status, &value)) {
            const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&op);
            if (!reply) {
                return -1;
            }
            if (out_reply) {
                *out_reply = *reply;
            }
            return 0;
        }
        /* PARK between polls, never spin. wasmos_sys_event_loop_poll does not
         * block, so polling it in a loop ran this budget at full dispatch rate --
         * and the reply being waited for is owed by the VT, which that spin is
         * competing with. The wait is the load on the service that has to answer,
         * which is why the CLI appeared to hang while the VT was merely late.
         *
         * A wait that cannot be performed ends the call rather than degrading to
         * a yield loop: the caller treats -1 as "no character" and parks. */
        if (g_vt_select >= 0) {
            if (!wasmos_sys_wait_parked(
                    wasmos_ipc_select_wait_timeout(g_vt_select, CLI_VT_WAIT_MS))) {
                break;
            }
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 4);
    }
    /* Give up, but retract the intent: leaving it registered lets a late reply
     * be mistaken for a later request's. */
    wasmos_sys_wasm_ipc_future_cancel(&op, -1);
    return -1;
}

/* Move the serial console to `tty`.  The serial-bound slot and the visible slot
 * are separate selectors: this changes which slot receives COM1 input and mirrors
 * to it, and changes nothing on screen.  Returns 0, or -1 with *out_error set to
 * the vt's packed code when it has one. */
static int cli_bind_serial_tty(int32_t tty, int32_t* out_error) {
    if (out_error) {
        *out_error = 0;
    }
    if (g_vt_endpoint < 0 || g_vt_client_endpoint < 0) {
        if (out_error) {
            *out_error = -1;
        }
        return -1;
    }
    wasmos_ipc_message_t reply;
    if (cli_vt_call(VT_IPC_BIND_SERIAL_REQ, tty, 0, 0, 0, &reply, CLI_VT_RESP_RETRIES) != 0) {
        if (out_error) {
            *out_error = -2;
        }
        return -1;
    }
    if (reply.type == VT_IPC_RESP) {
        return 0;
    }
    if (out_error) {
        *out_error = reply.arg0;
    }
    return -1;
}

static int cli_switch_tty(int32_t tty, int wait_resp, int32_t* out_error) {
    if (out_error) {
        *out_error = 0;
    }
    if (g_vt_endpoint < 0 || g_vt_client_endpoint < 0) {
        if (out_error) {
            *out_error = -1;
        }
        return -1;
    }

    if (!wait_resp) {
        /* Fire-and-forget: no reply is awaited, so no request id is needed. */
        int32_t send_rc = wasmos_sys_ipc_send_retry(g_vt_endpoint,
                                                    g_vt_client_endpoint,
                                                    VT_IPC_SWITCH_TTY,
                                                    0,
                                                    tty,
                                                    0,
                                                    0,
                                                    0,
                                                    CLI_VT_SEND_RETRIES);
        if (send_rc != 0) {
            if (out_error) {
                *out_error = send_rc;
            }
            return -1;
        }
        return 0;
    }

    wasmos_ipc_message_t reply;
    if (cli_vt_call(VT_IPC_SWITCH_TTY, tty, 0, 0, 0, &reply, CLI_VT_RESP_RETRIES) != 0) {
        if (out_error) {
            *out_error = -2;
        }
        return -1;
    }
    if (reply.type == VT_IPC_RESP) {
        return 0;
    }
    if (out_error) {
        *out_error = reply.arg0;
    }
    return -1;
}

/* cli_register_vt_writer's result when the vt endpoint no longer exists: a
 * stale binding of the name, whose successor the vt watch reports. */
#define CLI_VT_PEER_GONE 1

/* Register as the home tty's writer with the vt at g_vt_endpoint. Returns 0,
 * CLI_VT_PEER_GONE when the endpoint is dead (the send fails WASMOS_NOENT, how
 * a stale service binding is learned of), or -1 for any other failure.
 * TODO(#673): a synchronous exchange (send, then poll the reply endpoint) whose
 * other failures are a bare -1. */
static int cli_register_vt_writer(void) {
    if (g_vt_endpoint < 0 || g_vt_client_endpoint < 0) {
        return -1;
    }
    int32_t req_id = g_request_id++;
    int32_t send_rc = wasmos_sys_ipc_send_retry(g_vt_endpoint,
                                                g_vt_client_endpoint,
                                                VT_IPC_REGISTER_WRITER,
                                                req_id,
                                                (int32_t)g_home_tty,
                                                0,
                                                0,
                                                0,
                                                CLI_VT_SEND_RETRIES);
    if (send_rc == WASMOS_NOENT) {
        return CLI_VT_PEER_GONE;
    }
    if (send_rc != 0) {
        return -1;
    }

    for (int tries = 0; tries < CLI_VT_RESP_RETRIES; ++tries) {
        wasmos_ipc_message_t reply;
        int32_t rc = wasmos_ipc_try_recv_message(g_vt_client_endpoint, &reply);
        if (rc < 0) {
            return -1;
        }
        if (rc == 0) {
            /* Park until the endpoint has traffic rather than yielding: a yield
             * here returns immediately and burns the whole retry budget at full
             * dispatch rate, competing with the VT that owes this reply. */
            if (g_vt_select >= 0 && !wasmos_sys_wait_parked(wasmos_ipc_select_wait_timeout(
                                        g_vt_select, CLI_VT_WAIT_MS))) {
                return -1;
            }
            continue;
        }
        int32_t resp_type = reply.type;
        int32_t resp_req = reply.request_id;
        if (resp_req != req_id) {
            /* Consumed, so report it: this is an init-time poll that predates
             * the CLI's pump, and a reply eaten here is a reply its owner waits
             * for forever. */
            wasmos_sys_ipc_report_discard("cli/vt-init", g_vt_client_endpoint, req_id, &reply);
            continue;
        }
        if (resp_type != VT_IPC_RESP) {
            return -1;
        }
        return 0;
    }
    return -1;
}

/* TODO(#673): a synchronous exchange with the vt (send, then poll the reply
 * endpoint) whose failures are a bare -1. */
static int cli_set_vt_mode(uint32_t mode) {
    if (g_vt_endpoint < 0 || g_vt_client_endpoint < 0) {
        return -1;
    }
    int32_t req_id = g_request_id++;
    if (wasmos_ipc_send(g_vt_endpoint,
                        g_vt_client_endpoint,
                        VT_IPC_SET_MODE_REQ,
                        req_id,
                        (int32_t)mode,
                        0,
                        0,
                        0) != 0) {
        return -1;
    }

    for (int tries = 0; tries < CLI_VT_RESP_RETRIES; ++tries) {
        wasmos_ipc_message_t reply;
        int32_t rc = wasmos_ipc_try_recv_message(g_vt_client_endpoint, &reply);
        if (rc < 0) {
            return -1;
        }
        if (rc == 0) {
            /* Park until the endpoint has traffic rather than yielding: a yield
             * here returns immediately and burns the whole retry budget at full
             * dispatch rate, competing with the VT that owes this reply. */
            if (g_vt_select >= 0 && !wasmos_sys_wait_parked(wasmos_ipc_select_wait_timeout(
                                        g_vt_select, CLI_VT_WAIT_MS))) {
                return -1;
            }
            continue;
        }
        int32_t resp_type = reply.type;
        int32_t resp_req = reply.request_id;
        if (resp_req != req_id) {
            /* Consumed, so report it: this is an init-time poll that predates
             * the CLI's pump, and a reply eaten here is a reply its owner waits
             * for forever. */
            wasmos_sys_ipc_report_discard("cli/vt-init", g_vt_client_endpoint, req_id, &reply);
            continue;
        }
        return (resp_type == VT_IPC_RESP) ? 0 : -1;
    }
    return -1;
}

/* cli_vt_read_char: the vt no longer holds the home slot. */
#define CLI_READ_HUNG_UP (-2)

static int32_t cli_vt_read_char(char* out_ch) {
    if (!out_ch) {
        return -1;
    }
    if (g_vt_endpoint < 0 || g_vt_client_endpoint < 0) {
        return -1;
    }

    /* A read must never abandon an in-flight request while leaving it
     * registered: the VT answers every READ_REQ, and the reply can carry a typed
     * character, which the next read would then discard on a request-id
     * mismatch.  cli_vt_call holds the intent until the reply settles and
     * cancels it when it gives up, so a dropped read costs at most that
     * character, never a later one. */
    wasmos_ipc_message_t reply;
    if (cli_vt_call(VT_IPC_READ_REQ, (int32_t)g_home_tty, 0, 0, 0, &reply, CLI_VT_RESP_RETRIES) !=
        0) {
        return -1;
    }
    if (reply.type == VT_IPC_ERROR && reply.arg0 == WASMOS_ERR_VT_BAD_TTY_ID) {
        /* The home slot no longer exists: its pseudo slot was closed, which is
         * this session's hangup (doc 19, "Pseudo Slots"). Slot numbers are
         * never reused and the fixed slots are never freed. */
        return CLI_READ_HUNG_UP;
    }
    if (reply.type != VT_IPC_RESP) {
        return -1;
    }
    if (reply.arg0 != 0) {
        return 0; /* queue empty */
    }
    *out_ch = (char)(reply.arg1 & 0xFF);
    return 1;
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

static int cli_send_fs(int32_t type, uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    if (g_fs_endpoint < 0 || g_reply_endpoint < 0) {
        return -1;
    }
    /* The CLI tracks one outstanding request at a time, which keeps the state
     * machine small and makes the Python QEMU tests deterministic. */
    int32_t req_id = g_request_id++;
    if (wasmos_sys_ipc_send_retry(g_fs_endpoint,
                                  g_reply_endpoint,
                                  type,
                                  req_id,
                                  (int32_t)arg0,
                                  (int32_t)arg1,
                                  (int32_t)arg2,
                                  (int32_t)arg3,
                                  CLI_REQ_SEND_RETRIES) != 0) {
        return -1;
    }
    g_pending_req = req_id;
    return 0;
}

static int cli_send_proc(int32_t type, uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    if (g_proc_endpoint < 0 || g_reply_endpoint < 0) {
        return -1;
    }
    int32_t req_id = g_request_id++;
    if (wasmos_sys_ipc_send_retry(g_proc_endpoint,
                                  g_reply_endpoint,
                                  type,
                                  req_id,
                                  (int32_t)arg0,
                                  (int32_t)arg1,
                                  (int32_t)arg2,
                                  (int32_t)arg3,
                                  CLI_REQ_SEND_RETRIES) != 0) {
        return -1;
    }
    g_pending_req = req_id;
    return 0;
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

/* Resolve a command word to an absolute path.
 *
 * *out_reason is 0 when the command is simply not there, and otherwise the
 * packed reason the lookup failed for -- see cli_resolve_path_from_pathvar.
 * out_reason may be NULL for callers that only branch on success. */
static int cli_resolve_exec_path(const char* input, char* resolved, uint32_t resolved_len,
                                 int32_t* out_reason) {
    int n = 0;
    char path[96];
    int32_t reason = 0;
    path[0] = '\0';
    if (out_reason) {
        *out_reason = 0;
    }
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
        if (cli_resolve_path_from_pathvar(path, resolved, resolved_len, &reason) != 0) {
            char candidate[96];
            int32_t cwd_reason = 0;
            if (g_cwd[0] == '/' && g_cwd[1] == '\0') {
                n = snprintf(candidate, sizeof(candidate), "/%s", path);
            } else {
                n = snprintf(candidate, sizeof(candidate), "%s/%s", g_cwd, path);
            }
            if (n < 0 || (uint32_t)n >= sizeof(candidate)) {
                return -1;
            }
            /* A reason from $PATH outranks the cwd fallback's: the first
             * segment that failed for something other than absence is the one
             * worth reporting, and the fallback usually just is not there. */
            if (cli_probe_exec_candidate(candidate, &cwd_reason) != 0) {
                if (reason == 0 && cwd_reason != WASMOS_ERR_FS_NOT_FOUND) {
                    reason = cwd_reason;
                }
                if (out_reason) {
                    *out_reason = reason;
                }
                return -1;
            }
            n = snprintf(resolved, resolved_len, "%s", candidate);
            if (n < 0 || (uint32_t)n >= resolved_len) {
                return -1;
            }
        }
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
 * `reason` is 0 when every probe said the file is not there, and otherwise the
 * packed code from the probe that failed for another cause -- a filesystem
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

/* TODO(#673): a synchronous exchange with the PM (send, then block on the reply
 * endpoint) that packs the buffer id and path length into one argument and
 * fails with a bare -1; the CLI serves nothing else while the PM answers. */
static int cli_spawn_exec_path(const char* input, int32_t* out_pid) {
    char resolved[96];
    char list[CLI_ARG_LIST_MAX];
    uint32_t path_len = 0;
    const char* args = 0;
    uint32_t args_len = 0;
    uint32_t write_off = 0;
    int32_t fs_buf_size = 0;
    int32_t bid = -1;
    if (!input || !out_pid) {
        return -1;
    }
    *out_pid = -1;
    if (cli_split_command(input, list, sizeof(list), &args, &args_len) != 0) {
        return -1;
    }
    if (cli_resolve_exec_path(list, resolved, sizeof(resolved), NULL) != 0) {
        return -1;
    }
    path_len = (uint32_t)wasmos_sys_strlen(resolved);
    fs_buf_size = wasmos_xfer_buffer_size();
    if (path_len == 0u || path_len > 0xFFFu || fs_buf_size <= 0) {
        return -1;
    }
    write_off = path_len + 1u;
    if ((int32_t)path_len >= fs_buf_size ||
        (args_len > 0u &&
         ((int32_t)write_off >= fs_buf_size || (int32_t)(write_off + args_len) > fs_buf_size))) {
        return -1;
    }
    /* Owner-push spawn: PM reads the caller's buffer via ownership (no grant).
     * PROC_IPC_SPAWN_PATH arg1 packs both the buffer and the path length as
     * (buffer_id << 12) | (path_len & 0xFFF) -- see pm_handle_spawn_path -- which
     * is why path_len is bounded to 0xFFF above.  The path sits at offset 0 and
     * the argument list at offset path_len + 1. */
    bid = wasmos_xfer_buffer_acquire((int32_t)(write_off + args_len + 1u));
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_write(bid, resolved, (int32_t)path_len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    if (args_len > 0u &&
        wasmos_xfer_buffer_write(bid, args, (int32_t)args_len, (int32_t)write_off) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    if (cli_send_proc(
            PROC_IPC_SPAWN_PATH, 0, ((uint32_t)bid << 12) | (path_len & 0xFFFu), args_len, 0) !=
        0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    wasmos_ipc_message_t reply;
    if (wasmos_ipc_recv_message(g_reply_endpoint, &reply) < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    (void)wasmos_xfer_buffer_release(bid);
    if (reply.request_id != g_pending_req) {
        return -1;
    }
    if (reply.type != PROC_IPC_RESP) {
        return -1;
    }
    *out_pid = reply.arg0;
    return (*out_pid > 0) ? 0 : -1;
}

/* TODO(#673): a synchronous exchange with the PM that fails with a bare -1. */
static int cli_wait_for_pid_exit(int32_t pid, int32_t* out_exit_status) {
    if (pid <= 0 || !out_exit_status) {
        return -1;
    }
    *out_exit_status = -1;
    if (cli_send_proc(PROC_IPC_WAIT, (uint32_t)pid, 0, 0, 0) != 0) {
        return -1;
    }
    wasmos_ipc_message_t reply;
    if (wasmos_ipc_recv_message(g_reply_endpoint, &reply) < 0) {
        return -1;
    }
    if (reply.request_id != g_pending_req) {
        return -1;
    }
    if (reply.type != PROC_IPC_RESP) {
        return -1;
    }
    if (reply.arg0 != pid) {
        return -1;
    }
    *out_exit_status = reply.arg1;
    return 0;
}

static int cli_script_on_start(void* user, const char* path) {
    (void)user;
    int32_t pid = -1;
    if (cli_spawn_exec_path(path, &pid) != 0) {
        return 0;
    }
    return 0;
}

static int cli_script_on_spawn(void* user, const char* path) {
    (void)user;
    int32_t pid = -1;
    (void)cli_spawn_exec_path(path, &pid);
    return 0;
}

static int cli_script_on_exec(void* user, const char* path, const char* args,
                              int32_t* out_exit_code) {
    (void)user;
    int32_t pid = -1;
    char input[192];
    int pos = 0;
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
    if (cli_spawn_exec_path(input, &pid) != 0) {
        if (out_exit_code) {
            *out_exit_code = -1;
        }
        return 0;
    }
    int32_t exit_status = 0;
    (void)cli_wait_for_pid_exit(pid, &exit_status);
    if (out_exit_code) {
        *out_exit_code = exit_status;
    }
    return 0;
}

static int cli_script_on_wait_svc(void* user, const char* name) {
    (void)user;
    for (int i = 0; i < 256; i++) {
        int32_t ep =
            wasmos_sys_svc_lookup_retry(g_proc_endpoint, g_reply_endpoint, name, g_request_id, 1);
        g_request_id++;
        if (ep >= 0) {
            return 0;
        }
        /* Sleep between attempts rather than yielding. A service appears because
         * some other process got far enough to register it, so spinning here is
         * load on exactly the bring-up being waited for -- and a yield returns
         * immediately, making this loop a full-rate poll. The wait is timed
         * because a name has no event to park on; only a CLASS does. */
        if (g_idle_select >= 0 && !wasmos_sys_wait_parked(wasmos_ipc_select_wait_timeout(
                                      g_idle_select, CLI_VT_WAIT_MS))) {
            break;
        }
    }
    return 0;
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

static int cli_run_script(const char* script_path, int source_mode) {
    if (!script_path || script_path[0] == '\0') {
        return -1;
    }
    cli_scope_to_script(&g_cli_script_state, source_mode ? 1 : 0);
    wasmos_script_ops_t ops = {0};
    ops.on_start = cli_script_on_start;
    ops.on_spawn = cli_script_on_spawn;
    ops.on_exec = cli_script_on_exec;
    ops.on_wait_svc = cli_script_on_wait_svc;
    ops.on_echo = cli_script_on_echo;
    ops.on_echo_ex = cli_script_on_echo_ex;
    ops.on_export = cli_script_on_export;
    ops.user = 0;
    if (wasmos_script_run(&g_cli_script_state, &ops, script_path) != 0) {
        return -1;
    }
    if (source_mode) {
        cli_scope_from_script(&g_cli_script_state);
    }
    return 0;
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
        wasmos_xfer_buffer_write(g_pending_spawn_bid, name, (int32_t)len, 0) != 0 ||
        wasmos_xfer_buffer_write(g_pending_spawn_bid, &nul, 1, (int32_t)len) != 0 ||
        cli_send_fs(FS_IPC_READLINK_REQ,
                    len,
                    (uint32_t)g_ls_cap,
                    (uint32_t)g_pending_spawn_bid,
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

static int cli_handle_line(void) {
    g_line[g_line_len] = '\0';
    if (g_line_len == 0) {
        return 0;
    }
    if (line_eq_ci("help")) {
        console_write("commands: help, kmaps [all], ls, cd [-L|-P] <path>, pwd [-L|-P], script "
                      "<file>, source "
                      "<file>, spawn <cmd>, export VAR=<value>, set VAR=<value>, echo [-n] [-e|-E] "
                      "[--] [text|${VAR}...], tty <0-3>, tty -s <1-3>, exit, halt, reboot\n");
        return 0;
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
        return 0;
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
        return 0;
    }
    if (g_line_len > 7 && line_starts_with_ci("tty -s ")) {
        /* Retarget the serial console, not the screen. */
        if (g_line[7] < '0' || g_line[7] > '3' || g_line[8] != '\0') {
            console_write("tty usage: tty -s <1-3>\n");
            return 0;
        }
        int32_t tty = (int32_t)(g_line[7] - '0');
        if (g_vt_endpoint < 0 || g_reply_endpoint < 0) {
            console_write("tty bind unavailable\n");
            return 0;
        }
        int32_t bind_err = 0;
        if (cli_bind_serial_tty(tty, &bind_err) != 0) {
            if (bind_err != 0) {
                console_write_num("tty serial bind failed: ", bind_err);
            } else {
                console_write("tty serial bind failed\n");
            }
            return 0;
        }
        console_write_num("serial console bound to tty", tty);
        return 0;
    }
    if (g_line_len > 4 && line_starts_with_ci("tty ")) {
        int32_t tty = (int32_t)(g_line[4] - '0');
        if (g_line[4] < '0' || g_line[4] > '3' || g_line[5] != '\0') {
            console_write("tty usage: tty <0-3>\n");
            return 0;
        }
        if (g_vt_endpoint < 0 || g_reply_endpoint < 0) {
            console_write("tty switch unavailable\n");
            return 0;
        }
        int32_t sw_err = 0;
        if (cli_switch_tty(tty, 1, &sw_err) != 0) {
            if (sw_err != 0) {
                console_write_num("tty switch failed: ", sw_err);
            } else {
                console_write("tty switch failed\n");
            }
            return 0;
        }
        if (tty == 0) {
            console_write("switched to tty0 (system console)\n");
        }
        return 0;
    }
    if (line_eq_ci("pwd") || line_eq_ci("pwd -L") || line_eq_ci("pwd -P")) {
        console_write(line_eq_ci("pwd -P") ? g_cwd_phys : g_cwd);
        console_write("\n");
        return 0;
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
            return 0;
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
            return 0;
        }
        /* Sized for the ANSWER, not the request: fs-manager writes the resolved
         * working directory back into this buffer. */
        bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(g_cwd_phys));
        if (bid < 0) {
            console_write("cd failed\n");
            return 0;
        }
        if (wasmos_xfer_buffer_write(bid, path, (int32_t)len, 0) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("cd failed\n");
            return 0;
        }
        b1 = wasmos_xfer_buffer_borrow(
            g_fs_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        if (b1 < 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("cd failed\n");
            return 0;
        }
        if (cli_send_fs(FS_IPC_CHDIR_REQ, (int32_t)len, 0, bid, b1) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("cd failed\n");
            return 0;
        }
        /* Held until the reply lands: fs-manager reads the path through the
         * grant, and releasing early would revoke it mid-request. */
        g_pending_spawn_bid = bid;
        g_pending_kind = PENDING_CD;
        return 1;
    }
    if (g_line_len > 7 && line_starts_with_ci("script ")) {
        const char* path = &g_line[7];
        while (*path == ' ' || *path == '\t') {
            path++;
        }
        if (*path == '\0') {
            console_write("script failed\n");
            return 0;
        }
        if (cli_run_script(path, 0) != 0) {
            return 0;
        }
        console_write("script ok\n");
        return 0;
    }
    if ((g_line_len > 7 && line_starts_with_ci("source ")) ||
        (g_line_len > 2 && g_line[0] == '.' && g_line[1] == ' ')) {
        const char* path = line_starts_with_ci("source ") ? &g_line[7] : &g_line[2];
        while (*path == ' ' || *path == '\t') {
            path++;
        }
        if (*path == '\0') {
            console_write("source failed\n");
            return 0;
        }
        if (cli_run_script(path, 1) != 0) {
            return 0;
        }
        console_write("source ok\n");
        return 0;
    }
    if (g_line_len > 7 && line_starts_with_ci("export ")) {
        if (cli_env_apply_export_line(&g_line[7]) != 0) {
            console_write("export usage: export VAR=<value>\n");
        }
        return 0;
    }
    if (g_line_len > 4 && line_starts_with_ci("set ")) {
        if (cli_env_set_local_line(&g_line[4]) != 0) {
            console_write("set usage: set VAR=<value>\n");
        }
        return 0;
    }
    if (g_line_len > 5 && line_starts_with_ci("echo ")) {
        if (cli_echo_env_expr(&g_line[5]) != 0) {
            console_write("echo usage: echo [-n] [-e|-E] [--] [text|${VAR}...]\n");
        }
        return 0;
    }
    if (line_eq_ci("exit")) {
        /* A fixed slot's console is not a session to end: the vt spawns a
         * text slot's shell once (vt_spawn_cli_for_slot keeps cli_spawned
         * set), so on vt-2/vt-3 exiting would leave the console without a
         * shell. A pseudo slot's shell ends its session; its master closes
         * the slot when it hears the exit (doc 19, "Pseudo Slots"). */
        if (g_home_tty < VT_CONSOLE_FIXED_SLOTS) {
            console_write("exit: this console has no other shell; use halt or reboot\n");
            return 0;
        }
        (void)wasmos_proc_exit(0);
        return 0;
    }
    if (line_eq_ci("halt")) {
        wasmos_system_halt();
        return 0;
    }
    if (line_eq_ci("reboot")) {
        wasmos_system_reboot();
        return 0;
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
            return 0;
        }
        cli_ls_reset();
        g_pending_spawn_bid = bid;
        g_ls_grant = grant;
        g_ls_cap = cap;
        g_pending_kind = PENDING_LIST;
        return 1;
    }
    if (g_line_len > 6 && line_starts_with_ci("spawn ")) {
        const char* spawn_input = &g_line[6];
        char resolved[96];
        char list[CLI_ARG_LIST_MAX];
        uint32_t path_len = 0;
        const char* args = 0;
        uint32_t args_len = 0;
        uint32_t write_off = 0;
        int32_t fs_buf_size = 0;
        int32_t resolve_reason = 0;
        if (cli_split_command(spawn_input, list, sizeof(list), &args, &args_len) != 0) {
            return 0;
        }
        /* list starts with the command word. */
        if (cli_resolve_exec_path(list, resolved, sizeof(resolved), &resolve_reason) != 0) {
            cli_report_unresolved(list, resolve_reason);
            return 0;
        }
        path_len = (uint32_t)wasmos_sys_strlen(resolved);
        fs_buf_size = wasmos_xfer_buffer_size();
        write_off = path_len + 1u;
        if (path_len == 0u || path_len > 0xFFFu || fs_buf_size <= 0 ||
            (int32_t)path_len >= fs_buf_size ||
            (args_len > 0u && ((int32_t)write_off >= fs_buf_size ||
                               (int32_t)(write_off + args_len) > fs_buf_size))) {
            console_write("spawn failed\n");
            return 0;
        }
        /* Owner-push spawn: PM reads the caller's buffer via ownership. */
        int32_t bid = wasmos_xfer_buffer_acquire((int32_t)(write_off + args_len + 1u));
        if (bid < 0) {
            console_write("spawn failed\n");
            return 0;
        }
        if (wasmos_xfer_buffer_write(bid, resolved, (int32_t)path_len, 0) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("spawn failed\n");
            return 0;
        }
        if (args_len > 0u &&
            wasmos_xfer_buffer_write(bid, args, (int32_t)args_len, (int32_t)write_off) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("spawn failed\n");
            return 0;
        }
        if (cli_send_proc(PROC_IPC_SPAWN_PATH,
                          PROC_SPAWN_PATH_FLAG_DETACH,
                          ((uint32_t)bid << 12) | (path_len & 0xFFFu),
                          (int32_t)args_len,
                          0) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            console_write("spawn failed\n");
            return 0;
        }
        g_pending_spawn_bid = bid;
        g_pending_kind = PENDING_SPAWN;
        return 1;
    }

    char list[CLI_ARG_LIST_MAX];
    char resolved[96];
    uint32_t path_len = 0;
    const char* args = 0;
    uint32_t args_len = 0;
    uint32_t write_off = 0;
    int32_t fs_buf_size = 0;
    int32_t resolve_reason = 0;
    if (cli_split_command(g_line, list, sizeof(list), &args, &args_len) != 0) {
        return 0;
    }
    /* list starts with the command word. */
    if (cli_resolve_exec_path(list, resolved, sizeof(resolved), &resolve_reason) != 0) {
        cli_report_unresolved(list, resolve_reason);
        return 0;
    }
    path_len = (uint32_t)wasmos_sys_strlen(resolved);
    fs_buf_size = wasmos_xfer_buffer_size();
    write_off = path_len + 1u;
    if (path_len == 0u || path_len > 0xFFFu || fs_buf_size <= 0 ||
        (int32_t)path_len >= fs_buf_size ||
        (args_len > 0u &&
         ((int32_t)write_off >= fs_buf_size || (int32_t)(write_off + args_len) > fs_buf_size))) {
        console_write("exec failed\n");
        return 0;
    }
    /* Owner-push spawn: PM reads the caller's buffer via ownership. */
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)(write_off + args_len + 1u));
    if (bid < 0) {
        console_write("exec failed\n");
        return 0;
    }
    if (wasmos_xfer_buffer_write(bid, resolved, (int32_t)path_len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        console_write("exec failed\n");
        return 0;
    }
    if (args_len > 0u &&
        wasmos_xfer_buffer_write(bid, args, (int32_t)args_len, (int32_t)write_off) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        console_write("exec failed\n");
        return 0;
    }
    if (cli_send_proc(PROC_IPC_SPAWN_PATH,
                      0,
                      ((uint32_t)bid << 12) | (path_len & 0xFFFu),
                      (int32_t)args_len,
                      0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        console_write("exec failed\n");
        return 0;
    }
    g_pending_spawn_bid = bid;
    g_pending_kind = PENDING_EXEC;
    return 1;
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
    g_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_reply_endpoint < 0) {
        cli_fail_and_stall("[cli] failed to create reply endpoint\n");
    }
    g_vt_client_endpoint = wasmos_ipc_create_endpoint();
    if (g_vt_client_endpoint >= 0) {
        g_vt_select = wasmos_ipc_select_create();
        if (g_vt_select >= 0 && wasmos_ipc_select_add(g_vt_select, g_vt_client_endpoint) != 0) {
            g_vt_select = -1;
        }
    }
    if (g_vt_client_endpoint < 0) {
        cli_fail_and_stall("[cli] failed to create vt endpoint\n");
    }
    /* The pump owns g_vt_client_endpoint only.  The PM/FS paths do their own
     * blocking select_one(g_reply_endpoint) and discard what they did not ask
     * for, so the two endpoints must stay separate.
     * TODO: collapse both onto one endpoint once the PM/FS paths go through the
     * pump; sharing before then would move the input loss into them. */
    wasmos_sys_event_loop_init(&g_loop, g_vt_client_endpoint, 0xC000);
    (void)wasmos_sys_event_register(&g_loop, VT_IPC_INPUT_NOTIFY, cli_on_input_notify, 0);
    (void)wasmos_sys_event_register(&g_loop, WASMOS_IPC_HANGUP, cli_on_hangup, 0);
    (void)wasmos_sys_event_set_default(&g_loop, cli_on_unclaimed, 0);
    g_proc_endpoint = proc_endpoint;
    /* Idle park over both endpoints.  The park keeps its timeout as a
     * liveness/foreground-refresh backstop; the pump must not be the parking
     * mechanism, because it blocks with no timeout once its queue is empty. */
    g_idle_select = wasmos_ipc_select_create();
    if (g_idle_select >= 0) {
        (void)wasmos_ipc_select_add(g_idle_select, g_reply_endpoint);
        (void)wasmos_ipc_select_add(g_idle_select, g_vt_client_endpoint);
    }
    /* The shell's slot is whatever the spawn-info names: a fixed text slot or a
     * pseudo slot the vt allocated later, so there is no upper bound. Slot 0 is
     * the GUI slot and has no text input; a shell handed it, or no slot at all,
     * runs on the system console. */
    if ((uint32_t)home_tty_arg != 0u) {
        g_home_tty = (uint32_t)home_tty_arg;
    } else {
        g_home_tty = 1;
    }
    /* READY means the shell's endpoints exist; it is sent before any peer is
     * awaited, because a spawner that waits for it (sysinit `start`) may be
     * what is about to start that peer. */
    if (wasmos_sys_intent_send(&g_loop,
                               g_proc_endpoint,
                               g_vt_client_endpoint,
                               PROC_IPC_NOTIFY_READY,
                               0,
                               0,
                               0,
                               0,
                               cli_on_ready_ack,
                               0,
                               0) != 0) {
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
    g_vt_deadline_tick =
        (uint32_t)wasmos_sched_ticks() + (CLI_PEER_AWAIT_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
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
    int32_t status = -1;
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
    return (int32_t)((uint32_t)wasmos_sched_ticks() - g_vt_deadline_tick) >= 0;
}

static int cli_peer_settled(const wasmos_future_t* future) {
    int32_t status = 0;
    uintptr_t value = 0;
    return !future || wasmos_future_poll(future, &status, &value);
}

/* Wait for the peer awaits, then finish bring-up and show the first prompt.
 * Each step dispatches what arrived (the poll parks for at most
 * CLI_PEER_WAIT_MS on an empty queue) and expires awaits past their deadline. */
static void cli_phase_await_peers_step(void) {
    if (!cli_peer_settled(g_await_fs_future) || !cli_peer_settled(g_await_devmgr_future) ||
        !cli_vt_settled()) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 4);
        wasmos_sys_svc_watch_set_expire(&g_watch_set);
        return;
    }
    if (!g_vt_watch_failed && g_vt_bound >= 0) {
        g_vt_endpoint = g_vt_bound;
        /* TODO(#139): the writer registration and the mode set below are
         * synchronous request/replies on g_vt_select; they belong on the
         * event loop as intents. */
        int rc = cli_register_vt_writer();
        if (rc == CLI_VT_PEER_GONE) {
            /* The name still names a dead vt. Forgetting it makes the watch
             * report the next binding even if the successor reuses the
             * endpoint id (wasmos_sys_svc_watch_forget). Nothing is printed
             * here: this shell's console output goes to its slot through the
             * vt that just proved dead. */
            g_vt_dead = g_vt_endpoint;
            wasmos_sys_svc_watch_forget(&g_vt_watch);
            g_vt_bound = -1;
            g_vt_endpoint = -1;
            return;
        }
        if (rc != 0) {
            console_write("[cli] vt writer register failed; serial fallback\n");
            g_vt_endpoint = -1;
            g_vt_client_endpoint = -1;
        }
    } else {
        printf("[cli] vt unavailable\n");
        g_vt_endpoint = -1;
    }
    wasmos_sys_svc_watch_stop(&g_vt_watch);
    g_loop.poll_timeout_ms = 0;
    g_fs_endpoint = cli_peer_endpoint(g_await_fs_future, "fs.vfs");
    g_devmgr_endpoint = cli_peer_endpoint(g_await_devmgr_future, "devmgr.query");
    if (g_vt_endpoint >= 0 && cli_set_vt_mode((uint32_t)VT_INPUT_MODE_RAW) != 0) {
        console_write("[cli] vt mode set failed; serial fallback\n");
        g_vt_endpoint = -1;
        g_vt_client_endpoint = -1;
    }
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

/* Block until input (a VT_IPC_INPUT_NOTIFY push) or a reply arrives on one of
 * the CLI's endpoints, or CLI_IDLE_WAIT_MS elapses.  The caller must not treat
 * this as a poll: on the normal path it parks the thread. */
/* Dispatches the pushes queued on the vt endpoint -- VT_IPC_INPUT_NOTIFY, and
 * the vt's WASMOS_IPC_HANGUP, which ends the shell. Only a vt request pumps the
 * loop otherwise, and once the vt is gone no request gets as far as the pump:
 * the hangup would stay queued, keep the idle wait from parking, and the read
 * step would spin on it. Bounded to 1 ms, because the loop's own park is
 * untimed after bring-up and an empty queue would otherwise stop the shell
 * there. */
static void cli_pump_pushes(void) {
    int32_t saved = g_loop.poll_timeout_ms;
    g_loop.poll_timeout_ms = 1;
    (void)wasmos_sys_event_loop_poll(&g_loop, 4);
    g_loop.poll_timeout_ms = saved;
}

static void cli_idle_wait(void) {
    if (g_idle_select >= 0) {
        int32_t rc = wasmos_ipc_select_wait_timeout(g_idle_select, CLI_IDLE_WAIT_MS);
        if (wasmos_sys_wait_parked(rc)) {
            cli_pump_pushes();
            return;
        }
        /* Said once, not per iteration: a wait that cannot be performed does not
         * start working again, so repeating it would be the log storm version of
         * the spin this function exists to avoid. The code is what distinguishes
         * the causes -- a set the table no longer holds (NOENT) from one owned by
         * another context (PERM) from a rejected id (INVALID) -- and without it a
         * broken wait is indistinguishable from an idle shell. */
        if (!g_idle_wait_failed) {
            g_idle_wait_failed = 1;
            printf("[cli] idle wait failed rc=%d; parking on the input endpoint\n", (int)rc);
        }
    }
    /* PARK, never yield. A failed wait returns immediately, so yielding here
     * returns to a caller that calls straight back in: that is a busy-spin at
     * full dispatch rate, and it pegs the CPU the rest of the system needs. A
     * blocking receive on the input endpoint parks the thread instead, which is
     * the worst case this path is allowed to have. */
    wasmos_ipc_message_t ignored;
    (void)wasmos_ipc_recv_message(g_vt_client_endpoint, &ignored);
}

static void cli_phase_prompt_step(void) {
    /* Always emit the prompt: console_write() routes it to the VT when the CLI
     * owns the visible TTY and to serial otherwise, so serial stays usable even
     * while the compositor owns tty0.  Foreground does NOT gate this — it only
     * governs whether keyboard input is pulled from the VT (see read step). */
    console_prompt();
    g_line_len = 0;
    g_esc_state = 0;
    cli_history_reset_nav();
    g_phase = CLI_PHASE_READ;
}

static void cli_phase_read_step(void) {
    if (g_line_len >= (int32_t)(sizeof(g_line) - 1)) {
        console_write("\n");
        g_line_len = 0;
        g_phase = CLI_PHASE_PROMPT;
        return;
    }
    int32_t have_ch = 0;
    int32_t from_vt = 0;
    char ch = '\0';
    /* The VT queue is read unconditionally: serial RX for the serial-bound slot
     * is injected by the VT no matter which slot is visible, and keyboard input
     * only reaches this slot when it is the active one -- so an unconditional
     * read yields serial always and keyboard only when focused, without the CLI
     * gating on focus itself. */
    if (g_vt_endpoint >= 0) {
        /* Push model: read on every wake (by VT_IPC_INPUT_NOTIFY or the
         * backstop), draining the queue one char per loop iteration until empty.
         * No poll backoff — a stale backoff skips the read the notify just woke
         * the CLI for, stalling input until the 1s backstop.  The pump routes the
         * notify to cli_on_input_notify rather than swallowing it in a drain
         * loop; the flag is consumed here so a push landing mid-read is not
         * mistaken for a fresh one. */
        g_input_notified = 0;
        have_ch = cli_vt_read_char(&ch);
        if (have_ch == CLI_READ_HUNG_UP) {
            /* Nothing can reach this session any more; anything it started
             * keeps running, and its output is dropped by the vt. */
            exit(0);
        }
        if (have_ch < 0) {
            /* Transient VT read error; treat as empty and retry on the next
             * wake.  All input arrives through the VT (the VT injects serial RX
             * into its serial-bound slot), so there is no separate fallback. */
            have_ch = 0;
        } else if (have_ch > 0) {
            from_vt = 1;
        }
    }
    if (!have_ch) {
        /* Nothing queued: block until the VT pushes VT_IPC_INPUT_NOTIFY. */
        cli_idle_wait();
        return;
    }
    if (from_vt) {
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
    }
    if (ch == '\r' || ch == '\n') {
        console_write("\n");
        cli_history_store_current();
        cli_history_reset_nav();
        g_phase = cli_handle_line() ? CLI_PHASE_WAIT_IPC : CLI_PHASE_PROMPT;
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
}

static void cli_phase_wait_ipc_step(void) {
    wasmos_ipc_message_t reply;
    int32_t recv_rc = wasmos_ipc_recv_message(g_reply_endpoint, &reply);
    if (recv_rc < 0) {
        cli_release_pending_spawn_bid();
        cli_fail_and_stall("[cli] ipc recv failed\n");
    }
    int32_t resp_type = reply.type;
    int32_t resp_req = reply.request_id;
    int32_t resp_status = reply.arg0;
    if (resp_req != g_pending_req) {
        cli_release_pending_spawn_bid();
        cli_fail_and_stall("[cli] ipc response mismatch\n");
    }
    if (g_pending_kind == PENDING_LS_LINK) {
        /* A link's target, arg0 bytes at the start of the listing buffer. A
         * refused READLINK prints the entry without one. */
        if (resp_type == FS_IPC_RESP && resp_status > 0 && resp_status <= g_ls_cap) {
            char chunk[65];
            console_write(" -> ");
            for (int32_t off = 0; off < resp_status;) {
                const int32_t n = (resp_status - off) < 64 ? (resp_status - off) : 64;
                if (wasmos_xfer_buffer_read(g_pending_spawn_bid, chunk, n, off) != 0) {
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
        cli_release_pending_spawn_bid();
        g_pending_req = -1;
        g_pending_kind = PENDING_NONE;
        g_phase = CLI_PHASE_PROMPT;
        return;
    }
    if (g_pending_kind == PENDING_LIST && resp_type == FS_IPC_RESP && resp_status == 0) {
        /* A chunk of the listing: arg1 bytes in the buffer, and arg3 the
         * cursor of the next chunk, 0 once there is none. Entries are
         * collected and sorted when the listing is complete. */
        const int32_t bytes = reply.arg1;
        const int32_t next = reply.arg3;
        char chunk[64];
        int read_failed = bytes < 0 || bytes > g_ls_cap;
        for (int32_t off = 0; !read_failed && off < bytes;) {
            const int32_t n =
                (bytes - off) < (int32_t)sizeof(chunk) ? (bytes - off) : (int32_t)sizeof(chunk);
            if (wasmos_xfer_buffer_read(g_pending_spawn_bid, chunk, n, off) != 0) {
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
                            (uint32_t)g_pending_spawn_bid,
                            (uint32_t)g_ls_grant) == 0) {
                return;
            }
            console_write("ls: the rest of the listing could not be asked for\n");
        }
    }
    if ((g_pending_kind == PENDING_EXEC || g_pending_kind == PENDING_SPAWN) &&
        g_pending_spawn_bid >= 0 && (resp_type == PROC_IPC_RESP || resp_type == PROC_IPC_ERROR)) {
        cli_release_pending_spawn_bid();
    }
    if (resp_type == PROC_IPC_ERROR) {
        /* PM packs the real failure rc into arg1 — surface it instead of a
         * blanket "exec failed", so a failed spawn reports why. */
        int32_t spawn_rc = reply.arg1;
        const char* reason = 0;
        switch (spawn_rc) {
        case WASMOS_ERR_PROC_SPAWN_BAD_ENDPOINT:
            reason = "bad request endpoint";
            break;
        case WASMOS_ERR_PROC_SPAWN_NO_CALLER:
            reason = "caller not found";
            break;
        case WASMOS_ERR_PROC_SPAWN_BAD_PATH:
            reason = "bad path";
            break;
        case WASMOS_ERR_PROC_SPAWN_CALLER_FSBUF:
            reason = "path too long";
            break;
        case WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG:
            reason = "args too long";
            break;
        case WASMOS_ERR_PROC_SPAWN_NO_PM_FSBUF:
            reason = "transfer buffer unavailable";
            break;
        case WASMOS_ERR_PROC_SPAWN_FS_READ:
            reason = "cannot read executable";
            break;
        case WASMOS_ERR_PROC_SPAWN_BROKER_IPC:
            reason = "broker plan IPC failed";
            break;
        case WASMOS_ERR_PROC_SPAWN_BROKER_PLAN:
            reason = "broker returned an invalid spawn plan";
            break;
        case WASMOS_ERR_PROC_SPAWN_BROKER_DEFERRED:
            reason = "broker plan validated but launch is not implemented yet";
            break;
        case WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED:
            /* Says what is known, not a guess at why. The old wording, "no free
             * slot?", named ONE of this code's several causes as though it were
             * the diagnosis: a reader who trusted it went looking at the process
             * table while the kernel was reporting 48 of 64 slots in use and no
             * exhaustion at all. The kernel reports table exhaustion itself
             * ("[process] table full"), so the shell has nothing to add. */
            reason = "the process manager could not create the process";
            break;
        case WASMOS_ERR_PROC_SPAWN_UNTRUSTED:
            reason = "signed, but no trusted key verifies the package";
            break;
        case WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL:
            /* The kernel log names the import; the package's own name is what
             * the user typed. */
            reason = "imports a host call this kernel does not provide";
            break;
        case WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE:
            /* The kernel log names the capability and why it was refused. */
            reason = "declares a capability it cannot be given here (see the kernel log)";
            break;
        case WASMOS_ERR_PROC_SPAWN_TTY_NOT_OWNED:
            reason = "pinned to a terminal slot this shell does not own";
            break;
        default:
            break;
        }
        /* A code without wording of its own here still has its generated
         * description (abi/errors.yaml), which says more than nothing. */
        console_write("exec failed: ");
        console_write(reason ? reason : wasmos_strerror(spawn_rc));
        console_write("\n");
    } else if (resp_type == FS_IPC_ERROR || (resp_type == FS_IPC_RESP && resp_status != 0)) {
        /* Say WHICH failure. The reply already carries a packed code from
         * abi/errors.yaml and wasmos_strerror decodes every one of them, so a
         * bare "fs failed" threw away the only thing that distinguishes "no such
         * file" from "the backend does not implement this" from "the volume is
         * corrupt" — and those send a reader to three different places. Unlike
         * the exec path above, this needs no per-code switch to maintain: the
         * decoder is generated from the same IDL as the codes. */
        console_write("fs failed: ");
        console_write(wasmos_strerror(resp_status));
        console_write("\n");
    } else if (resp_type != FS_IPC_RESP && resp_type != PROC_IPC_RESP) {
        cli_fail_and_stall("[cli] ipc response invalid\n");
    } else if (g_pending_kind == PENDING_EXEC && resp_type == PROC_IPC_RESP) {
        int32_t spawned_pid = resp_status;
        int32_t spawn_flags = reply.arg1;
#if WASMOS_TRACE
        (void)printf("spawned pid %u\n", (unsigned)spawned_pid);
#endif
        if (spawned_pid > 0 &&
            (spawn_flags & (WASMOS_SPAWN_FLAG_SERVICE | WASMOS_SPAWN_FLAG_DRIVER))) {
            /* Service/driver: PM already waited for NOTIFY_READY before responding.
             * Process is running in background; $? = 0 signals successful startup. */
            cli_env_set("?", "0", 0);
        } else if (spawned_pid > 0 &&
                   cli_send_proc(PROC_IPC_WAIT, (uint32_t)spawned_pid, 0, 0, 0) == 0) {
            g_pending_exec_pid = spawned_pid;
            g_pending_kind = PENDING_WAIT;
            return;
        } else {
            cli_env_set("?", "-1", 0);
        }
    } else if (g_pending_kind == PENDING_WAIT && resp_type == PROC_IPC_RESP) {
        int32_t exit_code = reply.arg1;
        char ec_buf[12];
        snprintf(ec_buf, sizeof(ec_buf), "%d", (int)exit_code);
        cli_env_set("?", ec_buf, 0);
        g_pending_exec_pid = -1;
    } else if (g_pending_kind == PENDING_SPAWN && resp_type == PROC_IPC_RESP) {
        /* detached: process started in background, $? unchanged */
        (void)resp_status;
    } else if (g_pending_kind == PENDING_CD) {
        /* fs-manager reports the physical working directory it settled on in
         * arg1 + the granted buffer. The logical one is what the shell joined,
         * now known to lead somewhere fs-manager accepted; `cd -P` shows the
         * physical one. An answer that cannot be read leaves the shell at the
         * root rather than claiming a directory fs-manager does not agree with. */
        static char physical[CLI_PATH_MAX];
        int32_t cwd_len = reply.arg1;
        if (cwd_len > 0 && cwd_len < (int32_t)sizeof(physical) && g_pending_spawn_bid >= 0 &&
            wasmos_xfer_buffer_read(g_pending_spawn_bid, physical, cwd_len, 0) == 0) {
            physical[cwd_len] = '\0';
            cli_cwd_commit(g_cd_target[0] ? g_cd_target : physical, physical);
        } else {
            set_cwd_root();
        }
    }
    if (g_pending_kind == PENDING_LIST && cli_ls_flush()) {
        return;
    }
    cli_release_pending_spawn_bid();
    g_pending_req = -1;
    g_pending_kind = PENDING_NONE;
    g_phase = CLI_PHASE_PROMPT;
}

/* Service entry point.  All four entry args are ignored: the proc endpoint and
 * the controlling TTY come from the spawn-info contract and overwrite the
 * corresponding parameters below.  Runs the phase state machine forever and
 * never returns; a fatal error parks in wasmos_sys_ipc_recv_loop instead. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    /* The spawn-info contract supplies both values; the entry args carry
     * nothing. */
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();
    int32_t home_tty_arg = wasmos_startup_tty();
    g_phase = CLI_PHASE_INIT;

    for (;;) {
        if (g_phase == CLI_PHASE_INIT) {
            cli_phase_init_step(proc_endpoint, home_tty_arg);
            continue;
        }

        if (g_phase == CLI_PHASE_AWAIT_PEERS) {
            cli_phase_await_peers_step();
            continue;
        }

        if (g_phase == CLI_PHASE_PROMPT) {
            cli_phase_prompt_step();
            continue;
        }

        if (g_phase == CLI_PHASE_READ) {
            cli_phase_read_step();
            continue;
        }

        if (g_phase == CLI_PHASE_WAIT_IPC) {
            cli_phase_wait_ipc_step();
            continue;
        }

        console_write("[cli] failed\n");
        wasmos_sys_ipc_recv_loop();
    }
}
