"""libtls.wlp: mbedTLS 3.6 (libs/mbedtls) as a native-backed shared library
(docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries") with
the crypto API of wasmos/crypto.h and the TLS client of wasmos/tls.h. The
native payload is mbedTLS, Monocypher's Ed25519 (libs/monocypher), the bridge
runtime and the library's native functions; the facade is the generated bridge
(abi/generated/nlib/libtls) under the hand-written C API. The facade module is
staged in the sysroot beside libc.wlp, so the SDK drivers read its NEEDED
list; scripts/sdk/BUILD.py packs it with the payload into /wasmos/system/lib."""

from wasmos_rules import NATIVE_PAYLOAD_CFLAGS, native_payload

# Linked as every system library is (src/libcbor/BUILD.py).
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]

# mbedTLS and Monocypher are vendored subtrees, compiled as they are.
# -Wuninitialized-const-pointer: without MBEDTLS_HAVE_TIME_DATE (the library
# reads no clock, libtls_mbedtls_config.h), x509_crt_verify_chain passes the
# address of its unset `now` to callees that discard it unread.
VENDOR_WARN = [
    "-Wno-error",
    "-Wno-unused-parameter",
    "-Wno-sign-compare",
    "-Wno-format",
    "-Wno-uninitialized-const-pointer",
]


def build(b):
    root = b.root
    mbedtls = root / "libs/mbedtls"
    gen = root / "abi/generated/nlib/libtls"
    mono = b.exports["monocypher"]
    config = '-DMBEDTLS_CONFIG_FILE="libtls_mbedtls_config.h"'
    includes = [
        "-nostdlibinc",
        "-DNDEBUG",
        f"-I{b.src('native')}",
        f"-I{b.src('include')}",
        f"-I{mbedtls / 'include'}",
        f"-I{root / 'src/libnbridge/include'}",
        f"-I{root / 'src/drivers/include'}",
        f"-I{root / 'abi/generated/c'}",
        f"-I{root / 'src/libc/include'}",
        *mono["include"],
        config,
    ]
    native = b.toolchain("native")
    vendor = native.compile(
        b.glob("library/*.c", root=mbedtls),
        cflags=[*NATIVE_PAYLOAD_CFLAGS, *includes, *VENDOR_WARN],
        subdir="obj/native-payload/libtls-mbedtls",
    )
    # Ed25519 (RFC 8032) with SHA-512: src/optional/monocypher-ed25519.c and
    # the core it builds on.
    vendor += native.compile(
        mono["sources"],
        cflags=[*NATIVE_PAYLOAD_CFLAGS, *includes, *VENDOR_WARN],
        subdir="obj/native-payload/libtls-monocypher",
    )
    # The string functions mbedTLS calls are libc's, which use the
    # general-purpose registers only, as mem.c does (native_payload()).
    libc_src = root / "src/libc/src"
    libc = native.compile(
        [libc_src / "string.c", libc_src / "ctype.c"],
        cflags=[*NATIVE_PAYLOAD_CFLAGS, "-iquote", str(root / "src/libc/include")],
        subdir="obj/native-payload/libtls-libc",
    )
    payload = native_payload(
        b,
        "libtls",
        [
            b.src("native/crypto_native.c"),
            b.src("native/tls_native.c"),
            b.src("native/tls_host.c"),
            b.src("native/tls_status.c"),
            b.src("native/tls_table.c"),
            b.src("native/libtls_platform.c"),
            gen / "libtls_native.c",
        ],
        flags=[*includes, f"-I{gen}"],
        objs=vendor + libc,
    )

    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    objs = wasm32.compile(
        [
            b.src("facade/crypto_facade.c"),
            b.src("facade/tls_facade.c"),
            gen / "libtls_facade.c",
            root / "src/libnbridge/facade/nlib_facade.c",
        ],
        flags=[
            f"-I{b.src('include')}",
            f"-I{gen}",
            f"-I{root / 'abi/generated/c'}",
            "-fPIC",
            "-fvisibility=default",
        ],
        subdir="obj/wasm32-pic/libtls",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    module = wasm32.link(
        f"{libdir}/libtls.wlp",
        objs,
        flags=SHARED,
        implicit=[libc_wlp],
        libs=[libc_wlp],
    )
    # scripts/sdk/BUILD.py packs it with the payload (sdk.libraries).
    b.exports["sdk.archives"].append(module)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libtls", module, b.src("lib.metadata"), payload)
    )
