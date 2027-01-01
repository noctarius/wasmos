/* net_stack_fs.h - net-stack's file reads: the interfaces file and the TLS
 * CA bundle, read from fs-manager on a completion channel of net-stack's own.
 *
 * Both reads are READ_PATH requests on one channel to fs-manager
 * (docs/architecture/33-completion-ports.md, "First User: fs-manager"),
 * through the native loop-less client core (wasmos/libsys_native.h,
 * "completion channels"). The owner of a net_stack_fs_t:
 *   - watches the client's doorbell (`client.doorbell`) in its idle select
 *     set and calls net_stack_fs_poll every turn, then net_stack_fs_advance;
 *   - bounds its idle wait by net_stack_fs_next_deadline (the open's, and
 *     each loader's next step);
 *   - routes the hangups arriving on the hangup endpoint given at init to
 *     net_stack_fs_on_hangup;
 *   - answers each lookup hook call with net_stack_fs_lookup_done.
 * The channel is opened when a loader first needs it and again after it
 * closed (fs-manager ended), once nothing of the old one is outstanding. Its
 * result buffer holds the interfaces file's slice; the CA bundle is read
 * straight into the loader's own buffer, attached to the channel.
 *
 * Each loader retries a failed attempt (the file not there yet, /wasmos not
 * mounted yet, fs-manager gone) a bounded number of times, then gives up and
 * logs it. Single-threaded: every entry point runs on the owner's loop. */
#ifndef NET_STACK_FS_H
#define NET_STACK_FS_H

#include <stdint.h>

#include "net_stack_ifcfg.h"
#include "wasmos/libsys_native.h"

#define NET_STACK_IFCFG_PATH "/wasmos/system/net/interfaces"
/* Read size for the interfaces file; a larger file is truncated to this. */
#define NET_STACK_IFCFG_CAP 1024u
#define NET_STACK_IFCFG_RETRY_TICKS 25u  /* ~100 ms at 250 Hz between attempts */
#define NET_STACK_IFCFG_MAX_ATTEMPTS 50u /* bounded post-up retry, then give up */

/* TLS CA trust store. Loaded once, asynchronously, like the interfaces file.
 * The bundle is PEM (concatenated certificates); mbedTLS requires PEM input
 * to be NUL terminated and the length to include that NUL, so the loader
 * appends a NUL and hands over bytes + 1. The full Mozilla bundle is
 * ~250 KiB; the hermetic test uses a tiny self-signed CA. */
#define NET_STACK_CA_PATH "/wasmos/system/net/certificates/ca-certs.pem"
#define NET_STACK_CA_CAP (512u * 1024u) /* xfer buffer for the read (<= ~2 MiB) */
#define NET_STACK_CA_RETRY_TICKS 25u    /* ~100 ms at 250 Hz between attempts */
#define NET_STACK_CA_MAX_ATTEMPTS 50u   /* bounded retry, then give up (TLS off) */

#define NET_STACK_FS_OPEN_TIMEOUT_MS 5000
#define NET_STACK_FS_CHAN_RESULT_BYTES 4096u
#define NET_STACK_FS_CHAN_CQ_ENTRIES 4u

/* The loaders, as a set: the waiters of an open, the asker of a lookup. */
#define NET_STACK_LOADER_IFCFG 1u
#define NET_STACK_LOADER_CA 2u

/* What the loaders need from the rest of net-stack. Each runs on the owner's
 * loop; `user` is passed to each. */
typedef struct {
    /* Send a lookup of the service `name` (`name_len` bytes) for `loader`
     * (NET_STACK_LOADER_*), answered later by net_stack_fs_lookup_done with
     * the same `loader`. Returns 0 when the request went out; any other value
     * leaves no lookup pending, and the loader asks again after its retry
     * interval, at no attempt's cost. */
    int32_t (*lookup)(void* user, const char* name, uint32_t name_len, uint32_t loader);
    /* Apply the parsed interfaces file. */
    void (*apply_ifcfg)(void* user, const net_ifcfg_t* cfg);
    /* Take the CA bundle: `bytes` is a malloc'd NUL-terminated PEM, owned by
     * the callee from here on; `len` counts the trailing NUL. */
    void (*apply_ca)(void* user, uint8_t* bytes, uint32_t len);
    void* user;
} net_stack_fs_hooks_t;

