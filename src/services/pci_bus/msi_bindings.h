/* msi_bindings.h - the functions whose interrupts pci-bus has programmed.
 *
 * One record per PCI function with a bound MSI or MSI-X entry, keyed by its
 * bus/device/function. A record stays claimed while any of its entries is bound
 * and is handed to a function's next driver when the previous one ended
 * (pci_bus.c, msi_bind). Pure bookkeeping: nothing here touches config space. */
#ifndef WASMOS_PCI_BUS_MSI_BINDINGS_H
#define WASMOS_PCI_BUS_MSI_BINDINGS_H

#include <stdint.h>

typedef struct {
    uint8_t in_use;
    uint8_t kind; /* WASMOS_PCI_MSI_KIND_* */
    uint16_t bdf;
    uint8_t cap_offset;
    int32_t owner_endpoint; /* the driver that claimed this function */
    uint32_t bound_mask;    /* entries currently unmasked */
} msi_binding_t;

/* The live record for `bdf`, or NULL. */
msi_binding_t* msi_binding_find(uint16_t bdf);

/* Claim a record for `bdf` (which has none), or NULL when no memory is left
 * for one. The pointer stays valid until the record is released. */
msi_binding_t* msi_binding_claim(uint16_t bdf, uint8_t kind, uint8_t cap, int32_t owner);

/* Return a record once its last entry is unbound. */
void msi_binding_release(msi_binding_t* binding);

#endif
