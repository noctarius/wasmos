"""Stage the relocatable WASMOS SDK: sysroot headers, wrappers, libexec, share/
and wasmos-sdk.conf (see scripts/sdk_stage.py and docs/toolchain.md)."""

from wasmos_rules import install, lang_available, pack

SDK_VERSION = "0.1.0-spike"
# Zig WASM layout, recorded in wasmos-sdk.conf for scripts/sdk/wasmos-zig.
#
# ZIG_STACK_SIZE is the shadow stack every Zig WASM app is built with
# (--stack). Zig's default is 1 MiB and is placed FIRST, so a module's globals
# land above 1 MiB and its declared linear memory must be at least 2 MiB. 8192
# gives the layout a C module has (stack_ptr = 0x2000, globals just above it),
# which lets a Zig app declare a single 64 KiB page like every C app. The reason
# is module size, not correctness.
#
# It is NOT a pointer-validity constraint. MEM_REGION_WASM_LINEAR is not a fixed
# 16-page user-VA mirror that a host-call pointer above 64 KiB falls outside of:
# mm_context_rebind_wasm_linear and mm_context_bind_wasm_linear_scattered
# (src/kernel/memory.c) repoint and resize that region to the guest's actual
# linear memory. Measured on 2026-08-21: a Zig module built with
# --stack 1048576 (data at 0x100000) executes console_write and reads its
# spawn-info buffer through xfer_buffer_read, with pointers above 1 MiB;
# examples/rust/hello keeps its data at 0x100000 and passes its
# guest test.
#
# ZIG_VA_LIMIT is the budget scripts/wasm_stack_check.py enforces on stack
# pointer + data end. It checks that the small stack was applied -- a module
# that reverted to the 1 MiB default trips it -- and is not a bound the kernel
# imposes. See #387 before treating it as a safety property.
ZIG_STACK_SIZE = 8192
ZIG_VA_LIMIT = 32768
# The linear memory every module's maximum carries beyond its manifest's
# [link] max_memory: room for the completion-channel windows libsys maps for
# its file calls (docs/architecture/33-completion-ports.md, "Mapping cost").
# The drivers that pin a maximum (wasmos-clang, wasmos-rustc, and wasmos-zig
# when the manifest declares one) add it on top of the declared value, which
# states only the module's own need; a module without a maximum has no ceiling
# to raise. Sized for two fs channels -- libc's private loop and the
# application's own loop each open one -- at libc's params (sq_bytes 4096,
# cq_entries 32, inline_bytes 256, result_bytes 16 KiB), each window a mapping
# of whole 4 KiB pages:
#   SQ           page_round(64 + 4096)            =  8 KiB
#   CQ           page_round(64 + 32 * (32 + 256)) = 12 KiB
#   result buffer page_round(16 KiB)              = 16 KiB
#   open descriptor page_round(80)                =  4 KiB
#   one channel                                   = 40 KiB, two = 80 KiB,
# rounded up to whole 64 KiB WASM pages (128 KiB), plus the 64 KiB page the
# formal size rises to over the highest window's end: 192 KiB. The large I/O
# buffers of the fs layer are never mapped and cost nothing here.
CHAN_MEMORY_ALLOWANCE = 3 * 65536
# The libraries a Kconfig switch leaves out (Kconfig "Libraries"), by soname
# stem: scripts/sdk_stage.py stages a switched-on one's bindings and removes a
# switched-off one's archive and link stub from the sysroot. Its headers come
# from the exports "sdk.include_dirs" (directories), "sdk.include_files"
# (single headers) and "sdk.include_subdirs" (a directory of headers staged
# under its own name, liblzma's lzma/) its manifest adds to when on.
SWITCHED_LIBRARIES = {
    "libz": "WASMOS_LIB_ZLIB",
    "libzstd": "WASMOS_LIB_ZSTD",
    "libbz2": "WASMOS_LIB_BZIP2",
    "liblzma": "WASMOS_LIB_LZMA",
    "libcompress": "WASMOS_LIB_COMPRESS",
}
# The switched libraries that have no language bindings yet: only their
# headers are staged when on, and their link stub is removed when off.
# TODO(#1301): bind libvector.wlp for Zig, Rust, Go and AssemblyScript and move
# it to SWITCHED_LIBRARIES.
UNBOUND_SWITCHED_LIBRARIES = {
    "libvector": "WASMOS_LIB_VECTOR",
}
AS_SOURCES = [
    "src/libc/assemblyscript/wasmos.ts",
    "src/libc/assemblyscript/coroutine.ts",
    "src/libc/assemblyscript/eventloop.ts",
    "src/libc/assemblyscript/chan.ts",
    "abi/generated/assemblyscript/wasmos_imports.ts",
    "abi/generated/assemblyscript/wasmos_status.ts",
]


