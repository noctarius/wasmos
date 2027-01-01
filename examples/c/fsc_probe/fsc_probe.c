/* fsc_probe - the test-only channel client of fs-manager
 * (docs/architecture/33-completion-ports.md, "First User: fs-manager", "How
 * fs-manager serves channels"; tests/test_fs_channel.py).
 *
 * It looks fs.vfs up, opens a completion channel to it with the client
 * library of wasmos/chan.h -- 4 KiB SQ, 32 CQ slots, 256 bytes inline, a 64 KiB
 * result buffer of variable slices -- and runs one mode, printing
 * "[fsc] <step> ..." lines:
 *
 *   fsc_probe proto <dir>
 *     The FS_IPC_* requests of the channel protocol against files it creates
 *     in the writable directory <dir>, one line per step, "status=<s> ok" or
 *     what differed; "[fsc] done ok" when every step matched:
 *       open        OPEN <dir>/fsc.txt O_CREAT|O_RDWR|O_TRUNC: the fd
 *       winline     WRITE of 13 bytes carried in the record
 *       wattached   WRITE of 5000 bytes at offset 1024 of a buffer it attached
 *                   READ|WRITE (an input target)
 *       seek        SEEK to 0
 *       rinline     READ of 13 bytes, an INLINE result
 *       rslice      READ of 1000 bytes into a slice of the result buffer
 *       rattached   READ of the next 4000 bytes into the attached buffer
 *       boundary    after a SEEK to 0, a READ of exactly inline_bytes (256,
 *                   INLINE) and one of 257 (a slice), each the right bytes
 *       stat        STAT: size and mode
 *       statmissing STAT of <dir>/fscnone, which does not exist: FS_NOT_FOUND
 *       ordered     after a SEEK to 0, READ 13, READ 13, SEEK 0, READ 13 on one
 *                   descriptor, submitted at once: bytes 0-13, 13-26, then
 *                   0-13 again, so they applied in submission order
 *       closebehind READ 13 twice on one descriptor and a CLOSE of a second
 *                   descriptor submitted at once: the second READ waits for
 *                   the first, the CLOSE behind it for that, and all three
 *                   complete
 *       burst       12 STATs submitted at once: more than fs-manager's 8
 *                   counted requests per context; all complete
 *       chdir       CHDIR <dir>: the resolved path is the result
 *       chdirbig    CHDIR into <dir>/fscdir with result_max 4: refused
 *                   RESULT_TOO_LARGE, and a relative STAT afterwards still
 *                   resolves in <dir>, so the working directory did not move
 *       readdir     READDIR of the working directory, an INLINE result: the
 *                   listing names fsc.txt and the cursor (reply[3]) is 0
 *       readdirslice CHDIR /wasmos/examples and READDIR into a 300-byte slice:
 *                   the cursor arrives, and a READDIR from it continues
 *       readlink    SYMLINK fsc.lnk -> fsc.txt, READLINK: the target; with
 *                   result_max 3: RESULT_TOO_LARGE
 *       readpath    READ_PATH fsc.txt with result_max 64: the first 64 bytes
 *       badreq      FSMGR_IPC_QUERY_MOUNTS_REQ: BAD_REQUEST
 *       close       CLOSE, then a READ on the closed fd: FS_BAD_FD
 *
 *   fsc_probe stream
 *     Against /sys/test/echo, the stream examples/c/sysfs_probe serves: two
 *     descriptors each get a READ that waits, and a second READ on each is
 *     refused FS_BUSY ("streambusy"); a WRITE on a third descriptor completes
 *     while both wait, and exactly one waiting READ gets its bytes ("feed");
 *     a CLOSE of the descriptor whose READ still waits ends that READ with an
 *     error and completes itself ("streamclose").
 *
 *   fsc_probe flood <file> <tag> <stopdir>
 *     Opens <file> 8 times and keeps 3 READs of 2048 bytes queued on each
 *     descriptor (24 in the SQ, at most 8 forwarded at a time), with a STAT of
 *     <stopdir> every 64 READs, until that STAT succeeds; then lets the READs
 *     drain, closes every descriptor and prints "[fsc] flood tag=<tag> done
 *     reads=N failed=F", F counting every READ, SEEK or CLOSE that did not
 *     succeed. "[fsc] flood tag=<tag> running" follows the opens.
 *
 *   fsc_probe ipcflood <path> <count> <tag> <stopdir>
 *     Sends <count> plain-IPC FS_IPC_STAT_REQ of <path> to fs.vfs at once,
 *     collects every answer, and repeats until libc's stat() of <stopdir>
 *     succeeds: "[fsc] ipcflood tag=<tag> done rounds=R refused=N other=O",
 *     N counting the answers WASMOS_ERR_FS_NOT_AUTHORIZED, O every other
 *     answer, every send that failed and every answer still missing after
 *     FSC_DEADLINE_MS without one. fs-manager serves FS_IPC_* as plain
 *     IPC to the process manager alone, so the flood is pressure on its
 *     service endpoint, never work at a backend. "[fsc] ipcflood tag=<tag>
 *     running" follows the first round.
 *
 *   fsc_probe ipcrefused <path> [forge]
 *     No channel: sends fs.vfs one plain-IPC FS_IPC_STAT_REQ of <path> and
 *     prints "[fsc] ipcrefused forged=<0|1> status=<s>", <s> "ok" for an
 *     FS_IPC_RESP or the FS_IPC_ERROR's code. With `forge` the send names the
 *     process manager's endpoint as its source, the one thing fs-manager
 *     tells the process manager by (its owner); <s> is then the send's own
 *     result, "DENIED" when the kernel refuses a source endpoint the sender
 *     does not own, "ok" when a forged request reached fs-manager.
 *
 *   fsc_probe resolveflood <path> <count> <rounds>
 *     No channel: sends fs.vfs <count> plain-IPC FSMGR_IPC_UNMOUNT_REQs of
 *     <path> (a directory nothing is mounted at) at once, collects every
 *     answer, and repeats until one is refused WASMOS_ERR_FS_MOUNT_PENDING
 *     or <rounds> rounds are spent: "[fsc] resolveflood rounds=R pending=P
 *     nobackend=N other=O". fs-manager holds one resolving STAT per context
 *     at a time, so an UNMOUNT that arrives while the probe's earlier one
 *     resolves is refused MOUNT_PENDING; one resolved finds no mount
 *     (NO_BACKEND). O counts every other answer, every send that failed and
 *     every answer missing after FSC_DEADLINE_MS without one.
 *
 *   fsc_probe mount2 <self> <dirA> <dirB>
 *     No channel: two processes' plain-IPC FSMGR_IPC_MOUNT_REQs resolving at
 *     once, so the per-context bound on resolving lookups (doc 33, "Plain
 *     IPC") refuses neither. It makes a chain of FSC_MOUNT_LINKS symbolic
 *     links <dirA>.l0 -> <dirA>.l1 -> ... -> <dirA>, spawns <self> as
 *     "mountpeer <dirB> <endpoint>" and, once the peer reports ready, sends a
 *     MOUNT of a tmpfs at <dirA>.l0, then tells the peer to send its own.
 *     fs-manager takes the probe's MOUNT first (it was queued first) and
 *     follows every link of its path with a STAT of its own (doc 18,
 *     "Redirect"); the peer's MOUNT resolves in one STAT and is placed. Its
 *     backend never registers (FSC_HELD_FSTYPE), so that placement stays in
 *     progress until fs-manager's 15 s mount deadline, and the probe's MOUNT
 *     reaches placement inside it and is refused there. Prints "[fsc] mount2
 *     first=<status> second=<status>", first the probe's MOUNT and second
 *     the peer's ("none" when its answer is missing after FSC_MOUNT_HOLD_MS),
 *     then "[fsc] mount2 ms first=<ms> second=<ms>", when each answer
 *     arrived counted from the probe's send, at the scheduler tick's
 *     resolution (-1 for a missing one), and removes the links.
 *
 *   fsc_probe replystall <tag> <stopdir>
 *     No channel: never takes a message off its endpoint and keeps sending
 *     fs.vfs plain-IPC FSMGR_IPC_QUERY_MOUNTS_REQs naming no buffer, each
 *     answered at intake with FS_IPC_ERROR WASMOS_ERR_FS_BAD_ARGS and no
 *     record. Its 32-slot endpoint is full after the first 32 answers, so
 *     every later answer finds it full; a send fs.vfs's full queue refuses is
 *     tried again after a yield. "[fsc] replystall tag=<tag> running" once
 *     FSC_STALL_RUNNING requests were taken; libc's stat() of <stopdir> every
 *     FSC_STALL_STAT_EVERY requests ends it; it then removes <stopdir> and
 *     prints "[fsc] replystall tag=<tag> done sent=N". fs-manager answers a
 *     process other than the process manager with one send (#1233), so the
 *     full endpoint costs it nothing.
 *
 *   fsc_probe epflood <service> <tag> <stopdir>
 *     No channel: looks <service> up by name and keeps every OTHER message
 *     endpoint its process owns full, the way any stranger can, since a send
 *     needs no permission and endpoint ids are small numbers
 *     (docs/architecture/09-process-and-ipc.md). The endpoints are found by
 *     asking ipc_endpoint_owner of every id below FSC_EPFLOOD_SCAN. Each is
 *     filled with FSC_EPFLOOD_MSG, a type no service defines, and one refused
 *     for a reason other than a full queue is dropped; those that take a
 *     message again during FSC_EPFLOOD_SETTLE_MS of sends, the ones their
 *     owner drains, are the targets (all of them when none does): "[fsc]
 *     epflood tag=<tag> targets=N" (N = 0 ends the mode). The targets then
 *     get FSC_EPFLOOD_MSG as fast as the kernel takes it, with no yield;
 *     "[fsc] epflood tag=<tag> running" once a send to every target was
 *     refused full. libc's stat() of <stopdir> every FSC_EPFLOOD_STAT_EVERY
 *     passes over the targets ends it, and so does a pass on which every
 *     target refused for a reason other than a full queue (its owner ended:
 *     "[fsc] epflood tag=<tag> targets gone"); it then removes <stopdir> and
 *     prints "[fsc] epflood tag=<tag> done sent=S full=F".
 *
 *   fsc_probe statlatency <path> <count>
 *     No channel of its own: <count> libc stat()s of <path>, one after
 *     another, timed at the scheduler tick's resolution: "[fsc] statlatency
 *     count=N failed=F total_ms=T max_ms=M".
 *
 *   fsc_probe mountpeer <dir> <endpoint>
 *     mount2's peer: sends FSC_PEER_READY to <endpoint>, waits for
 *     FSC_PEER_GO from it, sends a plain-IPC FSMGR_IPC_MOUNT_REQ of
 *     FSC_HELD_FSTYPE at <dir> and reports the answer's status in
 *     FSC_PEER_DONE.
 *
 *   fsc_probe exit <file>
 *     Opens <file> 8 times, then submits 3 READs on each descriptor and 8
 *     more OPENs of <file>, prints "[fsc] exit submitted 32" and exits with
 *     them in flight.
 *
 *   fsc_probe closeread <file>
 *     Opens <file>, submits a READ of 60000 bytes into a zeroed buffer it
 *     attached and closes the channel at once. The library ends a request
 *     with an attached range at the close's acknowledgement, which fs-manager
 *     sends only once the backend's READ completed, so the range then holds
 *     the file's bytes: "[fsc] closeread read=<status> range=<match|zero|
 *     differs> close=<status>", the range compared with <file>'s first 4096
 *     bytes read with libc afterwards.
 *
 *   fsc_probe copy <src> <dst>
 *     No channel: copies <src> to <dst> with libc, "[fsc] copy bytes=N ok".
 *
 *   fsc_probe create <path>
 *     No channel: libc open() of <path> O_WRONLY|O_CREAT|O_TRUNC, closed at
 *     once: "[fsc] create status=<s>", <s> "ok" or the packed code's name
 *     (fs.READ_ONLY from a read-only mount, tests/test_boot_read_only.py).
 *
 * The channel modes never wait for one answer: each request's callback
 * advances the mode, and the loop parks on the doorbell and its endpoint. */
