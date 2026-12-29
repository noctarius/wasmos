/* warp_ring3.h - Ring-3 (user-mode) execution model for WARP WASM modules.
 *
 * Places JIT code and linear memory in separate user-space VA ranges to
 * prevent commitVirtualMemory from zeroing JIT pages (the aliasing crash).
 *
 * VA layout (USER_VA_MIN = 0x8000000000):
 *   WARP_R3_JIT_BASE       = 0x008000000000  JIT code,     R-X, up to 512 MiB
 *   WARP_R3_LINMEM_BASE    = 0x00A000000000  linear memory, RW-, up to 2 GiB
 *   WARP_R3_HC_TRAMPOLINE  = 0x00A080000000  HC stub page,  R-X, 1 × 4 KiB
 *   WARP_R3_RET_TRAMPOLINE = 0x00A080001000  ret stub page, R-X, 1 × 4 KiB
 *   WARP_R3_MEMHELPER_TRAMPOLINE = RET page + 0x10, R-X, 1 stub
 *   WARP_R3_ENTRY_TRAMPOLINE = RET page + 0x20, R-X, 1 stub
 *   WARP_R3_STACK_BASE     = 0x00A080002000  user stack,    RW-, 256 KiB
 *   WARP_R3_FIBER_BASE     = 0x00A100000000  fiber stacks of native-backed
 *                            libraries, RW-, 32 x 32 MiB
 *   WARP_R3_STUBS_BASE     = 0x00B000000000  cross-instance call stubs, R-X
 *   WARP_R3_TABLE_BASE     = 0x00B800000000  link-set funcref table, R--
 *   WARP_R3_MEMBER_BASE    = 0x00C000000000  link-set library k (1..32): JIT
 *                            at MEMBER_BASE + (k-1) * MEMBER_STRIDE, the
 *                            native payload of a native-backed library at
 *                            that + MEMBER_NATIVE_OFFSET, linear memory at
 *                            that + MEMBER_LINMEM_OFFSET
 *
 * The main module of a dylink.0 link set (docs/architecture/41-dynamic-
 * libraries.md, "WARP: One Instance per Module") uses the JIT and linear-memory
 * bases a single module uses; each library instance has a member window of its
 * own, and its linear-memory window maps the same frames as the main module's.
 *
 * Physical zone floors (keep commitVirtualMemory's zero-fill off the low buffer
 * zone and JIT pages):
 *   linmem: pfa_alloc_pages_above(WASMOS_BUFFER_PHYS_LIMIT = 64 MiB)
 *   JIT:    pfa_alloc_pages_above(WARP_JIT_PHYS_MIN       = 256 MiB)
 * The kernel reaches these frames through the physmap (physmap.h), so neither
 * zone has a ceiling.
 */
#ifndef WASMOS_WARP_RING3_H
#define WASMOS_WARP_RING3_H

#include <stdint.h>
#include "syscall.h"

/* User-mode base address: the user slot of every address space, on every
 * architecture (cpu_x86_64.c and arch/aarch64/vm_layout.h use the same slot). */
#define USER_VA_MIN 0x0000008000000000ULL

/* VA regions. */
#define WARP_R3_JIT_BASE (USER_VA_MIN)
#define WARP_R3_LINMEM_BASE (USER_VA_MIN + 0x2000000000ULL)
#define WARP_R3_HC_TRAMPOLINE (WARP_R3_LINMEM_BASE + 0x80000000ULL)
#define WARP_R3_RET_TRAMPOLINE (WARP_R3_HC_TRAMPOLINE + 0x1000ULL)
#define WARP_R3_MEMHELPER_TRAMPOLINE (WARP_R3_RET_TRAMPOLINE + 0x10ULL)
#define WARP_R3_ENTRY_TRAMPOLINE (WARP_R3_RET_TRAMPOLINE + 0x20ULL)
#define WARP_R3_STACK_BASE (WARP_R3_RET_TRAMPOLINE + 0x1000ULL)
#define WARP_R3_STACK_SIZE (256ULL * 1024ULL)
#define WARP_R3_STACK_PAGES (WARP_R3_STACK_SIZE / 4096ULL)
#define WARP_R3_STACK_TOP (WARP_R3_STACK_BASE + WARP_R3_STACK_SIZE)

/* Fiber stacks of the native-backed libraries of a link set
 * (docs/architecture/41-dynamic-libraries.md; wasmos_native_lib.h): library k
 * (1..WARP_R3_MEMBER_MAX) owns WARP_R3_FIBER_STRIDE bytes from
 * WARP_R3_FIBER_MEMBER_BASE(k), which holds WASMOS_NLIB_MAX_FIBERS stacks of
 * WASMOS_NLIB_MAX_FIBER_STACK bytes, each below one page that is never mapped.
 * The region lies between the ring-3 stack and the call stubs. */
