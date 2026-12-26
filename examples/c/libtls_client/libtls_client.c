/* libtls_client - an HTTPS GET through libtls.wlp's TLS client (wasmos/tls.h)
 * over a net-stack TCP socket: the TLS runs in this process, net-stack
 * carries plain TCP (docs/architecture/41-dynamic-libraries.md,
 * "Native-Backed Libraries").
 *
 * Usage: libtls_client <ipv4> <port> <host> [loop|block]
 *                      [echo <bytes> | upload <bytes> | pause <seconds> |
 *                       hold <seconds> | late]
 *
 * It loads the system trust store, the CA roots the keyring answers, on its
 * event loop (wasmos_tls_trust_system_async), as two loads in flight at once,
 * then a third after them, which the process answers from the roots it added
 * without asking the keyring again. With `pause` it then waits <seconds>
 * before it connects, so the keyring can be restarted under a process that
 * holds its trust already. With `hold` it waits <seconds> between the first
 * two loads' answers and their finish, so the keyring can end after it
 * answered and before the loads take their roots. It connects to <ipv4>:<port> and opens a
 * session for <host>: the name the server's certificate must carry, sent as
 * SNI when it is a DNS name. Then it sends "GET / HTTP/1.0" and prints the
 * response body, or with `echo` sends <bytes> bytes of a fixed pattern
 * (echo_byte), reads as many back, checks them, and closes the session with
 * its own close_notify. With `upload` it sends <bytes> bytes of the same
 * pattern while the server sends nothing back, then reads the server's
 * one-line answer up to its close_notify: only net-stack's
 * NET_IPC_TX_SPACE_NOTIFY ends a wait for room in the full TX ring then, as
 * no data arrives to wake it. With `late` it waits LATE_MS after sending the GET
 * before it reads, so whatever the server does in that time -- its response,
 * its close_notify and a reset -- has all arrived before the first read. In
 * `loop` mode, the default, it drives the session as
 * event-loop code does: it calls the session functions, moves ciphertext with
 * wasmos_tls_net_pump, and parks on a select set over the socket's endpoint
 * when the session waits for the peer. In `block` mode it uses the blocking
 * helpers of wasmos/tls_net.h.
 *
 * It prints, each on a line of its own and prefixed "libtls_client: ":
 *   entropy available|unavailable   whether random_get serves randomness
 *   trust-api ok|FAIL ...           a load finished early (PENDING), then
 *                                   cancelled (CANCELLED, then idle)
 *   trust <n>                       wasmos_tls_trust_system_finish's result
 *   trust-again <n>                 its result for the load in flight with it
 *   trust-later <n> settled|asked   its result for the load after them, and
 *                                   whether that load's future had settled
 *                                   when it was returned (the keyring was
 *                                   not asked again)
 *   paused, resumed                 around the pause, with `pause`
 *   holding, held                   around the hold, with `hold`
 *   refusals ok|FAIL ...            the session calls' argument refusals
 *   handshake ok <version> <suite>  hex, after a completed handshake, or
 *   handshake <code> <name>         the code that ended it, then
 *   latched ok|FAIL ...             whether later calls answer that code
 *   body <text>                     the response body
 *   end <code> <name>               how the stream ended
 *   echo ok <n>                     the echo came back whole, or
 *   echo mismatch <offset>          its first wrong byte, or
 *   echo <code> <name>              the code that ended it
 *   upload sent <n>                 an upload's bytes are all in the session
 *                                   and the TX ring, or
 *   upload <code> <name>            the code that ended it, then
 *   upload reply <text>             the server's answer
 *   close <code>                    after this side's close_notify went out
 *   after-close <write> <close>     a write and a second close_notify then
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
/* The plaintext one wasmos_tls_write is offered in echo mode: more than one
 * record (2^14 bytes) and than the session's WASMOS_TLS_BUFFER, so a write
 * answers WANT_WRITE until the ciphertext before it is drained. */
#define ECHO_CHUNK 32768u
/* How many times a trust load that found a queue full starts again. */
#define TRUST_LOAD_TRIES 8
/* How long `late` waits before reading, in milliseconds. */
#define LATE_MS 3000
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

