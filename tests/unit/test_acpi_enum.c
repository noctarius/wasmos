/* test_acpi_enum.c - ACPI device enumeration (src/services/acpi_bus/acpi_enum.c).
 *
 * acpi_enumerate() runs against a platform the test implements: firmware memory
 * holding an XSDT, a FADT and a DSDT the test assembles from AML it encodes
 * itself, the RSDP's bytes, PCI configuration space as a register table, and
 * port I/O that reads as zero. What the enumerator publishes is collected and
 * asserted on.
 *
 * The DSDT has the shape firmware actually uses rather than the static form
 * QEMU generates: a `_CRS` that is a method returning a buffer, an `_STA` that
 * reads a PCI_Config operation region to decide whether a serial port exists.
 * A static `Name (_CRS, ...)` device is included as the control case both forms
 * must keep handling. The AML is assembled by the helpers below, so the fixture
 * carries no firmware vendor's tables.
 *
 * A failed check prints what was published against what was expected, then
 * aborts; main() prints "ok" only when every case ran to completion. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "acpi_enum.h"

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "test_acpi_enum: %s:%d: ", __FILE__, __LINE__);                        \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

/* ---- AML encoding --------------------------------------------------------- */

typedef struct {
    uint8_t b[4096];
    uint32_t n;
} aml_t;

static void put(aml_t* a, const void* p, uint32_t n) {
    CHECK(a->n + n <= sizeof(a->b), "AML fixture buffer too small");
    memcpy(a->b + a->n, p, n);
    a->n += n;
}

static void put8(aml_t* a, uint8_t v) {
    put(a, &v, 1);
}

static void put_aml(aml_t* a, const aml_t* src) {
    put(a, src->b, src->n);
}

/* PkgLength (ACPI 6.5 §20.2.4) for a package whose contents after the
 * PkgLength are `body` bytes: the encoded value counts its own bytes too. */
static void put_pkglen(aml_t* a, uint32_t body) {
    if (body + 1u < 0x40u) {
        put8(a, (uint8_t)(body + 1u));
        return;
    }
    uint32_t total = body + 2u;
    if (total < 0x1000u) {
        put8(a, (uint8_t)(0x40u | (total & 0x0Fu)));
        put8(a, (uint8_t)(total >> 4));
        return;
    }
    total = body + 3u;
    CHECK(total < 0x100000u, "AML package too large for the fixture");
    put8(a, (uint8_t)(0x80u | (total & 0x0Fu)));
    put8(a, (uint8_t)(total >> 4));
    put8(a, (uint8_t)(total >> 12));
}

/* opcode bytes, PkgLength, then `body`. */
static void put_pkg(aml_t* a, const uint8_t* op, uint32_t op_len, const aml_t* body) {
    put(a, op, op_len);
    put_pkglen(a, body->n);
    put_aml(a, body);
}

static void put_nameseg(aml_t* a, const char* seg) {
    CHECK(strlen(seg) == 4u, "name segment %s is not four characters", seg);
    put(a, seg, 4);
}

/* An integer in its shortest encoding: ZeroOp, OneOp, Byte/Word/DWordConst. */
static void put_int(aml_t* a, uint32_t v) {
    if (v == 0u) {
        put8(a, 0x00);
    } else if (v == 1u) {
        put8(a, 0x01);
    } else if (v <= 0xFFu) {
        put8(a, 0x0A);
        put8(a, (uint8_t)v);
    } else if (v <= 0xFFFFu) {
        put8(a, 0x0B);
        put8(a, (uint8_t)v);
        put8(a, (uint8_t)(v >> 8));
    } else {
        put8(a, 0x0C);
        for (int i = 0; i < 4; i++) {
            put8(a, (uint8_t)(v >> (8 * i)));
        }
    }
}

