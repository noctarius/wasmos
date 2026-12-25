/* libtls_client - an HTTPS GET through libtls.wlp's TLS client (wasmos/tls.h)
 * over a net-stack TCP socket: the TLS runs in this process, net-stack
 * carries plain TCP (docs/architecture/41-dynamic-libraries.md,
 * "Native-Backed Libraries").
 *
 * Usage: libtls_client <ipv4> <port> <host> [loop|block]
 *
 * It loads the system trust store, connects to <ipv4>:<port>, opens a session
 * for <host> (the name the server's certificate must carry, and the SNI),
 * sends "GET / HTTP/1.0" and prints the response body. In `loop` mode, the
 * default, it drives the session as event-loop code does: it calls the
 * session functions, moves ciphertext with wasmos_tls_net_pump, and parks on
 * a select set over the socket's endpoint when the session waits for the
 * peer. In `block` mode it uses the blocking helpers of wasmos/tls_net.h.
 *
 * It prints, each on a line of its own and prefixed "libtls_client: ":
 *   entropy available|unavailable   whether random_get serves randomness
 *   trust <n>                       wasmos_tls_trust_system's result
 *   refusals ok|FAIL ...            the session calls' argument refusals
 *   handshake ok <version> <suite>  hex, after a completed handshake, or
 *   handshake <code> <name>         the code that ended it
 *   body <text>                     the response body
 *   end <code> <name>               how the stream ended
 *   close <code>                    after answering the peer's close_notify
 *   done                            after the session is freed */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/crypto.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/net.h"
#include "wasmos/startup.h"
#include "wasmos/tls.h"
#include "wasmos/tls_net.h"

#define RING_CAP 16384u
/* How long net.stack has to register its name, and how often the loop that
 * awaits it wakes to check that deadline. */
#define STACK_NAME_TIMEOUT_MS 10000
#define STACK_POLL_MS 100

/* The lookup of net.stack runs on its own endpoint and event loop; the
 * socket's replies and doorbells arrive on another, which net.h's handshake
 * helpers and wasmos/tls_net.h dequeue themselves. */
static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;

/* The socket, its endpoint, and a select set over that endpoint, which waits
 * for a message without dequeuing it. */
static wasmos_net_tcp_t g_sock;
static int32_t g_sock_ep = -1;
static int32_t g_select = -1;

static void print_code(const char* what, int32_t code) {
    const char* name = wasmos_error_code_name((wasmos_error_code_t)code);
    printf("libtls_client: %s %d %s\n", what, (int)code, name ? name : "?");
}

/* Parses a dotted IPv4 literal into the network-order word net-stack takes
 * (octet a in the low byte). Returns 0 or -1. */
static int parse_ipv4(const char* s, uint32_t* out) {
    uint32_t addr = 0;
    for (int part = 0; part < 4; ++part) {
        uint32_t v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 3) {
            v = v * 10u + (uint32_t)(*s++ - '0');
            ++digits;
        }
        if (digits == 0 || v > 255u || (part < 3 && *s++ != '.')) {
            return -1;
        }
        addr |= v << (8 * part);
    }
    *out = addr;
    return *s == '\0' ? 0 : -1;
}

/* Runs the lookup loop until `future` settles; 0 with its value, or its
 * rejection. */
static int32_t await_future(wasmos_future_t* future, uintptr_t* value) {
    int32_t status = WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (!future) {
        return status;
    }
    while (!wasmos_future_poll(future, &status, value)) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
        wasmos_sys_svc_watch_set_expire(&g_watches);
    }
    return status;
}

/* Parks until a message is queued on the socket's endpoint. */
static void wait_socket(void) {
    (void)wasmos_ipc_select_wait(g_select);
}

/* Takes net-stack's doorbells off the socket's endpoint: the select set is
 * level-triggered, so a doorbell left queued would end every wait at once. The
 * rings, not the doorbells, say what arrived. */
static void drop_doorbells(void) {
    wasmos_ipc_message_t m;
    while (wasmos_ipc_try_recv_message(g_sock_ep, &m) > 0) {
    }
}