#include <stdint.h>

#include "fcntl.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "sys/stat.h"
#include "unistd.h"
#include "wasmos/api.h"
#include "wasmos/chan.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* The flood's STATs carry request ids from here up; g_loop's intents draw
 * theirs from 1, far below. */
#define FSC_IPC_REQUEST_BASE 0x46530000
#define FSC_LOOP_REQUEST_BASE 1
/* mount2 and its peer: message types only these two processes exchange, on
 * their g_endpoints. READY (peer to mount2) carries nothing; GO (mount2 to
 * peer) nothing; DONE (peer to mount2) arg0 = the status of the peer's MOUNT. */
#define FSC_PEER_READY 0x46531000
#define FSC_PEER_GO 0x46531001
#define FSC_PEER_DONE 0x46531002
/* mount2: the links fs-manager follows before the probe's MOUNT is placed,
 * under FSMGR_SYMLINK_HOPS (40). */
#define FSC_MOUNT_LINKS 32u
/* mount2's peer: a FAT mount on a disk no block driver serves. fs-fat waits
 * for that disk in the block class and never registers, so fs-manager keeps
 * the placement in progress for FSMGR_MOUNT_TIMEOUT_MS (15 s), then answers
 * WASMOS_ERR_FS_NOT_READY and retracts the unit. mount2 waits FSC_MOUNT_HOLD_MS
 * for that answer. */
#define FSC_HELD_FSTYPE "fat source=fsc-no-such-disk"
#define FSC_MOUNT_HOLD_MS 30000u
/* replystall: requests fs.vfs's queue took before it reports running: with
 * at most IPC_QUEUE_DEPTH (32) of them still queued there, at least 64 were
 * answered, 32 of them into a full endpoint. And how often it checks its stop
 * directory. */
#define FSC_STALL_RUNNING 96u
#define FSC_STALL_STAT_EVERY 128u
/* epflood: the endpoint ids searched for the service's endpoints, the most it
 * floods, the message type it floods them with, and how often, in passes over
 * the targets, it checks its stop directory. */
#define FSC_EPFLOOD_SCAN 4096
#define FSC_EPFLOOD_TARGETS 8u
#define FSC_EPFLOOD_MSG 0x46532000
/* epflood: sends that fill any target (IPC_QUEUE_DEPTH, 32, with room to
 * spare), and how long the sends that find which targets are drained run. */
#define FSC_EPFLOOD_FILL 64u
#define FSC_EPFLOOD_SETTLE_MS 200
#define FSC_EPFLOOD_STAT_EVERY 8192u
#define FSC_TICK_MS 100
#define FSC_DEADLINE_MS 10000
#define FSC_INLINE 256u
#define FSC_ATT_BYTES 8192u
#define FSC_ATT_WRITE_AT 1024u
#define FSC_BIG 5000u
#define FSC_BURST 12u
#define FSC_FLOOD_FDS 8u
#define FSC_FLOOD_DEPTH 3u
#define FSC_FLOOD_READ 2048u
#define FSC_FLOOD_STAT_EVERY 64u
#define FSC_FLOOD_STAT 0xFFFFu
#define FSC_CLOSEREAD_BYTES 60000u
#define FSC_CLOSEREAD_ATT 65536u
#define FSC_CLOSEREAD_CHECK 4096u

typedef enum {
    FSC_PROTO,
    FSC_STREAM,
    FSC_FLOOD,
    FSC_EXIT,
    FSC_CLOSEREAD,
} fsc_mode_t;

static fsc_mode_t g_mode;
static int32_t g_proc_endpoint = -1;
static int32_t g_endpoint = -1;
static uint32_t g_vfs;
static wasmos_sys_chan_client_t g_cl;
static wasmos_sys_chan_t g_chan;
static int32_t g_att = -1; /* proto: the attached buffer */
static int g_finished;
static int g_exit = 1;
static int g_failed;
static uint32_t g_pc;
static const char* g_dir;  /* proto: the directory; flood, exit, closeread: the file */
static const char* g_tag;  /* flood */
static const char* g_stop; /* flood: the directory whose existence stops it */
static char g_path[256];
static int32_t g_fd = -1;
static int32_t g_fd2 = -1;
static int g_chdir_refused;

/* The last request's end. */
static int32_t g_status;
static uint32_t g_reply[4];
static uint8_t g_result[1024];
static uint32_t g_result_len;

/* Several requests in flight at once: their ends, by submission index. Also
 * the scratch of a step that remembers one end across the next request. */
#define FSC_MANY 16u
static uint32_t g_ends;
static int32_t g_many_status[FSC_MANY];
static uint32_t g_many_reply0[FSC_MANY];
static uint8_t g_many[FSC_MANY][16];
static uint32_t g_many_len[FSC_MANY];

static const char k_small[] = "hello channel";

static void advance(void);

static char pattern(uint32_t i) {
    return (char)('a' + (i * 7u + i / 251u) % 26u);
}

static const char* err_name(int32_t status) {
    return status == 0 ? "ok" : wasmos_error_code_name(status);
}

static void finish(int code) {
    g_exit = code;
    g_finished = 1;
}

/* One step's line: its status and "ok" or what differed. */
static void report(const char* step, int matched, const char* detail) {
    printf("[fsc] %s status=%s %s\n", step, err_name(g_status), matched ? "ok" : detail);
    if (!matched) {
        g_failed = 1;
    }
}

static void on_open(void* user, int32_t status) {
    (void)user;
    g_status = status;
    advance();
}

static void on_request(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_status = op->status;
    memcpy(g_reply, op->reply, sizeof(g_reply));
    g_result_len = 0;
    if (op->result && op->result_length <= sizeof(g_result)) {
        memcpy(g_result, op->result, op->result_length);
        g_result_len = op->result_length;
    } else if (!op->result) {
        g_result_len = op->result_length;
    }
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(op->chan, op);
    }
    advance();
}

/* The end of one of several requests in flight at once, by index `user`. */
static void on_many(void* user, wasmos_sys_chan_op_t* op) {
    uint32_t i = (uint32_t)(uintptr_t)user;
    g_ends++;
    if (i < FSC_MANY) {
        g_many_status[i] = op->status;
        g_many_reply0[i] = op->reply[0];
        g_many_len[i] = 0;
        if (op->result && op->result_length <= sizeof(g_many[0])) {
            memcpy(g_many[i], op->result, op->result_length);
            g_many_len[i] = op->result_length;
        }
    }
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(op->chan, op);
    }
    advance();
}

static void many_reset(void) {
    g_ends = 0;
    memset(g_many_status, 0, sizeof(g_many_status));
    memset(g_many_len, 0, sizeof(g_many_len));
}

static int submit_cb(uint32_t opcode, const void* payload, uint32_t len, uint32_t result_max,
                     wasmos_sys_chan_cb cb, void* user) {
    int32_t rc = wasmos_sys_chan_submit_cb(
        &g_chan, 0, opcode, payload, len, result_max, FSC_DEADLINE_MS, 0, cb, user);
    if (rc != 0) {
        printf("[fsc] submit 0x%x refused: %s\n", (unsigned)opcode, err_name(rc));
        finish(1);
        return 0;
    }
    return 1;
}

static int submit(uint32_t opcode, const void* payload, uint32_t len, uint32_t result_max) {
    return submit_cb(opcode, payload, len, result_max, on_request, 0);
}

/* A request whose target is a range of the attached buffer. */
static int submit_to(uint32_t opcode, const void* payload, uint32_t len, uint32_t offset,
                     uint32_t capacity, uint32_t rights) {
    wasmos_sys_chan_target_t t;
    memset(&t, 0, sizeof(t));
    t.buffer_id = (uint32_t)g_att;
    t.offset = offset;
    t.capacity = capacity;
    t.rights = rights;
    int32_t rc = wasmos_sys_chan_submit_to_cb(
        &g_chan, 0, opcode, payload, len, &t, FSC_DEADLINE_MS, 0, on_request, 0);
    if (rc != 0) {
        printf("[fsc] submit_to 0x%x refused: %s\n", (unsigned)opcode, err_name(rc));
        finish(1);
        return 0;
    }
    return 1;
}

/* A path record: wasmos_fs_path_req_t, `path`, and for RENAME/SYMLINK a NUL
 * and `second`. */
static uint32_t path_record(uint8_t* out, const char* path, uint32_t flags, const char* second) {
    wasmos_fs_path_req_t h;
    uint32_t n = (uint32_t)strlen(path);
    memset(&h, 0, sizeof(h));
    h.path_len = n;
    h.flags = flags;
    h.second_len = second ? (uint32_t)strlen(second) : 0u;
    memcpy(out, &h, sizeof(h));
    memcpy(out + sizeof(h), path, n);
    if (!second) {
        return (uint32_t)sizeof(h) + n;
    }
    out[sizeof(h) + n] = 0;
    memcpy(out + sizeof(h) + n + 1u, second, h.second_len);
    return (uint32_t)sizeof(h) + n + 1u + h.second_len;
}

static uint8_t g_rec[sizeof(wasmos_fs_path_req_t) + 2u * 256u];

static int submit_path_cb(uint32_t opcode, const char* path, uint32_t flags, const char* second,
                          uint32_t result_max, wasmos_sys_chan_cb cb, void* user) {
    return submit_cb(opcode, g_rec, path_record(g_rec, path, flags, second), result_max, cb, user);
}

static int submit_path(uint32_t opcode, const char* path, uint32_t flags, const char* second,
                       uint32_t result_max) {
    return submit_path_cb(opcode, path, flags, second, result_max, on_request, 0);
}

static int submit_fd_cb(int32_t fd, uint32_t opcode, uint32_t arg1, uint32_t arg2,
                        uint32_t result_max, wasmos_sys_chan_cb cb, void* user) {
    const wasmos_fs_fd_req_t r = {(uint32_t)fd, arg1, arg2, 0};
    return submit_cb(opcode, &r, (uint32_t)sizeof(r), result_max, cb, user);
}

static int submit_fd(uint32_t opcode, uint32_t arg1, uint32_t arg2, uint32_t result_max) {
    return submit_fd_cb(g_fd, opcode, arg1, arg2, result_max, on_request, 0);
}

static int submit_write_inline(int32_t fd, const char* bytes, uint32_t n, wasmos_sys_chan_cb cb,
                               void* user) {
    static uint8_t rec[sizeof(wasmos_fs_write_req_t) + 64u];
    const wasmos_fs_write_req_t w = {(uint32_t)fd, n, 0u, 0u};
    memcpy(rec, &w, sizeof(w));
    memcpy(rec + sizeof(w), bytes, n);
    return submit_cb(FS_IPC_WRITE_REQ, rec, (uint32_t)sizeof(w) + n, 0, cb, user);
}