/* EisaId ("PNP0501") as the DWordConst ASL compiles it to (ACPI 6.5 §19.6.35). */
static void put_eisaid(aml_t* a, const char* id) {
    uint32_t vendor =
        ((uint32_t)(id[0] - '@') << 10) | ((uint32_t)(id[1] - '@') << 5) | (uint32_t)(id[2] - '@');
    uint32_t product = (uint32_t)strtoul(id + 3, NULL, 16);
    put8(a, 0x0C);
    put8(a, (uint8_t)(vendor >> 8));
    put8(a, (uint8_t)vendor);
    put8(a, (uint8_t)(product >> 8));
    put8(a, (uint8_t)product);
}

static void put_name_int(aml_t* a, const char* seg, uint32_t v) {
    put8(a, 0x08); /* NameOp */
    put_nameseg(a, seg);
    put_int(a, v);
}

static void put_name_eisaid(aml_t* a, const char* seg, const char* id) {
    put8(a, 0x08);
    put_nameseg(a, seg);
    put_eisaid(a, id);
}

/* A resource template: the descriptors in `desc` followed by an End Tag, as a
 * Buffer (BufferOp, PkgLength, BufferSize, bytes). */
static void put_template(aml_t* a, const aml_t* desc) {
    aml_t body = {0};
    aml_t bytes = {0};
    put_aml(&bytes, desc);
    put8(&bytes, 0x79); /* End Tag */
    put8(&bytes, 0x00);
    put_int(&body, bytes.n);
    put_aml(&body, &bytes);
    static const uint8_t op[] = {0x11}; /* BufferOp */
    put_pkg(a, op, sizeof(op), &body);
}

/* IO (Decode16, base, base, 1, len) (ACPI 6.5 §6.4.2.5). */
static void put_io_desc(aml_t* a, uint16_t base, uint8_t len) {
    const uint8_t d[] = {0x47,
                         0x01,
                         (uint8_t)base,
                         (uint8_t)(base >> 8),
                         (uint8_t)base,
                         (uint8_t)(base >> 8),
                         0x01,
                         len};
    put(a, d, sizeof(d));
}

/* IRQNoFlags () {line} (ACPI 6.5 §6.4.2.1). */
static void put_irq_desc(aml_t* a, uint32_t line) {
    uint16_t mask = (uint16_t)(1u << line);
    const uint8_t d[] = {0x22, (uint8_t)mask, (uint8_t)(mask >> 8)};
    put(a, d, sizeof(d));
}

/* Device (seg) { body } */
static void put_device(aml_t* a, const char* seg, const aml_t* terms) {
    aml_t body = {0};
    put_nameseg(&body, seg);
    put_aml(&body, terms);
    static const uint8_t op[] = {0x5B, 0x82}; /* DeviceOp */
    put_pkg(a, op, sizeof(op), &body);
}

/* Method (seg, 0, NotSerialized) { body } */
static void put_method(aml_t* a, const char* seg, const aml_t* terms) {
    aml_t body = {0};
    put_nameseg(&body, seg);
    put8(&body, 0x00); /* MethodFlags: no arguments, not serialized */
    put_aml(&body, terms);
    static const uint8_t op[] = {0x14}; /* MethodOp */
    put_pkg(a, op, sizeof(op), &body);
}

/* Name (_CRS, ResourceTemplate () { desc }) -- the static form. */
static void put_static_crs(aml_t* a, const aml_t* desc) {
    put8(a, 0x08);
    put_nameseg(a, "_CRS");
    put_template(a, desc);
}

/* Method (_CRS) { Name (TMP_, ResourceTemplate () { desc }) Return (TMP_) } --
 * the method form, building the buffer in a method-local object. */
static void put_method_crs(aml_t* a, const aml_t* desc) {
    aml_t terms = {0};
    put8(&terms, 0x08);
    put_nameseg(&terms, "TMP_");
    put_template(&terms, desc);
    put8(&terms, 0xA4); /* ReturnOp */
    put_nameseg(&terms, "TMP_");
    put_method(a, "_CRS", &terms);
}