#define WARP_R3_FIBER_BASE (USER_VA_MIN + 0x2100000000ULL)
#define WARP_R3_FIBER_STRIDE 0x2000000ULL
#define WARP_R3_FIBER_MEMBER_BASE(k)                                                               \
    (WARP_R3_FIBER_BASE + ((uint64_t)(k) - 1u) * WARP_R3_FIBER_STRIDE)

/* Cross-instance call stubs of a link set (arch_warp_r3_write_call_stub) and
 * the stubs of its native imports (arch_warp_r3_write_native_stub), one
 * WARP_R3_CALL_STUB_BYTES apart, in pages mapped R-X. */
#define WARP_R3_STUBS_BASE (USER_VA_MIN + 0x3000000000ULL)
#define WARP_R3_STUBS_LIMIT (USER_VA_MIN + 0x3800000000ULL)

/* The funcref table of a link set (LinkSetTable in WARP's basedataoffsets.hpp),
 * in pages mapped R-- to ring 3: the u32 entry count at TABLE_ENTRIES - 8,
 * entry 0 at TABLE_ENTRIES, 32 bytes per entry, up to TABLE_LIMIT. */
#define WARP_R3_TABLE_BASE (USER_VA_MIN + 0x3800000000ULL)
#define WARP_R3_TABLE_ENTRIES (WARP_R3_TABLE_BASE + 32ULL)
#define WARP_R3_TABLE_ENTRY_BYTES 32u
#define WARP_R3_TABLE_LIMIT (USER_VA_MIN + 0x4000000000ULL)

/* Member windows of link-set library instances: 8 GiB each, the JIT code at the
 * window's base (up to MEMBER_NATIVE_OFFSET, 2 GiB), the image of a
 * native-backed library's native payload from MEMBER_NATIVE_OFFSET (up to
 * WASMOS_NLIB_MAX_IMAGE, 1 GiB) and the linear-memory window, basedata below
 * it, from MEMBER_LINMEM_OFFSET (up to 4 GiB, which a 2 GiB linear-memory slot
 * and its basedata fit). They fill the rest of the user slot. */
#define WARP_R3_MEMBER_BASE (USER_VA_MIN + 0x4000000000ULL)
#define WARP_R3_MEMBER_STRIDE 0x200000000ULL
#define WARP_R3_MEMBER_LINMEM_OFFSET 0x100000000ULL
#define WARP_R3_MEMBER_MAX 32u
#define WARP_R3_MEMBER_JIT_BASE(k)                                                                 \
    (WARP_R3_MEMBER_BASE + ((uint64_t)(k) - 1u) * WARP_R3_MEMBER_STRIDE)
#define WARP_R3_MEMBER_LINMEM_BASE(k) (WARP_R3_MEMBER_JIT_BASE(k) + WARP_R3_MEMBER_LINMEM_OFFSET)
#define WARP_R3_MEMBER_NATIVE_OFFSET 0x80000000ULL
#define WARP_R3_MEMBER_NATIVE_BASE(k) (WARP_R3_MEMBER_JIT_BASE(k) + WARP_R3_MEMBER_NATIVE_OFFSET)

/* The call frame at the bottom of the ring-3 stack, as byte offsets from
 * WARP_R3_STACK_BASE (warp_r3_call_export fills it through the kernel alias).
 * The entry stub (arch_warp_r3_write_return_page) jumps through ENTRY_TARGET and
 * records the user stack pointer in ENTRY_SP. */
#define WARP_R3_FRAME_SER_ARGS 8u
#define WARP_R3_FRAME_TRAP_CODE 40u
#define WARP_R3_FRAME_RESULTS 48u
#define WARP_R3_FRAME_ENTRY_TARGET 56u
#define WARP_R3_FRAME_ENTRY_SP 64u
/* The linear-memory proxy of link-set library instance k (1..WARP_R3_MEMBER_MAX)
 * is at WARP_R3_FRAME_MEMBER_PROXIES + 8 * (k - 1); the main module's is at +0
 * (warp_r3_patch_basedata). A link set's stack fence sits above them, at
 * WARP_R3_LINK_SET_FENCE. */
#define WARP_R3_FRAME_MEMBER_PROXIES 128u
#define WARP_R3_LINK_SET_FENCE 4096u

/* Syscall IDs. WASMOS_SYSCALL_WARP_RETURN is defined in syscall.h enum.
 * A ring-3 host call arrives as a syscall with number WARP_HC_SYSCALL_BASE + N, where N
 * is the host call's position in abi/hostcalls.yaml.  The base sits above the ordinary
 * syscall numbers so the two namespaces cannot collide.  WARP_HC_MAX bounds both the
 * accepted N and the number of stubs written into the trampoline page, which must hold
 * WARP_HC_MAX stubs of WARP_R3_HC_STUB_BYTES each; arch/warp_ring3_arch.h asserts it. */
