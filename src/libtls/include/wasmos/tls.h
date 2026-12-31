#ifndef WASMOS_TLS_H
#define WASMOS_TLS_H

/* tls.h - the TLS client of libtls.wlp: TLS 1.2 and TLS 1.3 sessions that
 * verify the server's certificate chain and name, driven by a buffer pump.
 *
 * libtls.wlp is a native-backed library (docs/architecture/
 * 41-dynamic-libraries.md, "Native-Backed Libraries"): its native payload
 * runs mbedTLS 3.6, and a session's state, keys and secrets stay there. The
 * caller holds a session id, a positive int32_t, and nothing else.
 *
 * The library does no I/O. A session reads ciphertext only from what the
 * caller feeds it (wasmos_tls_feed) and writes ciphertext only into its
 * outgoing buffer, which the caller drains to the transport
 * (wasmos_tls_drain). No call blocks: a call that needs I/O answers
 *   WASMOS_ERR_TLS_WANT_READ   feed what the transport received, then call
 *                              again;
 *   WASMOS_ERR_TLS_WANT_WRITE  the outgoing buffer is full: drain it, then
 *                              call again with the same arguments.
 * Every call can leave ciphertext to send -- the handshake's messages, a
 * record, an alert that ends a failed session -- so a caller drains after
 * every call until wasmos_tls_drain returns 0, whatever the call returned.
 * wasmos/tls_net.h drives a session over a net-stack TCP socket.
 *
 * Verification is always on: the server's chain must lead to a certificate
 * of the trust store, and its certificate must name the host the session
 * was opened for. A DNS name is matched against the certificate's DNS
 * subjectAltNames (else its common name) and sent as SNI (RFC 6066, 3). An
 * IPv4 literal is matched against its iPAddress subjectAltNames only, and no
 * SNI is sent, which RFC 6066, 3 does not allow for an address. Certificate
 * dates are not checked: the library reads no clock (MBEDTLS_HAVE_TIME is
 * off), so an expired certificate verifies. The trust store is per process
 * and starts empty; load the system's (wasmos_tls_trust_system_async) or a
 * PEM bundle of the caller's (wasmos_tls_trust_pem) before the first
 * session.
 *
 * A session negotiates TLS 1.3 when the server offers it and TLS 1.2
 * otherwise, with an ECDHE key exchange (X25519, P-256 or P-384) and an
 * AES-GCM or ChaCha20-Poly1305 cipher suite.
 *
 * Every function returns 0, a count (>= 0), or a negative packed code: the
 * WASMOS_ERR_TLS_* codes (abi/errors.yaml, domain tls); the crypto domain's
 * WASMOS_ERR_CRYPTO_BAD_ARGS (a NULL buffer with a nonzero length, a host
 * name out of range), WASMOS_ERR_CRYPTO_NO_MEMORY (the library heap cannot
 * grow), WASMOS_ERR_CRYPTO_NO_ENTROPY (the kernel has no entropy: a
 * handshake needs randomness, so where random_get fails every handshake
 * does) and WASMOS_ERR_CRYPTO_FAILED; or a WASMOS_ERR_NLIB_* code when the
 * bridge to the native code fails. A session call that fails with anything
 * but WANT_READ or WANT_WRITE ends the session: every later call on it but
 * wasmos_tls_free answers the same code. */

#include <stdint.h>

#if defined(__wasm__)
#include "wasmos/libsys.h"
#endif

/* The CA bundle the system trust store comes from: the keyring reads it at its
 * start and answers its roots (KEYRING_IPC_CA_ROOTS_REQ); net-stack verifies
 * against the same file. */
#define WASMOS_TLS_SYSTEM_TRUST "/wasmos/system/net/certificates/ca-certs.pem"

/* Each direction's ciphertext buffer of a session, in bytes: 2^14 + 2048, the
 * largest TLSCiphertext fragment TLS 1.2 allows (RFC 5246, 6.2.3), which is
 * more than a TLS 1.3 record's with its 5-byte header (2^14 + 256 + 5, RFC
 * 8446, 5.2) and than any record mbedTLS writes. Neither direction needs a
 * whole record to fit: the session takes and hands out ciphertext in pieces,
 * so the size bounds only how much one feed or drain moves. */
#define WASMOS_TLS_BUFFER 18432u

/* The longest host name a session takes, in bytes (RFC 1035, 2.3.4). */
#define WASMOS_TLS_HOST_MAX 255u

/* Protocol versions, as wasmos_tls_version reports them (the wire values). */
#define WASMOS_TLS_VERSION_1_2 0x0303u
#define WASMOS_TLS_VERSION_1_3 0x0304u