def build(b):
    root, tools = b.root, b.tools
    sdk_dir = "wasmos-sdk"
    packer = b.exports["packer"]
    stamp = "sdk-obj/sysroot.stamp"
    as_sources = [root / s for s in AS_SOURCES]

    inputs = []
    for pattern in (
        "src/libc/include/*.h",
        "src/libc/include/sys/*.h",
        "src/libc/include/wasmos/*.h",
        "src/libsys/wasm/include/wasmos/*.h",
        "src/libui/include/wasmos/*.h",
        "src/libcbor/include/wasmos/*.h",
        "src/libvg/include/wasmos/*.h",
        "src/libtls/include/wasmos/*.h",
        "src/drivers/include/*.h",
        "src/drivers/include/wasmos/*.h",
        "abi/generated/c/*.h",
        "src/libc/zig/*.zig",
        "abi/generated/zig/wasmos_status.zig",
        "src/libc/zig/compat/*.h",
        "src/libc/rust/*.rs",
        "src/libc/go/*.go",
        "src/libc/go/library/*.go",
        "abi/generated/go/wasmos_status.go",
        "libs/monocypher/src/monocypher.h",
        "libs/monocypher/src/optional/monocypher-ed25519.h",
        "libs/tinycbor/src/cbor.h",
        "src/shared/tinycbor/*.h",
        "libs/nanosvg/src/*.h",
        "src/shared/tinyvg/*.h",
    ):
        inputs += b.glob(pattern, root=root)
    include_dirs = b.exports.get("sdk.include_dirs", [])
    for d in include_dirs:
        inputs += b.glob("*.h", root=d) + b.glob("wasmos/*.h", root=d)
    include_files = b.exports.get("sdk.include_files", [])
    inputs += include_files
    include_subdirs = b.exports.get("sdk.include_subdirs", [])
    for d in include_subdirs:
        inputs += b.glob("*.h", root=d)
    inputs += b.glob("wasmos-*") + b.glob("Platform/*.cmake")
    inputs += [
        b.src("default-manifest.toml"),
        b.src("WASMOSToolchain.cmake"),
        root / "src/libc/assemblyscript/runtime.ts",
        root / "src/libc/assemblyscript/library/dylink.ts",
        root / "src/libc/assemblyscript/library/libcbor.ts",
        root / "src/libc/assemblyscript/library/libvg.ts",
        root / "src/libc/assemblyscript/library/libtls.ts",
        root / "src/libc/assemblyscript/library/libz.ts",
        root / "src/libc/assemblyscript/library/libzstd.ts",
        root / "src/libc/assemblyscript/library/libbz2.ts",
        root / "src/libc/assemblyscript/library/liblzma.ts",
        root / "src/libc/assemblyscript/library/libcompress.ts",
        root / "scripts/wasm_inspect.py",
        root / "scripts/wasm_stack_check.py",
        root / "scripts/sdk_needed.py",
        root / "tools/as_coroutine_transform.mjs",
        *as_sources,
    ]
    # The libsys sources the stage copies into share/wasmos/go/c for TinyGo.
    inputs += [
        root / "src/libsys/wasm" / c
        for c in (
            "ipc_future_wasm.c",
            "go_coroutine_trampoline.c",
            "service_runtime_wasm.c",
            "go_async_app_wasm.c",
            "chan_wasm.c",
            "chan_loop_wasm.c",
            "fs_wasm.c",
            "go_c_heap.c",
        )
    ]
    inputs += [root / "src/libsys/common/chan.c"]
    inputs += [
        root / "src/shared/coroutines" / c
        for c in (
            "coroutines_wasm.c",
            "coroutines_core.c",
            "coroutines_wasm.h",
            "coroutines_core.h",
        )
    ]
    inputs += [
        root / "src/shared/libsys" / c for c in ("event_loop.c", "transport_wasm.h")
    ]

    stage = root / "scripts/sdk_stage.py"
    argv = [
        tools["python"],
        stage,
        "--src",
        root,
        "--sdk",
        sdk_dir,
        "--packer",
        packer,
        "--stamp",
        stamp,
    ]
    for a in as_sources:
        argv += ["--as-source", a]
    for d in include_dirs:
        argv += ["--include-dir", d]
    for f in include_files:
        argv += ["--include-file", f]
    for d in include_subdirs:
        argv += ["--include-subdir", d]
    for name, symbol in SWITCHED_LIBRARIES.items():
        argv += ["--library" if b.cfg.get(symbol, False) else "--library-off", name]
    for name, symbol in UNBOUND_SWITCHED_LIBRARIES.items():
        if not b.cfg.get(symbol, False):
            argv += ["--library-off", name]
    for name, tool in (
        ("ar", "llvm-ar"),
        ("nm", "llvm-nm"),
        ("ranlib", "llvm-ranlib"),
        ("strip", "llvm-strip"),
        ("objdump", "llvm-objdump"),
        ("ld", "wasm-ld"),
    ):
        argv += ["--tool", f"{name}={tools[tool]}"]
    conf = {
        "VERSION": SDK_VERSION,
        "TARGET": "wasm32-unknown-wasmos",
        "TARGET_LLVM": "wasm32-unknown-unknown",
        "CLANG": tools["clang"],
        "CLANGXX": tools["clangxx"],
        "ZIG": tools["zig"],
        "ZIG_STACK_SIZE": ZIG_STACK_SIZE,
        "ZIG_VA_LIMIT": ZIG_VA_LIMIT,
        "CHAN_MEMORY_ALLOWANCE": CHAN_MEMORY_ALLOWANCE,
        "ASC": tools["asc"],
        "RUSTC": tools["rustc"],
        "TINYGO": tools["tinygo"],
        "WASMOPT": tools["wasm-opt"],
    }
    argv += [x for k, v in conf.items() for x in ("--conf", f"{k}={v}")]

    clang = f"{sdk_dir}/bin/wasmos-clang"
    b.command(
        [stamp],
        argv,
        inputs=[stage],
        implicit=[packer, *inputs],
        implicit_outputs=[clang],
        description="SDK staging wasmos-sdk",
    )

    deps = [stamp, *b.exports["sdk.archives"]]
    b.exports["sdk"] = {
        "bin": f"{sdk_dir}/bin",
        "clang": clang,
        "packer": packer,
        "deps": deps,
    }
    b.alias("wasmos-sdk", *deps)

    # The system libraries (sdk.libraries: name, module, manifest and, for a
    # native-backed library, the native payloads pack() takes), each packed as
    # <name>.wlp into /wasmos/system/lib, the first directory the loader
    # searches (docs/architecture/41-dynamic-libraries.md).
    for name, module, manifest, *native in b.exports.get("sdk.libraries", []):
        wlp = pack(
            b, name, module, manifest, ext="wlp", native=native[0] if native else None
        )
        install(b, f"system/lib/{name}.wlp", wlp)

    # SDK smoke apps: each wrapper driven end to end from source to .wap with
    # the default manifest, the way an out-of-tree developer uses it. The Rust
    # and Zig apps also hand their driver a C source of their own and the
    # defines it needs, one of them a string with spaces.
    rust_helper = root / "examples/rust/sdk_hello/helper.c"
    zig_helper = root / "examples/zig/sdk_hello/helper.c"
    greeting = '-DSDK_HELLO_GREETING="from the C helper"'
    hellos = [
        ("c", "wasmos-clang", "examples/c/sdk_hello/hello.c", "sdkhello", []),
        (
            "zig",
            "wasmos-zig",
            "examples/zig/sdk_hello/hello.zig",
            "sdkzig",
            [zig_helper, greeting],
        ),
        ("as", "wasmos-asc", "examples/assemblyscript/sdk_hello/hello.ts", "sdkas", []),
        (
            "rust",
            "wasmos-rustc",
            "examples/rust/sdk_hello/hello.rs",
            "sdkrust",
            [rust_helper, "-DSDK_HELLO_ANSWER=42", "-DSDK_HELLO_C_HELPER", greeting],
        ),
        ("go", "wasmos-tinygo", "examples/go/sdk_hello/hello.go", "sdkgo", []),
    ]
    wasm32 = b.toolchain("wasm32").tc
    b.index(root / "examples/c/sdk_hello/hello.c", [wasm32.cc, *wasm32.cflags])
    b.index(
        rust_helper,
        [
            wasm32.cc,
            *wasm32.cflags,
            "-DSDK_HELLO_ANSWER=42",
            "-DSDK_HELLO_C_HELPER",
            greeting,
        ],
    )
    b.index(zig_helper, [wasm32.cc, *wasm32.cflags, greeting])
    # Switched by WASMOS_EXAMPLE_SDK_HELLO (examples/Kconfig).
    with b.component("WASMOS_EXAMPLE_SDK_HELLO") as c:
        for lang, driver, source, name, extra in hellos:
            wap = f"{name}.wap"
            if not lang_available(c, lang):
                install(c, f"/examples/hello/{wap}", None)
                continue
            c.command(
                [wap],
                [f"{sdk_dir}/bin/{driver}", root / source, *extra, "-o", wap],
                inputs=[root / source, *(a for a in extra if not isinstance(a, str))],
                implicit=deps,
                description=f"SDK {wap}",
            )
            install(c, f"/examples/hello/{wap}", wap)
            c.alias("modules", wap)
