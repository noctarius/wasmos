/* serror_aarch64.h - the disposition of an SError interrupt, decided from its
 * syndrome alone.
 *
 * An SError is asynchronous: the context it is taken in need not be the one
 * whose access raised it, so nothing here attributes an error to a process.
 * The decision is whether the PE may continue at all, which the RAS syndrome
 * in ESR_EL1 states (ARM ARM D17.2.37, ISS encoding for an SError interrupt).
 * Pure and free of system-register access, so the host unit suite runs it. */
#ifndef WASMOS_ARCH_AARCH64_SERROR_H
#define WASMOS_ARCH_AARCH64_SERROR_H

#include <stdint.h>

/* ESR_EL1 exception class of an SError interrupt. */
#define AARCH64_ESR_EC_SERROR 0x2Fu

typedef enum {
    /* The error was corrected: the interrupted context resumes. */
    AARCH64_SERROR_CONTINUE = 0,
    /* Uncorrected, or not described by an architected syndrome: the system
     * stops. */
    AARCH64_SERROR_FATAL = 1,
} aarch64_serror_action_t;

/* Disposition of the SError whose ESR_EL1 value is `esr`, on a PE that
 * implements FEAT_RAS (ID_AA64PFR0_EL1.RAS != 0) when `ras_implemented` is
 * non-zero. */
aarch64_serror_action_t aarch64_serror_classify(uint64_t esr, int ras_implemented);

#endif
