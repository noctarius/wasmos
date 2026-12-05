/* kernel_ring3_probe_runtime.c - Ring-3 probe launcher.
 *
 * Loads the two flat probe binaries (ring3_native_probe.bin,
 * ring3_thread_lifecycle_probe.bin) and the twelve inline fault probes below
 * into ring-3 processes. Each spawn follows the same shape: park the process,
 * map its linear region read-write to copy the code in, remap it read-execute,
 * mirror that on the region flags so a later fault is judged against R+X,
 * remap the top stack page user-writable, set the user entry, then unpark.
 *
 * Nothing here checks a probe's outcome: these functions return 0 once the
 * process is running. The verdict for the fault probes is reached by
 * kernel_ring3_fault_runtime.c from their exit statuses. */
#include "kernel_ring3_probe_runtime.h"

#include "klog.h"
#include "memory.h"
#include "paging.h"
#include "process.h"
#include "string.h"

extern const uint8_t _binary_ring3_native_probe_bin_start[];
extern const uint8_t _binary_ring3_native_probe_bin_end[];
extern const uint8_t _binary_ring3_thread_lifecycle_probe_bin_start[];
extern const uint8_t _binary_ring3_thread_lifecycle_probe_bin_end[];

static int map_linear_pages(uint64_t root_table, uint64_t virt_base, uint64_t phys_base,
                            uint32_t size, uint32_t map_flags) {
    if (!root_table || !virt_base || !phys_base || size == 0) {
        return -1;
    }
    uint64_t page_count = (size + 0xFFFULL) / 0x1000ULL;
    for (uint64_t i = 0; i < page_count; ++i) {
        uint64_t v = virt_base + i * 0x1000ULL;
        uint64_t p = phys_base + i * 0x1000ULL;
        (void)paging_unmap_4k_in_root(root_table, v);
        if (paging_map_4k_in_root(root_table, v, p, map_flags) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Load a flat probe image into the linear region. The code goes at the region's
 * base and is mapped read+exec; the rest of the region is zeroed and mapped
 * read+write, never exec, as the probe's static storage -- ring3_native.ld
 * starts .bss on the page after the code, so a probe's statics land there.
 * The region's recorded flags are the union of the two mappings. Returns 0, or
 * -1 when the image does not fit or a mapping fails. */
static int load_probe_image(process_t* proc, mm_context_t* ctx, const mem_region_t* linear,
                            const uint8_t* src, uint32_t code_size) {
    uint32_t code_span = (code_size + 0xFFFu) & ~0xFFFu;
    if (linear->phys_base == 0 || linear->size < code_span) {
        return -1;
    }
    if (map_linear_pages(ctx->root_table,
                         linear->base,
                         linear->phys_base,
                         code_size,
                         MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER) !=
        0) {
        return -1;
    }
    if (mm_copy_to_user(proc->context_id, linear->base, src, code_size) != 0) {
        return -1;
    }
    /* Make the copied code visible to instruction fetch (a no-op on x86_64). */
    paging_sync_instruction_cache(ptr_cast(void, (linear->phys_base | KERNEL_HIGHER_HALF_BASE)),
                                  code_size);
    if (map_linear_pages(ctx->root_table,
                         linear->base,
                         linear->phys_base,
                         code_size,
                         MEM_REGION_FLAG_READ | MEM_REGION_FLAG_EXEC | MEM_REGION_FLAG_USER) != 0) {
        return -1;
    }
    if (linear->size > code_span) {
        uint32_t data_size = (uint32_t)(linear->size - code_span);
        memset(ptr_cast(void, ((linear->phys_base + code_span) | KERNEL_HIGHER_HALF_BASE)),
               0,
               data_size);
        if (map_linear_pages(ctx->root_table,
                             linear->base + code_span,
                             linear->phys_base + code_span,
                             data_size,
                             MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER) !=
            0) {
            return -1;
        }
    }
    list_iter_t it;
    mem_region_t* region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (region->type == MEM_REGION_WASM_LINEAR) {
            region->flags |= MEM_REGION_FLAG_EXEC;
            break;
        }
        region = (mem_region_t*)list_next(&it);
    }
    return 0;
}

static process_run_result_t ring3_probe_bootstrap_entry(process_t* process, void* arg) {
    (void)arg;
    if (process) {
        process_set_exit_status(process, -1);
    }
    return PROCESS_RUN_EXITED;
}

/* Spawns the flat ring3_native_probe.bin as a ring-3 child of parent_pid.
 *
 * The process is created PARKED and only unparked after the code is copied in,
 * the linear region is remapped read-execute (and its region flags updated to
 * match, so a later fault is judged against R+X), the top stack page is made
 * user-writable, and the user entry is set — otherwise it could run the
 * bootstrap entry and exit before that setup lands.
 *
 * *out_pid receives the probe's pid.  Returns 0 once the process is running, and
 * -1 for a NULL out_pid, an empty probe binary, or any failure along that setup
 * chain — a failure leaves the process parked with the bootstrap entry, which
 * exits with status -1 if it is ever unparked.  Nothing here waits for or checks
 * the probe's outcome. */
int kernel_ring3_spawn_native_probe(uint32_t parent_pid, uint32_t* out_pid) {
    process_t* proc = 0;
    mm_context_t* ctx = 0;
    mem_region_t linear = {0};
    mem_region_t stack = {0};
    uint64_t user_rip = 0;
    uint64_t user_rsp = 0;
    const uint8_t* src = _binary_ring3_native_probe_bin_start;
    uint32_t code_size = (uint32_t)((uintptr_t)_binary_ring3_native_probe_bin_end -
                                    (uintptr_t)_binary_ring3_native_probe_bin_start);

    if (!out_pid || !src || code_size == 0) {
        return -1;
    }
    if (process_spawn_as_parked(
            parent_pid, "ring3-native", ring3_probe_bootstrap_entry, 0, out_pid) != 0) {
        return -1;
    }
    proc = process_get(*out_pid);
    if (!proc) {
        return -1;
    }
    ctx = mm_context_get(proc->context_id);
    if (!ctx) {
        return -1;
    }
    if (mm_context_region_for_type(ctx, MEM_REGION_WASM_LINEAR, &linear) != 0 ||
        mm_context_region_for_type(ctx, MEM_REGION_STACK, &stack) != 0) {
        return -1;
    }
    if (linear.phys_base == 0 || linear.size < code_size || stack.base == 0 || stack.size < 16u) {
        return -1;
    }
    if (load_probe_image(proc, ctx, &linear, src, code_size) != 0) {
        return -1;
    }
    /* Map the top stack page user-writable explicitly: the mapping
     * mm_context_alloc_region installed is not guaranteed to survive the
     * low-slot strip process_set_user_entry performs
     * (paging_strip_low_slot_in_root), and the probe's first push would then
     * fault. Every spawn path in this file repeats this step. */
    uint64_t stack_top_page_virt = (stack.base + stack.size - 1u) & ~0xFFFULL;
    uint64_t stack_top_page_phys = (stack.phys_base + stack.size - 1u) & ~0xFFFULL;
    if (map_linear_pages(ctx->root_table,
                         stack_top_page_virt,
                         stack_top_page_phys,
                         0x1000u,
                         MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER) !=
        0) {
        return -1;
    }

    user_rip = linear.base;
    user_rsp = stack.base + stack.size - 16u;
    if (process_set_user_entry(*out_pid, user_rip, user_rsp) != 0) {
        return -1;
    }
    /* Unpark only after full ring-3 setup is complete so the process cannot run
     * ring3_probe_bootstrap_entry and exit before that setup lands. */
    process_unpark_pid(*out_pid);
    klog_printf("[kernel] ring3 native pid=%016llx\n", (unsigned long long)*out_pid);
    return 0;
}

/* As kernel_ring3_spawn_native_probe, but loads ring3_thread_lifecycle_probe.bin
 * — the probe that exercises the spawn/join/detach orderings from ring 3.  Same
 * parked-until-ready sequence, same 0-once-running / -1-on-any-setup-failure
 * convention, and the same absence of any outcome check. */
int kernel_ring3_spawn_thread_lifecycle_probe(uint32_t parent_pid, uint32_t* out_pid) {
    process_t* proc = 0;
    mm_context_t* ctx = 0;
    mem_region_t linear = {0};
    mem_region_t stack = {0};
    uint64_t user_rip = 0;
    uint64_t user_rsp = 0;
    const uint8_t* src = _binary_ring3_thread_lifecycle_probe_bin_start;
    uint32_t code_size = (uint32_t)((uintptr_t)_binary_ring3_thread_lifecycle_probe_bin_end -
                                    (uintptr_t)_binary_ring3_thread_lifecycle_probe_bin_start);

    if (!out_pid || !src || code_size == 0) {
        return -1;
    }
    if (process_spawn_as_parked(
            parent_pid, "ring3-threading", ring3_probe_bootstrap_entry, 0, out_pid) != 0) {
        return -1;
    }
    proc = process_get(*out_pid);
    if (!proc) {
        return -1;
    }
    ctx = mm_context_get(proc->context_id);
    if (!ctx) {
        return -1;
    }
    if (mm_context_region_for_type(ctx, MEM_REGION_WASM_LINEAR, &linear) != 0 ||
        mm_context_region_for_type(ctx, MEM_REGION_STACK, &stack) != 0) {
        return -1;
    }
    if (linear.phys_base == 0 || linear.size < code_size || stack.base == 0 || stack.size < 16u) {
        return -1;
    }
    if (load_probe_image(proc, ctx, &linear, src, code_size) != 0) {
        return -1;
    }

    uint64_t stack_top_page_virt = (stack.base + stack.size - 1u) & ~0xFFFULL;
    uint64_t stack_top_page_phys = (stack.phys_base + stack.size - 1u) & ~0xFFFULL;
    if (map_linear_pages(ctx->root_table,
                         stack_top_page_virt,
                         stack_top_page_phys,
                         0x1000u,
                         MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER) !=
        0) {
        return -1;
    }

    user_rip = linear.base;
    user_rsp = stack.base + stack.size - 16u;
    if (process_set_user_entry(*out_pid, user_rip, user_rsp) != 0) {
        return -1;
    }
    process_unpark_pid(*out_pid);
    klog_printf("[kernel] ring3 threading pid=%016llx\n", (unsigned long long)*out_pid);
    return 0;
}

static int spawn_ring3_fault_probe_named(uint32_t parent_pid, const char* name, const uint8_t* code,
                                         uint32_t code_size, uint32_t* out_pid) {
    process_t* proc = 0;
    mm_context_t* ctx = 0;
    mem_region_t linear = {0};
    mem_region_t stack = {0};
    uint64_t stack_top_page_virt = 0;
    uint64_t stack_top_page_phys = 0;
    uint64_t user_rip = 0;
    uint64_t user_rsp = 0;
    if (!out_pid || !name || !code || code_size == 0) {
        return -1;
    }
    if (process_spawn_as_parked(parent_pid, name, ring3_probe_bootstrap_entry, 0, out_pid) != 0) {
        return -1;
    }
    proc = process_get(*out_pid);
    if (!proc) {
        goto discard;
    }
    ctx = mm_context_get(proc->context_id);
    if (!ctx) {
        goto discard;
    }
    if (mm_context_region_for_type(ctx, MEM_REGION_WASM_LINEAR, &linear) != 0 ||
        mm_context_region_for_type(ctx, MEM_REGION_STACK, &stack) != 0) {
        goto discard;
    }
    if (linear.phys_base == 0 || linear.size < code_size || stack.base == 0 || stack.size < 16u) {
        goto discard;
    }
    if (map_linear_pages(ctx->root_table,
                         linear.base,
                         linear.phys_base,
                         code_size,
                         MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER) !=
        0) {
        goto discard;
    }
    if (mm_copy_to_user(proc->context_id, linear.base, code, code_size) != 0) {
        goto discard;
    }
    /* Make the copied code visible to instruction fetch (a no-op on x86_64). */
    paging_sync_instruction_cache(ptr_cast(void, (linear.phys_base | KERNEL_HIGHER_HALF_BASE)),
                                  code_size);
    if (map_linear_pages(ctx->root_table,
                         linear.base,
                         linear.phys_base,
                         code_size,
                         MEM_REGION_FLAG_READ | MEM_REGION_FLAG_EXEC | MEM_REGION_FLAG_USER) != 0) {
        goto discard;
    }
    stack_top_page_virt = (stack.base + stack.size - 1u) & ~0xFFFULL;
    stack_top_page_phys = (stack.phys_base + stack.size - 1u) & ~0xFFFULL;
    if (map_linear_pages(ctx->root_table,
                         stack_top_page_virt,
                         stack_top_page_phys,
                         0x1000u,
                         MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER) !=
        0) {
        goto discard;
    }
    list_iter_t it;
    mem_region_t* region = (mem_region_t*)list_first(&ctx->regions, &it);
    while (region) {
        if (region->type == MEM_REGION_WASM_LINEAR) {
            region->flags |= MEM_REGION_FLAG_EXEC;
            region->flags &= ~MEM_REGION_FLAG_WRITE;
            break;
        }
        region = (mem_region_t*)list_next(&it);
    }
    user_rip = linear.base;
    user_rsp = stack.base + stack.size - 16u;
    if (process_set_user_entry(*out_pid, user_rip, user_rsp) != 0) {
        goto discard;
    }
    process_unpark_pid(*out_pid);
    klog_printf("[kernel] %s pid=%016llx\n", name, (unsigned long long)*out_pid);
    return 0;

discard:
    /* The child is parked and has never run. Killing it with auto-reap set
     * frees its slot and address space at once, so a failed probe leaves no
     * process behind for the rest of the boot. */
    (void)process_set_auto_reap(*out_pid, 1);
    (void)process_kill(*out_pid, -1);
    return -1;
}

#if defined(WASMOS_ARCH_AARCH64)
/* The A64 fault probes (arch/aarch64/ring3_probes_aarch64.S), each spawned
 * under the name of the x86_64 probe whose role it takes, so the fault-policy
 * process and the reason markers judge both architectures alike. */
#define RING3_A64_PROBE(blob)                                                                      \
    extern const uint8_t ring3_fault_a64_##blob##_start[];                                         \
    extern const uint8_t ring3_fault_a64_##blob##_end[]
RING3_A64_PROBE(read);
RING3_A64_PROBE(write);
RING3_A64_PROBE(exec);
RING3_A64_PROBE(udf);
RING3_A64_PROBE(daif);
RING3_A64_PROBE(brk);
RING3_A64_PROBE(pcalign);

static int spawn_a64_fault_probe(uint32_t parent_pid, const char* name, const uint8_t* start,
                                 const uint8_t* end, uint32_t* out_pid) {
    return spawn_ring3_fault_probe_named(parent_pid, name, start, (uint32_t)(end - start), out_pid);
}
#endif

/* The twelve fault probes below share one shape. Each blob opens with
 * `mov eax, WASMOS_SYSCALL_GETPID; int 0x80`, so a probe that never reaches
 * ring 3 is distinguishable from one that reached it and faulted as intended;
 * then comes the single instruction sequence that raises the vector named in
 * the function (#PF read/write/exec, #UD, #GP, #DE, #DB, #BP, #OF, #NM, #SS,
 * #AC); and each ends in `EB FE`, a self-jump that is reached only if the fault
 * fails to arrive -- the process then spins instead of running off into
 * whatever follows, and the policy runtime never sees an exit status.
 *
 * They share one signature too: the probe is spawned as a child of parent_pid,
 * *out_pid receives its pid, and the return is 0 once the process is unparked
 * and running, -1 for a NULL out_pid or any failure during spawn, region lookup,
 * code copy or mapping.  A 0 says the probe STARTED, never that it produced the
 * fault it is named for. */
int kernel_ring3_spawn_fault_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    return spawn_a64_fault_probe(
        parent_pid, "ring3-fault", ring3_fault_a64_read_start, ring3_fault_a64_read_end, out_pid);
#else
    static const uint8_t code[] = {0xB8,
                                   0x01,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0xCD,
                                   0x80,
                                   0x48,
                                   0x8B,
                                   0x04,
                                   0x25,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0xEB,
                                   0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_write_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    return spawn_a64_fault_probe(parent_pid,
                                 "ring3-fault-write",
                                 ring3_fault_a64_write_start,
                                 ring3_fault_a64_write_end,
                                 out_pid);
#else
    static const uint8_t code[] = {0xB8,
                                   0x01,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0xCD,
                                   0x80,
                                   0xC7,
                                   0x05,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0x34,
                                   0x12,
                                   0x00,
                                   0x00,
                                   0xEB,
                                   0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-write", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_exec_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    return spawn_a64_fault_probe(parent_pid,
                                 "ring3-fault-exec",
                                 ring3_fault_a64_exec_start,
                                 ring3_fault_a64_exec_end,
                                 out_pid);
#else
    static const uint8_t code[] = {0xB8,
                                   0x01,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0xCD,
                                   0x80,
                                   0x50,
                                   0x48,
                                   0x8D,
                                   0x44,
                                   0x24,
                                   0x00,
                                   0xFF,
                                   0xE0,
                                   0xEB,
                                   0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-exec", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_ud_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    return spawn_a64_fault_probe(
        parent_pid, "ring3-fault-ud", ring3_fault_a64_udf_start, ring3_fault_a64_udf_end, out_pid);
#else
    static const uint8_t code[] = {
        0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0x0F, 0x0B, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-ud", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_gp_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    return spawn_a64_fault_probe(parent_pid,
                                 "ring3-fault-gp",
                                 ring3_fault_a64_daif_start,
                                 ring3_fault_a64_daif_end,
                                 out_pid);
#else
    static const uint8_t code[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0xFA, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-gp", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_de_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    /* No aarch64 counterpart: an integer divide by zero does not trap on aarch64. */
    (void)parent_pid;
    (void)out_pid;
    return -1;
#else
    static const uint8_t code[] = {
        0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0x31, 0xD2, 0x31, 0xC0, 0xF7, 0xF2, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-de", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_db_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    /* No aarch64 counterpart: a debug exception needs debug state no probe sets up. */
    (void)parent_pid;
    (void)out_pid;
    return -1;
#else
    static const uint8_t code[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0xF1, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-db", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_bp_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    return spawn_a64_fault_probe(
        parent_pid, "ring3-fault-bp", ring3_fault_a64_brk_start, ring3_fault_a64_brk_end, out_pid);
#else
    static const uint8_t code[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0xCC, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-bp", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_of_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    /* No aarch64 counterpart: integer overflow does not trap on aarch64. */
    (void)parent_pid;
    (void)out_pid;
    return -1;
#else
    static const uint8_t code[] = {
        0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0xCD, 0x04, 0x0F, 0x0B, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-of", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_nm_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    /* No aarch64 counterpart: FP/SIMD is enabled at EL0, so its use does not trap. */
    (void)parent_pid;
    (void)out_pid;
    return -1;
#else
    static const uint8_t code[] = {
        0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0xD9, 0xE8, 0x0F, 0x0B, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-nm", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_ss_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    /* No aarch64 counterpart: SCTLR_EL1.SA0 is clear, so a misaligned SP does not fault at EL0. */
    (void)parent_pid;
    (void)out_pid;
    return -1;
#else
    static const uint8_t code[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0x48,
                                   0xBC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
                                   0x00, 0x50, 0x0F, 0x0B, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-ss", code, (uint32_t)sizeof(code), out_pid);
#endif
}

int kernel_ring3_spawn_fault_ac_probe(uint32_t parent_pid, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    return spawn_a64_fault_probe(parent_pid,
                                 "ring3-fault-ac",
                                 ring3_fault_a64_pcalign_start,
                                 ring3_fault_a64_pcalign_end,
                                 out_pid);
#else
    static const uint8_t code[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xCD, 0x80, 0x9C, 0x58, 0x48,
                                   0x0D, 0x00, 0x00, 0x04, 0x00, 0x50, 0x9D, 0x48, 0x8D, 0x44,
                                   0x24, 0x01, 0x8B, 0x00, 0x0F, 0x0B, 0xEB, 0xFE};
    return spawn_ring3_fault_probe_named(
        parent_pid, "ring3-fault-ac", code, (uint32_t)sizeof(code), out_pid);
#endif
}

/* A64 payloads, one instruction word each (little-endian, as the CPU fetches
 * them), every one followed by `b .` so a probe the kernel fails to stop spins
 * at EL0 instead of running off its page:
 *   udf   udf #0                             EC 0x00
 *   brk   brk #0                             EC 0x3C
 *   pc    adr x0, .+2 ; br x0                EC 0x22 on the misaligned fetch
 * An unaligned exclusive load is not among them: neither QEMU's TCG nor HVF on
 * Apple Silicon raises the alignment fault for one, so it is not a class a
 * probe can provoke deterministically. */
int kernel_ring3_spawn_el0_fault_probe(uint32_t parent_pid, const char* cls, uint32_t* out_pid) {
#if defined(WASMOS_ARCH_AARCH64)
    static const uint32_t udf[] = {0x00000000u, 0x14000000u};
    static const uint32_t brk[] = {0xD4200000u, 0x14000000u};
    static const uint32_t pc[] = {0x50000000u, 0xD61F0000u, 0x14000000u};
    const uint32_t* code = 0;
    uint32_t size = 0;
    const char* name = 0;
    if (!cls) {
        return -1;
    }
    if (strcmp(cls, "udf") == 0) {
        code = udf, size = sizeof(udf), name = "el0-fault-udf";
    } else if (strcmp(cls, "brk") == 0) {
        code = brk, size = sizeof(brk), name = "el0-fault-brk";
    } else if (strcmp(cls, "pc") == 0) {
        code = pc, size = sizeof(pc), name = "el0-fault-pc";
    } else {
        return -1;
    }
    return spawn_ring3_fault_probe_named(parent_pid, name, (const uint8_t*)code, size, out_pid);
#else
    (void)parent_pid;
    (void)cls;
    (void)out_pid;
    return -1;
#endif
}