static void path_in_dir(const char* leaf) {
    snprintf(g_path, sizeof(g_path), "%s/%s", g_dir, leaf);
}

/* Byte `at` of the file proto writes: k_small, then FSC_BIG bytes of
 * pattern(). */
static char file_byte(uint32_t at) {
    return at < sizeof(k_small) - 1u ? k_small[at] : pattern(at - (uint32_t)(sizeof(k_small) - 1u));
}

static int file_matches(const uint8_t* bytes, uint32_t at, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        if ((char)bytes[i] != file_byte(at + i)) {
            return 0;
        }
    }
    return 1;
}

static int open_channel(void) {
    static const wasmos_sys_chan_params_t params = {4096u, 32u, FSC_INLINE, 4064u, 65536u, 0u};
    int32_t rc = wasmos_sys_chan_open_cb(
        &g_cl, &g_chan, g_vfs, (uint32_t)CHAN_PROTOCOL_FS, &params, FSC_DEADLINE_MS, on_open, 0);
    if (rc != 0) {
        printf("[fsc] open-channel refused: %s\n", err_name(rc));
        finish(1);
        return 0;
    }
    return 1;
}

static int channel_opened(void) {
    if (g_status != 0) {
        printf("[fsc] open-channel status=%s\n", err_name(g_status));
        finish(1);
        return 0;
    }
    return 1;
}

/* --- proto ------------------------------------------------------------------ */

static void proto_advance(void) {
    char detail[96];
    for (;;) {
        if (g_finished) {
            return;
        }
        switch (g_pc++) {
        case 0:
            (void)open_channel();
            return;
        case 1:
            if (!channel_opened()) {
                return;
            }
            g_att = wasmos_xfer_buffer_acquire((int32_t)FSC_ATT_BYTES);
            if (g_att < 0 ||
                wasmos_sys_chan_attach_buffer(&g_chan,
                                              (uint32_t)g_att,
                                              FSC_ATT_BYTES,
                                              WASMOS_SYS_CHAN_READ | WASMOS_SYS_CHAN_WRITE) != 0) {
                printf("[fsc] attach failed\n");
                finish(1);
                return;
            }
            path_in_dir("fsc.txt");
            (void)submit_path(FS_IPC_OPEN_REQ, g_path, O_CREAT | O_RDWR | O_TRUNC, 0, 0);
            return;
        case 2:
            g_fd = (int32_t)g_reply[0];
            report("open", g_status == 0, "no-fd");
            if (g_status != 0) {
                finish(1);
                return;
            }
            (void)submit_write_inline(g_fd, k_small, (uint32_t)sizeof(k_small) - 1u, on_request, 0);
            return;
        case 3: {
            report("winline", g_status == 0 && g_reply[0] == sizeof(k_small) - 1u, "short");
            static char big[FSC_BIG];
            for (uint32_t i = 0; i < FSC_BIG; ++i) {
                big[i] = pattern(i);
            }
            const wasmos_fs_write_req_t w = {
                (uint32_t)g_fd, FSC_BIG, (uint32_t)g_att, FSC_ATT_WRITE_AT};
            if (wasmos_xfer_buffer_write(g_att, big, (int32_t)FSC_BIG, (int32_t)FSC_ATT_WRITE_AT) !=
                0) {
                printf("[fsc] attached buffer not writable\n");
                finish(1);
                return;
            }
            (void)submit_to(FS_IPC_WRITE_REQ,
                            &w,
                            (uint32_t)sizeof(w),
                            FSC_ATT_WRITE_AT,
                            FSC_BIG,
                            WASMOS_SYS_CHAN_READ);
            return;
        }
        case 4:
            report("wattached", g_status == 0 && g_reply[0] == FSC_BIG, "short");
            (void)submit_fd(FS_IPC_SEEK_REQ, 0u, 0u /* SEEK_SET */, 0);
            return;
        case 5:
            report("seek", g_status == 0 && g_reply[0] == 0u, "not-at-0");
            (void)submit_fd(FS_IPC_READ_REQ, 0, 0, (uint32_t)sizeof(k_small) - 1u);
            return;
        case 6:
            snprintf(detail,
                     sizeof(detail),
                     "bytes=%u len=%u",
                     (unsigned)g_reply[0],
                     (unsigned)g_result_len);
            report("rinline",
                   g_status == 0 && g_reply[0] == sizeof(k_small) - 1u &&
                       g_result_len == sizeof(k_small) - 1u &&
                       file_matches(g_result, 0, g_result_len),
                   detail);
            (void)submit_fd(FS_IPC_READ_REQ, 0, 0, 1000u);
            return;
        case 7:
            snprintf(detail,
                     sizeof(detail),
                     "bytes=%u len=%u",
                     (unsigned)g_reply[0],
                     (unsigned)g_result_len);
            report("rslice",
                   g_status == 0 && g_reply[0] == 1000u && g_result_len == 1000u &&
                       file_matches(g_result, (uint32_t)sizeof(k_small) - 1u, 1000u),
                   detail);
            const wasmos_fs_fd_req_t r_att = {(uint32_t)g_fd, 0, 0, 0};
            (void)submit_to(FS_IPC_READ_REQ,
                            &r_att,
                            (uint32_t)sizeof(r_att),
                            4096u,
                            4000u,
                            WASMOS_SYS_CHAN_WRITE);
            return;
        case 8: {
            static uint8_t back[4000];
            int matched = g_status == 0 && g_reply[0] == 4000u &&
                          wasmos_xfer_buffer_read(g_att, back, 4000, 4096) == 0 &&
                          file_matches(back, (uint32_t)sizeof(k_small) - 1u + 1000u, 4000u);
            snprintf(detail, sizeof(detail), "bytes=%u", (unsigned)g_reply[0]);
            report("rattached", matched, detail);
            (void)submit_fd(FS_IPC_SEEK_REQ, 0u, 0u, 0);
            return;
        }
        case 9:
            (void)submit_fd(FS_IPC_READ_REQ, 0, 0, FSC_INLINE);
            return;
        case 10:
            /* The INLINE READ's end, kept across the slice READ. */
            g_many_status[0] = g_status;
            g_many_reply0[0] = g_reply[0];
            g_many_len[0] = g_result_len == FSC_INLINE && file_matches(g_result, 0, FSC_INLINE);
            (void)submit_fd(FS_IPC_READ_REQ, 0, 0, FSC_INLINE + 1u);
            return;
        case 11:
            snprintf(detail,
                     sizeof(detail),
                     "inline=%u:%u slice=%u:%u",
                     (unsigned)g_many_reply0[0],
                     (unsigned)g_many_len[0],
                     (unsigned)g_reply[0],
                     (unsigned)g_result_len);
            report("boundary",
                   g_many_status[0] == 0 && g_many_reply0[0] == FSC_INLINE && g_many_len[0] &&
                       g_status == 0 && g_reply[0] == FSC_INLINE + 1u &&
                       g_result_len == FSC_INLINE + 1u &&
                       file_matches(g_result, FSC_INLINE, FSC_INLINE + 1u),
                   detail);
            path_in_dir("fsc.txt");
            (void)submit_path(FS_IPC_STAT_REQ, g_path, 0, 0, 0);
            return;
        case 12:
            snprintf(detail,
                     sizeof(detail),
                     "size=%u mode=0x%x",
                     (unsigned)g_reply[0],
                     (unsigned)g_reply[1]);
            report("stat",
                   g_status == 0 && g_reply[0] == FSC_BIG + sizeof(k_small) - 1u &&
                       (g_reply[1] & 0xF000u) == 0x8000u,
                   detail);
            path_in_dir("fscnone");
            (void)submit_path(FS_IPC_STAT_REQ, g_path, 0, 0, 0);
            return;
        case 13:
            report("statmissing", g_status == WASMOS_ERR_FS_NOT_FOUND, "not-refused");
            (void)submit_fd(FS_IPC_SEEK_REQ, 0u, 0u, 0);
            return;
        case 14:
            /* READ 13, READ 13, SEEK 0, READ 13 at once. */
            many_reset();
            if (submit_fd_cb(g_fd, FS_IPC_READ_REQ, 0, 0, 13u, on_many, (void*)(uintptr_t)0) &&
                submit_fd_cb(g_fd, FS_IPC_READ_REQ, 0, 0, 13u, on_many, (void*)(uintptr_t)1) &&
                submit_fd_cb(g_fd, FS_IPC_SEEK_REQ, 0, 0, 0, on_many, (void*)(uintptr_t)2)) {
                (void)submit_fd_cb(g_fd, FS_IPC_READ_REQ, 0, 0, 13u, on_many, (void*)(uintptr_t)3);
            }
            return;
        case 15: {
            if (g_ends < 4u) {
                g_pc--;
                return;
            }
            int matched = g_many_status[0] == 0 && g_many_status[1] == 0 && g_many_status[2] == 0 &&
                          g_many_status[3] == 0 && g_many_len[0] == 13u &&
                          file_matches(g_many[0], 0, 13u) && g_many_len[1] == 13u &&
                          file_matches(g_many[1], 13u, 13u) && g_many_reply0[2] == 0u &&
                          g_many_len[3] == 13u && file_matches(g_many[3], 0, 13u);
            g_status = 0;
            report("ordered", matched, "out-of-order");
            path_in_dir("fsc.txt");
            (void)submit_path(FS_IPC_OPEN_REQ, g_path, O_RDONLY, 0, 0);
            return;
        }
        case 16:
            if (g_status != 0) {
                report("closebehind", 0, "second-open-failed");
                finish(1);
                return;
            }
            g_fd2 = (int32_t)g_reply[0];
            many_reset();
            if (submit_fd_cb(g_fd, FS_IPC_READ_REQ, 0, 0, 13u, on_many, (void*)(uintptr_t)0) &&
                submit_fd_cb(g_fd, FS_IPC_READ_REQ, 0, 0, 13u, on_many, (void*)(uintptr_t)1)) {
                (void)submit_fd_cb(g_fd2, FS_IPC_CLOSE_REQ, 0, 0, 0, on_many, (void*)(uintptr_t)2);
            }
            return;
        case 17:
            if (g_ends < 3u) {
                g_pc--;
                return;
            }
            snprintf(detail,
                     sizeof(detail),
                     "read=%s read=%s close=%s",
                     err_name(g_many_status[0]),
                     err_name(g_many_status[1]),
                     err_name(g_many_status[2]));
            g_status = 0;
            report("closebehind",
                   g_many_status[0] == 0 && g_many_status[1] == 0 && g_many_status[2] == 0,
                   detail);
            many_reset();
            path_in_dir("fsc.txt");
            for (uint32_t i = 0; i < FSC_BURST; ++i) {
                if (!submit_path_cb(
                        FS_IPC_STAT_REQ, g_path, 0, 0, 0, on_many, (void*)(uintptr_t)i)) {
                    return;
                }
            }
            return;
        case 18: {
            if (g_ends < FSC_BURST) {
                g_pc--;
                return;
            }
            uint32_t ok = 0;
            for (uint32_t i = 0; i < FSC_BURST; ++i) {
                ok += g_many_status[i] == 0 ? 1u : 0u;
            }
            g_status = 0;
            snprintf(detail, sizeof(detail), "ok=%u", (unsigned)ok);
            report("burst", ok == FSC_BURST, detail);
            (void)submit_path(FS_IPC_CHDIR_REQ, g_dir, 0, 0, 255u);
            return;
        }
        case 19:
            snprintf(detail, sizeof(detail), "len=%u", (unsigned)g_reply[1]);
            report("chdir",
                   g_status == 0 && g_reply[1] == strlen(g_dir) && g_result_len == strlen(g_dir) &&
                       memcmp(g_result, g_dir, g_result_len) == 0,
                   detail);
            path_in_dir("fscdir");
            (void)submit_path(FS_IPC_MKDIR_REQ, g_path, 0, 0, 0);
            return;
        case 20:
            (void)submit_path(FS_IPC_CHDIR_REQ, "fscdir", 0, 0, 4u);
            return;
        case 21:
            g_chdir_refused = g_status == WASMOS_ERR_CHAN_RESULT_TOO_LARGE;
            (void)submit_path(FS_IPC_STAT_REQ, "fsc.txt", 0, 0, 0);
            return;
        case 22:
            report("chdirbig",
                   g_chdir_refused && g_status == 0,
                   g_chdir_refused ? "cwd-moved" : "not-refused");
            const wasmos_fs_readdir_req_t r_list = {0u, 0u};
            (void)submit(FS_IPC_READDIR_REQ, &r_list, (uint32_t)sizeof(r_list), FSC_INLINE);
            return;
        case 23: {
            g_result[g_result_len < sizeof(g_result) ? g_result_len : sizeof(g_result) - 1u] = 0;
            int named = strstr((const char*)g_result, "fsc.txt\n") != 0;
            snprintf(detail,
                     sizeof(detail),
                     "bytes=%u entries=%u cursor=%u",
                     (unsigned)g_reply[1],
                     (unsigned)g_reply[2],
                     (unsigned)g_reply[3]);
            report("readdir",
                   g_status == 0 && named && g_reply[1] == g_result_len && g_reply[3] == 0u,
                   detail);
            (void)submit_path(FS_IPC_CHDIR_REQ, "/wasmos/examples", 0, 0, 255u);
            return;
        }
        case 24:
            g_many_status[1] = g_status;
            const wasmos_fs_readdir_req_t r_slice = {0u, 0u};
            (void)submit(FS_IPC_READDIR_REQ, &r_slice, (uint32_t)sizeof(r_slice), 300u);
            return;
        case 25:
            /* The first slice's end, kept across the READDIR from its cursor. */
            g_many_status[0] = g_status;
            g_many_reply0[0] = g_reply[3];
            g_many_len[0] = g_status == 0 && g_result_len > 0u && g_reply[1] == g_result_len &&
                            g_reply[1] <= 300u && g_reply[1] > FSC_INLINE / 2u &&
                            g_reply[3] != 0u && g_result[g_result_len - 1u] == '\n';
            const wasmos_fs_readdir_req_t r_next = {g_reply[3], 0u};
            (void)submit(FS_IPC_READDIR_REQ, &r_next, (uint32_t)sizeof(r_next), 300u);
            return;
        case 26:
            snprintf(detail,
                     sizeof(detail),
                     "chdir=%s first=%s cursor=%u next=%s entries=%u",
                     err_name(g_many_status[1]),
                     g_many_len[0] ? "ok" : err_name(g_many_status[0]),
                     (unsigned)g_many_reply0[0],
                     err_name(g_status),
                     (unsigned)g_reply[2]);
            report("readdirslice",
                   g_many_status[1] == 0 && g_many_len[0] && g_status == 0 && g_reply[2] > 0u,
                   detail);
            (void)submit_path(FS_IPC_CHDIR_REQ, g_dir, 0, 0, 255u);
            return;
        case 27:
            g_many_status[1] = g_status;
            (void)submit_path(FS_IPC_SYMLINK_REQ, "fsc.lnk", 0, "fsc.txt", 0);
            return;
        case 28:
            g_many_status[2] = g_status;
            (void)submit_path(FS_IPC_READLINK_REQ, "fsc.lnk", 0, 0, 64u);
            return;
        case 29:
            g_many_len[0] = g_many_status[1] == 0 && g_many_status[2] == 0 && g_status == 0 &&
                            g_reply[0] == 7u && g_result_len == 7u &&
                            memcmp(g_result, "fsc.txt", 7) == 0;
            (void)submit_path(FS_IPC_READLINK_REQ, "fsc.lnk", 0, 0, 3u);
            return;
        case 30:
            report("readlink",
                   g_many_len[0] && g_status == WASMOS_ERR_CHAN_RESULT_TOO_LARGE,
                   g_many_len[0] ? "small-not-refused" : "wrong-target");
            (void)submit_path(FS_IPC_READ_PATH_REQ, "fsc.txt", 0, 0, 64u);
            return;
        case 31:
            snprintf(detail,
                     sizeof(detail),
                     "bytes=%u len=%u",
                     (unsigned)g_reply[0],
                     (unsigned)g_result_len);
            report("readpath",
                   g_status == 0 && g_reply[0] == 64u && g_result_len == 64u &&
                       file_matches(g_result, 0, 64u),
                   detail);
            (void)submit(FSMGR_IPC_QUERY_MOUNTS_REQ, 0, 0, 0);
            return;
        case 32:
            report("badreq", g_status == WASMOS_ERR_CHAN_BAD_REQUEST, "not-refused");
            (void)submit_fd(FS_IPC_CLOSE_REQ, 0, 0, 0);
            return;
        case 33:
            g_many_status[0] = g_status;
            (void)submit_fd(FS_IPC_READ_REQ, 0, 0, 16u);
            return;
        case 34:
            report("close",
                   g_many_status[0] == 0 && g_status == WASMOS_ERR_FS_BAD_FD,
                   g_many_status[0] == 0 ? "fd-still-open" : "close-failed");
            (void)submit_path(FS_IPC_UNLINK_REQ, "fsc.lnk", 0, 0, 0);
            return;
        case 35:
            (void)submit_path(FS_IPC_UNLINK_REQ, "fsc.txt", 0, 0, 0);
            return;
        case 36:
            (void)submit_path(FS_IPC_RMDIR_REQ, "fscdir", 0, 0, 0);
            return;
        case 37:
            printf("[fsc] done %s\n", g_failed ? "failed" : "ok");
            finish(g_failed ? 1 : 0);
            return;
        default:
            finish(1);
            return;
        }
    }
}

