/* process_manager_sysfs.c - the process manager as a sysfs owner
 * (docs/architecture/40-sysfs.md).
 *
 * The PM holds three subtrees of /sys, each a LISTED_DIR it names on demand
 * from its own tables rather than registering member by member:
 *   services/<name>/{pid,endpoint,classes}   the live entries of the name table
 *   class/<class>/<instance>                 a LINK to ../../services/<name>
 *   proc/<pid>/{name,state,runtime,memory,ipc,ring,host}  the process table
 * A service name outlives its owner in the name table (pm_service_set), so
 * services/ lists only the entries whose owner is alive, and a listing is
 * always the tables as they are when it is asked.
 *
 * sysfs is found through the `sysfs` service class, which the PM itself keeps:
 * it subscribes its owner endpoint and reads the providers already there. Each
 * sysfs that appears gets one SYSFS_REGISTER_REQ for the three directories, in
 * a transfer buffer the PM owns and lends sysfs READ for the request's
 * lifetime. Nothing here waits: the answer, sysfs's requests and the class
 * events all arrive on the owner endpoint, which is in the select set the PM's
 * loop parks on and is drained by pm_sysfs_poll every turn.
 *
 * Entitlement: sysfs grants these three paths to the context of the PM's
 * endpoint (fs_sysfs_store.zig's table) and requires sysfs.register of the
 * sender, which pm_sysfs_init grants the PM's context. */

#include "capability.h"
#include "klog.h"
#include "physmap.h"
#include "pm_sysfs_format.h"
#include "process_manager_internal.h"
#include "service_class_registry.h"
#include "string.h"

/* Bytes of the PM's registration buffer: one header and three entries. */
#define PMSYS_REGISTER_BYTES 4096u
/* Request ids of the PM's registrations: from here up, apart from the ids the
 * PM's other requests use. */
#define PMSYS_REQUEST_ID_BASE 0x30000000u
/* Longest escaped service name: every byte of a WASMOS_SVC_NAME_MAX name
 * written as three. */
#define PMSYS_NAME_MAX (3u * (WASMOS_SVC_NAME_MAX - 1u) + 1u)
/* Longest LINK target: "../../services/" and an escaped name. */
#define PMSYS_TARGET_MAX (15u + PMSYS_NAME_MAX)
/* Largest value text: the classes of a service or the endpoints of a process,
 * one per line. A longer one is cut at the last whole line that fits. */
#define PMSYS_VALUE_MAX 1024u

typedef struct {
    char name[SVC_CLASS_NAME_MAX];
} pmsys_class_t;

static uint32_t g_owner_ep = IPC_ENDPOINT_NONE;
/* The sysfs in use: its endpoint and context, or NONE and 0. */
static uint32_t g_sysfs_ep = IPC_ENDPOINT_NONE;
static uint32_t g_sysfs_ctx;
/* The registration buffer, acquired on first use and kept. `g_lent` is set
 * while sysfs holds the borrow of the request in flight, `g_register_id`. */
static uint8_t g_have_buffer;
static xfer_buffer_owner_t g_buffer;
static uint8_t g_lent;
static xfer_buffer_borrow_t g_borrow;
static uint32_t g_register_id;
static uint32_t g_next_id = PMSYS_REQUEST_ID_BASE;
/* Class names met in a listing or lookup; a class's id is its position plus
 * one, never given to another name. */
static list_t g_classes;
static uint8_t g_classes_ready;

static uint32_t pmsys_next_id(void) {
    uint32_t id = g_next_id++;
    if (g_next_id < PMSYS_REQUEST_ID_BASE) {
        g_next_id = PMSYS_REQUEST_ID_BASE;
    }
    return id;
}

static void pmsys_send(uint32_t pm_ctx, uint32_t dest, uint32_t type, uint32_t request_id,
                       uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    ipc_message_t m;
    m.type = type;
    m.source = g_owner_ep;
    m.destination = dest;
    m.request_id = request_id;
    m.arg0 = a0;
    m.arg1 = a1;
    m.arg2 = a2;
    m.arg3 = a3;
    (void)ipc_send_from(pm_ctx, dest, &m);
}

/* --- classes ------------------------------------------------------------- */

/* The id of class `name`, recorded on first sight; 0 when the list cannot
 * grow. */
