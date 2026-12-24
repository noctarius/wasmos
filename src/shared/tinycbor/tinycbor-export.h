/* tinycbor-export.h - TinyCBOR's export header, which its CMake build generates
 * (libs/tinycbor/src/tinycbor-export.h.in). TinyCBOR is compiled straight into
 * the packer, libcbor, libtinycbor.a and the host tests, so its API carries no
 * visibility attribute: libcbor.wlp's position-independent objects export it
 * through -fvisibility=default (src/libcbor/BUILD.py). */
#ifndef CBOR_API
#define CBOR_API
#endif
