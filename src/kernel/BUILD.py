"""Kernel: kernel.elf, linked twice so the final image embeds its own symbol
table (scripts/gen_kernel_kallsyms.py reads the first link's symbols)."""

import mbedtls_modules
from toolchains import arch

# Per-architecture sources. `head` links first, so the image starts with the
# entry point; `sources` link after the neutral core. An architecture whose
# `core` is False is a bring-up stub: it links its own sources alone.
ARCH = {
    "x86_64": {
        "head": [
            "arch/x86_64/entry.S",
            "arch/x86_64/context_switch.S",
            "arch/x86_64/cpu_isr.S",
            "arch/x86_64/smp_trampoline.S",
        ],
        "sources": [
            "arch/x86_64/cpu_x86_64.c",
            "arch/x86_64/paging.c",
            "arch/x86_64/irq_x86_64.c",
            "arch/x86_64/msi_x86_64.c",
            "arch/x86_64/lapic.c",
            "arch/x86_64/ioapic.c",
            "arch/x86_64/smp.c",
            "arch/x86_64/platform_x86_64.c",
            "arch/x86_64/pci_cfg_x86_64.c",
            "arch/x86_64/timer_x86_64.c",
            "arch/x86_64/user_enter_x86_64.c",
            "arch/x86_64/backtrace_x86_64.c",
            "tlb_shootdown.c",
        ],
        # Compiled with the WARP glue. The SJLJ unwinder is dormant (WARP
        # compiles with Dwarf -fexceptions) and its
        # _Unwind_FunctionContext layout is the x86_64 one.
        "warp": ["arch/x86_64/warp_ring3_x86_64.c", "warp/sjlj_unwind.cpp"],
        # WARP's code generator for this architecture (libs/warp/src/...).
        "warp_backend": [
            f"src/core/compiler/backend/x86_64/x86_64_{s}.cpp"
            for s in (
                "assembler",
                "backend",
                "call_dispatch",
                "cc",
                "instruction",
                "relpatchobj",
            )
        ],
        "ldscript": "arch/x86_64/linker.ld",
        "core": True,
    },
    "aarch64": {
        "head": [
            "arch/aarch64/entry.S",
            "arch/aarch64/vectors.S",
            "arch/aarch64/context_switch.S",
        ],
        "sources": [
            "arch/aarch64/cpu_aarch64.c",
            "arch/aarch64/paging.c",
            "arch/aarch64/device_map_aarch64.c",
            "arch/aarch64/gic_aarch64.c",
            "arch/aarch64/gicv3_aarch64.c",
            "arch/aarch64/gicv2_aarch64.c",
            "arch/aarch64/irq_aarch64.c",
            "arch/aarch64/timer_aarch64.c",
            "arch/aarch64/acpi_aarch64.c",
            "arch/aarch64/acpi_tables_aarch64.c",
            "arch/aarch64/pci_cfg_aarch64.c",
            "arch/aarch64/its_aarch64.c",
            "arch/aarch64/gicv2m_aarch64.c",
            "arch/aarch64/msi_aarch64.c",
            "arch/aarch64/platform_aarch64.c",
            "arch/aarch64/smp_aarch64.c",
            "arch/aarch64/diag_doorbell_aarch64.c",
            "arch/aarch64/serror_aarch64.c",
            "arch/aarch64/backtrace_aarch64.c",
            "arch/aarch64/ring3_probes_aarch64.S",
            "arch/aarch64/user_enter_aarch64.c",
        ],
        "warp": ["arch/aarch64/warp_ring3_aarch64.c"],
        # The non-local jump (arch/warp_jmp.h) WARP's checkpoints use, compiled
        # with the kernel profile: kernel-warp carries C/C++ flags only.
        "warp_asm": ["arch/aarch64/warp_jmp_aarch64.S"],
        "warp_backend": [
            f"src/core/compiler/backend/aarch64/aarch64_{s}.cpp"
            for s in (
                "assembler",
                "aux",
                "backend",
                "call_dispatch",
                "cc",
                "instruction",
                "relpatchobj",
            )
        ],
        "ldscript": "arch/aarch64/linker.ld",
        "core": True,
    },
}