/* --- stream ----------------------------------------------------------------- */

#define FSC_ECHO "/sys/test/echo"

/* Descriptors A and B read, C writes. READs 0 and 1 are on A, 2 and 3 on B. */
static int32_t g_stream_fd[3];
static int g_stream_ended[4];
static int32_t g_stream_status[4];
static uint8_t g_stream_bytes[4][16];
static uint32_t g_stream_len[4];
static int g_write_ended;
static int32_t g_write_status;
static uint32_t g_write_bytes;
static int g_close_ended;
static int32_t g_close_status;
static int g_starved = -1; /* the descriptor whose READ still waits after the feed */

static void on_stream_read(void* user, wasmos_sys_chan_op_t* op) {
    uint32_t i = (uint32_t)(uintptr_t)user;
    g_stream_ended[i] = 1;
    g_stream_status[i] = op->status;
    g_stream_len[i] = 0;
    if (op->status == 0 && op->result && op->result_length <= sizeof(g_stream_bytes[0])) {
        memcpy(g_stream_bytes[i], op->result, op->result_length);
        g_stream_len[i] = op->result_length;
    }
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(op->chan, op);
    }
    advance();
}

static void on_stream_write(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_write_ended = 1;
    g_write_status = op->status;
    g_write_bytes = op->reply[0];
    advance();
}

static void on_stream_close(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_close_ended = 1;
    g_close_status = op->status;
    advance();
}

/* How many of descriptor d's READs ended, and with FS_BUSY. */
static int stream_ended(int d) {
    return g_stream_ended[2 * d] + g_stream_ended[2 * d + 1];
}

static int stream_busy(int d) {
    int busy = 0;
    for (int i = 2 * d; i < 2 * d + 2; ++i) {
        busy += g_stream_ended[i] && g_stream_status[i] == WASMOS_ERR_FS_BUSY;
    }
    return busy;
}

/* Descriptor d's READ that was not refused FS_BUSY. */
static int stream_reader(int d) {
    return g_stream_ended[2 * d] && g_stream_status[2 * d] == WASMOS_ERR_FS_BUSY ? 2 * d + 1
                                                                                 : 2 * d;
}

static const char* stream_state(int i) {
    return g_stream_ended[i] ? err_name(g_stream_status[i]) : "waiting";
}

static void stream_advance(void) {
    char detail[96];
    for (;;) {
        if (g_finished) {
            return;
        }
        switch (g_pc++) {
        case 0:
            (void)open_channel();
            return;
        case 1:
            if (!channel_opened()) {
                return;
            }
            (void)submit_path(FS_IPC_OPEN_REQ, FSC_ECHO, O_RDONLY, 0, 0);
            return;
        case 2:
        case 3:
        case 4: {
            uint32_t at = g_pc - 3u;
            if (g_status != 0) {
                printf("[fsc] stream open %u status=%s\n", (unsigned)at, err_name(g_status));
                finish(1);
                return;
            }
            g_stream_fd[at] = (int32_t)g_reply[0];
            if (at < 2u) {
                (void)submit_path(FS_IPC_OPEN_REQ, FSC_ECHO, at == 0u ? O_RDONLY : O_WRONLY, 0, 0);
                return;
            }
            /* Two READs on each reading descriptor: one waits, the other is
             * refused FS_BUSY. */
            for (uint32_t i = 0; i < 4u; ++i) {
                if (!submit_fd_cb(g_stream_fd[i / 2u],
                                  FS_IPC_READ_REQ,
                                  0,
                                  0,
                                  16u,
                                  on_stream_read,
                                  (void*)(uintptr_t)i)) {
                    return;
                }
            }
            return;
        }
        case 5:
            if (stream_ended(0) == 0 || stream_ended(1) == 0) {
                g_pc--;
                return;
            }
            g_status = 0;
            snprintf(detail,
                     sizeof(detail),
                     "a=%s,%s b=%s,%s",
                     stream_state(0),
                     stream_state(1),
                     stream_state(2),
                     stream_state(3));
            if (!(stream_busy(0) == 1 && stream_busy(1) == 1 && stream_ended(0) == 1 &&
                  stream_ended(1) == 1)) {
                report("streambusy", 0, detail);
                finish(1);
                return;
            }
            report("streambusy", 1, detail);
            (void)submit_write_inline(g_stream_fd[2], "feed", 4u, on_stream_write, 0);
            return;
        case 6: {
            /* The WRITE, and one of the two waiting READs, end. */
            const int a = stream_reader(0);
            const int b = stream_reader(1);
            const int fed = g_stream_ended[a] ? a : g_stream_ended[b] ? b : -1;
            if (!g_write_ended || fed < 0) {
                g_pc--;
                return;
            }
            g_starved = fed == a ? 1 : 0;
            g_status = g_write_status;
            snprintf(detail,
                     sizeof(detail),
                     "write=%s:%u read=%s:%u other=%s",
                     err_name(g_write_status),
                     (unsigned)g_write_bytes,
                     err_name(g_stream_status[fed]),
                     (unsigned)g_stream_len[fed],
                     stream_state(fed == a ? b : a));
            report("feed",
                   g_write_status == 0 && g_write_bytes == 4u && g_stream_status[fed] == 0 &&
                       g_stream_len[fed] == 4u && memcmp(g_stream_bytes[fed], "feed", 4) == 0 &&
                       !g_stream_ended[fed == a ? b : a],
                   detail);
            (void)submit_fd_cb(
                g_stream_fd[g_starved], FS_IPC_CLOSE_REQ, 0, 0, 0, on_stream_close, 0);
            return;
        }
        case 7: {
            const int w = stream_reader(g_starved);
            if (!g_close_ended || !g_stream_ended[w]) {
                g_pc--;
                return;
            }
            g_status = g_close_status;
            snprintf(detail,
                     sizeof(detail),
                     "close=%s read=%s",
                     err_name(g_close_status),
                     err_name(g_stream_status[w]));
            report("streamclose", g_close_status == 0 && g_stream_status[w] != 0, detail);
            g_close_ended = 0;
            (void)submit_fd_cb(
                g_stream_fd[1 - g_starved], FS_IPC_CLOSE_REQ, 0, 0, 0, on_stream_close, 0);
            return;
        }
        case 8:
            if (!g_close_ended) {
                g_pc--;
                return;
            }
            g_close_ended = 0;
            (void)submit_fd_cb(g_stream_fd[2], FS_IPC_CLOSE_REQ, 0, 0, 0, on_stream_close, 0);
            return;
        case 9:
            if (!g_close_ended) {
                g_pc--;
                return;
            }
            printf("[fsc] done %s\n", g_failed ? "failed" : "ok");
            finish(g_failed ? 1 : 0);
            return;
        default:
            finish(1);
            return;
        }
    }
}