#define WARP_HC_SYSCALL_BASE 0x100U
#define WARP_HC_MAX 256U

/* Physical zone floor for JIT allocations (separate from linmem zone).  Above the 64 MiB
 * low buffer zone and above where linear memory is taken, so WARP's linear-memory zero-fill
 * through the physmap cannot land on a JIT page. */
#define WARP_JIT_PHYS_MIN (256ULL * 1024ULL * 1024ULL)

/* Ordered hostcall IDs — generated from abi/hostcalls.yaml
 * (scripts/gen_abi_hostcalls.py); position == ring-3 syscall id. */
#include "wasmos_hostcall_ids.h"

/* A host call past WARP_HC_MAX would have no stub and be refused by the dispatch:
 * its call would jump into the zeroed rest of the trampoline page. */
#ifdef __cplusplus
static_assert(HC_COUNT <= WARP_HC_MAX, "abi/hostcalls.yaml has outgrown WARP_HC_MAX");
#else
_Static_assert(HC_COUNT <= WARP_HC_MAX, "abi/hostcalls.yaml has outgrown WARP_HC_MAX");
#endif

/* ring3_trampolines.c
 *
 * Ring-3 execution state is per-process (stored on the wasm_driver: r3_user_root,
 * r3_stack_phys) and per-thread (warp_r3_old_cr3 / _active / _jbuf on thread_t).
 * setup/teardown therefore take the root and stack as parameters rather than a
 * global singleton — a global was racy under SMP, where a concurrent
 * spawn/teardown could destroy a different, live process's address space. */
/* Build one guest's ring-3 address space: a fresh user root inheriting the kernel higher
 * half, the host-call trampoline page, the return/memory-helper/entry trampoline page,
 * and the WARP_R3_STACK_PAGES user stack.  Writes the root's physical address and the
 * stack's physical base and returns 0; on any failure everything allocated so far is
 * released, -1 is returned, and the outputs are left untouched.  The JIT code and the
 * linear memory are NOT mapped here, so the returned root is not yet runnable.  The
 * caller owns both outputs and releases them with warp_r3_teardown. */
int warp_r3_setup(uint64_t* out_user_root, uint64_t* out_stack_phys);

/* Release what warp_r3_setup produced: free the two trampoline pages and the stack
 * frames, and destroy the user address space.  A zero root or stack is skipped, so a partially
 * built pair is safe to pass.  The caller must ensure no CPU still has `user_root` loaded in
 * CR3. */
void warp_r3_teardown(uint64_t user_root, uint64_t stack_phys);

/* The linear-memory length a ring-3 guest's extension request asks WARP for
 * (warp_r3_memory_helper): the length its access needs, rounded up to the
 * 4 KiB page. WARP extends the instance's usable length to exactly the length
 * asked (ActiveMemoryManager::ensureLinearSize), and every access past it is
 * one more request -- a trap out of the guest -- so asking for the bytes alone
 * makes a module that writes fresh memory sequentially trap every few bytes;
 * the kernel commits whole pages anyway (warp_linmem_grow). A length within
 * the memory stays within it after rounding, since a wasm memory is a whole
 * number of 64 KiB pages, and a length past the memory stays past it, so the
 * request is refused exactly when the unrounded one would be. */
static inline uint64_t warp_r3_linmem_request_len(uint64_t min_linmem_len) {
    if (min_linmem_len > UINT64_MAX - 0xFFFull) {
        return min_linmem_len;
    }
    return (min_linmem_len + 0xFFFull) & ~0xFFFull;
}

/* link.cpp (exposed as C for syscall.c).
 * frame is syscall_frame_t* but declared void* to avoid circular include. */
#ifdef __cplusplus
extern "C" {
#endif
/* Service one ring-3 host call.  Called from the syscall handler with hc_id = the
 * syscall number minus WARP_HC_SYSCALL_BASE, i.e. the host call's ordinal in
 * abi/hostcalls.yaml, and `frame` = the syscall_frame_t of that syscall.  Argument i is
 * arch_warp_r3_hostcall_arg(frame, i) (arch/warp_ring3_arch.h).  Returns the host call's
 * 32-bit result for the handler to place in the guest's result register; an unknown
 * hc_id is handled by the generated dispatch table, not here.  Runs on the kernel stack
 * with the guest's page-table root still loaded. */
uint32_t warp_ring3_dispatch(uint32_t hc_id, void* frame);
#ifdef __cplusplus
}
#endif

#endif /* WASMOS_WARP_RING3_H */