static uint32_t pmsys_class_id(const char* name) {
    list_iter_t it;
    uint32_t id = 1;
    if (!g_classes_ready) {
        if (list_init(&g_classes, sizeof(pmsys_class_t), LIST_IMPL_LINKED, 0) != 0) {
            return 0;
        }
        g_classes_ready = 1;
    }
    for (pmsys_class_t* c = (pmsys_class_t*)list_first(&g_classes, &it); c;
         c = (pmsys_class_t*)list_next(&it), ++id) {
        if (strcmp(c->name, name) == 0) {
            return id;
        }
    }
    pmsys_class_t* c = (pmsys_class_t*)list_alloc(&g_classes);
    if (!c) {
        return 0;
    }
    (void)str_copy(c->name, sizeof(c->name), name);
    return id;
}

/* The name of class `id`, or NULL. */
static const char* pmsys_class_name(uint32_t id) {
    list_iter_t it;
    uint32_t at = 1;
    if (!g_classes_ready || id == 0) {
        return 0;
    }
    for (pmsys_class_t* c = (pmsys_class_t*)list_first(&g_classes, &it); c;
         c = (pmsys_class_t*)list_next(&it), ++at) {
        if (at == id) {
            return c->name;
        }
    }
    return 0;
}

/* --- services ------------------------------------------------------------ */

static int pmsys_service_live(const pm_service_entry_t* e) {
    return e->in_use && pm_service_owner_alive(e->owner_context_id);
}

/* The live service entry named by `serial`, or NULL. */
static pm_service_entry_t* pmsys_service_by_serial(uint32_t serial) {
    list_iter_t it;
    for (pm_service_entry_t* e = (pm_service_entry_t*)list_first(&g_pm.services, &it); e;
         e = (pm_service_entry_t*)list_next(&it)) {
        if (e->serial == serial && pmsys_service_live(e)) {
            return e;
        }
    }
    return 0;
}

/* The live service entry whose endpoint is `endpoint`, or NULL: the name a
 * class provider registered with its class. */
static pm_service_entry_t* pmsys_service_by_endpoint(uint32_t endpoint) {
    list_iter_t it;
    for (pm_service_entry_t* e = (pm_service_entry_t*)list_first(&g_pm.services, &it); e;
         e = (pm_service_entry_t*)list_next(&it)) {
        if (e->endpoint == endpoint && pmsys_service_live(e)) {
            return e;
        }
    }
    return 0;
}

/* The LINK target of a class instance served at `endpoint`; its length, or -1
 * when no live service serves it. */
static int pmsys_instance_target(uint32_t endpoint, char* out, uint32_t cap) {
    static const char prefix[] = "../../services/";
    const uint32_t plen = (uint32_t)sizeof(prefix) - 1u;
    pm_service_entry_t* e = pmsys_service_by_endpoint(endpoint);
    if (!e || cap <= plen) {
        return -1;
    }
    for (uint32_t i = 0; i < plen; ++i) {
        out[i] = prefix[i];
    }
    int n = pmsys_escape_name(e->name, out + plen, cap - plen);
    return n < 0 ? -1 : (int)plen + n;
}

/* --- answers ------------------------------------------------------------- */

typedef struct {
    uint8_t* out;  /* the answer region */
    uint32_t cap;  /* its size */
    uint32_t used; /* bytes written */
} pmsys_answer_t;

/* LIST of the directory `token`, from child `cursor`: whole entries into
 * `a`. *entries and *next as the RESP carries them. A cursor is the index of
 * a child among the directory's children in the order they are listed
 * (SYSFS_LIST_REQ): sysfs continues a listing whose reader's buffer filled
 * mid-page at cursor + the entries the reader took, so every directory counts
 * its children densely, never by pid or table position. A child that appears
 * or goes between two pages can make a listing repeat or skip one entry. WASMOS_ERR_NONE, or
 * NODE_GONE for a token that names no directory. */