/* The loaders' state, owned by net-stack for its life. Written only by this
 * module's functions; the owner reads client.doorbell, client_ready and
 * ca_loaded. */
typedef struct {
    wasmos_driver_api_t* api; /* ticks, the console, the CA buffer */
    net_stack_fs_hooks_t hooks;

    wasmos_sys_chan_client_t client;
    uint8_t client_ready; /* the core exists and its hangups reach it */
    wasmos_sys_chan_t chan;
    uint8_t chan_opening;
    /* The loaders waiting for the open in flight: the one that started it and
     * each that was due while it ran. A refused open costs each of them, and
     * no other, an attempt. */
    uint8_t open_waiters;

    /* fs-manager's endpoint, 0 until looked up and again once it ended. */
    int32_t endpoint;
    uint8_t lookup_pending;
    uint8_t lookup_stage; /* 0 = try "fs.vfs", 1 = try legacy "fs" */

    /* The interfaces file (NET_STACK_IFCFG_PATH), read when the interface
     * comes up. Strict: absence/failure leaves the interface unconfigured. */
    uint8_t ifcfg_kicked; /* link-up requested a load */
    uint8_t ifcfg_loaded; /* config applied or given up */
    uint8_t ifcfg_read_pending;
    uint32_t ifcfg_attempts;
    uint32_t ifcfg_next_tick;

    /* The CA bundle (NET_STACK_CA_PATH); it shares the endpoint the
     * interfaces loader discovers. */
    uint8_t ca_kicked; /* startup requested a load */
    uint8_t ca_loaded; /* bundle handed over or given up */
    uint8_t ca_read_pending;
    uint32_t ca_buffer_id; /* the attached read buffer, 0 when none is held */
    uint8_t* ca_buffer;
    uint32_t ca_attempts;
    uint32_t ca_next_tick;
} net_stack_fs_t;

/* Set up `fs` and its client core over `api`, whose hangups for fs-manager
 * arrive on `hangup_endpoint`. Returns 0 with client_ready set, or the core's
 * code (no doorbell): then each loader gives up at its first due turn and
 * logs it, so the interface stays unconfigured and TLS has no trust store. */
int32_t net_stack_fs_init(net_stack_fs_t* fs, wasmos_driver_api_t* api, uint32_t hangup_endpoint,
                          const net_stack_fs_hooks_t* hooks);
/* The owner cannot route the hangups to net_stack_fs_on_hangup: the core is
 * not used, as if it could not be made. */
void net_stack_fs_drop_client(net_stack_fs_t* fs);

/* Request a load of the interfaces file, unless it was loaded or given up. */
void net_stack_fs_kick_ifcfg(net_stack_fs_t* fs);
/* Forget the interfaces file's load: the next kick reads it again. */
void net_stack_fs_reset_ifcfg(net_stack_fs_t* fs);
/* Request the CA bundle's load. */
void net_stack_fs_kick_ca(net_stack_fs_t* fs);

/* The channel's turn: take its doorbell, settle its open and its
 * completions, expire its deadlines. */
void net_stack_fs_poll(net_stack_fs_t* fs);
/* The loaders' turn: each due loader takes its next step (a lookup, an open,
 * a read). */
void net_stack_fs_advance(net_stack_fs_t* fs);
/* The earliest tick at which net_stack_fs_poll or net_stack_fs_advance has
 * timed work: the channel's deadlines (an open, a close), and each loader's
 * next step -- its retry tick while it backs off, or now when it is due. A
 * loader waiting for a lookup reply or for the channel names none: a message
 * or the doorbell ends that wait. Returns 1 with the tick in *tick, else 0. */
int net_stack_fs_next_deadline(net_stack_fs_t* fs, uint32_t* tick);

/* A WASMOS_IPC_HANGUP from the hangup endpoint. */
void net_stack_fs_on_hangup(net_stack_fs_t* fs, const nd_ipc_message_t* msg);
/* The answer to the lookup hook's call for `loader`: `found` with fs-manager's
 * `endpoint`, or not. */
void net_stack_fs_lookup_done(net_stack_fs_t* fs, uint32_t loader, int found, uint32_t endpoint);

#endif /* NET_STACK_FS_H */
