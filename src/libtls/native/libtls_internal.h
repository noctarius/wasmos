/* libtls_internal.h - what the native files of libtls.wlp's payload share. */
#ifndef WASMOS_LIBTLS_INTERNAL_H
#define WASMOS_LIBTLS_INTERNAL_H

/* Set by the PSA external RNG (crypto_native.c) when the facade's randomness
 * callback fails. The TLS calls clear it before they run mbedTLS and read it
 * after a failure, so a failure that a missing entropy source caused answers
 * WASMOS_ERR_CRYPTO_NO_ENTROPY whatever mbedTLS code it surfaced as. */
extern int libtls_entropy_failed;

#endif