/* --- flood and exit --------------------------------------------------------- */

static int32_t g_flood_fd[FSC_FLOOD_FDS];
static uint32_t g_flood_opened;
static uint32_t g_flood_outstanding;
static uint32_t g_flood_reads;
static uint32_t g_flood_failed;
static uint32_t g_flood_since_stat;
static int g_flood_stopping;
static int g_flood_closing;

static void on_flood(void* user, wasmos_sys_chan_op_t* op);

static void flood_submit_fd(uint32_t d, uint32_t opcode, uint32_t result_max) {
    if (submit_fd_cb(g_flood_fd[d], opcode, 0, 0, result_max, on_flood, (void*)(uintptr_t)d)) {
        g_flood_outstanding++;
    }
}

static void on_flood(void* user, wasmos_sys_chan_op_t* op) {
    const uint32_t d = (uint32_t)(uintptr_t)user;
    const int32_t status = op->status;
    const uint32_t opcode = op->opcode;
    const uint32_t bytes = op->reply[0];
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(op->chan, op);
    }
    g_flood_outstanding--;
    if (d == FSC_FLOOD_STAT) {
        g_flood_stopping |= status == 0;
        advance();
        return;
    }
    if (status != 0) {
        g_flood_failed++;
    }
    if (opcode == FS_IPC_READ_REQ) {
        g_flood_reads++;
        g_flood_since_stat++;
        if (!g_flood_stopping && !g_flood_closing) {
            /* At the end of the file, back to its start; the descriptor's
             * requests apply in order. */
            if (status == 0 && bytes == 0u) {
                flood_submit_fd(d, FS_IPC_SEEK_REQ, 0);
            }
            flood_submit_fd(d, FS_IPC_READ_REQ, FSC_FLOOD_READ);
            if (g_flood_since_stat >= FSC_FLOOD_STAT_EVERY) {
                g_flood_since_stat = 0;
                if (submit_path_cb(FS_IPC_STAT_REQ,
                                   g_stop,
                                   0,
                                   0,
                                   0,
                                   on_flood,
                                   (void*)(uintptr_t)FSC_FLOOD_STAT)) {
                    g_flood_outstanding++;
                }
            }
        }
    }
    advance();
}

static void flood_advance(void) {
    for (;;) {
        if (g_finished) {
            return;
        }
        switch (g_pc++) {
        case 0:
            (void)open_channel();
            return;
        case 1:
            if (!channel_opened()) {
                return;
            }
            (void)submit_path(FS_IPC_OPEN_REQ, g_dir, O_RDONLY, 0, 0);
            return;
        case 2:
            if (g_status != 0) {
                printf("[fsc] %s open status=%s\n",
                       g_mode == FSC_FLOOD ? "flood" : "exit",
                       err_name(g_status));
                finish(1);
                return;
            }
            g_flood_fd[g_flood_opened++] = (int32_t)g_reply[0];
            if (g_flood_opened < FSC_FLOOD_FDS) {
                g_pc--;
                (void)submit_path(FS_IPC_OPEN_REQ, g_dir, O_RDONLY, 0, 0);
                return;
            }
            for (uint32_t r = 0; r < FSC_FLOOD_DEPTH; ++r) {
                for (uint32_t d = 0; d < FSC_FLOOD_FDS; ++d) {
                    flood_submit_fd(d, FS_IPC_READ_REQ, FSC_FLOOD_READ);
                }
            }
            if (g_mode == FSC_EXIT) {
                for (uint32_t d = 0; d < FSC_FLOOD_FDS; ++d) {
                    if (submit_path_cb(FS_IPC_OPEN_REQ,
                                       g_dir,
                                       O_RDONLY,
                                       0,
                                       0,
                                       on_flood,
                                       (void*)(uintptr_t)d)) {
                        g_flood_outstanding++;
                    }
                }
                printf("[fsc] exit submitted %u\n", (unsigned)g_flood_outstanding);
                finish(0);
                return;
            }
            printf("[fsc] flood tag=%s running\n", g_tag);
            return;
        case 3:
            if (!g_flood_stopping || g_flood_outstanding != 0u) {
                g_pc--;
                return;
            }
            g_flood_closing = 1;
            for (uint32_t d = 0; d < FSC_FLOOD_FDS; ++d) {
                flood_submit_fd(d, FS_IPC_CLOSE_REQ, 0);
            }
            return;
        case 4:
            if (g_flood_outstanding != 0u) {
                g_pc--;
                return;
            }
            printf("[fsc] flood tag=%s done reads=%u failed=%u\n",
                   g_tag,
                   (unsigned)g_flood_reads,
                   (unsigned)g_flood_failed);
            finish(g_flood_failed ? 1 : 0);
            return;
        default:
            finish(1);
            return;
        }
    }
}

/* --- closeread -------------------------------------------------------------- */

static int g_read_ended;
static int32_t g_read_status;
static uint8_t g_range[FSC_CLOSEREAD_CHECK];

/* The READ's end. Its range is copied out here: the request ends only once
 * the service can no longer write it. */
static void on_closeread_read(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_read_ended = 1;
    g_read_status = op->status;
    if (wasmos_xfer_buffer_read(g_att, g_range, (int32_t)sizeof(g_range), 0) != 0) {
        memset(g_range, 0, sizeof(g_range));
    }
}

static void on_closeread_closed(void* user, int32_t status) {
    static uint8_t file[FSC_CLOSEREAD_CHECK];
    static const uint8_t zero[FSC_CLOSEREAD_CHECK];
    const char* range = "differs";
    (void)user;
    FILE* f = fopen(g_dir, "rb");
    size_t n = f ? fread(file, 1, sizeof(file), f) : 0u;
    if (f) {
        fclose(f);
    }
    if (n == sizeof(file) && memcmp(g_range, file, n) == 0) {
        range = "match";
    } else if (memcmp(g_range, zero, sizeof(zero)) == 0) {
        range = "zero";
    }
    printf("[fsc] closeread read=%s range=%s close=%s\n",
           g_read_ended ? err_name(g_read_status) : "none",
           range,
           err_name(status));
    finish(0);
}

static void closeread_advance(void) {
    if (g_finished) {
        return;
    }
    switch (g_pc++) {
    case 0:
        (void)open_channel();
        return;
    case 1:
        if (!channel_opened()) {
            return;
        }
        g_att = wasmos_xfer_buffer_acquire((int32_t)FSC_CLOSEREAD_ATT);
        if (g_att < 0 ||
            wasmos_sys_chan_attach_buffer(
                &g_chan, (uint32_t)g_att, FSC_CLOSEREAD_ATT, WASMOS_SYS_CHAN_WRITE) != 0) {
            printf("[fsc] closeread attach failed\n");
            finish(1);
            return;
        }
        (void)submit_path(FS_IPC_OPEN_REQ, g_dir, O_RDONLY, 0, 0);
        return;
    case 2: {
        if (g_status != 0) {
            printf("[fsc] closeread open status=%s\n", err_name(g_status));
            finish(1);
            return;
        }
        g_fd = (int32_t)g_reply[0];
        const wasmos_fs_fd_req_t r = {(uint32_t)g_fd, 0, 0, 0};
        wasmos_sys_chan_target_t t;
        memset(&t, 0, sizeof(t));
        t.buffer_id = (uint32_t)g_att;
        t.capacity = FSC_CLOSEREAD_BYTES;
        t.rights = WASMOS_SYS_CHAN_WRITE;
        int32_t rc = wasmos_sys_chan_submit_to_cb(&g_chan,
                                                  0,
                                                  FS_IPC_READ_REQ,
                                                  &r,
                                                  (uint32_t)sizeof(r),
                                                  &t,
                                                  FSC_DEADLINE_MS,
                                                  0,
                                                  on_closeread_read,
                                                  0);
        if (rc != 0) {
            printf("[fsc] closeread submit refused: %s\n", err_name(rc));
            finish(1);
            return;
        }
        rc = wasmos_sys_chan_close_cb(&g_chan, FSC_DEADLINE_MS, on_closeread_closed, 0);
        if (rc != 0) {
            printf("[fsc] closeread close refused: %s\n", err_name(rc));
            finish(1);
        }
        return;
    }
    default:
        return;
    }
}

static void advance(void) {
    switch (g_mode) {
    case FSC_PROTO:
        proto_advance();
        return;
    case FSC_STREAM:
        stream_advance();
        return;
    case FSC_FLOOD:
    case FSC_EXIT:
        flood_advance();
        return;
    case FSC_CLOSEREAD:
        closeread_advance();
        return;
    }
}

/* --- modes without a channel ------------------------------------------------ */

static int create_file(const char* path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        close(fd);
    }
    printf("[fsc] create status=%s\n", err_name(fd >= 0 ? 0 : fd));
    return fd >= 0 ? 0 : 1;
}

static int copy_file(const char* src, const char* dst) {
    static uint8_t chunk[4096];
    uint32_t total = 0;
    size_t n;
    FILE* in = fopen(src, "rb");
    FILE* out = in ? fopen(dst, "wb") : 0;
    if (!in || !out) {
        printf("[fsc] copy failed: open\n");
        return 1;
    }
    while ((n = fread(chunk, 1, sizeof(chunk), in)) > 0) {
        if (fwrite(chunk, 1, n, out) != n) {
            printf("[fsc] copy failed: write\n");
            return 1;
        }
        total += (uint32_t)n;
    }
    int bad = ferror(in);
    fclose(in);
    if (fclose(out) != 0 || bad) {
        printf("[fsc] copy failed: close\n");
        return 1;
    }
    printf("[fsc] copy bytes=%u ok\n", (unsigned)total);
    return 0;
}

/* --- the plain-IPC modes and discovery: the event loop ------------------------ */

/* g_loop takes g_endpoint's messages for discovery and the plain-IPC modes:
 * each request is an IPC future of the loop (doc 32, "WASM Stackless C
 * Baseline"), and the probe pumps the loop until the future settles. The
 * flood's STATs outnumber the loop's intents, so they are plain sends whose
 * answers the loop's default handler counts. */
static wasmos_sys_event_loop_t g_loop;

