/* sysfs_probe - the test-only sysfs owner (docs/architecture/40-sysfs.md).
 *
 * It registers the service name "sysfs.test", which sysfs's entitlement table
 * gives /sys/test, and registers this tree there:
 *
 *   test/            DIR
 *     hello          LEAF  "hello from sysfs-probe"
 *     renders        LEAF  how many renders this probe has answered, counted
 *                          when this one is rendered: a value is asked for at
 *                          every open, never cached
 *     gone           LEAF  answered NODE_GONE, as an owner answers a token it
 *                          no longer knows
 *     slow           LEAF  never answered, so an open meets the owner deadline
 *     drop           LEAF  rendered "dropped hello", and unregisters hello
 *     version        LINK  -> /sys/version
 *     items/         LISTED_DIR, its children named on demand:
 *       a b c        LEAF  "item <name>"
 *       up           LINK  -> /sys/test/hello
 *     echo           STREAM served here (40-sysfs.md, "Owner Streams"): a
 *                          WRITE queues its bytes, a READ takes what is
 *                          queued and, while nothing is, waits for the next
 *                          WRITE; each descriptor may have one READ waiting,
 *                          and a WRITE answers the one waiting longest; a
 *                          CLOSE drops its descriptor's READ still waiting
 *     echo_opener    LEAF  the context that last opened echo, as sysfs named it
 *     echo_open      LEAF  how many echo descriptors are open: an OPEN counts
 *                          one, its CLOSE takes it back
 *
 * It also asks for units/sysfs-probe, which the table gives the supervisor,
 * and logs the refusal. It finds sysfs through the "sysfs" class: it
 * subscribes first and enumerates second, and registers its whole tree again
 * whenever a provider is added, which is the replay after a sysfs restart.
 *
 * Nothing here waits for an answer: every request is sent and its answer
 * handled when the loop receives it. Log lines go to the kernel log,
 * "[sysfs-probe] ...". */
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* Tokens are 64-bit and the owner's own: the directory and hello carry high
 * bits so a token that loses its upper word on the way is noticed. */
#define TOK_TEST 0x0000010000000001ull
#define TOK_HELLO 0x0000010000000002ull
#define TOK_RENDERS 3ull
#define TOK_GONE 4ull
#define TOK_ITEMS 5ull
#define TOK_SLOW 6ull
#define TOK_VERSION 7ull
#define TOK_DROP 8ull
#define TOK_UNITS 9ull
#define TOK_ECHO 10ull
#define TOK_ECHO_OPENER 11ull
#define TOK_ECHO_OPEN 12ull
#define TOK_ITEM_BASE 0x100ull
/* Bytes echo holds between a WRITE and the READ that takes them. */
#define ECHO_CAP 256u

/* Request ids of what this probe sends. */
#define RID_NAME 1
#define RID_SUBSCRIBE 2
#define RID_LOOKUP 3
#define RID_TREE 4
#define RID_UNITS 5
#define RID_UNREGISTER 6

typedef struct {
    const char* name;
    uint8_t kind;
    const char* target;
} probe_item_t;

static const probe_item_t k_items[] = {
    {"a", SYSFS_NODE_LEAF, 0},
    {"b", SYSFS_NODE_LEAF, 0},
    {"c", SYSFS_NODE_LEAF, 0},
    {"up", SYSFS_NODE_LINK, "/sys/test/hello"},
};
#define ITEM_COUNT ((uint32_t)(sizeof(k_items) / sizeof(k_items[0])))

static int32_t g_ep = -1;
static int32_t g_proc_ep = -1;
static int32_t g_sysfs_ep = -1;
static uint32_t g_renders;
/* Buffers staged for a request in flight, released when its answer arrives. */
static int32_t g_name_bid = -1;
static int32_t g_subscribe_bid = -1;
static int32_t g_lookup_bid = -1;
static int32_t g_tree_bid = -1;
static int32_t g_units_bid = -1;
static uint8_t g_scratch[1024];
/* A sysfs appeared while the tree was still being registered: register it
 * again once both answers are in, since each request's buffer stays lent to
 * sysfs until its answer arrives. */
static int g_register_again;

/* echo: the queued bytes, the opener sysfs last named, the descriptors open,
 * and the one READ waiting while the queue is empty -- its stream, its
 * request id and source, and where its bytes go. One waiting READ is enough
 * for the test; a second is refused. */
