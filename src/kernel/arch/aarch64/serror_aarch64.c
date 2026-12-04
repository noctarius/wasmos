#include "serror_aarch64.h"

/* ISS fields of an SError interrupt (ARM ARM D17.2.37). */
#define ESR_EC(esr) (((esr) >> 26) & 0x3Fu)
#define ESR_SERROR_IDS (1ull << 24)
#define ESR_SERROR_AET(esr) (((esr) >> 10) & 0x7u)
#define ESR_SERROR_DFSC(esr) ((esr) & 0x3Fu)

#define SERROR_DFSC_ASYNC 0x11u
#define SERROR_AET_CE 0x6u

/* Without FEAT_RAS the syndrome is not the RAS encoding, so no bit pattern in
 * it establishes that an error was corrected: every SError is fatal. With RAS,
 * only an architected syndrome (IDS = 0) of an asynchronous SError
 * (DFSC = 0x11) carries a meaningful AET, and of its values only CE -- an error
 * the hardware has already corrected, so no data was lost -- lets the PE
 * continue. UEO (uncorrected, not yet consumed) is survivable only with
 * memory-failure handling that contains the poisoned location when it is
 * consumed, which this kernel does not have: continuing would defer the failure
 * to whoever reads it next. UER is recoverable only by the consumer of the
 * data, which an asynchronous error does not identify; UC and UEU are not
 * containable; the rest are reserved. An IMPLEMENTATION DEFINED or
 * uncategorized syndrome says nothing, so it is fatal, which is also what a PE
 * without RAS reports. */
aarch64_serror_action_t aarch64_serror_classify(uint64_t esr, int ras_implemented) {
    if (!ras_implemented || ESR_EC(esr) != AARCH64_ESR_EC_SERROR || (esr & ESR_SERROR_IDS) != 0u ||
        ESR_SERROR_DFSC(esr) != SERROR_DFSC_ASYNC) {
        return AARCH64_SERROR_FATAL;
    }
    switch (ESR_SERROR_AET(esr)) {
    case SERROR_AET_CE:
        return AARCH64_SERROR_CONTINUE;
    default:
        return AARCH64_SERROR_FATAL;
    }
}
