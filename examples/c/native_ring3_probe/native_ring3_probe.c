/* native_ring3_probe.c - a test-only native service for the ring-3 native path
 * (#175; docs/architecture/11-ring3-isolation-and-separation.md, "Native
 * Service Isolation"). It uses nothing but the wasmos_driver_api_t its
 * `initialize` is handed, which in a ring-3 image is the table the libsys_native
 * start file builds from the system-call wrappers (native_start.c).
 *
 * The first argument selects what it does (tests/test_native_ring3.py):
 *   api            walks the API through the table: the startup record,
 *                  endpoints, send and receive, a select set, a blocking wait,
 *                  anonymous memory, a transfer buffer lent to itself, a peer
 *                  await, and calls naming another process's context id. One
 *                  "[r3probe] <step> ok" line per step, then
 *                  "[r3probe] api done", exit status 0. The first step that
 *                  fails prints "[r3probe] <step> FAILED <value>" and ends the
 *                  process with status 1.
 *   fault-null     loads from address 0.
 *   fault-kernel   loads from the kernel half.
 *   fault-unmapped stores to an address of the user slot no region covers.
 *   mem            maps PROBE_MEM_BYTES with vm_map, writes every page and
 *                  exits 0 without unmapping, so only the exit frees them.
 *                  It also writes every page of PROBE_BALLAST_BYTES of .bss
 *                  and PROBE_STACK_TOUCH_BYTES of its stack, so the image's
 *                  and the stack's frames are as many as a leak of either
 *                  shows in sysinfo's whole-MB free count.
 *   fp             holds a pattern in every vector register and a non-default
 *                  rounding mode in the FP control registers across a first
 *                  touch of each of PROBE_FP_PAGES vm_map pages, a #PF the
 *                  kernel resolves and returns from, then on x86_64 across
 *                  PROBE_FP_CALLS int-0x80 system calls, and checks them
 *                  after each: "[r3probe] fp ok", exit status 0. The first
 *                  round (page, then PROBE_FP_PAGES + call) that comes back
 *                  with a register changed prints
 *                  "[r3probe] fp FAILED <round * 100 + register>" (vector
 *                  registers by number, then PROBE_FP_REG_CONTROL onwards for
 *                  the control registers) and exits 1.
 *   hold           prints "[r3probe] hold pid=<pid>", becomes READY and waits
 *                  on an endpoint nothing sends to, for as long as it lives.
 *   abi-refuse     prints "[r3probe] abi-refuse" and returns -2 from
 *                  `initialize`, the entry's refusal of the table's ABI
 *                  version, which the start file turns into a START_FAILED
 *                  end with WASMOS_ERR_DRIVER_ABI_MISMATCH.
 *   fb-gate        asks for the framebuffer geometry (framebuffer_info), to
 *                  register an endpoint of its own as the framebuffer
 *                  controller, and for a BUFFER_KIND_FRAMEBUFFER object, none
 *                  of which a process without `mmio.map` may get (#762).
 *                  Prints "[r3probe] fb-gate info refused <code>", "[r3probe]
 *                  fb-gate register refused <code>" and "[r3probe] fb-gate
 *                  acquire refused" (or "<step> GRANTED" for each), and exits
 *                  0 when all three were refused, 1 otherwise.
 * The probe is built a second time for the ring-0 loader, as
 * examples/r0probe.wap (examples/c/BUILD.py, PROBE_RING0). At ring 0 a bad
 * access is the kernel's own fault and the image can read kernel memory, so
 * that build has only the fb-gate and hold modes, its lines start "[r0probe]",
 * and any other argument prints its usage.
 * A fault mode that comes back from its access prints
 * "[r3probe] survived <mode>" and exits 3. No argument, or another one, prints
 * the usage and exits 2. */

#include <stdint.h>

#include "wasmos_native_driver.h"
#include "wasmos_status.h"
#if defined(__x86_64__)
#include "wasmos_syscall_ids.h"
#endif

/* The tag every line starts with. */
#ifdef PROBE_RING0
#define PROBE_TAG "[r0probe]"
#else
#define PROBE_TAG "[r3probe]"
#endif

#define PROBE_KERNEL_ADDRESS 0xFFFFFFFF80000000ull
/* In the user slot (docs/architecture/11, "Virtual Address Layout") and in no
 * window the kernel places regions in. */