/* Byte `i` of the echo pattern; tests/test_libtls_client_e2e.py computes the
 * same. */
static uint8_t echo_byte(uint32_t i) {
    return (uint8_t)((i * 2654435761u) >> 24);
}

/* Seconds the first round of loads waits between its answers and its
 * finish (`hold`); 0 once it has. */
static uint32_t g_hold;

/* Starts `count` loads of the system trust store from the keyring on the
 * lookup loop, whose endpoint receives the replies, all in flight at once,
 * waits for each, and finishes them in order: their results in `out`, a load
 * that cannot start answering WASMOS_ERR_TLS_NO_TRUST. A round in which a
 * load found a queue full starts again, after a yield. `*at_once` says
 * whether every future of the last round had settled when it was returned. */
static void load_trust(int32_t reply_ep, int count, int32_t* out, int* at_once) {
    static wasmos_tls_trust_load_t loads[2];
    for (int tries = 0; tries < TRUST_LOAD_TRIES; ++tries) {
        wasmos_future_t* futures[2] = {NULL, NULL};
        int full = 0;
        for (int i = 0; i < count; ++i) {
            futures[i] = wasmos_tls_trust_system_async(&g_loop, &loads[i], reply_ep);
        }
        *at_once = 1;
        for (int i = 0; i < count; ++i) {
            *at_once &= futures[i] != NULL && wasmos_future_poll(futures[i], NULL, NULL);
        }
        for (int i = 0; i < count; ++i) {
            uintptr_t value = 0;
            if (futures[i] != NULL) {
                (void)await_future(futures[i], &value);
            }
        }
        if (g_hold > 0u) {
            puts("libtls_client: holding");
            (void)wasmos_sched_sleep_ms((int32_t)(g_hold * 1000u));
            puts("libtls_client: held");
            g_hold = 0;
        }
        for (int i = 0; i < count; ++i) {
            out[i] = futures[i] == NULL ? WASMOS_ERR_TLS_NO_TRUST
                                        : wasmos_tls_trust_system_finish(&loads[i]);
            full |= out[i] == WASMOS_FULL;
        }
        if (!full) {
            return;
        }
        /* TODO(#1062): no event says the process manager's or the keyring's
         * queue has room again, so the next start only follows a yield. */
        (void)wasmos_sched_yield();
    }
}

/* The trust-load calls that need no answer from the keyring: finishing a
 * load before its future settled, and abandoning it. Prints "trust-api ok" or
 * the codes. */
