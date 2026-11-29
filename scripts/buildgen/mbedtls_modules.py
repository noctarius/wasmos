"""The mbedTLS subsets this tree compiles (libs/mbedtls/library/<module>.c),
one per configuration header, read by every build that compiles one: the
kernel (src/kernel/BUILD.py), its host unit tests (tests/unit/BUILD.py) and the
packer (BUILD.py, and CI's host-tools job, which runs this file as a script).
A module the configuration enables and the list lacks fails at link time; a
module the list holds and the configuration disables compiles to nothing.

    python3 scripts/buildgen/mbedtls_modules.py packer
prints that subset's sources, relative to the repository root, for a shell."""

import sys

# src/kernel/crypto/kernel_mbedtls_config.h: parse a DER SubjectPublicKeyInfo
# and verify RSASSA-PSS over a SHA-512 digest.
KERNEL = (
    "asn1parse",
    "asn1write",
    "bignum",
    "bignum_core",
    "constant_time",
    "md",
    "oid",
    "pk",
    "pk_wrap",
    "pkparse",
    "platform",
    "platform_util",
    "rsa",
    "rsa_alt_helpers",
    "sha512",
)

# scripts/packer_mbedtls_config.h: the kernel's subset, plus reading and
# writing PEM keys (and signing, which rsa already holds).
PACKER = KERNEL + ("base64", "pem", "pkwrite")

SUBSETS = {"kernel": KERNEL, "packer": PACKER}


def sources(root, subset):
    """The subset's source files under the repository root `root`."""
    return [root / "libs/mbedtls/library" / f"{m}.c" for m in subset]


if __name__ == "__main__":
    print(" ".join(f"libs/mbedtls/library/{m}.c" for m in SUBSETS[sys.argv[1]]))
