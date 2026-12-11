/* tinycbor-export.h - TinyCBOR's export header, which its CMake build generates
 * (libs/tinycbor/src/tinycbor-export.h.in). TinyCBOR is compiled straight into
 * the packer, libsys and the host tests, never as a shared library, so its API
 * carries no visibility attribute. */
#ifndef CBOR_API
#define CBOR_API
#endif