# Architecture-neutral kernel sources, in link order.
CORE = [
    "kernel.c",
    "kpanic.c",
    "backtrace.c",
    "diag_cpus.c",
    "diag_doorbell.c",
    "kallsyms.c",
    "kernel_boot_runtime.c",
    "kernel_init_runtime.c",
    "kernel_selftest_runtime.c",
    "kernel_sched_selftest_runtime.c",
    "kernel_ring3_fault_runtime.c",
    "kernel_ring3_probe_runtime.c",
    "kernel_ring3_smoke_runtime.c",
    "kernel_ring3_suite_runtime.c",
    "kernel_threading_selftest_runtime.c",
    "kernel_sched_smp_stress_runtime.c",
    "memory.c",
    "capability.c",
    "pci_config.c",
    "policy.c",
    "slab.c",
    "syscall.c",
    "syscall_native.c",
    "libc.c",
    "klog.c",
    "kmem.c",
    "ktable.c",
    "../shared/list.c",
    "../shared/list_linked.c",
    "../shared/list_array_chunk.c",
    "hashmap.c",
    "subsystem_registry.c",
    "service_class_registry.c",
    "pty_registry.c",
    "service_name_watch.c",
    "wasmos_exec_format.c",
    "linmem_slots.c",
    "linmem_window_arena.c",
    "physmem.c",
    "runtime_context.c",
    "ipc.c",
    "../shared/idtable.c",
    "block_buffer.c",
    "hostcall_dma.c",
    "hostcall_value.c",
    "hostcall_ipc_info.c",
    "phys_map.c",
    "kenv.c",
    "kmsg.c",
    "klog_backlog.c",
    "hostcall_buffer.c",
    "process.c",
    "thread.c",
    "sched_thread.c",
    "sched_event.c",
    "poll.c",
    "futex.c",
    "spinlock.c",
    "sync_mutex.c",
    "sync_semaphore.c",
    "user_mutex.c",
    "irq_sharing.c",
    "msi_vectors.c",
    "mmio.c",
    "device_window.c",
    "firmware_table.c",
    "io_region.c",
    "timer.c",
    "trace_span.c",
    "process_manager.cpp",
    "xfer_buffer/xfer_buffer.c",
    "xfer_buffer/xfer_buffer_offer.c",
    "warp_driver_ring3_call_policy.c",
    "process_manager_services.c",
    "process_manager_client_buffer.c",
    "process_manager_reply.c",
    "process_manager_sysfs.c",
    "pm_sysfs_format.c",
    "process_manager_spawn.c",
    "pm_fs_orphans.c",
    "pm_fs_send_gate.c",
    "process_manager_caps.c",
    "process_manager_errors.c",
    "process_manager_lib_search.c",
    "process_manager_shutdown.c",
    "shutdown_order.c",
    "wasmos_app.c",
    "wasm_imports.c",
    "dylink.c",
    "native_lib.c",
    "native_lib_map.c",
    "wasmos_app_meta.c",
    "native_driver.c",
    "native_enter.c",
    "native_image.c",
    "serial.c",
    "framebuffer.c",
    "efi_rtc.c",
]

WARP_GLUE = [
    "warp_driver.cpp",
    "warp/shim.cpp",
    "warp/link.cpp",
    "warp/link_dma.cpp",
    "warp/link_ipc.cpp",
    "warp/link_overlay.cpp",
    "warp/link_rtc.cpp",
    "warp/cxx_abi.cpp",
    "warp/exception_checkpoint.c",
    "warp/kernel_logger.cpp",
    "warp/log_line.c",
    "warp/mem_utils_kernel.cpp",
    "warp/os_api_checker_kernel.cpp",
    "warp/iostream_stubs.cpp",
    "warp/ring3_trampolines.c",
    "warp/linker_stubs.cpp",
    "warp/activation.cpp",
]

# Vendored WARP sources (libs/warp is a git subtree; never edited here), without
# the code generator, which is per architecture (ARCH[...]["warp_backend"]).
WARP_LIB = [
    "src/WasmModule/WasmModule.cpp",
    "src/core/runtime/Runtime.cpp",
    "src/core/runtime/ActiveMemoryManager.cpp",
    "src/core/runtime/MemoryHelper.cpp",
    "src/core/common/BinaryModule.cpp",
    "src/core/common/VbExceptions.cpp",
    "src/core/common/ExtendableMemory.cpp",
    "src/utils/VirtualMemoryAllocator.cpp",
    "src/core/compiler/Compiler.cpp",
    "src/core/compiler/backend/BackendBase.cpp",
    "src/core/compiler/common/Common.cpp",
    "src/core/compiler/common/CommonRegsPos.cpp",
    "src/core/compiler/common/MemWriter.cpp",
    "src/core/compiler/common/ModuleInfo.cpp",
    "src/core/compiler/common/Stack.cpp",
    "src/core/compiler/frontend/BytecodeReader.cpp",
    "src/core/compiler/frontend/Frontend.cpp",
    "src/core/compiler/frontend/ValidationStack.cpp",
]

RING3_PROBES = ["ring3_native_probe", "ring3_thread_lifecycle_probe"]


def ring3_probe_blob(b, name):
    """Compile a ring-3 native probe to a flat binary and wrap it as an ELF
    object. llvm-objcopy derives the _binary_<file>_start/_end symbols the
    kernel references from the input file NAME, so it runs in the build
    directory on a bare filename."""
    target = arch(b.cfg)
    probe = b.toolchain("probe")
    (obj,) = probe.compile([b.src(f"{name}.c")])
    ldscript = b.src(f"arch/{target.name}/ring3_native.ld")
    elf = probe.link(
        f"{name}.elf", [obj], flags=["-T", str(ldscript)], implicit=[ldscript]
    )
    objcopy = b.tools["llvm-objcopy"]
    b.command(
        [f"{name}.bin"],
        [objcopy, "--output-target=binary", elf, f"{name}.bin"],
        inputs=[elf],
        description=f"OBJCOPY {name}.bin",
    )
    return b.command(
        [f"{name}_blob.o"],
        [
            objcopy,
            "--input-target=binary",
            f"--output-target={target.objcopy_target}",
            f"--binary-architecture={target.objcopy_binary_arch}",
            f"{name}.bin",
            f"{name}_blob.o",
        ],
        inputs=[f"{name}.bin"],
        description=f"BLOB {name}_blob.o",
    )[0]


