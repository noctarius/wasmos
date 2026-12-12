"""The openlibm functions this tree builds (libs/openlibm/src/<name>.c), and
openlibm's own compile flags, read by every build that compiles them: libc.a
for wasm32 (src/libc/BUILD.py), the font service for its native target
(src/services/font_service/BUILD.py) and the host unit test
(tests/unit/BUILD.py). src/libc/include/math.h declares exactly these
functions."""

# The C99 functions guests use, in both precisions, with the kernels and
# argument reduction they call. e_powf is absent: it needs binary128 long double
# on wasm32, and libc's powf is src/libc/src/powf.c over pow.
ALL = (
    # trigonometric
    "s_sin", "s_cos", "s_tan", "k_sin", "k_cos", "k_tan", "e_rem_pio2", "k_rem_pio2",
    "s_sinf", "s_cosf", "s_tanf", "k_sinf", "k_cosf", "k_tanf", "e_rem_pio2f",
    "e_asin", "e_acos", "s_atan", "e_atan2",
    "e_asinf", "e_acosf", "s_atanf", "e_atan2f",
    # exponential, logarithmic, power
    "e_exp", "e_log", "e_log10", "e_log2", "e_pow", "e_sqrt", "e_hypot",
    "e_expf", "e_logf", "e_log10f", "e_log2f", "e_sqrtf", "e_hypotf",
    # rounding, remainder, manipulation
    "s_floor", "s_ceil", "s_round", "s_trunc", "s_rint", "e_fmod", "s_fabs",
    "s_floorf", "s_ceilf", "s_roundf", "s_truncf", "s_rintf", "e_fmodf", "s_fabsf",
    "s_scalbn", "s_scalbnf", "s_copysign", "s_copysignf", "s_frexp", "s_frexpf",
    "s_isfinite",
)  # fmt: skip

# Functions WebAssembly computes exactly in one instruction (f32/f64 sqrt, floor,
# ceil, trunc, nearest, abs, copysign: IEEE-exact by the core spec). On wasm32
# libc provides them from src/libc/src/wasm_fp.c instead of openlibm's portable
# C (bit-by-bit square-root loops among them). A native target keeps openlibm's:
# x86_64's baseline has no floor/ceil/trunc instruction, so a builtin there could
# lower to a call to the function itself.
WASM_INSTRUCTIONS = (
    "e_sqrt", "e_sqrtf", "s_floor", "s_floorf", "s_ceil", "s_ceilf", "s_trunc",
    "s_truncf", "s_rint", "s_rintf", "s_fabs", "s_fabsf", "s_copysign", "s_copysignf",
)  # fmt: skip

WASM32 = tuple(n for n in ALL if n not in WASM_INSTRUCTIONS)


def flags(root):
    """openlibm's compile flags (libs/openlibm/Make.inc), for its sources only."""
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


def sources(root, names):
    return [root / f"libs/openlibm/src/{n}.c" for n in names]