#ifdef __cplusplus
extern "C" {
#endif

/* Adds the certificates of `len` bytes at `pem` -- a PEM bundle, or one DER
 * certificate -- to the process's trust store. A certificate the library
 * cannot parse (an algorithm it is built without) is skipped: no chain could
 * lead to it. Returns the number of certificates added (> 0), or
 * WASMOS_ERR_TLS_NO_TRUST when the bytes hold none it parses. Sessions open
 * already verify against the anchors added. */
int32_t wasmos_tls_trust_pem(const void* pem, uint32_t len);

/* The system trust store load runs on the caller's event loop, so it is
 * declared for wasm callers only; libtls.wlp's native payload includes this
 * header for the constants above. */
#if defined(__wasm__)
/* A load of the system trust store in flight: caller-owned, zeroed before
 * the first start, and kept until wasmos_tls_trust_system_finish. Its layout
 * is part of libtls.wlp's ABI: what else a load holds the library allocates
 * itself, from the start to the finish. */
typedef struct {
    wasmos_sys_wasm_ipc_future_t request;
    int32_t reply_endpoint;
    int32_t stage; /* 0 when idle */
} wasmos_tls_trust_load_t;

/* Starts loading the system trust store, the CA roots the keyring service
 * reads from WASMOS_TLS_SYSTEM_TRUST, without blocking: the keyring is looked
 * up through the process manager, then asked to write its roots into a
 * transfer buffer this process owns and lends it WRITE for the request
 * (KEYRING_IPC_CA_ROOTS_REQ), and asked again with a buffer of the size it
 * answers when the first is too small; each request is answered through
 * `loop`, whose endpoint is `reply_endpoint` (wasmos/libsys.h, the IPC
 * futures). Only a keyring endpoint whose process holds keyring.register is
 * asked. Returns the future that settles when the last answer arrives; the
 * caller keeps polling `loop` until it has, then calls
 * wasmos_tls_trust_system_finish, which releases the buffer. Once a load has
 * added roots, the future returned is settled already. Returns NULL, with
 * nothing in flight, for a NULL argument, a negative `reply_endpoint` or a
 * `load` already in flight. A `load` abandoned without its finish or
 * wasmos_tls_trust_system_cancel keeps its buffer for the life of the
 * process. */
wasmos_future_t* wasmos_tls_trust_system_async(wasmos_sys_event_loop_t* loop,
                                               wasmos_tls_trust_load_t* load,
                                               int32_t reply_endpoint);

/* After the future of wasmos_tls_trust_system_async settled: takes the
 * keyring's write access to the buffer back, checks the store in it whole
 * (wasmos_keyring_ca_store_t: a store out of bounds anywhere adds nothing),
 * adds each root to the trust store as a copy in the library heap, and
 * releases the buffer; a root the library cannot parse (an algorithm it is
 * built without) is skipped. Leaves `load` idle. Returns the number of roots
 * added (> 0), the same number again for a later load in the same process;
 * WASMOS_ERR_TLS_NO_TRUST when no keyring runs, it holds no root, its store
 * is malformed, or no root parses; WASMOS_ERR_TLS_TRUST_SOURCE when the
 * process registered as the keyring does not hold keyring.register;
 * WASMOS_FULL when the process manager's or the keyring's queue was full
 * (start again on a later turn of the loop); the code a request, the buffer
 * or the library failed with; WASMOS_ERR_TLS_PENDING, leaving `load` as it
 * was, while the future has not settled; or WASMOS_ERR_CRYPTO_BAD_ARGS for a
 * NULL `load` or one not in flight. Only
 * a load that adds a root counts as loaded: after any other answer a later
 * load asks the keyring again. A load the library heap ends part way
 * (WASMOS_ERR_CRYPTO_NO_MEMORY) keeps the roots it added, and a later load
 * adds the whole store again. */
int32_t wasmos_tls_trust_system_finish(wasmos_tls_trust_load_t* load);

/* Abandons a load whose answer is not wanted or does not come: takes the
 * keyring's write access to the buffer back, releases the buffer and what the
 * library holds for the load, and leaves `load` idle. A future not settled
 * yet rejects with WASMOS_ERR_TLS_CANCELLED; one settled already keeps its
 * result, and nothing is added from it. An answer that arrives later goes to
 * the loop's handler for its type, or to its default handler when none is
 * registered, and a keyring still writing finds its borrow
 * revoked. Does nothing for a NULL or idle `load`. */
void wasmos_tls_trust_system_cancel(wasmos_tls_trust_load_t* load);
#endif

/* Opens a client session for server `host`, NUL-terminated: a DNS name, or
 * the IPv4 literal the connection goes to. Returns the session id (> 0),
 * WASMOS_ERR_TLS_NO_TRUST when the trust store is empty, or
 * WASMOS_ERR_CRYPTO_BAD_ARGS for a NULL or empty host, one longer than
 * WASMOS_TLS_HOST_MAX, or one with a ':' (an IPv6 literal: WASMOS networking
 * is IPv4). The handshake starts at the first wasmos_tls_handshake,
 * wasmos_tls_read or wasmos_tls_write. */
int32_t wasmos_tls_client(const char* host);

/* Ends session `tls` without a close_notify and forgets its id. Returns 0, or
 * WASMOS_ERR_TLS_BAD_SESSION. */
int32_t wasmos_tls_free(int32_t tls);

/* Gives the session up to `len` bytes of ciphertext the transport received.
 * Returns the number taken, which is less than `len` when the incoming buffer
 * (WASMOS_TLS_BUFFER) fills: run the session, then feed the rest. `len` 0
 * tells the session the transport has ended; a read that then runs out of
 * ciphertext answers WASMOS_ERR_TLS_EOF, never WANT_READ. */
int32_t wasmos_tls_feed(int32_t tls, const void* in, uint32_t len);

/* Moves up to `cap` bytes of the session's outgoing ciphertext to `out`, for
 * the caller to send in order. Returns the count moved, 0 when none waits. */
int32_t wasmos_tls_drain(int32_t tls, void* out, uint32_t cap);

/* Returns the number of outgoing ciphertext bytes waiting to be drained. */
int32_t wasmos_tls_pending(int32_t tls);

/* Runs the handshake as far as the ciphertext fed allows. Returns 0 once it
 * is complete, WANT_READ or WANT_WRITE, or the code that ended it:
 * WASMOS_ERR_TLS_CERT_UNTRUSTED, CERT_HOSTNAME or CERT_INVALID when the
 * server's certificate does not verify, HANDSHAKE when the two sides agree on
 * no version, suite or group, ALERT, PROTOCOL, EOF, or a crypto-domain code.
 * A code other than WANT_READ and WANT_WRITE that a handshake, read, write
 * or close_notify answered ends the session and is latched: each of those
 * four answers it from then on -- this one too, even after a completed
 * handshake -- while feed, drain and pending go on working, so that an
 * alert the session queued can still be sent (wasmos_tls_close_notify keeps
 * answering the peer's close_notify). */
int32_t wasmos_tls_handshake(int32_t tls);

/* Writes up to `cap` (> 0) bytes of plaintext the peer sent to `out`,
 * completing the handshake first. Returns the count (> 0), WANT_READ,
 * WANT_WRITE, WASMOS_ERR_TLS_CLOSED once the peer has sent close_notify,
 * WASMOS_ERR_TLS_EOF when the transport ended before it, or a code
 * wasmos_tls_handshake answers. */
int32_t wasmos_tls_read(int32_t tls, void* out, uint32_t cap);

/* Encrypts up to `len` bytes of plaintext at `in` into the outgoing buffer,
 * completing the handshake first. Returns the count taken (> 0; less than
 * `len` when it exceeds one record), WANT_READ, WANT_WRITE, or a code
 * wasmos_tls_handshake answers. After WANT_READ or WANT_WRITE, call again
 * with the same `in` and `len` (mbedTLS may hold part of them already). */
int32_t wasmos_tls_write(int32_t tls, const void* in, uint32_t len);

/* Queues the close_notify alert that ends this side of the session cleanly
 * -- also the answer to the peer's, after a read returned
 * WASMOS_ERR_TLS_CLOSED. Returns 0 once it is queued (drain it to the
 * transport), WANT_WRITE (drain, then call again), WASMOS_ERR_TLS_CLOSED when
 * this side's close_notify was queued already, or the latched or fatal code
 * of a session that has ended. After it, wasmos_tls_write answers
 * WASMOS_ERR_TLS_CLOSED; reads go on until the peer's close_notify. */
int32_t wasmos_tls_close_notify(int32_t tls);

/* The protocol version a completed handshake negotiated:
 * WASMOS_TLS_VERSION_1_2 or WASMOS_TLS_VERSION_1_3, or 0 before then. */
int32_t wasmos_tls_version(int32_t tls);

/* The IANA number of the cipher suite a completed handshake negotiated
 * (RFC 8446, B.4: 0x1301 TLS_AES_128_GCM_SHA256), or 0 before then. */
int32_t wasmos_tls_ciphersuite(int32_t tls);

#ifdef __cplusplus
}
#endif

#endif