/* Method (_STA) { Return (sta) } */
static void put_constant_sta(aml_t* a, uint32_t sta) {
    aml_t terms = {0};
    put8(&terms, 0xA4);
    put_int(&terms, sta);
    put_method(a, "_STA", &terms);
}

/* Method (_STA) {
 *     Store (\_SB.PCI0.PX13.DRSC, Local0)
 *     And (Local0, bit, Local0)
 *     If (LEqual (Local0, Zero)) { Return (Zero) } Else { Return (0x0F) }
 * } -- presence decided by a bit of a PCI_Config field, as chipset-integrated
 * serial ports are described. */
static void put_drsc_sta(aml_t* a, uint32_t bit) {
    aml_t terms = {0};
    static const uint8_t drsc_path[] = {0x5C,
                                        0x2F,
                                        0x04,
                                        '_',
                                        'S',
                                        'B',
                                        '_',
                                        'P',
                                        'C',
                                        'I',
                                        '0',
                                        'P',
                                        'X',
                                        '1',
                                        '3',
                                        'D',
                                        'R',
                                        'S',
                                        'C'};
    put8(&terms, 0x70); /* StoreOp */
    put(&terms, drsc_path, sizeof(drsc_path));
    put8(&terms, 0x60); /* Local0 */
    put8(&terms, 0x7B); /* AndOp */
    put8(&terms, 0x60);
    put_int(&terms, bit);
    put8(&terms, 0x60);
    aml_t then_part = {0};
    put8(&then_part, 0x93); /* LEqualOp */
    put8(&then_part, 0x60);
    put_int(&then_part, 0);
    put8(&then_part, 0xA4);
    put_int(&then_part, 0);
    static const uint8_t if_op[] = {0xA0};
    put_pkg(&terms, if_op, sizeof(if_op), &then_part);
    aml_t else_part = {0};
    put8(&else_part, 0xA4);
    put_int(&else_part, 0x0F);
    static const uint8_t else_op[] = {0xA1};
    put_pkg(&terms, else_op, sizeof(else_op), &else_part);
    put_method(a, "_STA", &terms);
}

/* ---- Firmware fixture ----------------------------------------------------- */

/* PCI function 00:01.3 holds the serial-port enable register at 0x90: bit 27
 * enables COM1, bit 31 COM2. */
#define PX13_BDF ((0u << 8) | (1u << 3) | 3u)
#define PX13_REG 0x90u
#define COM1_ENABLE 0x08000000u
#define COM2_ENABLE 0x80000000u

/* The DSDT's AML. ISA devices sit under a PCI root bridge whose function
 * 00:01.3 carries the serial-port enables, as on a PIIX4. KBD_ comes directly
 * before FDC0 on purpose: a reader that does not respect Device boundaries
 * takes FDC0's resources for KBD_. */