/* Event-loop form of one session call: `call` is retried while it answers
 * WANT_READ or WANT_WRITE, the ciphertext pumped after each try, and the
 * program parks when the session waits for the peer and nothing arrived. */
typedef int32_t (*session_call_t)(int32_t tls, void* buf, uint32_t len);

static int32_t call_handshake(int32_t tls, void* buf, uint32_t len) {
    (void)buf;
    (void)len;
    return wasmos_tls_handshake(tls);
}

static int32_t call_read(int32_t tls, void* buf, uint32_t len) {
    return wasmos_tls_read(tls, buf, len);
}

static int32_t call_write(int32_t tls, void* buf, uint32_t len) {
    return wasmos_tls_write(tls, buf, len);
}

static int32_t loop_call(int32_t tls, session_call_t call, void* buf, uint32_t len) {
    for (;;) {
        int32_t rc = call(tls, buf, len);
        int32_t moved = wasmos_tls_net_pump(tls, &g_sock);
        if (rc != WASMOS_ERR_TLS_WANT_READ && rc != WASMOS_ERR_TLS_WANT_WRITE) {
            /* Whatever the call left, an alert included, goes out. */
            while (moved > 0 && wasmos_tls_pending(tls) > 0) {
                (void)wasmos_sched_yield();
                moved = wasmos_tls_net_pump(tls, &g_sock);
            }
            return rc;
        }
        if (moved < 0) {
            return moved;
        }
        if (moved == 0) {
            if (rc == WASMOS_ERR_TLS_WANT_WRITE) {
                /* The TX ring is full: net-stack frees it without a doorbell. */
                (void)wasmos_sched_yield();
                continue;
            }
            drop_doorbells();
            moved = wasmos_tls_net_pump(tls, &g_sock);
            if (moved < 0) {
                return moved;
            }
            if (moved == 0) {
                wait_socket();
            }
        }
    }
}

/* Writes the whole request in loop mode. */
static int32_t loop_write_all(int32_t tls, const char* data, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        int32_t n = loop_call(tls, call_write, (void*)(data + done), len - done);
        if (n < 0) {
            return n;
        }
        done += (uint32_t)n;
    }
    return (int32_t)len;
}

/* The session calls' refusals of bad arguments, which need no peer. */
static int check_refusals(void) {
    char longname[WASMOS_TLS_HOST_MAX + 2u];
    memset(longname, 'a', sizeof(longname) - 1u);
    longname[sizeof(longname) - 1u] = '\0';
    int32_t empty = wasmos_tls_client("");
    int32_t toolong = wasmos_tls_client(longname);
    int32_t badfree = wasmos_tls_free(0x7FFF0001);
    int32_t badfeed = wasmos_tls_feed(1, 0, 1u);
    if (empty == WASMOS_ERR_CRYPTO_BAD_ARGS && toolong == WASMOS_ERR_CRYPTO_BAD_ARGS &&
        badfree == WASMOS_ERR_TLS_BAD_SESSION && badfeed == WASMOS_ERR_TLS_BAD_SESSION) {
        puts("libtls_client: refusals ok");
        return 0;
    }
    printf("libtls_client: refusals FAIL %d %d %d %d\n",
           (int)empty,
           (int)toolong,
           (int)badfree,
           (int)badfeed);
    return -1;
}

/* Prints the body: what follows the blank line that ends the headers. */
static void print_body(const char* response, uint32_t len) {
    const char* body = 0;
    for (uint32_t i = 0; i + 3u < len; ++i) {
        if (memcmp(response + i, "\r\n\r\n", 4) == 0) {
            body = response + i + 4u;
            break;
        }
    }
    if (body == 0) {
        puts("libtls_client: body (no headers end)");
        return;
    }
    printf("libtls_client: body %.*s\n", (int)(response + len - body), body);
}