#define PROBE_UNMAPPED_ADDRESS 0x000000F000000000ull
#define PROBE_MEM_BYTES (8u * 1024u * 1024u)
/* 1 MiB of .bss, and 768 KiB of the 1 MiB stack linker.metadata asks for. */
#define PROBE_BALLAST_BYTES (1024u * 1024u)
#define PROBE_STACK_TOUCH_BYTES (768u * 1024u)
#define PROBE_PAGE 4096u
#define PROBE_ARGS_CAP 128u
#define PROBE_IPC_ENDPOINT_NONE 0xFFFFFFFFu
#define PROBE_IPC_EMPTY 1
#define PROBE_MSG_TYPE 0x7A00u
#define PROBE_FP_PAGES 256u
#define PROBE_FP_CALLS 16u
#if defined(__aarch64__)
/* v0-v31; the control register is FPCR. */
#define PROBE_FP_VREGS 32u
#define PROBE_FP_CONTROLS 1u
#else
/* xmm0-xmm15; the control registers are MXCSR and the x87 control word. */
#define PROBE_FP_VREGS 16u
#define PROBE_FP_CONTROLS 2u
#endif
#define PROBE_FP_REG_CONTROL PROBE_FP_VREGS

static wasmos_driver_api_t* g_api;

static uint32_t probe_strlen(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        ++n;
    }
    return n;
}