static void build_dsdt_aml(aml_t* out) {
    aml_t px13 = {0};
    put_name_int(&px13, "_ADR", 0x00010003u);
    /* OperationRegion (P13C, PCI_Config, 0x90, 4) */
    static const uint8_t opregion[] = {0x5B, 0x80, 'P', '1', '3', 'C', 0x02};
    put(&px13, opregion, sizeof(opregion));
    put_int(&px13, PX13_REG);
    put_int(&px13, 4);
    /* Field (P13C, DWordAcc, NoLock, Preserve) { DRSC, 32 } */
    aml_t field = {0};
    put_nameseg(&field, "P13C");
    put8(&field, 0x03);
    put_nameseg(&field, "DRSC");
    put_pkglen(&field, 32u - 1u); /* a NamedField's PkgLength is its bit count */
    static const uint8_t field_op[] = {0x5B, 0x81};
    put_pkg(&px13, field_op, sizeof(field_op), &field);

    aml_t kbd = {0};
    put_name_eisaid(&kbd, "_HID", "PNP0303");
    put_constant_sta(&kbd, 0x0F);
    aml_t kbd_res = {0};
    put_io_desc(&kbd_res, 0x60, 1);
    put_io_desc(&kbd_res, 0x64, 1);
    put_irq_desc(&kbd_res, 1);
    put_method_crs(&kbd, &kbd_res);

    aml_t fdc = {0};
    put_name_eisaid(&fdc, "_HID", "PNP0700");
    aml_t fdc_res = {0};
    put_io_desc(&fdc_res, 0x3F0, 6);
    put_irq_desc(&fdc_res, 6);
    put_static_crs(&fdc, &fdc_res);

    aml_t com1 = {0};
    put_name_eisaid(&com1, "_HID", "PNP0501");
    put_name_int(&com1, "_UID", 1);
    put_drsc_sta(&com1, COM1_ENABLE);
    aml_t com1_res = {0};
    put_io_desc(&com1_res, 0x3F8, 8);
    put_irq_desc(&com1_res, 4);
    put_method_crs(&com1, &com1_res);

    aml_t com2 = {0};
    put_name_eisaid(&com2, "_HID", "PNP0501");
    put_name_int(&com2, "_UID", 2);
    put_drsc_sta(&com2, COM2_ENABLE);
    aml_t com2_res = {0};
    put_io_desc(&com2_res, 0x2F8, 8);
    put_irq_desc(&com2_res, 3);
    put_method_crs(&com2, &com2_res);

    aml_t rtc = {0};
    put_name_eisaid(&rtc, "_HID", "PNP0B00");
    aml_t rtc_res = {0};
    put_io_desc(&rtc_res, 0x70, 2);
    put_irq_desc(&rtc_res, 8);
    put_static_crs(&rtc, &rtc_res);

    aml_t isa = {0};
    put_name_int(&isa, "_ADR", 0x00010000u);
    put_device(&isa, "KBD_", &kbd);
    put_device(&isa, "FDC0", &fdc);
    put_device(&isa, "COM1", &com1);
    put_device(&isa, "COM2", &com2);
    put_device(&isa, "RTC_", &rtc);

    aml_t pci0 = {0};
    put_name_eisaid(&pci0, "_HID", "PNP0A03");
    put_name_int(&pci0, "_ADR", 0);
    put_device(&pci0, "PX13", &px13);
    put_device(&pci0, "ISA_", &isa);

    aml_t sb = {0};
    static const uint8_t sb_path[] = {0x5C, '_', 'S', 'B', '_'};
    put(&sb, sb_path, sizeof(sb_path));
    put_device(&sb, "PCI0", &pci0);
    static const uint8_t scope_op[] = {0x10};
    put_pkg(out, scope_op, sizeof(scope_op), &sb);
}

/* Firmware memory: the XSDT, the FADT and the DSDT at fixed physical
 * addresses. The RSDP's physical address lies outside it: like the kernel's
 * preserved copy, the RSDP is reached through its bytes. */
#define FW_BASE 0x7FE00000u
#define FW_SIZE 0x4000u
#define XSDT_PHYS (FW_BASE + 0x000u)
#define FADT_PHYS (FW_BASE + 0x100u)
#define DSDT_PHYS (FW_BASE + 0x400u)
#define RSDP_PHYS 0x000F0000u

typedef struct {
    uint8_t mem[FW_SIZE];
    uint8_t rsdp[36];
    uint32_t pci_px13_reg;
    wasmos_acpi_device_desc_t published[16];
    uint32_t published_count;
} fixture_t;

static uint8_t checksum_fix(const uint8_t* p, uint32_t len) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) {
        sum = (uint8_t)(sum + p[i]);
    }
    return (uint8_t)(0u - sum);
}

static void put_le32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static void put_le64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static void sdt_header(uint8_t* t, const char* sig, uint32_t len, uint8_t rev) {
    memcpy(t, sig, 4);
    put_le32(t + 4, len);
    t[8] = rev;
    memcpy(t + 10, "WASMOS", 6);
    memcpy(t + 16, "TESTFW  ", 8);
    put_le32(t + 24, 1);
    memcpy(t + 28, "WTST", 4);
    put_le32(t + 32, 1);
}

