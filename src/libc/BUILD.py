"""wasm32 libc for guest modules: libc.a and crt1.o in the staged sysroot."""

import openlibm_sources

# Everything under src/ except startup.c, which becomes crt1.o. script.c is
# included although only the CLI and the script executor use it: archive
# semantics leave it out of every module that does not reference it.
SOURCES = [
    "args.c",
    "ctype.c",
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