static int pmsys_list(uint64_t token, uint32_t cursor, pmsys_answer_t* a, uint32_t* entries,
                      uint32_t* next) {
    const uint32_t group = pmsys_token_group(token);
    const uint64_t payload = pmsys_token_payload(token);
    char name[PMSYS_TARGET_MAX];
    *entries = 0;
    *next = 0;

    if (group == PMSYS_GROUP_ROOT && payload == PMSYS_ROOT_SERVICES) {
        list_iter_t it;
        uint32_t idx = 0;
        for (pm_service_entry_t* e = (pm_service_entry_t*)list_first(&g_pm.services, &it); e;
             e = (pm_service_entry_t*)list_next(&it)) {
            int n = pmsys_service_live(e) ? pmsys_escape_name(e->name, name, sizeof(name)) : -1;
            if (n <= 0 || idx++ < cursor) {
                continue;
            }
            if (pmsys_put_entry(a->out,
                                a->cap,
                                &a->used,
                                token,
                                pmsys_token(PMSYS_GROUP_SERVICE, (uint64_t)e->serial << 8),
                                SYSFS_NODE_DIR,
                                name,
                                (uint32_t)n,
                                0,
                                0) != 0) {
                *next = idx - 1u;
                return WASMOS_ERR_NONE;
            }
            ++*entries;
        }
        return WASMOS_ERR_NONE;
    }
    if (group == PMSYS_GROUP_ROOT && payload == PMSYS_ROOT_CLASS) {
        char cls[SVC_CLASS_NAME_MAX];
        for (uint32_t i = cursor; service_class_registry_class_at(i, cls) == 0; ++i) {
            uint32_t id = pmsys_class_id(cls);
            if (id == 0) {
                return WASMOS_ERR_FS_NO_SPACE;
            }
            if (pmsys_put_entry(a->out,
                                a->cap,
                                &a->used,
                                token,
                                pmsys_token(PMSYS_GROUP_CLASS, (uint64_t)id << 8),
                                SYSFS_NODE_DIR,
                                cls,
                                (uint32_t)strlen(cls),
                                0,
                                0) != 0) {
                *next = i;
                return WASMOS_ERR_NONE;
            }
            ++*entries;
        }
        return WASMOS_ERR_NONE;
    }
    if (group == PMSYS_GROUP_ROOT && payload == PMSYS_ROOT_PROC) {
        uint32_t idx = 0;
        for (uint32_t pid = process_next_reportable_pid(0); pid != 0;
             pid = process_next_reportable_pid(pid)) {
            if (idx++ < cursor) {
                continue;
            }
            char text[10];
            uint32_t n = pmsys_u32_text(pid, text);
            if (pmsys_put_entry(a->out,
                                a->cap,
                                &a->used,
                                token,
                                pmsys_token(PMSYS_GROUP_PROC, (uint64_t)pid << 8),
                                SYSFS_NODE_DIR,
                                text,
                                n,
                                0,
                                0) != 0) {
                *next = idx - 1u;
                return WASMOS_ERR_NONE;
            }
            ++*entries;
        }
        return WASMOS_ERR_NONE;
    }
    if (group == PMSYS_GROUP_CLASS) {
        const uint32_t id = (uint32_t)(payload >> 8);
        const char* cls = pmsys_class_name(id);
        service_class_provider_t p;
        if (!cls || (payload & 0xFFu) != 0) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        /* Instances in ascending order. A provider no live service serves is
         * not a child: it has no name to link to. */
        uint32_t idx = 0;
        for (uint32_t i = 0; service_class_registry_provider_at(cls, i, &p) == 0; ++i) {
            char text[10];
            int tn = pmsys_instance_target(p.endpoint, name, sizeof(name));
            if (tn < 0 || idx++ < cursor) {
                continue;
            }
            uint32_t n = pmsys_u32_text(p.instance, text);
            if (pmsys_put_entry(
                    a->out,
                    a->cap,
                    &a->used,
                    token,
                    pmsys_token(PMSYS_GROUP_INSTANCE, ((uint64_t)id << 32) | (uint64_t)p.instance),
                    SYSFS_NODE_LINK,
                    text,
                    n,
                    name,
                    (uint32_t)tn) != 0) {
                *next = idx - 1u;
                return WASMOS_ERR_NONE;
            }
            ++*entries;
        }
        return WASMOS_ERR_NONE;
    }
    if (group == PMSYS_GROUP_SERVICE || group == PMSYS_GROUP_PROC) {
        const int service = group == PMSYS_GROUP_SERVICE;
        const uint32_t id = (uint32_t)(payload >> 8);
        const uint32_t count = service ? PMSYS_SERVICE_ATTR_COUNT : PMSYS_PROC_ATTR_COUNT;
        const char* pname = 0;
        process_stats_t stats;
        if ((payload & 0xFFu) != 0 || (service ? pmsys_service_by_serial(id) == 0
                                               : process_stats_for_pid(id, &pname, &stats) != 0)) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        /* Child k is attribute k + 1. */
        for (uint32_t attr = cursor + 1u; attr < count; ++attr) {
            const char* an = service ? pmsys_service_attr_name(attr) : pmsys_proc_attr_name(attr);
            if (pmsys_put_entry(a->out,
                                a->cap,
                                &a->used,
                                token,
                                token | attr,
                                SYSFS_NODE_LEAF,
                                an,
                                (uint32_t)strlen(an),
                                0,
                                0) != 0) {
                *next = attr - 1u;
                return WASMOS_ERR_NONE;
            }
            ++*entries;
        }
        return WASMOS_ERR_NONE;
    }
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

/* A decimal number with no sign and no leading zero, as the PM writes pids and
 * instances; 0 and *out set, or -1. */
static int pmsys_parse_u32(const char* text, uint32_t len, uint32_t* out) {
    uint64_t v = 0;
    if (len == 0 || len > 10u || (len > 1u && text[0] == '0')) {
        return -1;
    }
    for (uint32_t i = 0; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return -1;
        }
        v = v * 10u + (uint64_t)(text[i] - '0');
    }
    if (v > 0xFFFFFFFFull) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int pmsys_name_is(const char* want, const char* name, uint32_t len) {
    return strlen(want) == len && memcmp(want, name, len) == 0;
}

/* LOOKUP of child `name` (len bytes) of the directory `token`: one entry into
 * `a`. WASMOS_ERR_NONE, FS_NOT_FOUND for a name the directory does not hold,
 * or NODE_GONE for a token that names no directory. */
static int pmsys_lookup(uint64_t token, const char* name, uint32_t len, pmsys_answer_t* a) {
    const uint32_t group = pmsys_token_group(token);
    const uint64_t payload = pmsys_token_payload(token);
    char buf[PMSYS_TARGET_MAX];
    uint32_t num = 0;

    if (group == PMSYS_GROUP_ROOT && payload == PMSYS_ROOT_SERVICES) {
        list_iter_t it;
        for (pm_service_entry_t* e = (pm_service_entry_t*)list_first(&g_pm.services, &it); e;
             e = (pm_service_entry_t*)list_next(&it)) {
            if (!pmsys_service_live(e) || pmsys_escape_name(e->name, buf, sizeof(buf)) < 0 ||
                !pmsys_name_is(buf, name, len)) {
                continue;
            }
            return pmsys_put_entry(a->out,
                                   a->cap,
                                   &a->used,
                                   token,
                                   pmsys_token(PMSYS_GROUP_SERVICE, (uint64_t)e->serial << 8),
                                   SYSFS_NODE_DIR,
                                   name,
                                   len,
                                   0,
                                   0) == 0
                       ? WASMOS_ERR_NONE
                       : WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
        return WASMOS_ERR_FS_NOT_FOUND;
    }
    if (group == PMSYS_GROUP_ROOT && payload == PMSYS_ROOT_CLASS) {
        char cls[SVC_CLASS_NAME_MAX];
        service_class_provider_t p;
        if (len == 0 || len >= sizeof(cls)) {
            return WASMOS_ERR_FS_NOT_FOUND;
        }
        memcpy(cls, name, len);
        cls[len] = '\0';
        if (strlen(cls) != len || service_class_registry_provider_at(cls, 0, &p) != 0) {
            return WASMOS_ERR_FS_NOT_FOUND;
        }
        uint32_t id = pmsys_class_id(cls);
        if (id == 0) {
            return WASMOS_ERR_FS_NO_SPACE;
        }
        return pmsys_put_entry(a->out,
                               a->cap,
                               &a->used,
                               token,
                               pmsys_token(PMSYS_GROUP_CLASS, (uint64_t)id << 8),
                               SYSFS_NODE_DIR,
                               name,
                               len,
                               0,
                               0) == 0
                   ? WASMOS_ERR_NONE
                   : WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    if (group == PMSYS_GROUP_ROOT && payload == PMSYS_ROOT_PROC) {
        const char* pname = 0;
        process_stats_t stats;
        if (pmsys_parse_u32(name, len, &num) != 0 ||
            process_stats_for_pid(num, &pname, &stats) != 0) {
            return WASMOS_ERR_FS_NOT_FOUND;
        }
        return pmsys_put_entry(a->out,
                               a->cap,
                               &a->used,
                               token,
                               pmsys_token(PMSYS_GROUP_PROC, (uint64_t)num << 8),
                               SYSFS_NODE_DIR,
                               name,
                               len,
                               0,
                               0) == 0
                   ? WASMOS_ERR_NONE
                   : WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    if (group == PMSYS_GROUP_CLASS) {
        const uint32_t id = (uint32_t)(payload >> 8);
        const char* cls = pmsys_class_name(id);
        service_class_provider_t p;
        if (!cls || (payload & 0xFFu) != 0) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        if (pmsys_parse_u32(name, len, &num) != 0) {
            return WASMOS_ERR_FS_NOT_FOUND;
        }
        for (uint32_t i = 0; service_class_registry_provider_at(cls, i, &p) == 0; ++i) {
            if (p.instance != num) {
                continue;
            }
            int tn = pmsys_instance_target(p.endpoint, buf, sizeof(buf));
            if (tn < 0) {
                return WASMOS_ERR_FS_NOT_FOUND;
            }
            return pmsys_put_entry(a->out,
                                   a->cap,
                                   &a->used,
                                   token,
                                   pmsys_token(PMSYS_GROUP_INSTANCE,
                                               ((uint64_t)id << 32) | (uint64_t)p.instance),
                                   SYSFS_NODE_LINK,
                                   name,
                                   len,
                                   buf,
                                   (uint32_t)tn) == 0
                       ? WASMOS_ERR_NONE
                       : WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
        return WASMOS_ERR_FS_NOT_FOUND;
    }
    if (group == PMSYS_GROUP_SERVICE || group == PMSYS_GROUP_PROC) {
        const int service = group == PMSYS_GROUP_SERVICE;
        const uint32_t id = (uint32_t)(payload >> 8);
        const uint32_t count = service ? PMSYS_SERVICE_ATTR_COUNT : PMSYS_PROC_ATTR_COUNT;
        const char* pname = 0;
        process_stats_t stats;
        if ((payload & 0xFFu) != 0 || (service ? pmsys_service_by_serial(id) == 0
                                               : process_stats_for_pid(id, &pname, &stats) != 0)) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        for (uint32_t attr = 1; attr < count; ++attr) {
            const char* an = service ? pmsys_service_attr_name(attr) : pmsys_proc_attr_name(attr);
            if (!pmsys_name_is(an, name, len)) {
                continue;
            }
            return pmsys_put_entry(a->out,
                                   a->cap,
                                   &a->used,
                                   token,
                                   token | attr,
                                   SYSFS_NODE_LEAF,
                                   name,
                                   len,
                                   0,
                                   0) == 0
                       ? WASMOS_ERR_NONE
                       : WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
        return WASMOS_ERR_FS_NOT_FOUND;
    }
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

/* The classes a service provides, "<class>/<instance>" a line, in class then
 * instance order. Stops at the last whole line that fits. */
static void pmsys_render_classes(uint32_t endpoint, char* out, uint32_t cap, uint32_t* pos) {
    char cls[SVC_CLASS_NAME_MAX];
    char line[SVC_CLASS_NAME_MAX + 12u];
    service_class_provider_t p;
    for (uint32_t c = 0; service_class_registry_class_at(c, cls) == 0; ++c) {
        for (uint32_t i = 0; service_class_registry_provider_at(cls, i, &p) == 0; ++i) {
            if (p.endpoint != endpoint) {
                continue;
            }
            uint32_t n = (uint32_t)strlen(cls);
            memcpy(line, cls, n);
            line[n++] = '/';
            n += pmsys_u32_text(p.instance, line + n);
            if (pmsys_put_line(out, cap, pos, line, n) != 0) {
                return;
            }
        }
    }
}

/* One process tag of process_stats_t as a line: the tag is
 * WASMOS_APP_SUBSYSTEM_TAG_LEN bytes, NUL-padded but not NUL-terminated. */
static void pmsys_put_tag_line(char* out, uint32_t cap, uint32_t* len,
                               const char tag[WASMOS_APP_SUBSYSTEM_TAG_LEN]) {
    uint32_t n = 0;
    while (n < WASMOS_APP_SUBSYSTEM_TAG_LEN && tag[n] != '\0') {
        ++n;
    }
    (void)pmsys_put_line(out, cap, len, tag, n);
}

/* RENDER of the leaf `token` into out[0..cap); the length through *len.
 * WASMOS_ERR_NONE, or NODE_GONE for a token that names no leaf, or whose
 * service or process has gone. */
static int pmsys_render(uint64_t token, char* out, uint32_t cap, uint32_t* len) {
    const uint32_t group = pmsys_token_group(token);
    const uint64_t payload = pmsys_token_payload(token);
    const uint32_t id = (uint32_t)(payload >> 8);
    const uint32_t attr = (uint32_t)(payload & 0xFFu);
    *len = 0;

    if (group == PMSYS_GROUP_SERVICE) {
        pm_service_entry_t* e = pmsys_service_by_serial(id);
        if (!e) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        switch (attr) {
        case PMSYS_SERVICE_PID: {
            process_t* p = process_find_by_context(e->owner_context_id);
            if (!p) {
                return WASMOS_ERR_SYSFS_NODE_GONE;
            }
            (void)pmsys_put_u64_line(out, cap, len, p->pid);
            return WASMOS_ERR_NONE;
        }
        case PMSYS_SERVICE_ENDPOINT:
            (void)pmsys_put_u64_line(out, cap, len, e->endpoint);
            return WASMOS_ERR_NONE;
        case PMSYS_SERVICE_CLASSES:
            pmsys_render_classes(e->endpoint, out, cap, len);
            return WASMOS_ERR_NONE;
        default:
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
    }
    if (group == PMSYS_GROUP_PROC) {
        const char* pname = 0;
        process_stats_t stats;
        if (process_stats_for_pid(id, &pname, &stats) != 0) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        switch (attr) {
        case PMSYS_PROC_NAME:
            (void)pmsys_put_line(out, cap, len, pname, (uint32_t)strlen(pname));
            return WASMOS_ERR_NONE;
        case PMSYS_PROC_STATE: {
            const char* st = pmsys_state_name(stats.state);
            (void)pmsys_put_line(out, cap, len, st, (uint32_t)strlen(st));
            return WASMOS_ERR_NONE;
        }
        case PMSYS_PROC_RUNTIME:
            pmsys_put_tag_line(out, cap, len, stats.runtime_tag);
            return WASMOS_ERR_NONE;
        case PMSYS_PROC_HOST:
            pmsys_put_tag_line(out, cap, len, stats.host_tag);
            return WASMOS_ERR_NONE;
        case PMSYS_PROC_MEMORY:
            (void)pmsys_put_u64_line(out, cap, len, stats.mem_total_bytes);
            return WASMOS_ERR_NONE;
        case PMSYS_PROC_IPC: {
            /* The endpoints the process owns, in id order. */
            ipc_endpoint_info_t info;
            uint32_t after = 0;
            if (stats.context_id == 0) {
                return WASMOS_ERR_NONE;
            }
            while (ipc_endpoint_info_next(after, stats.context_id, 0, &info) == IPC_OK) {
                if (pmsys_put_u64_line(out, cap, len, info.id) != 0) {
                    break;
                }
                after = info.id;
            }
            return WASMOS_ERR_NONE;
        }
        case PMSYS_PROC_RING:
            (void)pmsys_put_u64_line(out, cap, len, stats.ring);
            return WASMOS_ERR_NONE;
        case PMSYS_PROC_DISPATCHES:
            (void)pmsys_put_u64_line(out, cap, len, stats.dispatches);
            return WASMOS_ERR_NONE;
        default:
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
    }
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

/* --- the owner endpoint -------------------------------------------------- */

/* Answers the request `msg` through `*reply`, its reserved reply
 * (docs/architecture/09-process-and-ipc.md, "Reserved Replies"), or with an
 * ordinary send when it holds none: SYSFS_IPC_ERROR with `code` in arg0 for a
 * negative code, else SYSFS_IPC_RESP with a1..a3. */
static void pmsys_answer(uint32_t pm_ctx, const ipc_message_t* msg, ipc_owed_t** reply, int code,
                         uint32_t a1, uint32_t a2, uint32_t a3) {
    ipc_message_t m;
    m.type = code < 0 ? SYSFS_IPC_ERROR : SYSFS_IPC_RESP;
    m.source = g_owner_ep;
    m.destination = msg->source;
    m.request_id = msg->request_id;
    m.arg0 = code < 0 ? (uint32_t)code : 0u;
    m.arg1 = code < 0 ? 0u : a1;
    m.arg2 = code < 0 ? 0u : a2;
    m.arg3 = code < 0 ? 0u : a3;
    (void)pm_reply_to(pm_ctx, reply, &m);
}

/* SYSFS_RENDER_REQ, SYSFS_LIST_REQ, SYSFS_LOOKUP_REQ: the request record at
 * offset arg1 of the buffer sysfs lent READ|WRITE (arg0, arg2 bytes from
 * arg1), the answer into its region [out_offset, out_offset + out_cap). Only
 * the sysfs in use is answered. The reply is reserved before the request is
 * performed; one that cannot be is refused with
 * WASMOS_ERR_PROC_PM_REPLY_RESERVE, unperformed. */
static void pmsys_on_request(uint32_t pm_ctx, const ipc_message_t* msg) {
    wasmos_sysfs_request_t req;
    pm_lent_region_t region;
    uint64_t end = (uint64_t)msg->arg1 + msg->arg2;
    int code = WASMOS_ERR_NONE;
    uint32_t a1 = 0;
    uint32_t a2 = 0;
    uint32_t a3 = 0;
    ipc_owed_t* reply = 0;

    if (g_sysfs_ep == IPC_ENDPOINT_NONE || msg->source != g_sysfs_ep) {
        return;
    }
    if (pm_reply_reserve(g_owner_ep, msg, &reply) != 0) {
        pmsys_answer(pm_ctx, msg, &reply, WASMOS_ERR_PROC_PM_REPLY_RESERVE, 0, 0, 0);
        return;
    }
    if (end > 0xFFFFFFFFull || msg->arg2 < sizeof(req) ||
        pm_lent_region_pin(pm_ctx,
                           g_sysfs_ctx,
                           msg->arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           0,
                           (uint32_t)end,
                           &region) != WASMOS_ERR_NONE) {
        pmsys_answer(pm_ctx, msg, &reply, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
        return;
    }
    memcpy(&req, region.ptr + msg->arg1, sizeof(req));
    const uint64_t name_end = (uint64_t)msg->arg1 + sizeof(req) + req.name_len;
    if (req.version != WASMOS_SYSFS_REQUEST_VERSION || name_end > end ||
        req.out_offset < name_end || (uint64_t)req.out_offset + req.out_cap > end) {
        pm_lent_region_unpin(&region);
        pmsys_answer(pm_ctx, msg, &reply, WASMOS_ERR_SYSFS_BAD_REQUEST, 0, 0, 0);
        return;
    }
    pmsys_answer_t a = {region.ptr + req.out_offset, req.out_cap, 0};
    if (msg->type == SYSFS_RENDER_REQ) {
        char value[PMSYS_VALUE_MAX];
        uint32_t len = 0;
        uint32_t cap = req.out_cap < sizeof(value) ? req.out_cap : (uint32_t)sizeof(value);
        code = pmsys_render(req.token, value, cap, &len);
        if (code == WASMOS_ERR_NONE) {
            memcpy(a.out, value, len);
            a1 = len;
        }
    } else if (msg->type == SYSFS_LIST_REQ) {
        code = pmsys_list(req.token, req.cursor, &a, &a2, &a3);
        a1 = a.used;
        /* A page that names nothing yet has more to come would loop sysfs:
         * an entry that cannot fit in an empty page is a request too small. */
        if (code == WASMOS_ERR_NONE && a2 == 0 && a3 != 0) {
            code = WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
    } else {
        char name[256];
        uint32_t len = req.name_len < sizeof(name) ? req.name_len : 0u;
        memcpy(name, region.ptr + msg->arg1 + sizeof(req), len);
        code = len ? pmsys_lookup(req.token, name, len, &a) : WASMOS_ERR_FS_NOT_FOUND;
        a1 = a.used;
    }
    pm_lent_region_unpin(&region);
    pmsys_answer(pm_ctx, msg, &reply, code, a1, a2, a3);
}

/* Revoke sysfs's borrow of the registration buffer, if it holds one. */
static void pmsys_end_lend(void) {
    if (g_lent) {
        (void)xfer_buffer_unborrow(&g_borrow);
        g_lent = 0;
    }
    g_register_id = 0;
}

/* The registration could not be sent: forget the sysfs, so the next ADD of
 * one -- a restart -- registers again, and say so. */
static void pmsys_register_failed(void) {
    klog_write("[pm] sysfs: could not send the registration of /sys/services, class and proc\n");
    g_sysfs_ep = IPC_ENDPOINT_NONE;
    g_sysfs_ctx = 0;
}

/* Register services/, class/ and proc/ with the sysfs in use: one request, so
 * sysfs applies all three or none. */
static void pmsys_register(uint32_t pm_ctx) {
    static const char* const names[3] = {"services", "class", "proc"};
    static const uint32_t roots[3] = {PMSYS_ROOT_SERVICES, PMSYS_ROOT_CLASS, PMSYS_ROOT_PROC};
    wasmos_sysfs_register_header_t h = {WASMOS_SYSFS_REGISTER_VERSION, 3u};
    uint32_t size = 0;
    uint32_t pos = sizeof(h);
    uint64_t phys = 0;
    uint8_t* buf = 0;

    pmsys_end_lend();
    if (!g_have_buffer) {
        if (xfer_buffer_acquire(BUFFER_KIND_TRANSFER, pm_ctx, PMSYS_REGISTER_BYTES, &g_buffer) !=
            WASMOS_ERR_NONE) {
            pmsys_register_failed();
            return;
        }
        g_have_buffer = 1;
    }
    /* The PM owns the buffer and never releases it, so its frames stay
     * allocated while the PM fills it (docs/architecture/12-dma-transfers.md,
     * "Copies"); sysfs's borrow of it was revoked above. */
    phys = xfer_buffer_object_phys(&g_buffer.buffer);
    buf = phys != 0u ? (uint8_t*)phys_to_virt(phys) : 0;
    size = g_buffer.buffer.size_bytes;
    if (!buf || size < PMSYS_REGISTER_BYTES) {
        pmsys_register_failed();
        return;
    }
    memcpy(buf, &h, sizeof(h));
    for (uint32_t i = 0; i < 3u; ++i) {
        (void)pmsys_put_entry(buf,
                              size,
                              &pos,
                              0,
                              pmsys_token(PMSYS_GROUP_ROOT, roots[i]),
                              SYSFS_NODE_LISTED_DIR,
                              names[i],
                              (uint32_t)strlen(names[i]),
                              0,
                              0);
    }
    if (xfer_buffer_borrow(&g_buffer, g_sysfs_ctx, BUFFER_BORROW_READ, &g_borrow) !=
        WASMOS_ERR_NONE) {
        pmsys_register_failed();
        return;
    }
    g_lent = 1;
    g_register_id = pmsys_next_id();
    pmsys_send(pm_ctx,
               g_sysfs_ep,
               SYSFS_REGISTER_REQ,
               g_register_id,
               g_buffer.buffer.buffer_id,
               0,
               pos,
               0);
}

/* A sysfs appeared at `endpoint`: register with it, unless it is the one in
 * use. */
static void pmsys_found(uint32_t pm_ctx, uint32_t endpoint) {
    uint32_t ctx = 0;
    if (endpoint == g_sysfs_ep || ipc_endpoint_owner(endpoint, &ctx) != IPC_OK || ctx == 0) {
        return;
    }
    g_sysfs_ep = endpoint;
    g_sysfs_ctx = ctx;
    pmsys_register(pm_ctx);
}

static void pmsys_on_message(uint32_t pm_ctx, const ipc_message_t* msg) {
    switch (msg->type) {
    case SVC_IPC_CLASS_EVENT:
        /* The registry's events come from the PM's own endpoint, which no
         * other context can send as. */
        if (msg->source != pm_atomic_load_u32(&g_pm.proc_endpoint)) {
            return;
        }
        if (msg->arg0 == SVC_CLASS_EVENT_ADD) {
            pmsys_found(pm_ctx, msg->arg2);
        } else if (msg->arg0 == SVC_CLASS_EVENT_REMOVE && msg->arg2 == g_sysfs_ep) {
            pmsys_end_lend();
            g_sysfs_ep = IPC_ENDPOINT_NONE;
            g_sysfs_ctx = 0;
        }
        return;
    case SYSFS_IPC_RESP:
    case SYSFS_IPC_ERROR:
        if (msg->source != g_sysfs_ep || g_register_id == 0 || msg->request_id != g_register_id) {
            return;
        }
        pmsys_end_lend();
        if (msg->type == SYSFS_IPC_ERROR) {
            klog_printf("[pm] sysfs did not apply the registration of /sys/services, class and "
                        "proc: 0x%x\n",
                        msg->arg0);
        }
        return;
    case SYSFS_RENDER_REQ:
    case SYSFS_LIST_REQ:
    case SYSFS_LOOKUP_REQ:
        pmsys_on_request(pm_ctx, msg);
        return;
    default:
        return;
    }
}

/* The requests pmsys_on_request answers with a reserved reply: the owner
 * endpoint's ipc_reply_request_fn. The sysfs's answers to the PM's
 * registration are not requests, and are never refused for the reply bound. */
static int pmsys_answers_request(uint32_t type) {
    return type == SYSFS_RENDER_REQ || type == SYSFS_LIST_REQ || type == SYSFS_LOOKUP_REQ;
}

void pm_sysfs_poll(uint32_t pm_context_id) {
    ipc_message_t msg;
    if (g_owner_ep == IPC_ENDPOINT_NONE) {
        return;
    }
    while (ipc_recv_for(pm_context_id, g_owner_ep, &msg) == IPC_OK) {
        pmsys_on_message(pm_context_id, &msg);
    }
}

int pm_sysfs_init(uint32_t pm_context_id, uint32_t owner_endpoint) {
    static const char cap[] = "sysfs.register";
    service_class_provider_t p;

    g_owner_ep = owner_endpoint;
    /* Its requests are answered with reserved replies, so the sysfs is refused
     * at its send while it is owed IPC_REPLIES_OWED_MAX of them. */
    if (ipc_endpoint_reserve_replies(pm_context_id, owner_endpoint, pmsys_answers_request) !=
        IPC_OK) {
        return WASMOS_ERR_PROC_PM_REPLY_ENDPOINT;
    }
    if (capability_grant_name(pm_context_id, (const uint8_t*)cap, sizeof(cap) - 1u, 0) != 0) {
        return WASMOS_ERR_PROC_PM_CAPS_APPLY;
    }
    if (service_class_registry_subscribe("sysfs", owner_endpoint, pm_context_id) != 0) {
        return WASMOS_ERR_PROC_PM_SVC_SUB_NO_SPACE;
    }
    /* A subscription does not replay the providers already registered. */
    if (service_class_registry_provider_at("sysfs", 0, &p) == 0) {
        pmsys_found(pm_context_id, p.endpoint);
    }
    return WASMOS_ERR_NONE;
}
