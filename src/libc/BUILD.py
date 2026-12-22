"""wasm32 libc for guest modules: libc.a and crt1.o in the staged sysroot, and
libc.wlp, the C library as a shared library (docs/architecture/
41-dynamic-libraries.md), with the position-independent crt1.o and libm.a a
-pie main module links against it."""

import openlibm_sources

# Everything under src/ except startup.c, which becomes crt1.o. script.c is
# included although only the CLI and the script executor use it: archive
# semantics leave it out of every module that does not reference it.
SOURCES = [
    "args.c",
    "ctype.c",
    "dlfcn.c",
    "ipc_managed.c",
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
    "unistd.c",
    "wasm_fp.c",
]


def build(b):
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    objs = wasm32.compile([b.src("src/" + s) for s in SOURCES])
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
        [b.src("src/" + s) for s in SOURCES], flags=pic, subdir="obj/wasm32-pic/libc"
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
