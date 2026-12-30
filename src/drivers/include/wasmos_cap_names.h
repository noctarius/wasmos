/* wasmos_cap_names.h - the manifest name of every capability kind.
 *
 * One table for every reader of a package manifest's capability names: the
 * kernel, when it grants them (capability_kind_from_name), and a guest that
 * reads what a package declares (wasmos_wap_cap_mask, the workbench before it
 * starts a package for someone else). The values are WASMOS_CAP_*
 * (abi/constants.yaml), which the kernel's capability_kind_t equals
 * (capability.h asserts it). Depends on <stdint.h> and the generated
 * constants only. The packer validates names against its own list
 * (scripts/make_wasmos_app.py). */
#ifndef WASMOS_CAP_NAMES_H
#define WASMOS_CAP_NAMES_H
#include <stdint.h>
#include "../../../abi/generated/c/wasmos_constants.h"

typedef struct {
    const char* name;
    uint32_t kind; /* WASMOS_CAP_* */
} wasmos_cap_name_t;

static const wasmos_cap_name_t k_wasmos_cap_names[] = {
    {"io.port", WASMOS_CAP_IO_PORT},
    {"irq.route", WASMOS_CAP_IRQ_ROUTE},
    {"mmio.map", WASMOS_CAP_MMIO_MAP},
    {"dma.buffer", WASMOS_CAP_DMA_BUFFER},
    {"system.control", WASMOS_CAP_SYSTEM_CONTROL},
    {"subsystem.register", WASMOS_CAP_SUBSYSTEM_REGISTER},
    {"svc.class", WASMOS_CAP_SVC_CLASS_REGISTER},
    {"console.owner", WASMOS_CAP_CONSOLE_OWNER},
    {"spawn.grant", WASMOS_CAP_SPAWN_GRANT},
    {"svc.control", WASMOS_CAP_SVC_CONTROL},
    {"pci.config", WASMOS_CAP_PCI_CONFIG},
    {"rtc.efi", WASMOS_CAP_RTC_EFI},
    {"inventory.device", WASMOS_CAP_INVENTORY_DEVICE},
    {"inventory.storage", WASMOS_CAP_INVENTORY_STORAGE},
    {"keyring.register", WASMOS_CAP_KEYRING_REGISTER},
    {"keyring.admin", WASMOS_CAP_KEYRING_ADMIN},
    {"fs.inspect", WASMOS_CAP_FS_INSPECT},
    {"acpi.opregion", WASMOS_CAP_ACPI_OPREGION},
    {"apps.install", WASMOS_CAP_APPS_INSTALL},
    {"sysfs.register", WASMOS_CAP_SYSFS_REGISTER},
    {"keymap.set", WASMOS_CAP_KEYMAP_SET},
};

/* The kind named by the `len` bytes at `name` (not NUL-terminated), matched
 * exactly; -1 for a name that is no capability. ipc.basic is not a kind: every
 * process holds it, and it has no bit. */
static inline int32_t wasmos_cap_kind_from_name(const char* name, uint32_t len) {
    for (uint32_t i = 0; i < sizeof(k_wasmos_cap_names) / sizeof(k_wasmos_cap_names[0]); ++i) {
        const char* n = k_wasmos_cap_names[i].name;
        uint32_t j = 0;
        while (j < len && n[j] && n[j] == name[j])
            ++j;
        if (j == len && n[j] == '\0')
            return (int32_t)k_wasmos_cap_names[i].kind;
    }
    return -1;
}

/* The manifest name of kind `kind`, NULL for none. */
static inline const char* wasmos_cap_name_of(uint32_t kind) {
    for (uint32_t i = 0; i < sizeof(k_wasmos_cap_names) / sizeof(k_wasmos_cap_names[0]); ++i) {
        if (k_wasmos_cap_names[i].kind == kind)
            return k_wasmos_cap_names[i].name;
    }
    return 0;
}

#endif /* WASMOS_CAP_NAMES_H */