/* Pump g_loop until `f` settles; its status (0, or the rejection's code). */
static int32_t loop_wait(wasmos_future_t* f) {
    int32_t status = 0;
    uintptr_t value = 0;
    while (!wasmos_future_poll(f, &status, &value)) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
    }
    return status;
}

/* Send one request as an IPC future of g_loop from g_endpoint and wait for it:
 * 0 with the reply in *out, or the rejection's code (WASMOS_PEER_GONE when
 * `dest` ended, the send's refusal). */
static int32_t ipc_request(int32_t dest, int32_t type, int32_t a0, int32_t a1, int32_t a2,
                           int32_t a3, wasmos_ipc_message_t* out) {
    wasmos_sys_wasm_ipc_future_t op;
    wasmos_sys_wasm_ipc_future_init(&op, 0, 0);
    wasmos_future_t* f =
        wasmos_sys_wasm_ipc_future_send(&g_loop, &op, dest, g_endpoint, type, a0, a1, a2, a3, 0);
    if (!f) {
        return WASMOS_INVAL;
    }
    int32_t status = loop_wait(f);
    if (status == 0) {
        *out = *wasmos_sys_wasm_ipc_future_reply(&op);
    }
    return status;
}

/* A buffer holding `path` and its NUL, lent READ|WRITE to fs.vfs, as the
 * libsys fs layer lends a path. Returns the buffer (the caller releases it)
 * with the borrow in *out_borrow, or a negative code with nothing kept. */
static int32_t ipc_path_buffer(const char* path, int32_t* out_borrow) {
    int32_t len = (int32_t)strlen(path);
    int32_t bid = wasmos_xfer_buffer_acquire(len + 1);
    if (bid < 0) {
        return bid;
    }
    int32_t rc = wasmos_xfer_buffer_write(bid, path, len + 1, 0);
    if (rc == 0) {
        rc = wasmos_xfer_buffer_borrow(
            (int32_t)g_vfs, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    }
    if (rc < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return rc;
    }
    *out_borrow = rc;
    return bid;
}

/* The flood's round: the STATs sent and the answers counted so far. */
static uint32_t g_flood_count;
static uint32_t g_flood_sent;
static uint32_t g_flood_got;
static uint32_t g_flood_refused;
static uint32_t g_flood_other;
static int g_flood_gone;

/* g_loop's default handler: an answer to one of the flood's STATs (matched by
 * its request id), or fs.vfs's end. */
static void flood_on_message(void* user, const wasmos_ipc_message_t* m) {
    (void)user;
    if (m->type == WASMOS_IPC_HANGUP) {
        if ((uint32_t)m->arg0 == g_vfs) {
            g_flood_gone = 1;
        }
        return;
    }
    if (m->request_id < FSC_IPC_REQUEST_BASE ||
        m->request_id >= FSC_IPC_REQUEST_BASE + (int32_t)g_flood_count) {
        return;
    }
    g_flood_got++;
    if (m->type == FS_IPC_ERROR && m->arg0 == WASMOS_ERR_FS_NOT_AUTHORIZED) {
        g_flood_refused++;
    } else {
        g_flood_other++;
    }
}

static uint32_t ipc_answers_wait(const uint32_t* got, uint32_t want, uint32_t idle_ms);

static int ipc_flood_run(const char* path, uint32_t count, const char* tag, const char* stop,
                         int32_t bid, int32_t borrow) {
    uint32_t rounds = 0;
    g_flood_count = count;
    (void)wasmos_sys_event_set_default(&g_loop, flood_on_message, 0);
    for (;;) {
        g_flood_sent = 0;
        g_flood_got = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (wasmos_ipc_send((int32_t)g_vfs,
                                g_endpoint,
                                FS_IPC_STAT_REQ,
                                FSC_IPC_REQUEST_BASE + (int32_t)i,
                                (int32_t)strlen(path),
                                0,
                                bid,
                                borrow) == 0) {
                g_flood_sent++;
            } else {
                g_flood_other++;
            }
        }
        g_flood_other += ipc_answers_wait(&g_flood_got, g_flood_sent, FSC_DEADLINE_MS);
        if (g_flood_gone) {
            printf("[fsc] ipcflood tag=%s fs.vfs ended\n", tag);
            return 1;
        }
        if (rounds++ == 0u) {
            printf("[fsc] ipcflood tag=%s running\n", tag);
        }
        struct stat st;
        if (stat(stop, &st) == 0) {
            break;
        }
    }
    printf("[fsc] ipcflood tag=%s done rounds=%u refused=%u other=%u\n",
           tag,
           (unsigned)rounds,
           (unsigned)g_flood_refused,
           (unsigned)g_flood_other);
    return g_flood_other ? 1 : 0;
}

static int ipc_flood(const char* path, uint32_t count, const char* tag, const char* stop) {
    int32_t borrow = 0;
    const int32_t bid = ipc_path_buffer(path, &borrow);
    int rc = 1;
    if (bid < 0 || count == 0u) {
        printf("[fsc] ipcflood tag=%s no buffer\n", tag);
    } else {
        rc = ipc_flood_run(path, count, tag, stop, bid, borrow);
    }
    /* Releasing the buffer revokes fs.vfs's borrow of it. */
    if (bid >= 0) {
        (void)wasmos_xfer_buffer_release(bid);
    }
    return rc;
}

/* resolveflood: one round's answers, counted by g_loop's default handler. */
static uint32_t g_resolve_count;
static uint32_t g_resolve_got;
static uint32_t g_resolve_pending;
static uint32_t g_resolve_nobackend;
static uint32_t g_resolve_other;

static void resolve_on_message(void* user, const wasmos_ipc_message_t* m) {
    (void)user;
    if (m->type == WASMOS_IPC_HANGUP || m->request_id < FSC_IPC_REQUEST_BASE ||
        m->request_id >= FSC_IPC_REQUEST_BASE + (int32_t)g_resolve_count) {
        return;
    }
    g_resolve_got++;
    if (m->type == FS_IPC_ERROR && m->arg0 == WASMOS_ERR_FS_MOUNT_PENDING) {
        g_resolve_pending++;
    } else if (m->type == FS_IPC_ERROR && m->arg0 == WASMOS_ERR_FS_NO_BACKEND) {
        g_resolve_nobackend++;
    } else {
        g_resolve_other++;
    }
}

/* Pump g_loop until `*got` reaches `want`, or `idle_ms` pass with nothing
 * delivered. Returns the answers still missing. */
static uint32_t ipc_answers_wait(const uint32_t* got, uint32_t want, uint32_t idle_ms) {
    const int32_t saved = g_loop.poll_timeout_ms;
    uint32_t idle = 0;
    g_loop.poll_timeout_ms = FSC_TICK_MS;
    while (*got < want && idle < idle_ms / FSC_TICK_MS) {
        idle = wasmos_sys_event_loop_poll(&g_loop, 8) > 0 ? 0u : idle + 1u;
    }
    g_loop.poll_timeout_ms = saved;
    return *got < want ? want - *got : 0u;
}

static int resolve_flood(const char* path, uint32_t count, uint32_t rounds) {
    int32_t borrow = 0;
    const int32_t bid = ipc_path_buffer(path, &borrow);
    uint32_t round = 0;
    if (bid < 0 || count == 0u) {
        printf("[fsc] resolveflood no buffer\n");
        return 1;
    }
    g_resolve_count = count;
    (void)wasmos_sys_event_set_default(&g_loop, resolve_on_message, 0);
    while (round < rounds && g_resolve_pending == 0u) {
        uint32_t sent = 0;
        g_resolve_got = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (wasmos_ipc_send((int32_t)g_vfs,
                                g_endpoint,
                                FSMGR_IPC_UNMOUNT_REQ,
                                FSC_IPC_REQUEST_BASE + (int32_t)i,
                                (int32_t)strlen(path),
                                0,
                                bid,
                                borrow) == 0) {
                sent++;
            } else {
                g_resolve_other++;
            }
        }
        g_resolve_other += ipc_answers_wait(&g_resolve_got, sent, FSC_DEADLINE_MS);
        round++;
    }
    /* Releasing the buffer revokes fs.vfs's borrow of it. */
    (void)wasmos_xfer_buffer_release(bid);
    printf("[fsc] resolveflood rounds=%u pending=%u nobackend=%u other=%u\n",
           (unsigned)round,
           (unsigned)g_resolve_pending,
           (unsigned)g_resolve_nobackend,
           (unsigned)g_resolve_other);
    return 0;
}

/* ipcrefused: one plain-IPC STAT of `path` from g_endpoint, as an IPC future
 * of g_loop; with `forge`, one sent naming the process manager's endpoint as
 * its source. */
static int ipc_refused(const char* path, int forge) {
    int32_t borrow = 0;
    const int32_t bid = ipc_path_buffer(path, &borrow);
    if (bid < 0) {
        printf("[fsc] ipcrefused no buffer: %s\n", err_name(bid));
        return 1;
    }
    if (forge) {
        const int32_t rc = wasmos_ipc_send((int32_t)g_vfs,
                                           g_proc_endpoint,
                                           FS_IPC_STAT_REQ,
                                           FSC_IPC_REQUEST_BASE,
                                           (int32_t)strlen(path),
                                           0,
                                           bid,
                                           borrow);
        (void)wasmos_xfer_buffer_release(bid);
        /* The send's refusal is a transport code (WASMOS_DENIED), which
         * wasmos_error_code_name does not name. */
        printf("[fsc] ipcrefused forged=1 status=%s\n",
               rc == 0 ? "ok" : wasmos_status_str((wasmos_status_t)rc));
        return 0;
    }
    wasmos_sys_wasm_ipc_future_t op;
    wasmos_sys_wasm_ipc_future_init(&op, 0, 0);
    wasmos_future_t* f = wasmos_sys_wasm_ipc_future_send(&g_loop,
                                                         &op,
                                                         (int32_t)g_vfs,
                                                         g_endpoint,
                                                         FS_IPC_STAT_REQ,
                                                         (int32_t)strlen(path),
                                                         0,
                                                         bid,
                                                         borrow,
                                                         0);
    int32_t status = f ? loop_wait(f) : WASMOS_INVAL;
    if (status == 0) {
        const wasmos_ipc_message_t* r = wasmos_sys_wasm_ipc_future_reply(&op);
        status = r->type == FS_IPC_RESP    ? 0
                 : r->type == FS_IPC_ERROR ? r->arg0
                                           : WASMOS_ERR_FS_BACKEND_IPC;
    }
    /* Releasing the buffer revokes fs.vfs's borrow of it. */
    (void)wasmos_xfer_buffer_release(bid);
    printf("[fsc] ipcrefused forged=0 status=%s\n", err_name(status));
    return 0;
}

/* One of mount2's MOUNTs: its descriptor buffer and its IPC future. */
typedef struct {
    int32_t bid;
    int32_t status;
    wasmos_sys_wasm_ipc_future_t op;
    wasmos_future_t* f;
} fsc_mount_t;

/* Send FSMGR_IPC_MOUNT_REQ of `type` at `dir` as an IPC future of g_loop, the
 * descriptor ("type=<type> mount=<dir>", `type` with its own tokens) in a
 * buffer of this probe's lent READ to fs.vfs. On a failure before the send,
 * m->status holds its code and m->f is NULL. */