static uint8_t g_echo[ECHO_CAP];
static uint32_t g_echo_len;
static uint32_t g_echo_opener;
static uint32_t g_echo_open;
/* A READ on echo waiting for a WRITE: at most one per descriptor (sysfs
 * refuses a second READ on a stream with one in flight), oldest first. */
typedef struct echo_wait {
    struct echo_wait* next;
    uint32_t stream;
    wasmos_ipc_message_t msg;
    int32_t buffer;
    uint32_t len;
} echo_wait_t;
static echo_wait_t* g_echo_waits;

static void probe_log(const char* what) {
    char line[128];
    (void)snprintf(line, sizeof(line), "[sysfs-probe] %s\n", what);
    (void)wasmos_console_write(addr_cast(int32_t, line), (int32_t)strlen(line));
}

static void probe_release(int32_t* bid) {
    if (*bid >= 0) {
        (void)wasmos_xfer_buffer_release(*bid);
        *bid = -1;
    }
}

/* Append one entry (wasmos_sysfs_entry_t, name, target) at `at` in `out`.
 * Returns the offset after it, or 0 when it does not fit `cap`. */
static uint32_t put_entry(uint8_t* out, uint32_t at, uint32_t cap, uint64_t parent, uint64_t token,
                          uint8_t kind, const char* name, const char* target) {
    wasmos_sysfs_entry_t e;
    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t target_len = target ? (uint32_t)strlen(target) : 0u;
    uint32_t need = (uint32_t)sizeof(e) + name_len + target_len;
    if (need > cap - at) {
        return 0;
    }
    memset(&e, 0, sizeof(e));
    e.parent_token = parent;
    e.token = token;
    e.kind = kind;
    e.name_len = (uint16_t)name_len;
    e.target_len = (uint16_t)target_len;
    memcpy(out + at, &e, sizeof(e));
    /* Name and target are counted by name_len and target_len and carry no
     * terminator (wasmos_sysfs_entry_t). */
    memcpy(out + at + sizeof(e), name, name_len); // NOLINT(bugprone-not-null-terminated-result)
    if (target_len) {
        memcpy(out + at + sizeof(e) + name_len, // NOLINT(bugprone-not-null-terminated-result)
               target,
               target_len);
    }
    return at + need;
}

/* Stage a registration descriptor of `count` entries built in g_scratch,
 * lend it READ to sysfs and send it. The buffer is held in *bid until the
 * answer arrives. */
static void send_register(uint32_t len, uint32_t count, int32_t* bid, int32_t request_id) {
    wasmos_sysfs_register_header_t head = {WASMOS_SYSFS_REGISTER_VERSION, count};
    memcpy(g_scratch, &head, sizeof(head));
    probe_release(bid);
    *bid = wasmos_xfer_buffer_acquire((int32_t)len);
    if (*bid < 0 || wasmos_xfer_buffer_write(*bid, g_scratch, (int32_t)len, 0) != 0 ||
        wasmos_xfer_buffer_borrow(g_sysfs_ep, *bid, WASMOS_BUFFER_GRANT_READ) < 0 ||
        wasmos_ipc_send(
            g_sysfs_ep, g_ep, SYSFS_REGISTER_REQ, request_id, *bid, 0, (int32_t)len, 0) != 0) {
        probe_log("register could not be sent");
        probe_release(bid);
    }
}

/* Register the whole tree, and ask for a subtree this probe is not entitled
 * to. Called once sysfs is known, and again for every sysfs that appears;
 * while an earlier registration is unanswered it is deferred until it is. */