static void build_firmware(fixture_t* fx, uint32_t pci_px13_reg) {
    memset(fx, 0, sizeof(*fx));
    fx->pci_px13_reg = pci_px13_reg;

    aml_t aml = {0};
    build_dsdt_aml(&aml);
    uint8_t* dsdt = fx->mem + (DSDT_PHYS - FW_BASE);
    uint32_t dsdt_len = 36u + aml.n;
    CHECK(DSDT_PHYS - FW_BASE + dsdt_len <= FW_SIZE, "DSDT does not fit the fixture");
    sdt_header(dsdt, "DSDT", dsdt_len, 2);
    memcpy(dsdt + 36, aml.b, aml.n);
    dsdt[9] = checksum_fix(dsdt, dsdt_len);

    /* FADT revision 6 (276 bytes): DSDT at 40 and X_DSDT at 140, the PIIX4's
     * power-management blocks at 0xB000. */
    uint8_t* fadt = fx->mem + (FADT_PHYS - FW_BASE);
    sdt_header(fadt, "FACP", 276, 6);
    put_le32(fadt + 40, DSDT_PHYS);
    put_le32(fadt + 56, 0xB000); /* PM1a_EVT_BLK */
    put_le32(fadt + 64, 0xB004); /* PM1a_CNT_BLK */
    put_le32(fadt + 76, 0xB008); /* PM_TMR_BLK */
    fadt[88] = 4;                /* PM1_EVT_LEN */
    fadt[89] = 2;                /* PM1_CNT_LEN */
    fadt[91] = 4;                /* PM_TMR_LEN */
    fadt[131] = 6;               /* FADT minor version */
    put_le64(fadt + 140, DSDT_PHYS);
    fadt[9] = checksum_fix(fadt, 276);

    uint8_t* xsdt = fx->mem + (XSDT_PHYS - FW_BASE);
    sdt_header(xsdt, "XSDT", 36 + 8, 1);
    put_le64(xsdt + 36, FADT_PHYS);
    xsdt[9] = checksum_fix(xsdt, 36 + 8);

    uint8_t* r = fx->rsdp;
    memcpy(r, "RSD PTR ", 8);
    memcpy(r + 9, "WASMOS", 6);
    r[15] = 2;            /* revision */
    put_le32(r + 20, 36); /* length */
    put_le64(r + 24, XSDT_PHYS);
    r[8] = checksum_fix(r, 20);
    r[32] = checksum_fix(r, 36);
}

static int fx_rsdp(void* ctx, uint64_t* phys, const uint8_t** bytes, uint32_t* len) {
    fixture_t* fx = (fixture_t*)ctx;
    *phys = RSDP_PHYS;
    *bytes = fx->rsdp;
    *len = sizeof(fx->rsdp);
    return 0;
}

static const uint8_t* fx_map(void* ctx, uint64_t phys, uint32_t size) {
    fixture_t* fx = (fixture_t*)ctx;
    if (phys < FW_BASE || phys + size > (uint64_t)FW_BASE + FW_SIZE) {
        return NULL;
    }
    return fx->mem + (phys - FW_BASE);
}

static int fx_pci_read32(void* ctx, uint32_t seg, uint32_t bdf, uint32_t reg, uint32_t* out) {
    fixture_t* fx = (fixture_t*)ctx;
    if (seg == 0 && bdf == PX13_BDF && reg == PX13_REG) {
        *out = fx->pci_px13_reg;
    } else {
        *out = 0xFFFFFFFFu;
    }
    return 0;
}

static int fx_pci_write32(void* ctx, uint32_t seg, uint32_t bdf, uint32_t reg, uint32_t value) {
    fixture_t* fx = (fixture_t*)ctx;
    if (seg == 0 && bdf == PX13_BDF && reg == PX13_REG) {
        fx->pci_px13_reg = value;
    }
    return 0;
}

