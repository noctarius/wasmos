/* stubs_syscall_native.h - the layers behind src/kernel/syscall_native.c, for
 * host suites that link the syscall dispatcher (stubs_syscall_native.c).
 *
 * The dispatcher's generated cases call the sys_native_* bodies, so every
 * suite that links syscall.c links syscall_native.c and these stubs. A stub
 * answers what `g_sn` tells it and records what it was called with, so a case
 * can assert which context a body acted for and that a refused call reached
 * no layer.
 *
 * User memory is modelled as host memory: a "user address" is a host pointer,
 * and mm_user_range_permitted / mm_user_read / mm_user_write accept it only
 * inside a range a case registered with sn_user_range_add for the context the
 * body passed. */
#ifndef WASMOS_TEST_STUBS_SYSCALL_NATIVE_H
#define WASMOS_TEST_STUBS_SYSCALL_NATIVE_H

#include <stdint.h>

#include "framebuffer.h"
#include "native_driver.h"

#define SN_USER_RANGES_MAX 8u
#define SN_STUB_PAGES_MAX 16u

typedef struct {
    /* --- user memory */
    struct {
        uint32_t context_id;
        uint64_t base;
        uint64_t size;
        int writable;
    } ranges[SN_USER_RANGES_MAX];
    uint32_t range_count;
    /* When non-zero, mm_user_read and mm_user_write answer this code for a
     * range mm_user_range_permitted accepts: a page that lost its frame
     * between the check and the copy. */
    int32_t user_copy_rc;
    /* When non-zero, mm_user_write answers user_copy_rc only once this many
     * writes have succeeded since sn_reset. */
    unsigned user_write_ok_first;
    unsigned user_reads;
    unsigned user_writes;

    /* --- policy: non-zero bit N allows policy_action_t N */
    uint32_t policy_allowed;
    uint32_t policy_context; /* context of the last policy_authorize */
    unsigned policy_calls;

    /* --- the context the last core/layer call acted for, and how many ran */
    uint32_t core_context;
    unsigned core_calls;
    /* What the next core call answers. */
    int32_t core_rc;
    uint64_t core_virt;
    uint32_t core_id;
    uint32_t core_value;
    uint32_t core_args[4]; /* the scalar arguments of the last core call */

    /* --- console */
    uint32_t ctty;
    char console[512];
    uint32_t console_len;
    const char* serial_input; /* bytes serial_read_char hands out, NUL-ended */
    uint32_t serial_taken;
    const char* early_log;
    uint32_t early_log_len;

    /* --- framebuffer */
    int32_t fb_rc;
    framebuffer_info_t fb_info;
    uint32_t fb_endpoint; /* last process_manager_set_framebuffer_endpoint */
    unsigned fb_endpoint_sets;
    int owns_framebuffer_object; /* native_xfer_buffer_owns_mapped_kind's answer */

    /* --- spawn info */
    native_spawn_info_view_t spawn_view;
    uint32_t spawn_buffer_id; /* the id native_spawn_info_view was given */

    /* --- frames and regions */
    int pfa_fail;
    unsigned pfa_allocs;
    unsigned pfa_frees;
    uint64_t region_base;   /* what mm_user_region_place / reserve store */
    int32_t region_rc;      /* what mm_user_region_place / reserve / remove answer */
    uint64_t region_window; /* the window_base of the last place or reserve */
    uint64_t region_pages;
    int region_owned;
    uint64_t region_removed_base;
    unsigned region_places;
    unsigned region_reserves;
    uint32_t region_flags; /* the flags of the last reserve */
    unsigned region_removes;
    int placed_frames_were_zero; /* the frames handed to place read all-zero */
    unsigned dma_unreserves;
} sn_stub_state_t;

extern sn_stub_state_t g_sn;

/* Zero every knob and record; policy then denies everything. */
void sn_reset(void);

/* Let context_id use [base, base + size), read-only or writable. */
void sn_user_range_add(uint32_t context_id, const void* base, uint64_t size, int writable);

#endif