static void register_tree(void) {
    if (g_tree_bid >= 0 || g_units_bid >= 0) {
        g_register_again = 1;
        return;
    }
    const uint32_t cap = (uint32_t)sizeof(g_scratch);
    uint32_t at = (uint32_t)sizeof(wasmos_sysfs_register_header_t);
    at = put_entry(g_scratch, at, cap, 0, TOK_TEST, SYSFS_NODE_DIR, "test", 0);
    at = put_entry(g_scratch, at, cap, TOK_TEST, TOK_HELLO, SYSFS_NODE_LEAF, "hello", 0);
    at = put_entry(g_scratch, at, cap, TOK_TEST, TOK_RENDERS, SYSFS_NODE_LEAF, "renders", 0);
    at = put_entry(g_scratch, at, cap, TOK_TEST, TOK_GONE, SYSFS_NODE_LEAF, "gone", 0);
    at = put_entry(g_scratch, at, cap, TOK_TEST, TOK_SLOW, SYSFS_NODE_LEAF, "slow", 0);
    at = put_entry(g_scratch, at, cap, TOK_TEST, TOK_DROP, SYSFS_NODE_LEAF, "drop", 0);
    at = put_entry(
        g_scratch, at, cap, TOK_TEST, TOK_VERSION, SYSFS_NODE_LINK, "version", "/sys/version");
    at = put_entry(g_scratch, at, cap, 0, TOK_ITEMS, SYSFS_NODE_LISTED_DIR, "test/items", 0);
    at = put_entry(g_scratch, at, cap, TOK_TEST, TOK_ECHO, SYSFS_NODE_STREAM, "echo", 0);
    at =
        put_entry(g_scratch, at, cap, TOK_TEST, TOK_ECHO_OPENER, SYSFS_NODE_LEAF, "echo_opener", 0);
    at = put_entry(g_scratch, at, cap, TOK_TEST, TOK_ECHO_OPEN, SYSFS_NODE_LEAF, "echo_open", 0);
    send_register(at, 11u, &g_tree_bid, RID_TREE);

    at = (uint32_t)sizeof(wasmos_sysfs_register_header_t);
    at = put_entry(g_scratch, at, cap, 0, TOK_UNITS, SYSFS_NODE_DIR, "units", 0);
    send_register(at, 1u, &g_units_bid, RID_UNITS);
}

static void answer(const wasmos_ipc_message_t* msg, int32_t code, int32_t a1, int32_t a2,
                   int32_t a3) {
    int32_t type = code < 0 ? SYSFS_IPC_ERROR : SYSFS_IPC_RESP;
    (void)wasmos_ipc_send(msg->source, g_ep, type, msg->request_id, code, a1, a2, a3);
}

