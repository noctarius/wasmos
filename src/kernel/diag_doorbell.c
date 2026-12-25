/* diag_doorbell.c - the diagnosis doorbell's option parser and the kernel's
 * claim on its UART. See diag_doorbell.h. */
#include "diag_doorbell.h"

/* The claim: written once on the boot CPU before any process exists
 * (diag_doorbell_claim), read-only afterwards. g_claimed is 0 until then. */
static uint8_t g_claimed;
static uint64_t g_base;
static uint32_t g_gsi;

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

int diag_doorbell_parse(const char* text, uint64_t* out_base, uint32_t* out_gsi) {
    if (!text || !out_base || !out_gsi) {
        return -1;
    }
    const char* p = text;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    uint64_t base = 0;
    uint32_t digits = 0;
    for (; hex_digit(*p) >= 0; ++p) {
        if (++digits > 16u) {
            return -1;
        }
        base = (base << 4) | (uint64_t)hex_digit(*p);
    }
    if (digits == 0u || *p != ',') {
        return -1;
    }
    ++p;
    uint64_t gsi = 0;
    digits = 0;
    for (; *p >= '0' && *p <= '9'; ++p) {
        gsi = gsi * 10u + (uint64_t)(*p - '0');
        if (++digits > 10u || gsi > 0xFFFFFFFFULL) {
            return -1;
        }
    }
    if (digits == 0u || *p != '\0') {
        return -1;
    }
    *out_base = base;
    *out_gsi = (uint32_t)gsi;
    return 0;
}

void diag_doorbell_claim(uint64_t base, uint32_t gsi) {
    g_base = base;
    g_gsi = gsi;
    g_claimed = 1;
}

int diag_doorbell_owns_region(uint64_t base, uint64_t length) {
    if (!g_claimed || length == 0u) {
        return 0;
    }
    uint64_t end = base + length;
    if (end < base) {
        end = UINT64_MAX;
    }
    return base < g_base + DIAG_DOORBELL_WINDOW && g_base < end;
}

int diag_doorbell_owns_irq(uint32_t gsi) {
    return g_claimed && gsi == g_gsi;
}