def build(b):
    cfg = b.cfg
    kernel = b.toolchain("kernel")
    target = ARCH[arch(cfg).name]
    ldscript = b.src(target["ldscript"])
    ldflags = ["-T", str(ldscript)]

    if not target["core"]:
        objs = kernel.compile(b.srcs(*target["head"], *target["sources"]))
        elf = kernel.link("kernel.elf", objs, flags=ldflags, implicit=[ldscript])
        b.alias("kernel", elf, default=True)
        b.exports["kernel.elf"] = elf
        return

    core = [*target["head"], *CORE, *target["sources"]]
    # The mbedTLS subset that verifies RSA-PSS package signatures
    # (crypto/kernel_mbedtls_config.h).
    mbedtls = b.root / "libs/mbedtls"
    mbedtls_flags = [
        f"-I{mbedtls / 'include'}",
        f"-I{b.src('crypto')}",
        '-DMBEDTLS_CONFIG_FILE="kernel_mbedtls_config.h"',
    ]
    objs = kernel.compile(
        b.srcs(*core), flags=b.exports["monocypher"]["include"] + mbedtls_flags
    )
    kwarp = b.toolchain("kernel-warp")
    objs += kernel.compile(b.srcs(*target.get("warp_asm", [])))
    objs += kwarp.compile(b.srcs(*WARP_GLUE, *target.get("warp", [])))
    objs += b.toolchain("kernel-warp-lib").compile(
        [b.root / "libs/warp" / s for s in WARP_LIB + target["warp_backend"]]
    )

    # Ed25519 (libs/monocypher) and the build's public key: the kernel checks
    # package signatures with them (wasmos_app_signature_valid).
    mono = b.exports["monocypher"]
    objs += kernel.compile(mono["sources"], flags=mono["include"])
    objs += kernel.compile(
        mbedtls_modules.sources(b.root, mbedtls_modules.KERNEL),
        flags=mbedtls_flags + ["-Wno-unused-parameter", "-Wno-sign-compare"],
        subdir="obj/kernel_mbedtls",
    )
    objs += kernel.compile(b.srcs("crypto/kernel_mbedtls.c"), flags=mbedtls_flags)
    objs += kernel.compile(
        [b.exports["signing.pubkey_c"]],
        obj_names={b.exports["signing.pubkey_c"]: "wasmos_signing_pubkey.o"},
    )

    # Index the other architectures' C sources with their own kernel flags, so
    # the same lint pass covers every arch directory.
    for name, spec in ARCH.items():
        if name == arch(cfg).name:
            continue
        sets = {
            "WASMOS_ARCH_AARCH64": name == "aarch64",
            "WASMOS_ARCH_X86_64": name == "x86_64",
        }
        tc = b.toolchain("kernel", overrides=sets).tc
        for src in b.srcs(*spec["sources"]):
            b.index(src, [tc.cc, *tc.cflags])
        # The architecture's WARP glue, as that architecture's WARP tree
        # compiles it.
        tc = b.toolchain("kernel-warp", overrides=sets).tc
        for src in b.srcs(*spec.get("warp", [])):
            cxx = src.suffix == ".cpp"
            b.index(
                src, [tc.cxx if cxx else tc.cc, *(tc.cxxflags if cxx else tc.cflags)]
            )

    # Embedded blobs: guest modules registered by other manifests first, then
    # the native ring-3 probes.
    blobs = list(b.exports.get("kernel.blobs", []))
    blobs += [ring3_probe_blob(b, p) for p in RING3_PROBES]

    base = kernel.link(
        "kernel.base.elf", objs + blobs, flags=ldflags, implicit=[ldscript]
    )

    gen = b.root / "scripts/gen_kernel_kallsyms.py"
    b.command(
        ["kernel_kallsyms_data.c"],
        [
            b.tools["python"],
            gen,
            "--nm",
            b.tools["llvm-nm"],
            "--input",
            base,
            "--output",
            "kernel_kallsyms_data.c",
        ],
        inputs=[base],
        implicit=[gen],
        description="KALLSYMS kernel_kallsyms_data.c",
    )
    kallsyms = kernel.compile(
        [b.out / "kernel_kallsyms_data.c"],
        obj_names={b.out / "kernel_kallsyms_data.c": "kernel_kallsyms_data.o"},
    )

    elf = kernel.link(
        "kernel.elf", objs + blobs + kallsyms, flags=ldflags, implicit=[ldscript]
    )
    b.alias("kernel", elf, default=True)
    b.exports["kernel.elf"] = elf