/* The item named `name`, or -1. */
static int32_t item_index(const char* name, uint32_t len) {
    for (uint32_t i = 0; i < ITEM_COUNT; ++i) {
        if (strlen(k_items[i].name) == len && memcmp(k_items[i].name, name, len) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* SYSFS_RENDER_REQ, SYSFS_LIST_REQ, SYSFS_LOOKUP_REQ: the request record at
 * offset 0 of the buffer sysfs lent (arg0), the answer into its out region. */
static void serve(const wasmos_ipc_message_t* msg) {
    wasmos_sysfs_request_t req;
    int32_t bid = msg->arg0;
    char text[64];
    if (wasmos_xfer_buffer_read(bid, &req, (int32_t)sizeof(req), 0) != 0 ||
        req.version != WASMOS_SYSFS_REQUEST_VERSION) {
        answer(msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
        return;
    }
    /* Entries are built in g_scratch before they are written out, so no
     * answer is larger than it, whatever room sysfs offers. */
    if (req.out_cap > sizeof(g_scratch)) {
        req.out_cap = (uint32_t)sizeof(g_scratch);
    }
    if (msg->type == SYSFS_RENDER_REQ) {
        g_renders++;
        if (req.token == TOK_SLOW) {
            return;
        }
        if (req.token == TOK_HELLO) {
            (void)snprintf(text, sizeof(text), "hello from sysfs-probe\n");
        } else if (req.token == TOK_RENDERS) {
            (void)snprintf(text, sizeof(text), "%u\n", (unsigned)g_renders);
        } else if (req.token == TOK_ECHO_OPENER) {
            (void)snprintf(text, sizeof(text), "%u\n", (unsigned)g_echo_opener);
        } else if (req.token == TOK_ECHO_OPEN) {
            (void)snprintf(text, sizeof(text), "%u\n", (unsigned)g_echo_open);
        } else if (req.token == TOK_DROP) {
            (void)snprintf(text, sizeof(text), "dropped hello\n");
            (void)wasmos_ipc_send(g_sysfs_ep,
                                  g_ep,
                                  SYSFS_UNREGISTER_REQ,
                                  RID_UNREGISTER,
                                  (int32_t)(uint32_t)TOK_HELLO,
                                  (int32_t)(uint32_t)(TOK_HELLO >> 32),
                                  0,
                                  0);
        } else if (req.token >= TOK_ITEM_BASE && req.token < TOK_ITEM_BASE + ITEM_COUNT) {
            (void)snprintf(
                text, sizeof(text), "item %s\n", k_items[req.token - TOK_ITEM_BASE].name);
        } else {
            answer(msg, WASMOS_ERR_SYSFS_NODE_GONE, 0, 0, 0);
            return;
        }
        uint32_t len = (uint32_t)strlen(text);
        if (len > req.out_cap ||
            wasmos_xfer_buffer_write(bid, text, (int32_t)len, (int32_t)req.out_offset) != 0) {
            answer(msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
            return;
        }
        answer(msg, 0, (int32_t)len, 0, 0);
        return;
    }
    if (req.token != TOK_ITEMS) {
        answer(msg, WASMOS_ERR_SYSFS_NODE_GONE, 0, 0, 0);
        return;
    }
    if (msg->type == SYSFS_LIST_REQ) {
        uint32_t at = 0;
        uint32_t i = req.cursor;
        for (; i < ITEM_COUNT; ++i) {
            uint32_t next = put_entry(g_scratch,
                                      at,
                                      req.out_cap,
                                      TOK_ITEMS,
                                      TOK_ITEM_BASE + i,
                                      k_items[i].kind,
                                      k_items[i].name,
                                      k_items[i].target);
            if (next == 0) {
                break;
            }
            at = next;
        }
        if (at != 0 &&
            wasmos_xfer_buffer_write(bid, g_scratch, (int32_t)at, (int32_t)req.out_offset) != 0) {
            answer(msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
            return;
        }
        answer(msg, 0, (int32_t)at, (int32_t)(i - req.cursor), i < ITEM_COUNT ? (int32_t)i : 0);
        return;
    }
    /* SYSFS_LOOKUP_REQ: the name follows the request record. */
    char name[32];
    if (req.name_len == 0 || req.name_len >= sizeof(name) ||
        wasmos_xfer_buffer_read(bid, name, req.name_len, (int32_t)sizeof(req)) != 0) {
        answer(msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
        return;
    }
    int32_t i = item_index(name, req.name_len);
    if (i < 0) {
        answer(msg, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0);
        return;
    }
    uint32_t at = put_entry(g_scratch,
                            0,
                            req.out_cap,
                            TOK_ITEMS,
                            TOK_ITEM_BASE + (uint32_t)i,
                            k_items[i].kind,
                            k_items[i].name,
                            k_items[i].target);
    if (at == 0 ||
        wasmos_xfer_buffer_write(bid, g_scratch, (int32_t)at, (int32_t)req.out_offset) != 0) {
        answer(msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
        return;
    }
    answer(msg, 0, (int32_t)at, 0, 0);
}

/* Give `msg`'s READ what echo holds, up to `len` bytes into `buffer`, and
 * answer it with the count. */
static void echo_take(const wasmos_ipc_message_t* msg, int32_t buffer, uint32_t len) {
    uint32_t n = g_echo_len < len ? g_echo_len : len;
    if (wasmos_xfer_buffer_write(buffer, g_echo, (int32_t)n, 0) != 0) {
        answer(msg, WASMOS_ERR_FS_BUFFER, 0, 0, 0);
        return;
    }
    memmove(g_echo, g_echo + n, g_echo_len - n);
    g_echo_len -= n;
    answer(msg, 0, (int32_t)n, 0, 0);
}

/* Forget the READ waiting on `stream`, if any, unanswered. */
static void echo_wait_drop(uint32_t stream) {
    for (echo_wait_t** w = &g_echo_waits; *w; w = &(*w)->next) {
        if ((*w)->stream == stream) {
            echo_wait_t* gone = *w;
            *w = gone->next;
            free(gone);
            return;
        }
    }
}

/* Forget every waiting READ: the sysfs that sent them is gone. */
static void echo_wait_clear(void) {
    while (g_echo_waits) {
        echo_wait_t* gone = g_echo_waits;
        g_echo_waits = gone->next;
        free(gone);
    }
}

/* SYSFS_STREAM_*_REQ for echo: the request record at offset 0 of the buffer
 * sysfs lent (arg0). A READ or WRITE moves its bytes at offset 0 of the
 * reader's buffer, which sysfs reborrowed to this probe for the request. */
static void serve_stream(const wasmos_ipc_message_t* msg) {
    wasmos_sysfs_stream_request_t req;
    if (wasmos_xfer_buffer_read(msg->arg0, &req, (int32_t)sizeof(req), 0) != 0 ||
        req.version != WASMOS_SYSFS_STREAM_REQUEST_VERSION) {
        answer(msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
        return;
    }
    if (req.token != TOK_ECHO) {
        answer(msg, WASMOS_ERR_SYSFS_NODE_GONE, 0, 0, 0);
        return;
    }
    switch (msg->type) {
    case SYSFS_STREAM_OPEN_REQ:
        g_echo_opener = req.opener_context;
        g_echo_open++;
        answer(msg, 0, 0, 0, 0);
        return;
    case SYSFS_STREAM_CLOSE_REQ:
        if (g_echo_open > 0) {
            g_echo_open--;
        }
        /* The descriptor is gone, and so is whoever waited on it: its READ is
         * dropped unanswered. */
        echo_wait_drop(req.stream);
        answer(msg, 0, 0, 0, 0);
        return;
    case SYSFS_STREAM_WRITE_REQ: {
        uint32_t n = req.len;
        if (n > ECHO_CAP - g_echo_len) {
            n = ECHO_CAP - g_echo_len;
        }
        if (wasmos_xfer_buffer_read(req.data_buffer, g_echo + g_echo_len, (int32_t)n, 0) != 0) {
            answer(msg, WASMOS_ERR_FS_BUFFER, 0, 0, 0);
            return;
        }
        g_echo_len += n;
        answer(msg, 0, (int32_t)n, 0, 0);
        if (g_echo_waits && g_echo_len > 0) {
            echo_wait_t* w = g_echo_waits;
            g_echo_waits = w->next;
            echo_take(&w->msg, w->buffer, w->len);
            free(w);
        }
        return;
    }
    case SYSFS_STREAM_READ_REQ:
        if (g_echo_len > 0) {
            echo_take(msg, req.data_buffer, req.len);
            return;
        }
        /* Nothing queued: the READ waits for the next WRITE, with no
         * deadline, behind the READs already waiting. */
        {
            echo_wait_t* w = calloc(1, sizeof(*w));
            if (!w) {
                answer(msg, WASMOS_NOMEM, 0, 0, 0);
                return;
            }
            w->stream = req.stream;
            w->msg = *msg;
            w->buffer = req.data_buffer;
            w->len = req.len;
            echo_wait_t** tail = &g_echo_waits;
            while (*tail) {
                tail = &(*tail)->next;
            }
            *tail = w;
        }
        return;
    default:
        answer(msg, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
        return;
    }
}

/* The class name "sysfs" as the registry reads it: a NUL-padded
 * WASMOS_SVC_CLASS_MAX field, staged in a buffer this probe owns and held in
 * *bid until the answer arrives. The process manager is the kernel and reads
 * it without a grant. Returns the buffer, or -1. */
static int32_t stage_class_name(int32_t* bid) {
    char cn[WASMOS_SVC_CLASS_MAX];
    memset(cn, 0, sizeof(cn));
    (void)snprintf(cn, sizeof(cn), "sysfs");
    *bid = wasmos_xfer_stage(cn, (int32_t)sizeof(cn));
    return *bid;
}

static void on_registry(const wasmos_ipc_message_t* msg) {
    char line[96];
    if (msg->request_id == RID_NAME) {
        probe_release(&g_name_bid);
        if (msg->type != SVC_IPC_REGISTER_RESP) {
            probe_log("name registration refused");
            return;
        }
        /* Subscribe first, enumerate second: a sysfs that registers between the
         * two is then still seen. */
        if (stage_class_name(&g_subscribe_bid) < 0 || wasmos_ipc_send(g_proc_ep,
                                                                      g_ep,
                                                                      SVC_IPC_SUBSCRIBE_CLASS_REQ,
                                                                      RID_SUBSCRIBE,
                                                                      g_ep,
                                                                      g_subscribe_bid,
                                                                      0,
                                                                      0) != 0) {
            probe_log("subscribe could not be sent");
            probe_release(&g_subscribe_bid);
        }
        return;
    }
    if (msg->request_id == RID_SUBSCRIBE) {
        probe_release(&g_subscribe_bid);
        if (msg->type != SVC_IPC_SUBSCRIBE_CLASS_RESP) {
            probe_log("subscribe refused");
            return;
        }
        /* One entry: one sysfs serves the system. */
        if (stage_class_name(&g_lookup_bid) < 0 ||
            wasmos_ipc_send(
                g_proc_ep, g_ep, SVC_IPC_LOOKUP_CLASS_REQ, RID_LOOKUP, g_lookup_bid, 1, 0, 0) !=
                0) {
            probe_log("class lookup could not be sent");
            probe_release(&g_lookup_bid);
        }
        return;
    }
    if (msg->request_id == RID_LOOKUP) {
        svc_class_entry_t entry;
        if (msg->type == SVC_IPC_LOOKUP_CLASS_RESP && msg->arg0 > 0 && g_sysfs_ep < 0 &&
            wasmos_xfer_buffer_read(g_lookup_bid, &entry, (int32_t)sizeof(entry), 0) == 0) {
            g_sysfs_ep = (int32_t)entry.endpoint;
            (void)snprintf(line, sizeof(line), "sysfs found at endpoint %d", (int)g_sysfs_ep);
            probe_log(line);
            register_tree();
        }
        probe_release(&g_lookup_bid);
    }
}

static void on_sysfs_answer(const wasmos_ipc_message_t* msg) {
    char line[96];
    const char* what = msg->request_id == RID_TREE    ? "tree"
                       : msg->request_id == RID_UNITS ? "units"
                                                      : "unregister hello";
    if (msg->request_id == RID_TREE) {
        probe_release(&g_tree_bid);
    } else if (msg->request_id == RID_UNITS) {
        probe_release(&g_units_bid);
    }
    if (msg->type == SYSFS_IPC_RESP) {
        (void)snprintf(line, sizeof(line), "%s ok %d", what, (int)msg->arg1);
    } else {
        (void)snprintf(line,
                       sizeof(line),
                       "%s refused %s at %d",
                       what,
                       wasmos_error_code_name((wasmos_error_code_t)msg->arg0),
                       (int)msg->arg1);
    }
    probe_log(line);
    if (g_register_again && g_tree_bid < 0 && g_units_bid < 0 && g_sysfs_ep >= 0) {
        g_register_again = 0;
        register_tree();
    }
}

int main(void) {
    svc_register_desc_t desc;
    g_proc_ep = wasmos_startup_proc_endpoint();
    g_ep = wasmos_ipc_create_endpoint();
    if (g_proc_ep < 0 || g_ep < 0) {
        probe_log("no endpoint");
        return 1;
    }
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_ep;
    (void)snprintf(desc.name, sizeof(desc.name), "sysfs.test");
    g_name_bid = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_name_bid < 0 || wasmos_ipc_send(g_proc_ep,
                                          g_ep,
                                          SVC_IPC_REGISTER_DESC_REQ,
                                          RID_NAME,
                                          0,
                                          (int32_t)sizeof(desc),
                                          g_name_bid,
                                          0) != 0) {
        probe_log("name registration could not be sent");
        return 1;
    }
    (void)wasmos_ipc_send(g_proc_ep, g_ep, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, 0);
    probe_log("up");

    for (;;) {
        wasmos_ipc_message_t msg;
        if (wasmos_ipc_recv_message(g_ep, &msg) < 0) {
            continue;
        }
        switch (msg.type) {
        case SYSFS_RENDER_REQ:
        case SYSFS_LIST_REQ:
        case SYSFS_LOOKUP_REQ:
            serve(&msg);
            break;
        case SYSFS_STREAM_OPEN_REQ:
        case SYSFS_STREAM_READ_REQ:
        case SYSFS_STREAM_WRITE_REQ:
        case SYSFS_STREAM_CLOSE_REQ:
            serve_stream(&msg);
            break;
        case SYSFS_IPC_RESP:
        case SYSFS_IPC_ERROR:
            on_sysfs_answer(&msg);
            break;
        case SVC_IPC_CLASS_EVENT:
            /* A sysfs appeared: it starts empty, so register everything again. */
            if (msg.arg0 == SVC_CLASS_EVENT_ADD) {
                /* A new sysfs holds no descriptor of echo: none is open and no
                 * READ waits. */
                g_echo_open = 0;
                echo_wait_clear();
                g_sysfs_ep = msg.arg2;
                probe_log("sysfs added; registering again");
                register_tree();
            } else if (msg.arg0 == SVC_CLASS_EVENT_REMOVE && msg.arg2 == g_sysfs_ep) {
                /* What was lent to it is answered by no one now. */
                probe_release(&g_tree_bid);
                probe_release(&g_units_bid);
                g_sysfs_ep = -1;
                probe_log("sysfs removed");
            }
            break;
        default:
            on_registry(&msg);
            break;
        }
    }
}