static void check_trust_api(int32_t reply_ep) {
    static wasmos_tls_trust_load_t load;
    int32_t status = 0;
    uintptr_t value = 0;
    wasmos_future_t* future = wasmos_tls_trust_system_async(&g_loop, &load, reply_ep);
    int32_t early = wasmos_tls_trust_system_finish(&load);
    wasmos_tls_trust_system_cancel(&load);
    int settled = future != NULL && wasmos_future_poll(future, &status, &value);
    int32_t idle = wasmos_tls_trust_system_finish(&load);
    if (future != NULL && early == WASMOS_ERR_TLS_PENDING && settled &&
        status == WASMOS_ERR_TLS_CANCELLED && idle == WASMOS_ERR_CRYPTO_BAD_ARGS) {
        puts("libtls_client: trust-api ok");
    } else {
        printf("libtls_client: trust-api FAIL %d %d %d %d\n",
               (int)early,
               settled,
               (int)status,
               (int)idle);
    }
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

/* Waits for the socket's next doorbell after a pump that moved nothing:
 * NET_IPC_RX_NOTIFY (bytes arrived) or NET_IPC_TX_SPACE_NOTIFY (the full TX
 * ring has room; a pump that leaves ciphertext in the session armed the wait
 * net-stack answers with it). The doorbells queued so far are dropped and the
 * pump run again first, so one that arrives after that pump is still queued
 * when the wait starts. A TX doorbell still owed after that pump (net-stack's
 * queue was full) is not waited on -- nothing would answer it -- but given a
 * turn, and the next pump rings it again. Returns the pump's count or code. */
static int32_t park(int32_t tls) {
    drop_doorbells();
    int32_t moved = wasmos_tls_net_pump(tls, &g_sock);
    if (moved == 0) {
        if (g_sock.tx_doorbell_owed) {
            /* TODO(#1062): no event says net-stack's queue has room again,
             * so this yields until the pump's doorbell is taken. */
            (void)wasmos_sched_yield();
        } else {
            wait_socket();
        }
    }
    return moved;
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
            /* Whatever the call left, an alert included, goes out, until the
             * pump fails: a reset or closed socket takes nothing more. */
            while (moved >= 0 && wasmos_tls_pending(tls) > 0) {
                moved = moved == 0 ? park(tls) : wasmos_tls_net_pump(tls, &g_sock);
            }
            return rc;
        }
        if (moved < 0) {
            return moved;
        }
        if (moved == 0) {
            /* The session waits for the peer, or for room in the full TX
             * ring; either way a doorbell ends the wait. */
            moved = park(tls);
            if (moved < 0) {
                return moved;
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

/* Echo mode as event-loop code: writes go out and reads come in
 * interleaved, so neither direction waits for the other to finish. Returns
 * `total`, the code that ended it, or -1 after printing the first wrong
 * byte. */
static int32_t loop_echo(int32_t tls, uint32_t total) {
    static uint8_t out[ECHO_CHUNK];
    static uint8_t in[ECHO_CHUNK];
    uint32_t sent = 0;
    uint32_t got = 0;
    while (got < total) {
        int progress = 0;
        if (sent < total) {
            /* After WANT_READ or WANT_WRITE the same bytes are offered again,
             * as wasmos_tls_write requires. */
            uint32_t len = total - sent < ECHO_CHUNK ? total - sent : ECHO_CHUNK;
            for (uint32_t i = 0; i < len; ++i) {
                out[i] = echo_byte(sent + i);
            }
            int32_t n = wasmos_tls_write(tls, out, len);
            if (n > 0) {
                sent += (uint32_t)n;
                progress = 1;
            } else if (n != WASMOS_ERR_TLS_WANT_READ && n != WASMOS_ERR_TLS_WANT_WRITE) {
                return n;
            }
        }
        for (;;) {
            int32_t n = wasmos_tls_read(tls, in, sizeof(in));
            if (n == WASMOS_ERR_TLS_WANT_READ || n == WASMOS_ERR_TLS_WANT_WRITE) {
                break;
            }
            if (n < 0) {
                return n;
            }
            for (int32_t i = 0; i < n; ++i) {
                if (in[i] != echo_byte(got + (uint32_t)i)) {
                    printf("libtls_client: echo mismatch %u\n", (unsigned)(got + (uint32_t)i));
                    return -1;
                }
            }
            got += (uint32_t)n;
            progress = 1;
        }
        int32_t moved = wasmos_tls_net_pump(tls, &g_sock);
        if (moved < 0) {
            return moved;
        }
        if (moved > 0 || progress) {
            continue;
        }
        moved = park(tls);
        if (moved < 0) {
            return moved;
        }
    }
    return (int32_t)total;
}

/* Echo mode through the blocking helpers: each chunk is written whole, then
 * read back whole. Returns as loop_echo. */
static int32_t block_echo(int32_t tls, uint32_t total) {
    static uint8_t out[ECHO_CHUNK];
    static uint8_t in[ECHO_CHUNK];
    uint32_t done = 0;
    while (done < total) {
        uint32_t len = total - done < ECHO_CHUNK ? total - done : ECHO_CHUNK;
        for (uint32_t i = 0; i < len; ++i) {
            out[i] = echo_byte(done + i);
        }
        int32_t rc = wasmos_tls_net_write(tls, &g_sock, out, len);
        if (rc < 0) {
            return rc;
        }
        for (uint32_t got = 0; got < len;) {
            rc = wasmos_tls_net_read(tls, &g_sock, in + got, len - got);
            if (rc < 0) {
                return rc;
            }
            got += (uint32_t)rc;
        }
        for (uint32_t i = 0; i < len; ++i) {
            if (in[i] != out[i]) {
                printf("libtls_client: echo mismatch %u\n", (unsigned)(done + i));
                return -1;
            }
        }
        done += len;
    }
    return (int32_t)total;
}

/* The session calls' refusals of bad arguments, which need no peer, and of a
 * freed session's id once another session took its slot. */
static int check_refusals(void) {
    char longname[WASMOS_TLS_HOST_MAX + 2u];
    memset(longname, 'a', sizeof(longname) - 1u);
    longname[sizeof(longname) - 1u] = '\0';
    int32_t empty = wasmos_tls_client("");
    int32_t toolong = wasmos_tls_client(longname);
    int32_t ipv6 = wasmos_tls_client("fe80::1");
    int32_t badfree = wasmos_tls_free(0x7FFF0001);
    int32_t badfeed = wasmos_tls_feed(1, 0, 1u);
    int32_t first = wasmos_tls_client("first.example");
    (void)wasmos_tls_free(first);
    int32_t second = wasmos_tls_client("second.example");
    int32_t stale = wasmos_tls_handshake(first);
    (void)wasmos_tls_free(second);
    if (empty == WASMOS_ERR_CRYPTO_BAD_ARGS && toolong == WASMOS_ERR_CRYPTO_BAD_ARGS &&
        ipv6 == WASMOS_ERR_CRYPTO_BAD_ARGS && badfree == WASMOS_ERR_TLS_BAD_SESSION &&
        badfeed == WASMOS_ERR_TLS_BAD_SESSION && first > 0 && second > 0 && second != first &&
        stale == WASMOS_ERR_TLS_BAD_SESSION) {
        puts("libtls_client: refusals ok");
        return 0;
    }
    printf("libtls_client: refusals FAIL %d %d %d %d %d %d %d %d\n",
           (int)empty,
           (int)toolong,
           (int)ipv6,
           (int)badfree,
           (int)badfeed,
           (int)first,
           (int)second,
           (int)stale);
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

/* The HTTP exchange: a GET, the response body, and the answer to the
 * server's close_notify. */
static void run_get(int32_t tls, int block, int late, const char* host) {
    static char response[4096];
    uint32_t got = 0;
    char request[WASMOS_TLS_HOST_MAX + 64u];
    int len = snprintf(
        request, sizeof(request), "GET / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
    int32_t rc = block ? wasmos_tls_net_write(tls, &g_sock, request, (uint32_t)len)
                       : loop_write_all(tls, request, (uint32_t)len);
    if (rc != len) {
        print_code("write", rc);
        return;
    }
    if (late) {
        (void)wasmos_sched_sleep_ms(LATE_MS);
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
}

/* The upload exchange: `total` bytes of the echo pattern go out while the
 * server sends nothing back, then its one-line answer is read up to its
 * close_notify, which ours answers. */
static void run_upload(int32_t tls, int block, uint32_t total) {
    static uint8_t out[ECHO_CHUNK];
    static char reply[64];
    uint32_t done = 0;
    while (done < total) {
        uint32_t len = total - done < ECHO_CHUNK ? total - done : ECHO_CHUNK;
        for (uint32_t i = 0; i < len; ++i) {
            out[i] = echo_byte(done + i);
        }
        int32_t rc = block ? wasmos_tls_net_write(tls, &g_sock, out, len)
                           : loop_write_all(tls, (const char*)out, len);
        if (rc < 0) {
            print_code("upload", rc);
            return;
        }
        done += len;
    }
    printf("libtls_client: upload sent %u\n", (unsigned)total);
    uint32_t got = 0;
    int32_t rc = 0;
    while (got < sizeof(reply) - 1u) {
        rc = block ? wasmos_tls_net_read(tls, &g_sock, reply + got, sizeof(reply) - 1u - got)
                   : loop_call(tls, call_read, reply + got, sizeof(reply) - 1u - got);
        if (rc <= 0) {
            break;
        }
        got += (uint32_t)rc;
    }
    reply[got] = '\0';
    printf("libtls_client: upload reply %s\n", reply);
    print_code("end", rc);
    if (rc == WASMOS_ERR_TLS_CLOSED) {
        printf("libtls_client: close %d\n", (int)wasmos_tls_net_close(tls, &g_sock));
    }
}

/* The echo exchange, ended by this side's close_notify. */
static void run_echo(int32_t tls, int block, uint32_t total) {
    int32_t rc = block ? block_echo(tls, total) : loop_echo(tls, total);
    if (rc == (int32_t)total) {
        printf("libtls_client: echo ok %u\n", (unsigned)total);
    } else if (rc != -1) {
        print_code("echo", rc);
        return;
    } else {
        return;
    }
    printf("libtls_client: close %d\n", (int)wasmos_tls_net_close(tls, &g_sock));
    int32_t write = wasmos_tls_write(tls, "x", 1u);
    int32_t again = wasmos_tls_close_notify(tls);
    printf("libtls_client: after-close %d %d\n", (int)write, (int)again);
}

int main(int argc, char** argv) {
    uint32_t addr = 0;
    uint32_t echo = 0;
    uint32_t upload = 0;
    uint32_t pause = 0;
    int block = argc >= 5 && strcmp(argv[4], "block") == 0;
    int late = argc >= 6 && strcmp(argv[5], "late") == 0;
    if (argc >= 7) {
        uint32_t n = 0;
        for (const char* p = argv[6]; *p >= '0' && *p <= '9'; ++p) {
            n = n * 10u + (uint32_t)(*p - '0');
        }
        if (strcmp(argv[5], "echo") == 0) {
            echo = n;
        } else if (strcmp(argv[5], "upload") == 0) {
            upload = n;
        } else if (strcmp(argv[5], "pause") == 0) {
            pause = n;
        } else if (strcmp(argv[5], "hold") == 0) {
            g_hold = n;
        }
    }
    if (argc < 4 || parse_ipv4(argv[1], &addr) != 0) {
        puts("libtls_client: usage: libtls_client <ipv4> <port> <host> [loop|block] "
             "[echo <bytes> | upload <bytes> | pause <seconds> | hold <seconds> | late]");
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
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_ep) != 0) {
        puts("libtls_client: setup failed");
        return 1;
    }

    check_trust_api(ctl_ep);
    int32_t pair[2];
    int32_t later = 0;
    int at_once = 0;
    load_trust(ctl_ep, 2, pair, &at_once);
    load_trust(ctl_ep, 1, &later, &at_once);
    printf("libtls_client: trust %d\n", (int)pair[0]);
    printf("libtls_client: trust-again %d\n", (int)pair[1]);
    printf("libtls_client: trust-later %d %s\n", (int)later, at_once ? "settled" : "asked");
    if (check_refusals() != 0 || pair[0] <= 0) {
        return 1;
    }
    if (pause > 0u) {
        puts("libtls_client: paused");
        (void)wasmos_sched_sleep_ms((int32_t)(pause * 1000u));
        puts("libtls_client: resumed");
    }

    static wasmos_sys_svc_await_t stack_await;
    uintptr_t stack_ep = 0;
    if (await_future(wasmos_sys_svc_await_start(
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
        /* The code is latched: later calls answer it too. */
        int32_t again = wasmos_tls_handshake(tls);
        int32_t write = wasmos_tls_write(tls, "x", 1u);
        if (again == rc && write == rc) {
            puts("libtls_client: latched ok");
        } else {
            printf("libtls_client: latched FAIL %d %d\n", (int)again, (int)write);
        }
    } else {
        printf("libtls_client: handshake ok %04x %04x\n",
               (unsigned)wasmos_tls_version(tls),
               (unsigned)wasmos_tls_ciphersuite(tls));
        if (echo > 0u) {
            run_echo(tls, block, echo);
        } else if (upload > 0u) {
            run_upload(tls, block, upload);
        } else {
            run_get(tls, block, late, host);
        }
    }
    (void)wasmos_tls_free(tls);
    wasmos_net_tcp_close(&g_sock);
    puts("libtls_client: done");
    return rc == 0 ? 0 : 1;
}
