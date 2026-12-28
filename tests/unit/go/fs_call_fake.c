/* fs_call_fake.c - a recording stand-in for the libsys fs layer's synchronous
 * fs client (wasmos/libsys.h, "The synchronous fs client") in the Go binding's
 * fs test (test_fs_request.go), built into the test module in place of
 * fs_wasm.c (fs_fake_target.py). The layer itself is tested in C over a stub
 * fs-manager (test_libsys_fs.c, test_libc_fs.c); this checks what the Go
 * binding hands it and how the binding reads the answers.
 *
 * Each call is recorded (its opcode, record, result capacity; a write's fd and
 * length) and answered by the next queued answer (fsfake_answer), else with
 * status 0, zero reply words and, for a write, every byte taken. A READDIR
 * with no answer queued lists the directory fsfake_dir set as a backend
 * does (wasmos/fs_listing.h): whole lines from the record's cursor up to the
 * result capacity, the cursor to go on from, and FS_SPAN_TOO_SMALL when not
 * even the next line fits. */
#include <stdint.h>

#define FSFAKE_RECORD_MAX 4096u
#define FSFAKE_ANSWERS 8

typedef struct {
    int32_t status;
    int32_t reply[4];
    uint8_t result[256];
    uint32_t length;
} fsfake_answer_t;

static fsfake_answer_t g_answers[FSFAKE_ANSWERS];
static int g_head;
static int g_count;
static uint32_t g_calls;
static uint32_t g_opcode;
static uint32_t g_length;
static uint32_t g_result_max;
static uint8_t g_record[FSFAKE_RECORD_MAX];

void fsfake_answer(int32_t status, int32_t r0, int32_t r1, int32_t r2, int32_t r3,
                   const uint8_t* result, uint32_t length) {
    if (g_count == FSFAKE_ANSWERS) {
        return;
    }
    fsfake_answer_t* a = &g_answers[(g_head + g_count) % FSFAKE_ANSWERS];
    g_count++;
    a->status = status;
    a->reply[0] = r0;
    a->reply[1] = r1;
    a->reply[2] = r2;
    a->reply[3] = r3;
    a->length = length < sizeof(a->result) ? length : (uint32_t)sizeof(a->result);
    for (uint32_t i = 0; i < a->length; ++i) {
        a->result[i] = result[i];
    }
}

#define FSFAKE_DIR_MAX 256u
#define FSFAKE_READDIR 0x410u           /* FS_IPC_READDIR_REQ */
#define FSFAKE_SPAN_TOO_SMALL -0x4002C /* WASMOS_ERR_FS_SPAN_TOO_SMALL */

static uint8_t g_dir[FSFAKE_DIR_MAX];
static uint32_t g_dir_len;

/* The directory a READDIR with no answer queued lists: `len` bytes of
 * '\n'-terminated lines. */
void fsfake_dir(const uint8_t* lines, uint32_t len) {
    g_dir_len = len < FSFAKE_DIR_MAX ? len : FSFAKE_DIR_MAX;
    for (uint32_t i = 0; i < g_dir_len; ++i) {
        g_dir[i] = lines[i];
    }
}

/* A backend's chunk of g_dir from entry `cursor` into `dst`. */
static int32_t fsfake_list(uint32_t cursor, uint8_t* dst, uint32_t cap, int32_t* out_reply) {
    uint32_t at = 0;
    uint32_t index = 0;
    uint32_t bytes = 0;
    uint32_t entries = 0;
    int full = 0;
    while (at < g_dir_len) {
        uint32_t end = at;
        while (end < g_dir_len && g_dir[end] != '\n') {
            ++end;
        }
        const uint32_t n = end - at + 1u;
        if (index >= cursor) {
            if (n > cap - bytes) {
                full = 1;
                break;
            }
            for (uint32_t i = 0; i < n; ++i) {
                dst[bytes + i] = g_dir[at + i];
            }
            bytes += n;
            entries++;
        }
        index++;
        at = end + 1u;
    }
    if (full && entries == 0u) {
        return FSFAKE_SPAN_TOO_SMALL;
    }
    for (int i = 0; i < 8; ++i) {
        out_reply[i] = 0;
    }
    out_reply[0] = 0x480; /* FS_IPC_RESP */
    out_reply[3] = (int32_t)bytes;
    out_reply[4] = (int32_t)entries;
    out_reply[5] = full ? (int32_t)index : 0;
    return 0;
}

/* The calls made since the last read, and what the last one carried. */
uint32_t fsfake_calls(void) {
    uint32_t n = g_calls;
    g_calls = 0;
    return n;
}
uint32_t fsfake_last_opcode(void) {
    return g_opcode;
}
uint32_t fsfake_last_length(void) {
    return g_length;
}
uint32_t fsfake_last_result_max(void) {
    return g_result_max;
}
uint32_t fsfake_last_record_word(uint32_t index) {
    const uint8_t* p = g_record + index * 4u;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
uint32_t fsfake_last_record_byte(uint32_t index) {
    return g_record[index];
}

/* Answer a recorded call into the eight-word reply (wasmos_ipc_message_t:
 * type, request_id, arg0..arg3, source, destination); `taken` is the default
 * arg0. Returns the answer's status. */
static int32_t fsfake_take(void* dst, uint32_t result_max, int32_t* out_reply, int32_t taken) {
    fsfake_answer_t a = {0};
    a.reply[0] = taken;
    if (g_count > 0) {
        a = g_answers[g_head];
        g_head = (g_head + 1) % FSFAKE_ANSWERS;
        g_count--;
    }
    if (a.status != 0) {
        return a.status;
    }
    uint32_t n = a.length < result_max ? a.length : result_max;
    for (uint32_t i = 0; i < n; ++i) {
        ((uint8_t*)dst)[i] = a.result[i];
    }
    for (int i = 0; i < 8; ++i) {
        out_reply[i] = 0;
    }
    out_reply[0] = 0x480; /* FS_IPC_RESP */
    for (int i = 0; i < 4; ++i) {
        out_reply[2 + i] = a.reply[i];
    }
    return 0;
}

int32_t wasmos_sys_wasm_fs_call(uint32_t opcode, const void* payload, uint32_t length, void* dst,
                                uint32_t result_max, int32_t* out_reply) {
    g_calls++;
    g_opcode = opcode;
    g_length = length;
    g_result_max = result_max;
    for (uint32_t i = 0; i < length && i < FSFAKE_RECORD_MAX; ++i) {
        g_record[i] = ((const uint8_t*)payload)[i];
    }
    if (opcode == FSFAKE_READDIR && g_count == 0 && g_dir_len != 0u) {
        return fsfake_list(fsfake_last_record_word(0), dst, result_max, out_reply);
    }
    return fsfake_take(dst, result_max, out_reply, 0);
}

int32_t wasmos_sys_wasm_fs_call_write(int32_t fd, const void* src, uint32_t len,
                                      int32_t* out_reply) {
    (void)src;
    g_calls++;
    g_opcode = 0x406; /* FS_IPC_WRITE_REQ */
    g_length = len;
    g_result_max = 0;
    for (int i = 0; i < 4; ++i) {
        g_record[i] = (uint8_t)((uint32_t)fd >> (8 * i));
    }
    return fsfake_take(0, 0, out_reply, (int32_t)len);
}