static int probe_streq(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void probe_write(const char* s) {
    g_api->console_write(s, (int)probe_strlen(s));
}

/* `v` in decimal, a '-' first for a negative value. */
static void probe_write_i64(int64_t v) {
    char buf[24];
    uint32_t pos = sizeof(buf);
    uint64_t mag = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    buf[--pos] = '\0';
    do {
        buf[--pos] = (char)('0' + (mag % 10u));
        mag /= 10u;
    } while (mag != 0u);
    if (v < 0) {
        buf[--pos] = '-';
    }
    probe_write(&buf[pos]);
}

/* "<text><v>\n" in one console write, so that no other process's output
 * (the shell's prompt after a `spawn`) lands inside the line. `text` is cut
 * to fit. */
static void probe_write_line_i64(const char* text, int64_t v) {
    char line[96];
    char digits[24];
    uint32_t pos = sizeof(digits);
    uint64_t mag = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    do {
        digits[--pos] = (char)('0' + (mag % 10u));
        mag /= 10u;
    } while (mag != 0u);
    if (v < 0) {
        digits[--pos] = '-';
    }
    uint32_t n = 0;
    while (text[n] != '\0' && n < sizeof(line) - sizeof(digits) - 1u) {
        line[n] = text[n];
        ++n;
    }
    while (pos < sizeof(digits)) {
        line[n++] = digits[pos++];
    }
    line[n++] = '\n';
    g_api->console_write(line, (int)n);
}

#ifndef PROBE_RING0
static void probe_ok(const char* step) {
    probe_write(PROBE_TAG " ");
    probe_write(step);
    probe_write(" ok\n");
}

#endif

/* Reports `step` failed with `value` and ends the process with status 1. */
static void probe_fail(const char* step, int64_t value) {
    probe_write(PROBE_TAG " ");
    probe_write(step);
    probe_write(" FAILED ");
    probe_write_i64(value);
    probe_write("\n");
    g_api->proc_exit(1);
}

#ifndef PROBE_RING0
static void probe_message(nd_ipc_message_t* m, uint32_t source, uint32_t destination,
                          uint32_t arg0) {
    m->type = PROBE_MSG_TYPE;
    m->source = source;
    m->destination = destination;
    m->request_id = 1u;
    m->arg0 = arg0;
    m->arg1 = 0u;
    m->arg2 = 0u;
    m->arg3 = 0u;
}

/* Receives one message on `ep` and checks it carries `arg0`. */
static void probe_expect_message(const char* step, uint32_t ep, uint32_t arg0) {
    nd_ipc_message_t got;
    probe_message(&got, 0u, 0u, 0u);
    int rc = g_api->ipc_recv(0u, ep, &got);
    if (rc != 0) {
        probe_fail(step, rc);
    }
    if (got.arg0 != arg0) {
        probe_fail(step, (int64_t)got.arg0);
    }
}

static void probe_api(const wasmos_spawn_info_t* si) {
    nd_ipc_message_t msg;

    if (g_api->abi_magic != WASMOS_NATIVE_ABI_MAGIC ||
        g_api->abi_version != WASMOS_NATIVE_ABI_VERSION) {
        probe_fail("abi", (int64_t)g_api->abi_version);
    }
    probe_ok("abi");
    if (si->magic != WASMOS_SPAWN_INFO_MAGIC || si->proc_endpoint == 0u) {
        probe_fail("spawn_info", (int64_t)si->magic);
    }
    probe_ok("spawn_info");

    const uint32_t ep = g_api->ipc_create_endpoint();
    if (ep == PROBE_IPC_ENDPOINT_NONE) {
        probe_fail("endpoint", (int64_t)ep);
    }
    uint32_t own_ctx = 0u;
    int rc = g_api->ipc_endpoint_owner(ep, &own_ctx);
    if (rc != 0 || own_ctx == 0u) {
        probe_fail("endpoint", rc);
    }
    probe_ok("endpoint");

    /* The process manager's context: a context id this process does not own. */
    uint32_t pm_ctx = 0u;
    rc = g_api->ipc_endpoint_owner(si->proc_endpoint, &pm_ctx);
    if (rc != 0 || pm_ctx == own_ctx) {
        probe_fail("forged_ctx", rc);
    }
    /* Named as the receiver, it does not make the process manager's endpoint
     * this process's to drain; named as the sender, it does not make the
     * process manager's endpoint a source this process may send from. */
    rc = g_api->ipc_recv(pm_ctx, si->proc_endpoint, &msg);
    if (rc >= 0) {
        probe_fail("forged_ctx", rc);
    }
    probe_message(&msg, si->proc_endpoint, ep, 0x51u);
    rc = g_api->ipc_send(pm_ctx, ep, &msg);
    if (rc >= 0) {
        probe_fail("forged_ctx", rc);
    }
    /* On the process's own endpoint the forged id changes nothing either. */
    probe_message(&msg, ep, ep, 0x52u);
    rc = g_api->ipc_send(pm_ctx, ep, &msg);
    if (rc != 0) {
        probe_fail("forged_ctx", rc);
    }
    probe_expect_message("forged_ctx", ep, 0x52u);
    probe_ok("forged_ctx");

    if (g_api->ipc_recv(0u, ep, &msg) != PROBE_IPC_EMPTY) {
        probe_fail("ipc", 0);
    }
    probe_message(&msg, ep, ep, 0x53u);
    rc = g_api->ipc_send(0u, ep, &msg);
    if (rc != 0) {
        probe_fail("ipc", rc);
    }
    probe_expect_message("ipc", ep, 0x53u);
    probe_ok("ipc");

    uint32_t select_id = 0u;
    rc = g_api->ipc_select_listen(pm_ctx, &ep, 1u, &select_id);
    if (rc != 0) {
        probe_fail("select", rc);
    }
    probe_message(&msg, ep, ep, 0x54u);
    rc = g_api->ipc_send(0u, ep, &msg);
    if (rc != 0) {
        probe_fail("select", rc);
    }
    uint32_t ready = 0u;
    rc = g_api->ipc_select_wait(select_id, pm_ctx, &ready, 1000u);
    if (rc != 0 || ready != ep) {
        probe_fail("select", rc);
    }
    g_api->ipc_select_destroy(select_id, pm_ctx);
    probe_expect_message("select", ep, 0x54u);
    probe_ok("select");

    probe_message(&msg, ep, ep, 0x55u);
    rc = g_api->ipc_send(0u, ep, &msg);
    if (rc != 0) {
        probe_fail("ipc_wait", rc);
    }
    rc = g_api->ipc_wait(pm_ctx, ep, 1000u);
    if (rc != 0) {
        probe_fail("ipc_wait", rc);
    }
    probe_expect_message("ipc_wait", ep, 0x55u);
    probe_ok("ipc_wait");

    /* Anonymous memory: zeroed, writable, and a valid argument of another
     * call, also where the argument straddles two of its pages. */
    const uint32_t vm_bytes = 3u * PROBE_PAGE;
    volatile uint8_t* vm = (volatile uint8_t*)g_api->vm_map(vm_bytes);
    if (!vm) {
        probe_fail("vm_map", 0);
    }
    for (uint32_t off = 0; off < vm_bytes; off += PROBE_PAGE) {
        if (vm[off] != 0u) {
            probe_fail("vm_map", (int64_t)off);
        }
        vm[off] = (uint8_t)(0xA0u + off / PROBE_PAGE);
    }
    nd_ipc_message_t* straddling = (nd_ipc_message_t*)(uintptr_t)(vm + PROBE_PAGE - 12u);
    probe_message(straddling, ep, ep, 0x56u);
    rc = g_api->ipc_send(0u, ep, straddling);
    if (rc != 0) {
        probe_fail("vm_map", rc);
    }
    probe_expect_message("vm_map", ep, 0x56u);
    g_api->vm_unmap((void*)(uintptr_t)vm, vm_bytes);
    probe_ok("vm_map");

    /* A transfer buffer the probe owns. Lending it reaches the owner calls:
     * to the process manager, a borrow it can revoke; to the probe's own
     * endpoint, the refusal the transfer-buffer contract gives an owner
     * (docs/architecture/12-dma-transfers.md). The grantee calls reach the
     * kernel too and refuse a borrow this process does not hold. */
    uint32_t buffer_id = 0u;
    volatile uint8_t* own =
        (volatile uint8_t*)g_api->xfer_buffer_acquire(ND_BUFFER_KIND_XFER, PROBE_PAGE, &buffer_id);
    if (!own || buffer_id == 0u) {
        probe_fail("xfer_acquire", (int64_t)buffer_id);
    }
    own[0] = 0x5Au;
    own[PROBE_PAGE - 1u] = 0xA5u;
    if (own[0] != 0x5Au || own[PROBE_PAGE - 1u] != 0xA5u) {
        probe_fail("xfer_acquire", own[0]);
    }
    probe_ok("xfer_acquire");
    rc = g_api->xfer_buffer_borrow(si->proc_endpoint, buffer_id, ND_BUFFER_BORROW_READ);
    if (rc <= 0) {
        probe_fail("xfer_borrow", rc);
    }
    const uint32_t borrow_id = (uint32_t)rc;
    rc = g_api->xfer_buffer_unborrow(borrow_id);
    if (rc != 0) {
        probe_fail("xfer_borrow", rc);
    }
    rc = g_api->xfer_buffer_borrow(ep, buffer_id, ND_BUFFER_BORROW_READ);
    if (rc != WASMOS_ERR_XFER_BUFFER_SELF_BORROW) {
        probe_fail("xfer_borrow", rc);
    }
    rc = g_api->xfer_buffer_lent_borrow(buffer_id, ep, ND_BUFFER_BORROW_READ);
    if (rc >= 0) {
        probe_fail("xfer_borrow", rc);
    }
    if (g_api->xfer_buffer_map_borrowed(ND_BUFFER_KIND_XFER, buffer_id, borrow_id) != 0) {
        probe_fail("xfer_borrow", 0);
    }
    if (g_api->xfer_buffer_borrowed_size(borrow_id) != 0u) {
        probe_fail("xfer_borrow", (int64_t)g_api->xfer_buffer_borrowed_size(borrow_id));
    }
    rc = g_api->xfer_buffer_unmap_borrowed(borrow_id);
    if (rc >= 0) {
        probe_fail("xfer_borrow", rc);
    }
    probe_ok("xfer_borrow");
    rc = g_api->xfer_buffer_release(buffer_id);
    if (rc != 0) {
        probe_fail("xfer_release", rc);
    }
    probe_ok("xfer_release");

    rc = g_api->ipc_peer_await(pm_ctx, ep, si->proc_endpoint);
    if (rc != 0) {
        probe_fail("peer_await", rc);
    }
    probe_ok("peer_await");

    if (g_api->sched_current_pid() == 0u || g_api->thread_current_tid() == 0u) {
        probe_fail("ids", 0);
    }
    probe_ok("ids");
    probe_write(PROBE_TAG " api done\n");
}

static uint8_t g_ballast[PROBE_BALLAST_BYTES];

/* Writes every page of a PROBE_STACK_TOUCH_BYTES local array, so that much of
 * the stack has frames. */
static __attribute__((noinline)) void probe_touch_stack(void) {
    volatile uint8_t deep[PROBE_STACK_TOUCH_BYTES];
    for (uint32_t off = PROBE_STACK_TOUCH_BYTES; off >= PROBE_PAGE; off -= PROBE_PAGE) {
        deep[off - 1u] = 0x53u;
    }
}

static void probe_mem(void) {
    for (uint32_t off = 0; off < PROBE_BALLAST_BYTES; off += PROBE_PAGE) {
        ((volatile uint8_t*)g_ballast)[off] = 0x42u;
    }
    probe_touch_stack();
    volatile uint8_t* mem = (volatile uint8_t*)g_api->vm_map(PROBE_MEM_BYTES);
    if (!mem) {
        probe_fail("mem", 0);
    }
    for (uint32_t off = 0; off < PROBE_MEM_BYTES; off += PROBE_PAGE) {
        mem[off] = 0x6Du;
    }
    probe_write(PROBE_TAG " mem touched\n");
}

/* The pattern loaded into the vector registers, and what they held after the
 * fault. 16 bytes per register. */
static uint8_t g_fp_pattern[PROBE_FP_VREGS * 16u] __attribute__((aligned(16)));
static uint8_t g_fp_seen[PROBE_FP_VREGS * 16u] __attribute__((aligned(16)));

#if defined(__aarch64__)
/* RMode round-towards-zero (FPCR bits 23:22, ARM ARM C5.2.8). */
#define PROBE_FPCR_SET 0x00C00000ull

/* Loads the pattern and FPCR, stores one byte to `page`, and reads both back,
 * with no compiler-generated code in between; leaves FPCR at 0, the reset
 * value the rest of the probe runs with. */
static void probe_fp_touch(volatile uint8_t* page, uint64_t* control) {
    __asm__ volatile("msr fpcr, %[fpcr]\n"
                     "ldp q0, q1, [%[pat], #0]\n"
                     "ldp q2, q3, [%[pat], #32]\n"
                     "ldp q4, q5, [%[pat], #64]\n"
                     "ldp q6, q7, [%[pat], #96]\n"
                     "ldp q8, q9, [%[pat], #128]\n"
                     "ldp q10, q11, [%[pat], #160]\n"
                     "ldp q12, q13, [%[pat], #192]\n"
                     "ldp q14, q15, [%[pat], #224]\n"
                     "ldp q16, q17, [%[pat], #256]\n"
                     "ldp q18, q19, [%[pat], #288]\n"
                     "ldp q20, q21, [%[pat], #320]\n"
                     "ldp q22, q23, [%[pat], #352]\n"
                     "ldp q24, q25, [%[pat], #384]\n"
                     "ldp q26, q27, [%[pat], #416]\n"
                     "ldp q28, q29, [%[pat], #448]\n"
                     "ldp q30, q31, [%[pat], #480]\n"
                     "strb %w[byte], [%[page]]\n"
                     "stp q0, q1, [%[out], #0]\n"
                     "stp q2, q3, [%[out], #32]\n"
                     "stp q4, q5, [%[out], #64]\n"
                     "stp q6, q7, [%[out], #96]\n"
                     "stp q8, q9, [%[out], #128]\n"
                     "stp q10, q11, [%[out], #160]\n"
                     "stp q12, q13, [%[out], #192]\n"
                     "stp q14, q15, [%[out], #224]\n"
                     "stp q16, q17, [%[out], #256]\n"
                     "stp q18, q19, [%[out], #288]\n"
                     "stp q20, q21, [%[out], #320]\n"
                     "stp q22, q23, [%[out], #352]\n"
                     "stp q24, q25, [%[out], #384]\n"
                     "stp q26, q27, [%[out], #416]\n"
                     "stp q28, q29, [%[out], #448]\n"
                     "stp q30, q31, [%[out], #480]\n"
                     "mrs %[c0], fpcr\n"
                     "msr fpcr, xzr\n"
                     : [c0] "=&r"(control[0])
                     : [fpcr] "r"(PROBE_FPCR_SET),
                       [pat] "r"(g_fp_pattern),
                       [out] "r"(g_fp_seen),
                       [page] "r"(page),
                       [byte] "r"(0x5Au)
                     : "memory",
                       "v0",
                       "v1",
                       "v2",
                       "v3",
                       "v4",
                       "v5",
                       "v6",
                       "v7",
                       "v8",
                       "v9",
                       "v10",
                       "v11",
                       "v12",
                       "v13",
                       "v14",
                       "v15",
                       "v16",
                       "v17",
                       "v18",
                       "v19",
                       "v20",
                       "v21",
                       "v22",
                       "v23",
                       "v24",
                       "v25",
                       "v26",
                       "v27",
                       "v28",
                       "v29",
                       "v30",
                       "v31");
}

static void probe_fp_expected(uint64_t* control) {
    control[0] = PROBE_FPCR_SET;
}
#else
/* MXCSR with every exception masked and round-towards-zero (bits 14:13), and
 * the x87 control word with every exception masked, double precision and
 * round-towards-zero (bits 11:10) (Intel SDM Vol. 1, 10.2.3 and 8.1.5). The
 * reset values are 0x1F80 and 0x037F. */
#define PROBE_MXCSR_SET 0x7F80u
#define PROBE_FCW_SET 0x0E7Fu
#define PROBE_MXCSR_RESET 0x1F80u
#define PROBE_FCW_RESET 0x037Fu

/* The vector registers loaded from %[pat] and stored to %[out], 16 bytes each. */
#define PROBE_X86_LOAD_XMM                                                                         \
    "movdqa 0(%[pat]), %%xmm0\n"                                                                   \
    "movdqa 16(%[pat]), %%xmm1\n"                                                                  \
    "movdqa 32(%[pat]), %%xmm2\n"                                                                  \
    "movdqa 48(%[pat]), %%xmm3\n"                                                                  \
    "movdqa 64(%[pat]), %%xmm4\n"                                                                  \
    "movdqa 80(%[pat]), %%xmm5\n"                                                                  \
    "movdqa 96(%[pat]), %%xmm6\n"                                                                  \
    "movdqa 112(%[pat]), %%xmm7\n"                                                                 \
    "movdqa 128(%[pat]), %%xmm8\n"                                                                 \
    "movdqa 144(%[pat]), %%xmm9\n"                                                                 \
    "movdqa 160(%[pat]), %%xmm10\n"                                                                \
    "movdqa 176(%[pat]), %%xmm11\n"                                                                \
    "movdqa 192(%[pat]), %%xmm12\n"                                                                \
    "movdqa 208(%[pat]), %%xmm13\n"                                                                \
    "movdqa 224(%[pat]), %%xmm14\n"                                                                \
    "movdqa 240(%[pat]), %%xmm15\n"
#define PROBE_X86_STORE_XMM                                                                        \
    "movdqa %%xmm0, 0(%[out])\n"                                                                   \
    "movdqa %%xmm1, 16(%[out])\n"                                                                  \
    "movdqa %%xmm2, 32(%[out])\n"                                                                  \
    "movdqa %%xmm3, 48(%[out])\n"                                                                  \
    "movdqa %%xmm4, 64(%[out])\n"                                                                  \
    "movdqa %%xmm5, 80(%[out])\n"                                                                  \
    "movdqa %%xmm6, 96(%[out])\n"                                                                  \
    "movdqa %%xmm7, 112(%[out])\n"                                                                 \
    "movdqa %%xmm8, 128(%[out])\n"                                                                 \
    "movdqa %%xmm9, 144(%[out])\n"                                                                 \
    "movdqa %%xmm10, 160(%[out])\n"                                                                \
    "movdqa %%xmm11, 176(%[out])\n"                                                                \
    "movdqa %%xmm12, 192(%[out])\n"                                                                \
    "movdqa %%xmm13, 208(%[out])\n"                                                                \
    "movdqa %%xmm14, 224(%[out])\n"                                                                \
    "movdqa %%xmm15, 240(%[out])\n"
#define PROBE_X86_XMM_CLOBBERS                                                                     \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",       \
        "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"

/* Loads the pattern, MXCSR and the x87 control word, stores one byte to
 * `page`, and reads all three back, with no compiler-generated code in
 * between; leaves both control registers at their reset values. */
static void probe_fp_touch(volatile uint8_t* page, uint64_t* control) {
    uint32_t mxcsr_set = PROBE_MXCSR_SET;
    uint16_t fcw_set = PROBE_FCW_SET;
    uint32_t mxcsr_reset = PROBE_MXCSR_RESET;
    uint16_t fcw_reset = PROBE_FCW_RESET;
    uint32_t mxcsr_seen = 0;
    uint16_t fcw_seen = 0;
    __asm__ volatile("ldmxcsr %[mxs]\n"
                     "fldcw %[fcs]\n" PROBE_X86_LOAD_XMM
                     "movb $0x5A, (%[page])\n" PROBE_X86_STORE_XMM "stmxcsr %[mxo]\n"
                     "fnstcw %[fco]\n"
                     "ldmxcsr %[mxr]\n"
                     "fldcw %[fcr]\n"
                     : [mxo] "=m"(mxcsr_seen), [fco] "=m"(fcw_seen)
                     : [mxs] "m"(mxcsr_set),
                       [fcs] "m"(fcw_set),
                       [mxr] "m"(mxcsr_reset),
                       [fcr] "m"(fcw_reset),
                       [pat] "r"(g_fp_pattern),
                       [out] "r"(g_fp_seen),
                       [page] "r"(page)
                     : "memory", PROBE_X86_XMM_CLOBBERS);
    control[0] = mxcsr_seen;
    control[1] = fcw_seen;
}

/* As probe_fp_touch, with an int-0x80 xfer_buffer_acquire of one page in
 * place of the store: a system call whose kernel C copies with SSE. Returns
 * the call's buffer id (0 when it failed), for the caller to release. */
static uint32_t probe_fp_syscall(uint64_t* control) {
    uint32_t mxcsr_set = PROBE_MXCSR_SET;
    uint16_t fcw_set = PROBE_FCW_SET;
    uint32_t mxcsr_reset = PROBE_MXCSR_RESET;
    uint16_t fcw_reset = PROBE_FCW_RESET;
    uint32_t mxcsr_seen = 0;
    uint16_t fcw_seen = 0;
    uint64_t rax = WASMOS_SYSCALL_XFER_BUFFER_ACQUIRE;
    uint64_t rdx = 0;
    __asm__ volatile("ldmxcsr %[mxs]\n"
                     "fldcw %[fcs]\n" PROBE_X86_LOAD_XMM "int $0x80\n" PROBE_X86_STORE_XMM
                     "stmxcsr %[mxo]\n"
                     "fnstcw %[fco]\n"
                     "ldmxcsr %[mxr]\n"
                     "fldcw %[fcr]\n"
                     : [mxo] "=m"(mxcsr_seen), [fco] "=m"(fcw_seen), "+a"(rax), "+d"(rdx)
                     : [mxs] "m"(mxcsr_set),
                       [fcs] "m"(fcw_set),
                       [mxr] "m"(mxcsr_reset),
                       [fcr] "m"(fcw_reset),
                       [pat] "r"(g_fp_pattern),
                       [out] "r"(g_fp_seen),
                       "D"((uint64_t)ND_BUFFER_KIND_XFER),
                       "S"((uint64_t)PROBE_PAGE),
                       "c"(0ull)
                     : "memory", "r8", "r9", PROBE_X86_XMM_CLOBBERS);
    control[0] = mxcsr_seen;
    control[1] = fcw_seen;
    return (int64_t)rax < 0 ? 0u : (uint32_t)rdx;
}

static void probe_fp_expected(uint64_t* control) {
    control[0] = PROBE_MXCSR_SET;
    control[1] = PROBE_FCW_SET;
}
#endif

/* Fails the probe with `round * 100 + register` for the first register that
 * did not come back as loaded. */
static void probe_fp_check(uint32_t round, const uint64_t* control) {
    uint64_t expected[PROBE_FP_CONTROLS];
    probe_fp_expected(expected);
    for (uint32_t reg = 0; reg < PROBE_FP_VREGS; ++reg) {
        for (uint32_t b = 0; b < 16u; ++b) {
            if (g_fp_seen[reg * 16u + b] != g_fp_pattern[reg * 16u + b]) {
                probe_fail("fp", (int64_t)round * 100 + (int64_t)reg);
            }
        }
    }
    for (uint32_t c = 0; c < PROBE_FP_CONTROLS; ++c) {
        if (control[c] != expected[c]) {
            probe_fail("fp", (int64_t)round * 100 + (int64_t)(PROBE_FP_REG_CONTROL + c));
        }
    }
}

/* The vector and FP control registers of ring-3 code survive a kernel entry
 * that resolves a page fault and returns to it, and on x86_64 a system call. */
static void probe_fp(void) {
    uint64_t control[PROBE_FP_CONTROLS];
    for (uint32_t i = 0; i < PROBE_FP_VREGS * 16u; ++i) {
        g_fp_pattern[i] = (uint8_t)(0xA5u ^ (i * 29u + 7u));
    }
    volatile uint8_t* mem = (volatile uint8_t*)g_api->vm_map(PROBE_FP_PAGES * PROBE_PAGE);
    if (!mem) {
        probe_fail("fp", -1);
    }
    for (uint32_t page = 0; page < PROBE_FP_PAGES; ++page) {
        probe_fp_touch(mem + (uintptr_t)page * PROBE_PAGE, control);
        probe_fp_check(page, control);
    }
#if defined(__x86_64__)
    for (uint32_t call = 0; call < PROBE_FP_CALLS; ++call) {
        uint32_t buffer_id = probe_fp_syscall(control);
        if (buffer_id == 0u) {
            probe_fail("fp", -2);
        }
        (void)g_api->xfer_buffer_release(buffer_id);
        probe_fp_check(PROBE_FP_PAGES + call, control);
    }
#endif
    probe_write(PROBE_TAG " fp ok\n");
}
#endif

static void probe_hold(void) {
    const uint32_t ep = g_api->ipc_create_endpoint();
    probe_write_line_i64(PROBE_TAG " hold pid=", g_api->sched_current_pid());
    g_api->proc_notify_ready();
    for (;;) {
        (void)g_api->ipc_wait(0u, ep, 0u);
    }
}

/* Asks for what only a holder of `mmio.map` gets
 * (docs/architecture/11-ring3-isolation-and-separation.md, "Native System
 * Calls"; #762): the framebuffer geometry, the framebuffer controller role for
 * an endpoint of its own, and the framebuffer object, which is released again
 * when it is given. The probe holds no framebuffer object when it registers,
 * so that refusal shows that a caller without the object is not made the
 * controller; the `mmio.map` part of that check is covered by
 * tests/unit/test_syscall_native.c. The geometry and the object are refused
 * for want of `mmio.map` alone. Returns 1 when any of the three was granted. */
static int probe_fb_gate(void) {
    int granted = 0;
    nd_framebuffer_info_t info;
    const int info_rc = g_api->framebuffer_info(&info);
    if (info_rc == 0) {
        probe_write(PROBE_TAG " fb-gate info GRANTED\n");
        granted = 1;
    } else {
        probe_write_line_i64(PROBE_TAG " fb-gate info refused ", info_rc);
    }
    const uint32_t ep = g_api->ipc_create_endpoint();
    if (ep == PROBE_IPC_ENDPOINT_NONE) {
        probe_fail("fb-gate endpoint", (int64_t)ep);
    }
    const int rc = g_api->console_register_fb(0u, ep);
    if (rc == 0) {
        probe_write(PROBE_TAG " fb-gate register GRANTED\n");
        granted = 1;
    } else {
        probe_write_line_i64(PROBE_TAG " fb-gate register refused ", rc);
    }
    uint32_t buffer_id = 0u;
    void* fb = g_api->xfer_buffer_acquire(ND_BUFFER_KIND_FRAMEBUFFER, PROBE_PAGE, &buffer_id);
    if (fb) {
        (void)g_api->xfer_buffer_release(buffer_id);
        probe_write(PROBE_TAG " fb-gate acquire GRANTED\n");
        granted = 1;
    } else {
        probe_write(PROBE_TAG " fb-gate acquire refused\n");
    }
    return granted;
}

/* The first argument of the startup record's NUL-separated list, or "". */
static const char* probe_mode(const char* args, uint32_t len) {
    return len > 0u ? args : "";
}

int initialize(wasmos_driver_api_t* api) {
    static char args[PROBE_ARGS_CAP];
    wasmos_spawn_info_t si;

    g_api = api;
    if (api->spawn_info(&si, args, PROBE_ARGS_CAP) != 0) {
        probe_write(PROBE_TAG " no spawn info\n");
        return 1;
    }
    args[PROBE_ARGS_CAP - 1u] = '\0';
    const char* mode = probe_mode(args, si.args_len);

    if (probe_streq(mode, "fb-gate")) {
        api->proc_exit(probe_fb_gate());
    }
    if (probe_streq(mode, "hold")) {
        probe_hold();
    }
#ifdef PROBE_RING0
    probe_write(PROBE_TAG " usage: fb-gate | hold\n");
    api->proc_exit(2);
    return 2;
#else
    if (probe_streq(mode, "api")) {
        probe_api(&si);
        api->proc_exit(0);
    }
    if (probe_streq(mode, "mem")) {
        probe_mem();
        api->proc_exit(0);
    }
    if (probe_streq(mode, "fp")) {
        probe_fp();
        api->proc_exit(0);
    }
    if (probe_streq(mode, "abi-refuse")) {
        probe_write(PROBE_TAG " abi-refuse\n");
        return -2;
    }
    if (probe_streq(mode, "fault-null")) {
        probe_write(PROBE_TAG " fault-null\n");
        (void)*(volatile uint32_t*)(uintptr_t)0u;
    } else if (probe_streq(mode, "fault-kernel")) {
        probe_write(PROBE_TAG " fault-kernel\n");
        (void)*(volatile uint32_t*)(uintptr_t)PROBE_KERNEL_ADDRESS;
    } else if (probe_streq(mode, "fault-unmapped")) {
        probe_write(PROBE_TAG " fault-unmapped\n");
        *(volatile uint32_t*)(uintptr_t)PROBE_UNMAPPED_ADDRESS = 1u;
    } else {
        probe_write(PROBE_TAG " usage: api | mem | fp | hold | abi-refuse | fb-gate | fault-null | "
                              "fault-kernel | fault-unmapped\n");
        api->proc_exit(2);
    }
    probe_write(PROBE_TAG " survived ");
    probe_write(mode);
    probe_write("\n");
    api->proc_exit(3);
    return 3;
#endif
}
