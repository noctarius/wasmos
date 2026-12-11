"""wasm32 libc for guest modules: libc.a and crt1.o in the staged sysroot."""

# Everything under src/ except startup.c, which becomes crt1.o. script.c is
# included although only the CLI and the script executor use it: archive
# semantics leave it out of every module that does not reference it.
SOURCES = [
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
]


# The math library: openlibm (libs/openlibm, a subtree, never edited), one
# function per source and so one object per function in libc.a. A module --
# C, or Zig through -lc -- pulls exactly the functions it calls and their
# kernels, never the rest of libc. The list is the C99 functions guests call
# (math.h declares exactly these), in both precisions.
OPENLIBM = [
    # trigonometric, with their kernels and argument reduction
    "s_sin",
    "s_cos",
    "s_tan",
    "k_sin",
    "k_cos",
    "k_tan",
    "e_rem_pio2",
    "k_rem_pio2",
    "s_sinf",
    "s_cosf",
    "s_tanf",
    "k_sinf",
    "k_cosf",
    "k_tanf",
    "e_rem_pio2f",
    "e_asin",
    "e_acos",
    "s_atan",
    "e_atan2",
    "e_asinf",
    "e_acosf",
    "s_atanf",
    "e_atan2f",
    # exponential, logarithmic, power
    "e_exp",
    "e_log",
    "e_log10",
    "e_log2",
    "e_pow",
    "e_sqrt",
    "e_hypot",
    # powf is src/powf.c over pow: e_powf needs binary128 long double on wasm32.
    "e_expf",
    "e_logf",
    "e_log10f",
    "e_log2f",
    "e_sqrtf",
    "e_hypotf",
    # rounding, remainder, manipulation
    "s_floor",
    "s_ceil",
    "s_round",
    "s_trunc",
    "s_rint",
    "e_fmod",
    "s_fabs",
    "s_floorf",
    "s_ceilf",
    "s_roundf",
    "s_truncf",
    "s_rintf",
    "e_fmodf",
    "s_fabsf",
    "s_scalbn",
    "s_scalbnf",
    "s_copysign",
    "s_copysignf",
    "s_frexp",
    "s_frexpf",
    "s_isfinite",
]


def openlibm_flags(root):
    """openlibm's own compile flags (libs/openlibm/Make.inc, ARCH=wasm32), for
    its sources only."""
    olm = root / "libs/openlibm"
    return [
        "-std=c99",
        "-fno-builtin",
        "-fno-strict-aliasing",
        "-D__BSD_VISIBLE",
        "-DASSEMBLER",
        f"-I{olm}",
        f"-I{olm / 'include'}",
        f"-I{olm / 'src'}",
        "-Wno-implicit-function-declaration",
        "-Wno-unused-but-set-variable",
        "-Wno-unknown-pragmas",
        "-Wno-sign-compare",
        "-Wno-unused-variable",
    ]


def build(b):
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    olm_srcs = [b.root / f"libs/openlibm/src/{n}.c" for n in OPENLIBM]
    b.exports["openlibm"] = {"sources": olm_srcs, "flags": openlibm_flags(b.root)}
    objs = wasm32.compile([b.src("src/" + s) for s in SOURCES])
    objs += wasm32.compile(
        olm_srcs, flags=openlibm_flags(b.root), subdir="obj/openlibm"
    )
    libc = wasm32.archive(f"{libdir}/libc.a", objs)
    crt1 = wasm32.compile(
        [b.src("src/startup.c")], obj_names={b.src("src/startup.c"): f"{libdir}/crt1.o"}
    )[0]
    b.exports["sdk.archives"] += [libc, crt1]