int main(int argc, char** argv) {
    static char response[4096];
    uint32_t got = 0;
    uint32_t addr = 0;
    int block = argc >= 5 && strcmp(argv[4], "block") == 0;
    if (argc < 4 || parse_ipv4(argv[1], &addr) != 0) {
        puts("libtls_client: usage: libtls_client <ipv4> <port> <host> [loop|block]");
        return 2;
    }
    uint32_t port = 0;
    for (const char* p = argv[2]; *p >= '0' && *p <= '9'; ++p) {
        port = port * 10u + (uint32_t)(*p - '0');
    }
    const char* host = argv[3];

    uint8_t probe = 0;
    printf("libtls_client: entropy %s\n",
           wasmos_crypto_random(&probe, 1u) == 0 ? "available" : "unavailable");
    int32_t trust = wasmos_tls_trust_system();
    printf("libtls_client: trust %d\n", (int)trust);
    if (check_refusals() != 0 || trust <= 0) {
        return 1;
    }

    int32_t proc_ep = wasmos_startup_arg(0);
    int32_t ctl_ep = wasmos_ipc_create_endpoint();
    g_sock_ep = wasmos_ipc_create_endpoint();
    g_select = wasmos_ipc_select_create();
    if (proc_ep <= 0 || ctl_ep < 0 || g_sock_ep < 0 || g_select < 0 ||
        wasmos_ipc_select_add(g_select, g_sock_ep) != 0) {
        puts("libtls_client: setup failed");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, ctl_ep, 1);
    g_loop.poll_timeout_ms = STACK_POLL_MS;
    static wasmos_sys_svc_await_t stack_await;
    uintptr_t stack_ep = 0;
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_ep) != 0 ||
        await_future(wasmos_sys_svc_await_start(
                         &g_watches, &stack_await, "net.stack", STACK_NAME_TIMEOUT_MS),
                     &stack_ep) != 0) {
        puts("libtls_client: no net.stack");
        return 1;
    }

    /* A plain TCP connect, stepped by each reply net-stack sends. */
    int32_t rc = wasmos_net_tcp_connect_begin(
        &g_sock, (int32_t)stack_ep, g_sock_ep, addr, (uint16_t)port, RING_CAP, 1, 0u, 0);
    while (rc == 0) {
        rc = wasmos_net_tcp_advance(&g_sock);
        if (rc == 0) {
            wait_socket();
        }
    }
    if (rc != 1) {
        print_code("connect", rc);
        return 1;
    }

    int32_t tls = wasmos_tls_client(host);
    if (tls <= 0) {
        print_code("open", tls);
        wasmos_net_tcp_close(&g_sock);
        return 1;
    }
    rc = block ? wasmos_tls_net_handshake(tls, &g_sock) : loop_call(tls, call_handshake, 0, 0u);
    if (rc != 0) {
        print_code("handshake", rc);
        (void)wasmos_tls_free(tls);
        wasmos_net_tcp_close(&g_sock);
        return 1;
    }
    printf("libtls_client: handshake ok %04x %04x\n",
           (unsigned)wasmos_tls_version(tls),
           (unsigned)wasmos_tls_ciphersuite(tls));

    char request[WASMOS_TLS_HOST_MAX + 64u];
    int len = snprintf(
        request, sizeof(request), "GET / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
    rc = block ? wasmos_tls_net_write(tls, &g_sock, request, (uint32_t)len)
               : loop_write_all(tls, request, (uint32_t)len);
    if (rc != len) {
        print_code("write", rc);
        (void)wasmos_tls_free(tls);
        wasmos_net_tcp_close(&g_sock);
        return 1;
    }
    for (;;) {
        if (got == sizeof(response)) {
            break;
        }
        rc = block ? wasmos_tls_net_read(tls, &g_sock, response + got, sizeof(response) - got)
                   : loop_call(tls, call_read, response + got, sizeof(response) - got);
        if (rc <= 0) {
            break;
        }
        got += (uint32_t)rc;
    }
    print_body(response, got);
    print_code("end", rc);
    if (rc == WASMOS_ERR_TLS_CLOSED) {
        /* Answer the peer's close_notify with ours, and wait until net-stack
         * took it out of the TX ring before the socket closes. */
        printf("libtls_client: close %d\n", (int)wasmos_tls_net_close(tls, &g_sock));
    }
    (void)wasmos_tls_free(tls);
    wasmos_net_tcp_close(&g_sock);
    puts("libtls_client: done");
    return 0;
}