static int fx_io_read(void* ctx, uint32_t port, uint32_t width, uint32_t* out) {
    (void)ctx;
    (void)port;
    (void)width;
    *out = 0;
    return 0;
}

static int fx_io_write(void* ctx, uint32_t port, uint32_t width, uint32_t value) {
    (void)ctx;
    (void)port;
    (void)width;
    (void)value;
    return 0;
}

/* A clock that advances a microsecond per reading: monotonic, as uACPI
 * requires, without depending on the host's time. */
static uint64_t fx_now_ns(void* ctx) {
    static uint64_t now;
    (void)ctx;
    now += 1000u;
    return now;
}

static void fx_stall_us(void* ctx, uint32_t us) {
    (void)ctx;
    (void)us;
}

static void fx_sleep_ms(void* ctx, uint64_t ms) {
    (void)ctx;
    (void)ms;
}

static int fx_publish(void* ctx, const wasmos_acpi_device_desc_t* desc) {
    fixture_t* fx = (fixture_t*)ctx;
    CHECK(fx->published_count < sizeof(fx->published) / sizeof(fx->published[0]),
          "more devices published than the fixture describes");
    fx->published[fx->published_count++] = *desc;
    return 0;
}

static uint32_t enumerate(fixture_t* fx) {
    const acpi_platform_t platform = {
        .ctx = fx,
        .rsdp = fx_rsdp,
        .map = fx_map,
        .pci_read32 = fx_pci_read32,
        .pci_write32 = fx_pci_write32,
        .io_read = fx_io_read,
        .io_write = fx_io_write,
        .now_ns = fx_now_ns,
        .stall_us = fx_stall_us,
        .sleep_ms = fx_sleep_ms,
        .publish = fx_publish,
    };
    return acpi_enumerate(&platform);
}

static void dump_published(const fixture_t* fx) {
    for (uint32_t i = 0; i < fx->published_count; i++) {
        const wasmos_acpi_device_desc_t* d = &fx->published[i];
        fprintf(stderr, "  published %s windows=%u", d->hid, (unsigned)d->window_count);
        for (uint32_t w = 0; w < d->window_count; w++) {
            fprintf(stderr,
                    " [%s 0x%llX+%u]",
                    d->windows[w].kind == WASMOS_REGION_GRANT_IO ? "io" : "mmio",
                    (unsigned long long)d->windows[w].base,
                    (unsigned)d->windows[w].length);
        }
        fprintf(stderr, " irq=%d\n", d->irq == WASMOS_ACPI_NO_IRQ ? -1 : (int)d->irq);
    }
}

/* The devices published with `hid`, and the first of them. */
static uint32_t count_hid(const fixture_t* fx, const char* hid,
                          const wasmos_acpi_device_desc_t** first) {
    uint32_t n = 0;
    *first = NULL;
    for (uint32_t i = 0; i < fx->published_count; i++) {
        if (strcmp(fx->published[i].hid, hid) == 0) {
            if (!*first) {
                *first = &fx->published[i];
            }
            n++;
        }
    }
    return n;
}

static void expect_io_window(const fixture_t* fx, const wasmos_acpi_device_desc_t* d, uint32_t idx,
                             uint64_t base, uint32_t length) {
    if (d->window_count <= idx || d->windows[idx].kind != WASMOS_REGION_GRANT_IO ||
        d->windows[idx].base != base || d->windows[idx].length != length) {
        dump_published(fx);
        CHECK(0,
              "%s window %u: expected io 0x%llX+%u",
              d->hid,
              (unsigned)idx,
              (unsigned long long)base,
              (unsigned)length);
    }
}

static void expect_irq(const fixture_t* fx, const wasmos_acpi_device_desc_t* d, uint32_t irq) {
    if (d->irq != irq) {
        dump_published(fx);
        CHECK(0, "%s: expected irq %u", d->hid, (unsigned)irq);
    }
}

