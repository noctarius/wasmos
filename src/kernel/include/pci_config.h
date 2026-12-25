/* pci_config.h - PCI configuration space access (mechanism 1, ports 0xCF8/0xCFC)
 * and the quiesce of a dead driver's function.
 *
 * The kernel is the only process that touches the two ports. An access is a
 * write of the address port followed by an access of the data port, so two
 * writers interleaving would each reach the other's register: pci-bus reaches
 * config space through the pci_config_read / pci_config_write host calls
 * (abi/hostcalls.yaml), which serialise on the same lock as the quiesce.
 *
 * A function is named by its routing id, bdf = bus << 8 | device << 3 |
 * function. Registers are 32-bit and dword-aligned; reg & 0xFC is used. */
#ifndef WASMOS_PCI_CONFIG_H
#define WASMOS_PCI_CONFIG_H

#include <stdint.h>

/* Reads the dword at `reg`. An absent function reads all-ones. */
uint32_t pci_config_read32(uint16_t bdf, uint8_t reg);

/* Writes the dword at `reg`. */
void pci_config_write32(uint16_t bdf, uint8_t reg, uint32_t value);

/* Writes the low `width` bytes (1, 2 or 4) of `value` at `reg` as one access
 * of that width, leaving the dword's other bytes unwritten (a status register
 * beside a control register holds write-1-to-clear bits). Returns 0, or -1
 * without an access for another width or a `reg` not aligned to `width`. */
int pci_config_write_width(uint16_t bdf, uint8_t reg, uint32_t width, uint32_t value);

/* Stops a function from reaching memory or raising interrupts on its own:
 * clears Bus Master Enable, sets INTx Disable, and clears the enable bit of its
 * MSI and MSI-X capabilities, then reads the command register back so the
 * writes have reached the device. Status bits are written as zero, which
 * leaves their write-1-to-clear state alone. Returns 1 when the function is
 * present and was quiesced, 0 when it reads as absent.
 *
 * What this does not undo is the device's own state: its queues still name the
 * old frames, so the next driver must reset the device before it turns bus
 * mastering back on (an MSI bind through pci-bus does). */
int pci_quiesce_function(uint16_t bdf);

/* The kernel's record of which process drives which function. A function is
 * UNMANAGED until a spawn profile names it (DEVMGR_CAP_PCI_FUNCTION), OWNED by
 * that process while it lives, and RETIRED once the reap has quiesced it, until
 * a new driver names it. A function no profile ever named stays unmanaged:
 * drivers spawned without a descriptor cannot name theirs, and are not refused.
 *
 * pci_function_attach records context_id as the function's driver, from its
 * spawn profile. Returns 0, or -1 when the table is full. */
int pci_function_attach(uint32_t context_id, uint16_t bdf);

/* Quiesces the function context_id drives, if any, retires it and logs it --
 * all under the config lock, so no checked write lands between the quiesce and
 * the retirement. The reap path calls this before it releases the context's
 * DMA regions and borrows, so no frame the device could still write is
 * recycled while it can. Returns 1 when the context drove a function, which
 * can no longer master: bus mastering is off, or the function is gone from
 * config space. Returns 0 when it drove none, and then nothing stops a device
 * it programmed (#785). */
int pci_quiesce_context(uint32_t context_id, uint32_t pid);

/* The function context_id drives, from its spawn profile: 0 with *out_bdf set,
 * or -1 when it drives none. Kernel-internal; callers report their own code. */
int pci_function_of_context(uint32_t context_id, uint16_t* out_bdf);

/* Whether context_id may drive `bdf`: 0 for an unmanaged function or one it
 * owns, WASMOS_ERR_MSI_NOT_FUNCTION_DRIVER for one another process owns or one
 * retired at its driver's reap. */
int32_t pci_function_check(uint32_t context_id, uint16_t bdf);

/* pci_config_write32 on behalf of context_id: performed only when
 * pci_function_check allows it, judged under the same lock as the write and as
 * the quiesce, so a request from a driver that has since been reaped cannot
 * turn bus mastering or MSI back on. Returns 0 or pci_function_check's
 * refusal. */
int32_t pci_config_write_checked(uint32_t context_id, uint16_t bdf, uint8_t reg, uint32_t value);

/* The pci_config_read host call for context_id, decided and performed here so
 * every caller shares one decision. holds_pci_config is whether the context
 * holds the pci.config capability, which reads any function. Without it the
 * context may read only a function it OWNS -- one its spawn profile named
 * (pci_function_attach) and that has not been retired -- which is how a driver
 * walks its own device's capability list (virtio-modern finds its register
 * blocks there). Writes stay pci.config-only. Returns 0 with *out set,
 * WASMOS_INVAL for a bdf above 0xFFFF or a register above 0xFC or not
 * dword-aligned, or WASMOS_ERR_KERNEL_NOT_AUTHORIZED; *out is untouched on
 * failure. */
int32_t pci_config_guest_read(uint32_t context_id, int holds_pci_config, uint32_t bdf, uint32_t reg,
                              uint32_t* out);

#endif