static void mount_send(fsc_mount_t* m, const char* type, const char* dir) {
    char desc[192];
    snprintf(desc, sizeof(desc), "type=%s mount=%s", type, dir);
    const int32_t len = (int32_t)strlen(desc);
    m->f = 0;
    m->bid = wasmos_xfer_buffer_acquire(len);
    if (m->bid < 0) {
        m->status = m->bid;
        return;
    }
    if (wasmos_xfer_buffer_write(m->bid, desc, len, 0) != 0) {
        m->status = WASMOS_ERR_FS_BUFFER;
        return;
    }
    const int32_t borrow =
        wasmos_xfer_buffer_borrow((int32_t)g_vfs, m->bid, WASMOS_BUFFER_GRANT_READ);
    if (borrow < 0) {
        m->status = borrow;
        return;
    }
    wasmos_sys_wasm_ipc_future_init(&m->op, 0, 0);
    m->f = wasmos_sys_wasm_ipc_future_send(&g_loop,
                                           &m->op,
                                           (int32_t)g_vfs,
                                           g_endpoint,
                                           FSMGR_IPC_MOUNT_REQ,
                                           len,
                                           0,
                                           m->bid,
                                           borrow,
                                           0);
    if (!m->f) {
        m->status = WASMOS_INVAL;
    }
}

/* Wait for one MOUNT's answer, set its status and release its buffer. */
static void mount_settle(fsc_mount_t* m) {
    if (m->f) {
        m->status = loop_wait(m->f);
        if (m->status == 0) {
            const wasmos_ipc_message_t* r = wasmos_sys_wasm_ipc_future_reply(&m->op);
            m->status = r->type == FSMGR_IPC_MOUNT_RESP ? r->arg0
                        : r->arg0 < 0                   ? r->arg0
                                                        : WASMOS_ERR_FS_BACKEND_IPC;
        }
    }
    if (m->bid >= 0) {
        (void)wasmos_xfer_buffer_release(m->bid);
    }
}

/* mount2 and its peer: what each heard from the other, set by g_loop's
 * default handler (peer_on_message). g_peer is the other process's endpoint:
 * the peer's, from its FSC_PEER_READY, in mount2; mount2's, from the
 * argument, in the peer. */
static int32_t g_peer = -1;
static uint32_t g_peer_ready;
static uint32_t g_peer_go;
static uint32_t g_peer_done;
static int32_t g_peer_status;
static int32_t g_peer_done_tick;

static void peer_on_message(void* user, const wasmos_ipc_message_t* m) {
    (void)user;
    if (m->type == FSC_PEER_READY && g_peer < 0) {
        g_peer = m->source;
        g_peer_ready = 1u;
    } else if (m->type == FSC_PEER_GO && m->source == g_peer) {
        g_peer_go = 1u;
    } else if (m->type == FSC_PEER_DONE && m->source == g_peer) {
        g_peer_status = m->arg0;
        g_peer_done_tick = wasmos_sched_ticks();
        g_peer_done = 1u;
    }
}

/* The name of link `i` of the chain to `dir` (<dir>.l<i>), or `dir` itself
 * for i == FSC_MOUNT_LINKS, into `out`. */
static void mount_link_name(const char* dir, uint32_t i, char* out, uint32_t size) {
    if (i == FSC_MOUNT_LINKS) {
        snprintf(out, size, "%s", dir);
    } else {
        snprintf(out, size, "%s.l%u", dir, (unsigned)i);
    }
}

/* Make the chain <dir>.l0 -> <dir>.l1 -> ... -> <dir> of absolute links,
 * replacing links of those names a former run left. Returns 1 when every
 * link was made. */
static int mount_links_make(const char* dir) {
    char link[192];
    char target[192];
    for (uint32_t i = FSC_MOUNT_LINKS; i-- > 0u;) {
        mount_link_name(dir, i, link, sizeof(link));
        mount_link_name(dir, i + 1u, target, sizeof(target));
        (void)unlink(link);
        if (symlink(target, link) != 0) {
            return 0;
        }
    }
    return 1;
}

static void mount_links_remove(const char* dir) {
    char link[192];
    for (uint32_t i = 0; i < FSC_MOUNT_LINKS; ++i) {
        mount_link_name(dir, i, link, sizeof(link));
        (void)unlink(link);
    }
}

/* Spawn `self` as "mountpeer <dir> <g_endpoint>", watched from g_endpoint.
 * The descriptor, path and arguments share one buffer lent READ|WRITE to the
 * process manager (abi/opcodes.yaml, PROC_IPC_SPAWN_WATCHED). Returns 0, or
 * a negative code with nothing spawned. */
static int32_t peer_spawn(const char* self, const char* dir) {
    static const char mode[] = "mountpeer";
    char endpoint[16];
    const int endpoint_len = snprintf(endpoint, sizeof(endpoint), "%d", (int)g_endpoint);
    const uint32_t path_off = (uint32_t)sizeof(wasmos_spawn_watch_desc_t);
    const uint32_t path_len = (uint32_t)strlen(self);
    const uint32_t dir_len = (uint32_t)strlen(dir) + 1u;
    const uint32_t args_off = path_off + path_len;
    const uint32_t args_len = (uint32_t)sizeof(mode) + dir_len + (uint32_t)endpoint_len + 1u;
    const int32_t size = (int32_t)(args_off + args_len);
    wasmos_spawn_watch_desc_t desc;
    wasmos_ipc_message_t reply;
    memset(&desc, 0, sizeof(desc));
    desc.version = SPAWN_WATCH_DESC_VERSION;
    desc.notify_endpoint = (uint32_t)g_endpoint;
    desc.path_off = path_off;
    desc.path_len = path_len;
    desc.args_off = args_off;
    desc.args_len = args_len;
    const int32_t bid = wasmos_xfer_buffer_acquire(size);
    if (bid < 0) {
        return bid;
    }
    int32_t rc = WASMOS_ERR_FS_BUFFER;
    uint32_t at = args_off;
    if (wasmos_xfer_buffer_write(bid, &desc, (int32_t)sizeof(desc), 0) == 0 &&
        wasmos_xfer_buffer_write(bid, self, (int32_t)path_len, (int32_t)path_off) == 0 &&
        wasmos_xfer_buffer_write(bid, mode, (int32_t)sizeof(mode), (int32_t)at) == 0 &&
        wasmos_xfer_buffer_write(
            bid, dir, (int32_t)dir_len, (int32_t)(at += (uint32_t)sizeof(mode))) == 0 &&
        wasmos_xfer_buffer_write(bid, endpoint, endpoint_len + 1, (int32_t)(at += dir_len)) == 0) {
        rc = wasmos_xfer_buffer_borrow(
            g_proc_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    }
    if (rc >= 0) {
        rc = ipc_request(g_proc_endpoint, PROC_IPC_SPAWN_WATCHED, bid, 0, size, 0, &reply);
        if (rc == 0 && reply.type != PROC_IPC_RESP) {
            rc = reply.arg1 < 0 ? reply.arg1 : WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED;
        }
    }
    (void)wasmos_xfer_buffer_release(bid);
    return rc;
}

/* The probe's MOUNT is queued on fs.vfs before the peer is told to send its
 * own, so fs-manager takes it first; it resolves through FSC_MOUNT_LINKS
 * links, one STAT each, while the peer's, from another context (doc 33,
 * "Plain IPC": FSMGR_CLIENT_RESOLVES is per context), resolves in one STAT
 * and is placed. The peer's backend never registers, so that placement stays
 * in progress until fs-manager's FSMGR_MOUNT_TIMEOUT_MS refuses it
 * WASMOS_ERR_FS_NOT_READY: the probe's MOUNT reaches placement inside that
 * window whatever the speed of its STATs. */
static int mount_two(const char* self, const char* a, const char* b) {
    static fsc_mount_t mine;
    char first[192];
    const char* peer = "none";
    (void)wasmos_sys_event_set_default(&g_loop, peer_on_message, 0);
    if (!mount_links_make(a)) {
        printf("[fsc] mount2 no links\n");
        mount_links_remove(a);
        return 1;
    }
    const int32_t spawned = peer_spawn(self, b);
    if (spawned != 0 || ipc_answers_wait(&g_peer_ready, 1u, FSC_DEADLINE_MS) != 0u) {
        printf("[fsc] mount2 no peer: %s\n", spawned != 0 ? err_name(spawned) : "not ready");
        mount_links_remove(a);
        return 1;
    }
    mount_link_name(a, 0u, first, sizeof(first));
    const int32_t sent_tick = wasmos_sched_ticks();
    mount_send(&mine, "tmpfs", first);
    if (wasmos_ipc_send(g_peer, g_endpoint, FSC_PEER_GO, 0, 0, 0, 0, 0) != 0) {
        printf("[fsc] mount2 peer not told\n");
    }
    mount_settle(&mine);
    const int32_t mine_tick = wasmos_sched_ticks();
    if (ipc_answers_wait(&g_peer_done, 1u, FSC_MOUNT_HOLD_MS) == 0u) {
        peer = err_name(g_peer_status);
    }
    mount_links_remove(a);
    printf("[fsc] mount2 first=%s second=%s\n", err_name(mine.status), peer);
    printf("[fsc] mount2 ms first=%d second=%d\n",
           (int)(mine_tick - sent_tick) * (1000 / WASMOS_SCHED_TICK_HZ),
           g_peer_done ? (int)(g_peer_done_tick - sent_tick) * (1000 / WASMOS_SCHED_TICK_HZ) : -1);
    return 0;
}

/* mount2's peer: ready, then its MOUNT of `dir` on mount2's word. */
static int mount_peer(const char* dir, int32_t parent) {
    static fsc_mount_t m;
    g_peer = parent;
    (void)wasmos_sys_event_set_default(&g_loop, peer_on_message, 0);
    if (wasmos_ipc_send(parent, g_endpoint, FSC_PEER_READY, 0, 0, 0, 0, 0) != 0 ||
        ipc_answers_wait(&g_peer_go, 1u, FSC_DEADLINE_MS) != 0u) {
        return 1;
    }
    mount_send(&m, FSC_HELD_FSTYPE, dir);
    mount_settle(&m);
    return wasmos_ipc_send(parent, g_endpoint, FSC_PEER_DONE, 0, m.status, 0, 0, 0) == 0 ? 0 : 1;
}

/* Look fs.vfs up by name, as an IPC future of g_loop. */
/* replystall: see the header. The answers are never received. */
static int reply_stall(const char* tag, const char* stop) {
    uint32_t sent = 0;
    for (;;) {
        if (wasmos_ipc_send((int32_t)g_vfs,
                            g_endpoint,
                            FSMGR_IPC_QUERY_MOUNTS_REQ,
                            FSC_IPC_REQUEST_BASE + (int32_t)(sent & 0xFFFFu),
                            0,
                            0,
                            0,
                            0) != 0) {
            (void)wasmos_sched_yield();
            continue;
        }
        sent++;
        if (sent == FSC_STALL_RUNNING) {
            printf("[fsc] replystall tag=%s running\n", tag);
        }
        struct stat st;
        if (sent % FSC_STALL_STAT_EVERY == 0u && stat(stop, &st) == 0) {
            break;
        }
    }
    (void)rmdir(stop);
    printf("[fsc] replystall tag=%s done sent=%u\n", tag, (unsigned)sent);
    return 0;
}

/* epflood: see the header. */
static int ep_flood(int32_t service, const char* tag, const char* stop) {
    int32_t targets[FSC_EPFLOOD_TARGETS];
    uint32_t count = 0;
    const int32_t owner = wasmos_ipc_endpoint_owner(service);
    for (int32_t ep = 0; owner >= 0 && ep < FSC_EPFLOOD_SCAN && count < FSC_EPFLOOD_TARGETS; ++ep) {
        if (ep != service && wasmos_ipc_endpoint_owner(ep) == owner) {
            targets[count++] = ep;
        }
    }
    uint32_t sent = 0;
    uint32_t full = 0;
    uint32_t kept = 0;
    /* Each target is filled until a send is refused. One refused for any
     * reason but a full queue (a notification endpoint) never fills, so it is
     * dropped. */
    for (uint32_t i = 0; i < count; ++i) {
        int32_t rc = 0;
        for (uint32_t n = 0; rc == 0 && n <= FSC_EPFLOOD_FILL; ++n) {
            rc = wasmos_ipc_send(targets[i], g_endpoint, FSC_EPFLOOD_MSG, 0, 0, 0, 0, 0);
        }
        if (rc == WASMOS_FULL) {
            targets[kept++] = targets[i];
        }
    }
    count = kept;
    /* An endpoint its owner never takes from stays full by itself, and
     * sending to it only spaces out the sends that keep a drained one full.
     * Those that take a message during FSC_EPFLOOD_SETTLE_MS of sends to all
     * of them -- room another flood leaves included -- are the ones flooded,
     * or all of them when none does. */
    uint32_t took[FSC_EPFLOOD_TARGETS] = {0};
    const int32_t settle_end =
        wasmos_sched_ticks() + FSC_EPFLOOD_SETTLE_MS * WASMOS_SCHED_TICK_HZ / 1000;
    while (wasmos_sched_ticks() - settle_end < 0) {
        for (uint32_t i = 0; i < count; ++i) {
            if (wasmos_ipc_send(targets[i], g_endpoint, FSC_EPFLOOD_MSG, 0, 0, 0, 0, 0) == 0) {
                took[i]++;
            }
        }
    }
    kept = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (took[i] != 0u) {
            targets[kept++] = targets[i];
        }
    }
    if (kept != 0u) {
        count = kept;
    }
    printf("[fsc] epflood tag=%s targets=%u\n", tag, (unsigned)count);
    if (count == 0u) {
        return 1;
    }
    uint32_t refused_mask = 0;
    int running = 0;
    int gone = 0;
    /* The stop directory is checked by pass, not by send counts: a target
     * whose owner ended refuses with something other than FULL, which counts
     * neither. A pass on which no target took a message or refused it full
     * means every owner is gone, and ends the flood. */
    for (uint32_t pass = 1;; ++pass) {
        uint32_t answered = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const int32_t rc =
                wasmos_ipc_send(targets[i], g_endpoint, FSC_EPFLOOD_MSG, 0, 0, 0, 0, 0);
            if (rc == 0) {
                sent++;
                answered++;
            } else if (rc == WASMOS_FULL) {
                full++;
                answered++;
                refused_mask |= 1u << i;
            }
        }
        if (answered == 0u) {
            gone = 1;
            break;
        }
        if (!running && refused_mask == (1u << count) - 1u) {
            running = 1;
            printf("[fsc] epflood tag=%s running\n", tag);
        }
        struct stat st;
        if (pass % FSC_EPFLOOD_STAT_EVERY == 0u && stat(stop, &st) == 0) {
            break;
        }
    }
    if (gone) {
        printf("[fsc] epflood tag=%s targets gone\n", tag);
    }
    (void)rmdir(stop);
    printf("[fsc] epflood tag=%s done sent=%u full=%u\n", tag, (unsigned)sent, (unsigned)full);
    return 0;
}

