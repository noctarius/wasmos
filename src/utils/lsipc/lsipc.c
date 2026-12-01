/* lsipc.c - list IPC endpoints and who they talk to.
 *
 *   lsipc          every endpoint on the system
 *   lsipc <pid>    the endpoints process <pid> owns
 *
 * One line per endpoint: its id, owning process, kind, queued messages,
 * blocked receivers, whether a select set watches it, and the sends it refused
 * because its queue was full. Below it, the endpoints it has sent to that are
 * still alive (its "peers"), each with the process that owns it. That list is
 * the kernel's own record of whom to tell when the endpoint ends
 * (WASMOS_IPC_HANGUP, docs/architecture/09-process-and-ipc.md), so it shows
 * every peer the endpoint has sent to, not only the ones it talks to now.
 *
 * The listing is a sequence of snapshots, not one: an endpoint created or
 * released while it runs may or may not appear, and a peer that ends between
 * two calls is shown without an owner.
 */
#include <stdint.h>
#include "stdio.h"
#include "stdlib.h"
#include "wasmos/api.h"
#include "wasmos/startup.h"

#define LSIPC_NAME_MAX 24

typedef struct {
    uint32_t pid;
    char name[LSIPC_NAME_MAX];
} lsipc_proc_t;

static lsipc_proc_t* g_procs;
static uint32_t g_proc_count;

/* Record every live process's pid and name once, so each line can name an
 * owner without another enumeration. */
static void load_processes(void) {
    uint32_t cap = 0;
    for (int32_t index = 0;; ++index) {
        char name[LSIPC_NAME_MAX];
        uint32_t parent = 0;
        int32_t pid = wasmos_proc_info_ex(
            index, (int32_t)(uintptr_t)name, (int32_t)sizeof(name), (int32_t)(uintptr_t)&parent);
        if (pid < 0) {
            return;
        }
        if (g_proc_count == cap) {
            uint32_t next = cap ? cap * 2u : 32u;
            lsipc_proc_t* grown = (lsipc_proc_t*)realloc(g_procs, next * sizeof(*grown));
            if (!grown) {
                return;
            }
            g_procs = grown;
            cap = next;
        }
        g_procs[g_proc_count].pid = (uint32_t)pid;
        for (uint32_t i = 0; i < LSIPC_NAME_MAX; ++i) {
            g_procs[g_proc_count].name[i] = name[i];
        }
        g_procs[g_proc_count].name[LSIPC_NAME_MAX - 1] = '\0';
        g_proc_count++;
    }
}

static const char* process_name(uint32_t pid) {
    if (pid == 0) {
        return "kernel";
    }
    for (uint32_t i = 0; i < g_proc_count; ++i) {
        if (g_procs[i].pid == pid) {
            return g_procs[i].name;
        }
    }
    return "?";
}

/* The owner of endpoint `id`, or 0 with *found = 0 when it no longer exists. */
static uint32_t endpoint_owner(uint32_t id, int* found) {
    wasmos_ipc_endpoint_info_t info;
    *found = 0;
    if (id == 0 || wasmos_ipc_endpoint_next((int32_t)(id - 1u), 0, &info) != WASMOS_OK ||
        info.id != id) {
        return 0;
    }
    *found = 1;
    return info.owner_pid;
}

static uint32_t* g_peers;
static uint32_t g_peer_cap;

static void print_peers(uint32_t endpoint) {
    int32_t total = wasmos_ipc_endpoint_contacts(
        (int32_t)endpoint, 0, g_peers, (int32_t)(g_peer_cap * sizeof(uint32_t)));
    if (total <= 0) {
        return;
    }
    if ((uint32_t)total > g_peer_cap) {
        uint32_t* grown = (uint32_t*)realloc(g_peers, (uint32_t)total * sizeof(uint32_t));
        if (grown) {
            g_peers = grown;
            g_peer_cap = (uint32_t)total;
            total = wasmos_ipc_endpoint_contacts(
                (int32_t)endpoint, 0, g_peers, (int32_t)(g_peer_cap * sizeof(uint32_t)));
            if (total <= 0) {
                return;
            }
        }
    }
    uint32_t shown = (uint32_t)total < g_peer_cap ? (uint32_t)total : g_peer_cap;
    for (uint32_t i = 0; i < shown; ++i) {
        int found = 0;
        uint32_t owner = endpoint_owner(g_peers[i], &found);
        if (found) {
            printf("        -> %-5u %5u %s\n",
                   (unsigned)g_peers[i],
                   (unsigned)owner,
                   process_name(owner));
        } else {
            printf("        -> %-5u     - (gone)\n", (unsigned)g_peers[i]);
        }
    }
    if ((uint32_t)total > shown) {
        printf("        -> ... %u more\n", (unsigned)((uint32_t)total - shown));
    }
}

/* Parse a decimal pid; returns 0 for anything else. */
static uint32_t parse_pid(const char* s) {
    uint32_t value = 0;
    while (*s == ' ') {
        s++;
    }
    if (*s < '0' || *s > '9') {
        return 0;
    }
    while (*s >= '0' && *s <= '9') {
        value = value * 10u + (uint32_t)(*s - '0');
        s++;
    }
    while (*s == ' ') {
        s++;
    }
    return *s ? 0 : value;
}

int main(void) {
    char args[64];
    uint32_t pid = 0;
    uint32_t after = 0;
    uint32_t listed = 0;
    wasmos_ipc_endpoint_info_t info;
    int32_t rc;

    args[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));
    const char* arg = args;
    while (*arg == ' ') {
        arg++;
    }
    if (*arg) {
        pid = parse_pid(arg);
        if (pid == 0) {
            printf("usage: lsipc [pid]\n");
            return 2;
        }
    }

    load_processes();
    g_peer_cap = 16u;
    g_peers = (uint32_t*)malloc(g_peer_cap * sizeof(uint32_t));
    if (!g_peers) {
        g_peer_cap = 0;
    }

    printf("EP      PID NAME                     KIND  QUEUED WAIT SEL REFUSED PEERS\n");
    for (;;) {
        rc = wasmos_ipc_endpoint_next((int32_t)after, (int32_t)pid, &info);
        if (rc != WASMOS_OK) {
            break;
        }
        after = info.id;
        listed++;
        printf("%-5u %5u %-24s %-5s %6u %4u %-3s %7u %5u\n",
               (unsigned)info.id,
               (unsigned)info.owner_pid,
               process_name(info.owner_pid),
               info.type == 1u ? "note" : "msg",
               (unsigned)(info.type == 1u ? info.notify_count : info.queued),
               (unsigned)info.waiters,
               info.watched ? "yes" : "no",
               (unsigned)info.refused_count,
               (unsigned)info.contact_count);
        if (info.contact_count) {
            print_peers(info.id);
        }
    }
    if (rc == WASMOS_ERR_KERNEL_NO_SUCH_PROCESS) {
        printf("lsipc: no process %u\n", (unsigned)pid);
        return 1;
    }
    if (rc != WASMOS_NOENT) {
        printf("lsipc: listing failed (%d)\n", (int)rc);
        return 1;
    }
    printf("%u endpoint(s)\n", (unsigned)listed);
    return 0;
}
