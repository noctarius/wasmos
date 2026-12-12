/* spawn_info.c - process startup contract accessors.
 *
 * Every process (both wasmos_main apps and initialize-entry services/drivers)
 * receives a spawn-info buffer from PM (see wasmos_spawn_info.h): a
 * wasmos_spawn_info_t header followed by the argument list -- each argument
 * followed by a NUL, args_len counting every byte. These accessors fetch
 * the buffer_id via the wasmos_spawn_info_buffer() hostcall and read the header
 * + args once, lazily, so they work regardless of which entry symbol the
 * component exports. This lives in the always-linked libc core (NOT startup.c,
 * which is only linked into wasmos_main apps). */
#include "wasmos/startup.h"
#include "wasmos/api.h"
#include "wasmos_spawn_info.h"

#include <stdint.h>

#define WASMOS_STARTUP_ARGS_MAX 256u

static wasmos_spawn_info_t g_spawn_info;
/* The first WASMOS_STARTUP_ARGS_MAX bytes of the argument list; g_spawn_len
 * of them are held. A list longer than that is cut, and its last held
 * argument has no NUL: argv and the joined text both leave it out. */
static char g_spawn_args[WASMOS_STARTUP_ARGS_MAX];
static uint32_t g_spawn_len;
static int g_spawn_loaded;
/* argv[0], the empty program-name slot. */
static char g_program_slot[1];

/* Zero the whole record. A partial reset is not enough: the accessors below read
 * proc_endpoint/tty/module_* unconditionally, so any field left holding buffer
 * bytes is returned to the caller as a startup value. */
static void wasmos_spawn_info_clear(void) {
    uint8_t* p = ptr_cast(uint8_t, &g_spawn_info);
    uint32_t i;
    for (i = 0; i < (uint32_t)sizeof(g_spawn_info); ++i) {
        p[i] = 0u;
    }
}

/* Read this process's spawn-info header + args blob into static storage, once.
 * Lazy + idempotent: works for main-entry apps and initialize-entry
 * services/drivers alike. Leaves the record all-zero when no buffer is
 * available or the header does not carry WASMOS_SPAWN_INFO_MAGIC, so every
 * accessor reports 0 rather than whatever the buffer held. */
static void wasmos_startup_load(void) {
    int32_t bid;
    uint32_t n = 0;

    if (g_spawn_loaded) {
        return;
    }
    g_spawn_loaded = 1;
    bid = wasmos_spawn_info_buffer();
    wasmos_spawn_info_clear();
    g_spawn_len = 0u;
    if (bid <= 0) {
        return;
    }
    if (wasmos_xfer_buffer_read(bid, &g_spawn_info, (int32_t)sizeof(g_spawn_info), 0) != 0 ||
        g_spawn_info.magic != WASMOS_SPAWN_INFO_MAGIC) {
        wasmos_spawn_info_clear();
        return;
    }
    n = g_spawn_info.args_len;
    if (n > WASMOS_STARTUP_ARGS_MAX) {
        n = WASMOS_STARTUP_ARGS_MAX;
    }
    if (n > 0u && wasmos_xfer_buffer_read(
                      bid, g_spawn_args, (int32_t)n, (int32_t)g_spawn_info.args_off) != 0) {
        n = 0u;
    }
    g_spawn_len = n;
}

/* The bytes of `list[0..len)` that hold whole arguments: up to and including
 * the last NUL. What follows it is an argument that was cut. */
static uint32_t wasmos_startup_whole(const char* list, uint32_t len) {
    while (len > 0u && list[len - 1u] != '\0') {
        --len;
    }
    return len;
}

int32_t wasmos_startup_arg(uint32_t index) {
    wasmos_startup_load();
    if (index == 0u) {
        return (int32_t)g_spawn_info.proc_endpoint;
    }
    return 0;
}

int32_t wasmos_startup_proc_endpoint(void) {
    wasmos_startup_load();
    return (int32_t)g_spawn_info.proc_endpoint;
}

int32_t wasmos_startup_tty(void) {
    wasmos_startup_load();
    return (int32_t)g_spawn_info.tty;
}

uint32_t wasmos_startup_module_count(void) {
    wasmos_startup_load();
    return g_spawn_info.module_count;
}

uint32_t wasmos_startup_module_index(void) {
    wasmos_startup_load();
    return g_spawn_info.module_index;
}

uint32_t wasmos_startup_args(char* dst, uint32_t cap) {
    uint32_t len;
    uint32_t i;
    uint32_t n = 0u;
    wasmos_startup_load();
    if (!dst || cap == 0u) {
        return 0u;
    }
    len = wasmos_startup_whole(g_spawn_args, g_spawn_len);
    /* Each argument's NUL becomes the space before the next one; the last
     * argument's is the text's end. */
    for (i = 0u; i < len && n < cap - 1u; ++i) {
        if (g_spawn_args[i] != '\0') {
            dst[n++] = g_spawn_args[i];
        } else if (i + 1u < len) {
            dst[n++] = ' ';
        }
    }
    dst[n] = '\0';
    return n;
}

/* Build an argv array from this process's argument list.
 *
 * The list holds what followed the command name, never the name itself (see
 * wasmos_spawn_info.h), so argv[0] is an empty program-name slot and argv[1]
 * is the first argument. The slot exists because every C program expects it:
 * without it each argument would appear one index lower than the language says.
 * TODO: wasmos_spawn_info_t carries no program name, so argv[0] cannot be one.
 * Appending a name field (the .wap package name PM already parsed) is the fix,
 * and until then a program that prints argv[0] prints nothing.
 *
 * An argument is every byte up to its NUL -- spaces, tabs and empty arguments
 * included; nothing here splits text. `buf` receives the list and must stay
 * live for as long as argv is used; `buf_cap` and `argv_max` both bound the
 * result, and argv_max counts the program slot and the NULL terminator. An
 * argument the buffer cannot hold WHOLE is dropped rather than truncated: a
 * silently shortened path or number is a failure nothing downstream can
 * detect, while one fewer argument is visible in argc.
 *
 * Returns argc (>= 1 on success), and 0 without touching anything when buf or
 * argv is NULL, buf_cap is 0, or argv_max leaves no room for the slot and the
 * terminator. argv[argc] is always set to NULL. */
int wasmos_startup_argv(char* buf, uint32_t buf_cap, char** argv, uint32_t argv_max) {
    uint32_t len;
    uint32_t i;
    uint32_t start = 0u;
    int argc = 1;

    if (!buf || !argv || buf_cap == 0u || argv_max < 2u) {
        return 0;
    }
    wasmos_startup_load();
    len = g_spawn_len < buf_cap ? g_spawn_len : buf_cap;
    len = wasmos_startup_whole(g_spawn_args, len);
    for (i = 0u; i < len; ++i) {
        buf[i] = g_spawn_args[i];
    }
    argv[0] = g_program_slot;
    for (i = 0u; i < len && (uint32_t)argc + 1u < argv_max; ++i) {
        if (buf[i] == '\0') {
            argv[argc++] = &buf[start];
            start = i + 1u;
        }
    }
    argv[argc] = 0;
    return argc;
}

/* Drop the one-shot cache so a host unit test can serve a second spawn-info blob
 * through the stubbed hostcalls. Not part of the guest API: nothing in a running
 * process may re-read its startup contract, which is fixed at spawn. */
void wasmos_startup_reset_for_test(void) {
    g_spawn_loaded = 0;
}
