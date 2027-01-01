"""wasm32 libc for guest modules: libc.a and crt1.o in the staged sysroot, and
libc.wlp, the C library as a shared library (docs/architecture/
41-dynamic-libraries.md), with the position-independent crt1.o and libm.a a
-pie main module links against it. Both carry the guest service runtime of
src/libsys/wasm (coroutines, IPC futures, the event loop's state, service-class
watches, the sysfs owner helper; docs/architecture/
14-libsys-and-service-runtime.md), which libc's own file calls run on."""

import coroutines_sources
import libsys_sources
import openlibm_sources

# Everything under src/ except startup.c, which becomes crt1.o. script.c is
# included although only the CLI and the script executor use it: archive
# semantics leave it out of every module that does not reference it.
SOURCES = [
    "args.c",
    "ctype.c",
    "dlfcn.c",
    "ipc_managed.c",
    "mem.c",
    "mem_trace.c",
    "powf.c",
    "process.c",
    "qsort.c",
    "scanf.c",
    "script.c",
    "spawn_info.c",
    "stdio.c",
    "stdlib.c",
    "stream.c",
    "string.c",
    "time.c",
    "unistd.c",
    "wasm_fp.c",
]

# The service runtime (libsys_sources.wasm_runtime: src/libsys/wasm, the
# event loop and the other shared libsys sources of src/shared/libsys over the
# WASM coroutine runtime of src/shared/coroutines), part of the C library:
# libc's file calls (unistd.c) run on its event loop and the fs layer's
# requests, so libc.a and libc.wlp each define everything they call. The async entry shims
# and the Go glue in src/libsys/wasm are compiled into each module that uses
# them by the SDK drivers, not archived (src/libsys/BUILD.py indexes them).


def build(b):
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    sources = [b.src("src/" + s) for s in SOURCES]
    sources += libsys_sources.wasm_runtime(b.root)
    # The completion-channel client and the fs layer over it, which libc's
    # file calls use.
    sources += libsys_sources.wasm_fs(b.root)
    # The define selects the runtime coroutines_core.c and the shared libsys
    # sources are built for; no other source reads it. WASMOS_TRACE_MEM turns
    # on mem.c's copy-trace calls (Kconfig; docs/architecture/
    # 25-diagnostics-status.md, "Copy Trace"); no other source reads it.
    # WASMOS_EXAMPLES_VOLUME adds /examples/lib to dlopen's search directories
    # (dlfcn.c), as to the process manager's; no other source reads it.
    runtime = [
        coroutines_sources.WASM_DEFINE,
        f"-DWASMOS_TRACE_MEM={b.cfg.flag('WASMOS_TRACE_MEM')}",
        f"-DWASMOS_EXAMPLES_VOLUME={b.cfg.flag('WASMOS_EXAMPLES_VOLUME')}",
    ]
    objs = wasm32.compile(sources, flags=runtime)
    # The math library: openlibm (libs/openlibm, a subtree, never edited), one
    # function per source and so one object per function in libc.a. A module --
    # C, or Zig through -lc -- pulls exactly the functions it calls and their
    # kernels, never the rest of libc. The functions wasm computes in one
    # instruction come from wasm_fp.c instead (openlibm_sources.py).
    objs += wasm32.compile(
        openlibm_sources.sources(b.root, openlibm_sources.WASM32),
        flags=openlibm_sources.flags(b.root),
        subdir="obj/openlibm",
    )
    libc = wasm32.archive(f"{libdir}/libc.a", objs)
    crt1 = wasm32.compile(
        [b.src("src/startup.c")], obj_names={b.src("src/startup.c"): f"{libdir}/crt1.o"}
    )[0]
    b.exports["sdk.archives"] += [libc, crt1]

    # The shared C library. Its objects are position-independent with default
    # visibility (wasm32 symbols are otherwise hidden: neither exported to the
    # other modules of a link set nor interposable). The math functions libc
    # itself calls are linked in from the position-independent libm.a; a main
    # module links the ones it calls from the same archive, as math functions
    # keep no state. The module is staged in the sysroot under its soname, so a
    # -pie main module linking against it records libc.wlp in its NEEDED list;
    # scripts/sdk/BUILD.py packs it (sdk.libraries).
    pic = ["-fPIC", "-fvisibility=default"]
    pic_objs = wasm32.compile(
        sources, flags=pic + runtime, subdir="obj/wasm32-pic/libc"
    )
    libm_pic = wasm32.archive(
        f"{libdir}/pic/libm.a",
        wasm32.compile(
            openlibm_sources.sources(b.root, openlibm_sources.WASM32),
            flags=[*openlibm_sources.flags(b.root), *pic],
            subdir="obj/wasm32-pic/openlibm",
        ),
    )
    crt1_pic = wasm32.compile(
        [b.src("src/startup.c")],
        flags=pic,
        obj_names={b.src("src/startup.c"): f"{libdir}/pic/crt1.o"},
    )[0]
    libc_wlp = wasm32.link(
        f"{libdir}/libc.wlp",
        pic_objs,
        flags=[
            "-shared",
            "--experimental-pic",
            "--no-entry",
            "--export-if-defined=__wasm_call_ctors",
            "--unresolved-symbols=import-dynamic",
            "--strip-debug",
        ],
        implicit=[libm_pic],
        libs=[libm_pic],
    )
    b.exports["sdk.archives"] += [libm_pic, crt1_pic, libc_wlp]
    b.exports["sdk.libc_wlp"] = libc_wlp
    # A system library that computes math links the functions it calls from
    # it, as libc.wlp does (libvg.wlp).
    b.exports["sdk.libm_pic"] = libm_pic
    b.exports.setdefault("sdk.libraries", []).append(
        ("libc", libc_wlp, b.src("lib.metadata"))
    )