/* statlatency: see the header. */
static int stat_latency(const char* path, uint32_t count) {
    uint32_t failed = 0;
    int32_t max_ticks = 0;
    const int32_t start = wasmos_sched_ticks();
    for (uint32_t i = 0; i < count; ++i) {
        struct stat st;
        const int32_t before = wasmos_sched_ticks();
        if (stat(path, &st) != 0) {
            failed++;
        }
        const int32_t took = wasmos_sched_ticks() - before;
        if (took > max_ticks) {
            max_ticks = took;
        }
    }
    const int32_t total = wasmos_sched_ticks() - start;
    printf("[fsc] statlatency count=%u failed=%u total_ms=%d max_ms=%d\n",
           (unsigned)count,
           (unsigned)failed,
           (int)total * (1000 / WASMOS_SCHED_TICK_HZ),
           (int)max_ticks * (1000 / WASMOS_SCHED_TICK_HZ));
    return failed ? 1 : 0;
}

/* The endpoint of the service registered as `service`, or -1. */
static int32_t lookup_service(const char* service) {
    int32_t name[4];
    wasmos_ipc_message_t m;
    wasmos_ipc_pack_name16(service, name);
    if (ipc_request(g_proc_endpoint, SVC_IPC_LOOKUP_REQ, name[0], name[1], name[2], name[3], &m) !=
            0 ||
        m.type != SVC_IPC_LOOKUP_RESP || m.arg0 < 0) {
        return -1;
    }
    return m.arg0;
}

static int lookup_vfs(void) {
    const int32_t vfs = lookup_service("fs.vfs");
    if (vfs < 0) {
        return 0;
    }
    g_vfs = (uint32_t)vfs;
    return 1;
}

static int usage(void) {
    printf("usage: fsc_probe proto <dir> | stream | flood <file> <tag> <stopdir>\n"
           "       | ipcflood <path> <count> <tag> <stopdir> | ipcrefused <path> [forge]\n"
           "       | exit <file>\n"
           "       | closeread <file> | copy <src> <dst> | create <path>\n"
           "       | mount2 <self> <dirA> <dirB>\n"
           "       | mountpeer <dir> <endpoint>\n"
           "       | resolveflood <path> <count> <rounds>\n"
           "       | replystall <tag> <stopdir> | statlatency <path> <count>\n"
           "       | epflood <service> <tag> <stopdir>\n");
    return 2;
}

int main(int argc, char** argv) {
    int ipcflood = 0;
    int ipcrefused = 0;
    int mount2 = 0;
    int mountpeer = 0;
    int resolveflood = 0;
    int replystall = 0;
    int epflood = 0;
    if (argc < 2) {
        return usage();
    }
    if (strcmp(argv[1], "copy") == 0) {
        return argc < 4 ? usage() : copy_file(argv[2], argv[3]);
    }
    if (strcmp(argv[1], "create") == 0) {
        return argc < 3 ? usage() : create_file(argv[2]);
    }
    if (strcmp(argv[1], "statlatency") == 0) {
        return argc < 4 ? usage() : stat_latency(argv[2], (uint32_t)atoi(argv[3]));
    }
    if (strcmp(argv[1], "proto") == 0 && argc >= 3) {
        g_mode = FSC_PROTO;
        g_dir = argv[2];
    } else if (strcmp(argv[1], "stream") == 0) {
        g_mode = FSC_STREAM;
    } else if (strcmp(argv[1], "flood") == 0 && argc >= 5) {
        g_mode = FSC_FLOOD;
        g_dir = argv[2];
        g_tag = argv[3];
        g_stop = argv[4];
    } else if (strcmp(argv[1], "ipcflood") == 0 && argc >= 6) {
        ipcflood = 1;
    } else if (strcmp(argv[1], "ipcrefused") == 0 && argc >= 3) {
        ipcrefused = 1;
    } else if (strcmp(argv[1], "mount2") == 0 && argc >= 5) {
        mount2 = 1;
    } else if (strcmp(argv[1], "mountpeer") == 0 && argc >= 4) {
        mountpeer = 1;
    } else if (strcmp(argv[1], "resolveflood") == 0 && argc >= 5) {
        resolveflood = 1;
    } else if (strcmp(argv[1], "replystall") == 0 && argc >= 4) {
        replystall = 1;
    } else if (strcmp(argv[1], "epflood") == 0 && argc >= 5) {
        epflood = 1;
    } else if (strcmp(argv[1], "exit") == 0 && argc >= 3) {
        g_mode = FSC_EXIT;
        g_dir = argv[2];
    } else if (strcmp(argv[1], "closeread") == 0 && argc >= 3) {
        g_mode = FSC_CLOSEREAD;
        g_dir = argv[2];
    } else {
        return usage();
    }
    g_proc_endpoint = wasmos_startup_proc_endpoint();
    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_proc_endpoint < 0 || g_endpoint < 0) {
        printf("[fsc] no endpoints\n");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, FSC_LOOP_REQUEST_BASE);
    if (!lookup_vfs()) {
        printf("[fsc] no fs.vfs\n");
        return 1;
    }
    /* The floods run as supervised units (`svc submit`), and the supervisor
     * kills a unit without READY within its ready timeout (doc 15,
     * "Lifecycle"). WARP latches the implicit READY only on a process's first
     * blocking receive; a wait in wasmos_ipc_select_wait* never latches it, so a
     * flood announces READY itself once its endpoint is live. */
    if (g_mode == FSC_FLOOD || ipcflood || replystall || epflood) {
        int32_t rc = wasmos_sys_notify_ready_nowait(g_proc_endpoint);
        if (rc != 0) {
            printf("[fsc] notify ready failed: %d\n", (int)rc);
            return 1;
        }
    }
    if (ipcflood) {
        return ipc_flood(argv[2], (uint32_t)atoi(argv[3]), argv[4], argv[5]);
    }
    if (ipcrefused) {
        return ipc_refused(argv[2], argc >= 4 && strcmp(argv[3], "forge") == 0);
    }
    if (mount2) {
        return mount_two(argv[2], argv[3], argv[4]);
    }
    if (mountpeer) {
        return mount_peer(argv[2], (int32_t)atoi(argv[3]));
    }
    if (replystall) {
        return reply_stall(argv[2], argv[3]);
    }
    if (epflood) {
        const int32_t service = lookup_service(argv[2]);
        if (service < 0) {
            printf("[fsc] epflood tag=%s no %s\n", argv[3], argv[2]);
            return 1;
        }
        return ep_flood(service, argv[3], argv[4]);
    }
    if (resolveflood) {
        return resolve_flood(argv[2], (uint32_t)atoi(argv[3]), (uint32_t)atoi(argv[4]));
    }
    if (wasmos_sys_chan_client_init(&g_cl, (uint32_t)g_endpoint) != 0) {
        printf("[fsc] no channel client\n");
        return 1;
    }
    int32_t sel = wasmos_ipc_select_create();
    if (sel < 0 || wasmos_ipc_select_add(sel, g_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, (int32_t)g_cl.doorbell) != 0) {
        printf("[fsc] no select set\n");
        return 1;
    }
    advance();
    for (;;) {
        wasmos_sys_chan_client_poll(&g_cl);
        if (g_finished) {
            break;
        }
        int32_t ready = wasmos_ipc_select_wait_timeout(sel, FSC_TICK_MS);
        if (ready != g_endpoint) {
            continue;
        }
        wasmos_ipc_message_t m;
        if (wasmos_ipc_recv_message(g_endpoint, &m) < 0) {
            continue;
        }
        if (m.type == WASMOS_IPC_HANGUP) {
            wasmos_sys_chan_msg_t cm = {(uint32_t)m.type,
                                        (uint32_t)m.source,
                                        (uint32_t)m.arg0,
                                        (uint32_t)m.arg1,
                                        (uint32_t)m.arg2,
                                        (uint32_t)m.arg3};
            (void)wasmos_sys_chan_client_on_message(&g_cl, &cm);
        }
    }
    return g_exit;
}