/* ---- Cases ---------------------------------------------------------------- */

/* A static `Name (_CRS, ResourceTemplate ...)`, the form QEMU's generated DSDT
 * uses, yields the template's windows and interrupt. */
static void test_static_crs_device_is_published_with_its_resources(void) {
    static fixture_t fx;
    build_firmware(&fx, COM1_ENABLE);
    (void)enumerate(&fx);
    const wasmos_acpi_device_desc_t* rtc = NULL;
    if (count_hid(&fx, "PNP0B00", &rtc) != 1u) {
        dump_published(&fx);
        CHECK(0, "the RTC (static _CRS) was not published exactly once");
    }
    expect_io_window(&fx, rtc, 0, 0x70, 2);
    expect_irq(&fx, rtc, 8);
}

/* Regression: #474 -- a device whose _CRS is a method got the resources of the
 * next device's static _CRS: acpi-bus searched the bytes after `_HID` for a
 * static template with no regard for Device boundaries, so on Bochs the PS/2
 * keyboard and mouse were granted another device's ports and IRQ, their IRQ
 * routing failed, and the mouse driver restart-looped. */
static void test_method_crs_yields_the_devices_own_resources(void) {
    static fixture_t fx;
    build_firmware(&fx, COM1_ENABLE);
    (void)enumerate(&fx);
    const wasmos_acpi_device_desc_t* kbd = NULL;
    if (count_hid(&fx, "PNP0303", &kbd) != 1u) {
        dump_published(&fx);
        CHECK(0, "the keyboard (method _CRS) was not published exactly once");
    }
    expect_io_window(&fx, kbd, 0, 0x60, 1);
    expect_io_window(&fx, kbd, 1, 0x64, 1);
    expect_irq(&fx, kbd, 1);
}

/* Regression: #474 -- a serial port whose _STA reads a PCI_Config field and
 * whose _CRS is a method was never published: no static template followed its
 * `_HID`, so acpi-bus dropped it silently, no serial driver started, and COM1
 * input never reached the CLI under Bochs. Only the enabled port may appear;
 * the disabled one's _STA reports it absent. */
static void test_serial_port_present_per_sta_is_published(void) {
    static fixture_t fx;
    build_firmware(&fx, COM1_ENABLE);
    (void)enumerate(&fx);
    const wasmos_acpi_device_desc_t* com = NULL;
    uint32_t n = count_hid(&fx, "PNP0501", &com);
    if (n != 1u) {
        dump_published(&fx);
        CHECK(0, "expected exactly one serial port (COM1 enabled, COM2 not), got %u", (unsigned)n);
    }
    expect_io_window(&fx, com, 0, 0x3F8, 8);
    expect_irq(&fx, com, 4);
}

/* The other half of _STA: with the enable register reading COM2's bit instead,
 * COM2 is the port published and COM1 is absent. */
static void test_sta_follows_the_hardware_register(void) {
    static fixture_t fx;
    build_firmware(&fx, COM2_ENABLE);
    (void)enumerate(&fx);
    const wasmos_acpi_device_desc_t* com = NULL;
    uint32_t n = count_hid(&fx, "PNP0501", &com);
    if (n != 1u) {
        dump_published(&fx);
        CHECK(0, "expected exactly one serial port (COM2 enabled, COM1 not), got %u", (unsigned)n);
    }
    expect_io_window(&fx, com, 0, 0x2F8, 8);
    expect_irq(&fx, com, 3);
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_static_crs_device_is_published_with_its_resources),
        WASMOS_TEST_CASE(test_method_crs_yields_the_devices_own_resources),
        WASMOS_TEST_CASE(test_serial_port_present_per_sta_is_published),
        WASMOS_TEST_CASE(test_sta_follows_the_hardware_register),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_acpi_enum: ok\n");
    return 0;
}
