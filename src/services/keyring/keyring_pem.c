/* keyring_pem.c - see keyring_pem.h. */
#include "keyring_pem.h"

#include "monocypher.h"

static const char k_begin[] = "-----BEGIN PUBLIC KEY-----";
static const char k_end[] = "-----END PUBLIC KEY-----";

/* RFC 8410: SEQUENCE { SEQUENCE { OID 1.3.101.112 } BIT STRING (32 bytes) }. */
static const uint8_t k_ed25519_prefix[12] = {
    0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
/* The DER encoding of OID 1.2.840.113549.1.1.1 (rsaEncryption), tag and length
 * included. */
static const uint8_t k_rsa_oid[11] = {
    0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01};

/* With KEYRING_PEM_COUNT_WORK (tests/unit/test_keyring_pem.c only) every
 * byte comparison the scan makes is counted, so a test can bound the work a
 * crafted bundle costs. */
#ifdef KEYRING_PEM_COUNT_WORK
uint64_t keyring_pem_work;
#define KEYRING_PEM_WORK() (++keyring_pem_work)
#else
#define KEYRING_PEM_WORK() ((void)0)
#endif

static int32_t find(const char* hay, uint32_t len, uint32_t from, const char* needle,
                    uint32_t needle_len) {
    for (uint32_t i = from; i + needle_len <= len; ++i) {
        uint32_t j = 0;
        while (j < needle_len && (KEYRING_PEM_WORK(), hay[i + j] == needle[j])) {
            ++j;
        }
        if (j == needle_len) {
            return (int32_t)i;
        }
    }
    return -1;
}

static int same(const char* a, const char* b, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        KEYRING_PEM_WORK();
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

/* Decode the base64 of pem[from, to) -- line breaks and blanks skipped,
 * '=' padding only at the end -- into `der`, at most `cap` bytes; with `der`
 * NULL, only count the bytes. Returns the decoded length (> 0), or -1 when the
 * text is not base64, decodes to nothing, or does not fit `cap`. */
static int32_t b64_decode(const char* pem, uint32_t from, uint32_t to, uint8_t* der, uint32_t cap) {
    uint32_t acc = 0;
    uint32_t bits = 0;
    uint32_t out = 0;
    uint32_t pad = 0;
    for (uint32_t i = from; i < to; ++i) {
        char c = pem[i];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') {
            continue;
        }
        if (c == '=') {
            ++pad;
            continue;
        }
        int v = b64_value(c);
        if (v < 0 || pad != 0) {
            return -1; /* not base64, or data after padding */
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (der) {
                if (out >= cap) {
                    return -1;
                }
                der[out] = (uint8_t)(acc >> bits);
            }
            ++out;
        }
    }
    if (pad > 2 || out == 0) {
        return -1;
    }
    return (int32_t)out;
}

int32_t keyring_pem_to_der(const char* pem, uint32_t len, uint8_t* der, uint32_t cap) {
    if (!pem || !der) {
        return -1;
    }
    int32_t begin = find(pem, len, 0, k_begin, (uint32_t)(sizeof(k_begin) - 1u));
    if (begin < 0) {
        return -1;
    }
    uint32_t body = (uint32_t)begin + (uint32_t)(sizeof(k_begin) - 1u);
    int32_t end = find(pem, len, body, k_end, (uint32_t)(sizeof(k_end) - 1u));
    if (end < 0) {
        return -1;
    }
    return b64_decode(pem, body, (uint32_t)end, der, cap);
}

int32_t keyring_pem_next_cert(const char* pem, uint32_t len, uint32_t* pos, uint8_t* der,
                              uint32_t cap) {
    static const char begin[] = "-----BEGIN ";
    static const char end[] = "-----END ";
    static const char dashes[] = "-----";
    static const char cert[] = "CERTIFICATE";
    const uint32_t begin_len = (uint32_t)(sizeof(begin) - 1u);
    const uint32_t end_len = (uint32_t)(sizeof(end) - 1u);
    const uint32_t dashes_len = (uint32_t)(sizeof(dashes) - 1u);
    const uint32_t cert_len = (uint32_t)(sizeof(cert) - 1u);
    if (!pem || !pos) {
        return 0;
    }
    /* Every step moves *pos past the bytes it looked at, and each byte is
     * looked at a bounded number of times: the walk is linear in len. */
    while (*pos < len) {
        int32_t at = find(pem, len, *pos, begin, begin_len);
        if (at < 0) {
            *pos = len;
            return 0;
        }
        /* The label runs to the "-----" that closes the BEGIN line. */
        uint32_t label = (uint32_t)at + begin_len;
        uint32_t label_end = label;
        while (label_end < len && pem[label_end] != '-' && pem[label_end] != '\n') {
            KEYRING_PEM_WORK();
            ++label_end;
        }
        if (label_end + dashes_len > len || !same(pem + label_end, dashes, dashes_len)) {
            *pos = label; /* not a BEGIN line */
            continue;
        }
        const uint32_t label_len = label_end - label;
        const uint32_t body = label_end + dashes_len;
        const int is_cert = label_len == cert_len && same(pem + label, cert, cert_len);
        /* The block ends at the first marker after its BEGIN line, which must
         * be "-----END <label>-----". Any other marker ends it unterminated,
         * and the walk resumes at that marker, so a BEGIN without an END never
         * swallows the block after it. */
        int32_t mark = find(pem, len, body, dashes, dashes_len);
        if (mark < 0) {
            *pos = len;
            return is_cert ? -1 : 0;
        }
        if ((uint32_t)mark + end_len > len || !same(pem + mark, end, end_len)) {
            *pos = (uint32_t)mark;
            if (is_cert) {
                return -1;
            }
            continue;
        }
        const uint32_t tail = (uint32_t)mark + end_len;
        if (tail + label_len + dashes_len > len || !same(pem + tail, pem + label, label_len) ||
            !same(pem + tail + label_len, dashes, dashes_len)) {
            *pos = tail; /* an END line of another label */
            if (is_cert) {
                return -1;
            }
            continue;
        }
        *pos = tail + label_len + dashes_len;
        if (!is_cert) {
            continue; /* another kind of block */
        }
        return b64_decode(pem, body, (uint32_t)mark, der, cap);
    }
    return 0;
}

int keyring_der_kind(const uint8_t* der, uint32_t len) {
    if (!der) {
        return KEYRING_KEY_UNKNOWN;
    }
    if (len == sizeof(k_ed25519_prefix) + 32u) {
        uint32_t i = 0;
        while (i < sizeof(k_ed25519_prefix) && der[i] == k_ed25519_prefix[i]) {
            ++i;
        }
        if (i == sizeof(k_ed25519_prefix)) {
            return KEYRING_KEY_ED25519;
        }
    }
    /* An RSA SubjectPublicKeyInfo names rsaEncryption in its AlgorithmIdentifier,
     * the first element of the outer SEQUENCE: within its first few bytes. */
    for (uint32_t i = 0; i + sizeof(k_rsa_oid) <= len && i < 16u; ++i) {
        uint32_t j = 0;
        while (j < sizeof(k_rsa_oid) && der[i + j] == k_rsa_oid[j]) {
            ++j;
        }
        if (j == sizeof(k_rsa_oid)) {
            return KEYRING_KEY_RSA;
        }
    }
    return KEYRING_KEY_UNKNOWN;
}

void keyring_key_id(const uint8_t* der, uint32_t len, uint8_t id[KEYRING_KEY_ID_LEN]) {
    uint8_t hash[32];
    crypto_blake2b(hash, sizeof(hash), der, len);
    for (uint32_t i = 0; i < KEYRING_KEY_ID_LEN; ++i) {
        id[i] = hash[i];
    }
}

int keyring_listing_next(const char* listing, uint32_t len, uint32_t* pos, char* name,
                         uint32_t cap) {
    if (!listing || !pos || !name || cap == 0u) {
        return 0;
    }
    while (*pos < len) {
        uint32_t start = *pos;
        uint32_t end = start;
        while (end < len && listing[end] != '\n') {
            ++end;
        }
        *pos = end < len ? end + 1u : end;
        uint32_t n = end - start;
        while (n > 0 && (listing[start + n - 1u] == '\r' || listing[start + n - 1u] == ' ')) {
            --n;
        }
        if (n < 5u || n + 1u > cap || listing[start + n - 1u] == '/') {
            continue;
        }
        const char* tail = &listing[start + n - 4u];
        if (tail[0] != '.' || tail[1] != 'p' || tail[2] != 'e' || tail[3] != 'm') {
            continue;
        }
        for (uint32_t i = 0; i < n; ++i) {
            name[i] = listing[start + i];
        }
        name[n] = '\0';
        return 1;
    }
    return 0;
}

static int hex_value(char c) {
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

int keyring_allow_next(const char* text, uint32_t len, uint32_t* pos,
                       uint8_t digest[KEYRING_DIGEST_LEN], char* path, uint32_t path_cap) {
    if (!text || !pos || !digest || !path || path_cap == 0u) {
        return 0;
    }
    while (*pos < len) {
        uint32_t start = *pos;
        uint32_t end = start;
        while (end < len && text[end] != '\n') {
            ++end;
        }
        *pos = end < len ? end + 1u : end;
        uint32_t n = end - start;
        while (n > 0 && (text[start + n - 1u] == '\r' || text[start + n - 1u] == ' ' ||
                         text[start + n - 1u] == '\t')) {
            --n;
        }
        if (n == 0 || text[start] == '#') {
            continue;
        }
        const uint32_t hex_len = 2u * KEYRING_DIGEST_LEN;
        if (n < hex_len ||
            (n > hex_len && text[start + hex_len] != ' ' && text[start + hex_len] != '\t')) {
            return -1;
        }
        for (uint32_t i = 0; i < KEYRING_DIGEST_LEN; ++i) {
            int hi = hex_value(text[start + 2u * i]);
            int lo = hex_value(text[start + 2u * i + 1u]);
            if (hi < 0 || lo < 0) {
                return -1;
            }
            digest[i] = (uint8_t)((hi << 4) | lo);
        }
        uint32_t from = start + hex_len;
        while (from < start + n && (text[from] == ' ' || text[from] == '\t')) {
            ++from;
        }
        uint32_t p = 0;
        while (from < start + n && p + 1u < path_cap) {
            path[p++] = text[from++];
        }
        path[p] = '\0';
        return 1;
    }
    return 0;
}

static const char k_hex_digits[] = "0123456789abcdef";

int32_t keyring_allow_line(const uint8_t digest[KEYRING_DIGEST_LEN], const char* path,
                           uint32_t path_len, char* out, uint32_t cap) {
    if (!digest || !out || (path_len > 0u && !path) || path_len > KEYRING_ALLOW_PATH_MAX) {
        return -1;
    }
    uint32_t need = 2u * KEYRING_DIGEST_LEN + (path_len > 0u ? 1u + path_len : 0u) + 1u;
    if (need > cap) {
        return -1;
    }
    uint32_t o = 0;
    for (uint32_t i = 0; i < KEYRING_DIGEST_LEN; ++i) {
        out[o++] = k_hex_digits[digest[i] >> 4];
        out[o++] = k_hex_digits[digest[i] & 15u];
    }
    if (path_len > 0u) {
        out[o++] = ' ';
        for (uint32_t i = 0; i < path_len; ++i) {
            unsigned char c = (unsigned char)path[i];
            out[o++] = (c < 0x20u || c == 0x7fu) ? '?' : (char)c;
        }
    }
    out[o++] = '\n';
    return (int32_t)o;
}

void keyring_key_file_name(const uint8_t id[KEYRING_KEY_ID_LEN], uint32_t variant, char out[13]) {
    static const char k_variants[] = "ghijklmnopqrstuvwxyz";
    for (uint32_t i = 0; i < 4u; ++i) {
        out[2u * i] = k_hex_digits[id[i] >> 4];
        out[2u * i + 1u] = k_hex_digits[id[i] & 15u];
    }
    if (variant > 0u && variant < KEYRING_KEY_FILE_VARIANTS) {
        out[7] = k_variants[variant - 1u];
    }
    out[8] = '.';
    out[9] = 'p';
    out[10] = 'e';
    out[11] = 'm';
    out[12] = '\0';
}

uint32_t keyring_allow_kept(const char* text, uint32_t len, char* out, uint32_t cap) {
    uint32_t written = 0;
    uint32_t pos = 0;
    if (!text || !out) {
        return 0;
    }
    while (pos < len) {
        uint32_t start = pos;
        while (pos < len && text[pos] != '\n') {
            ++pos;
        }
        uint32_t end = pos;
        if (pos < len) {
            ++pos;
        }
        /* A line keyring_allow_next reads as a digest is the table's. */
        uint8_t digest[KEYRING_DIGEST_LEN];
        char path[2];
        uint32_t probe = 0;
        int kind =
            keyring_allow_next(text + start, end - start, &probe, digest, path, sizeof(path));
        uint32_t n = end - start;
        while (n > 0u && (text[start + n - 1u] == '\r' || text[start + n - 1u] == ' ' ||
                          text[start + n - 1u] == '\t')) {
            --n;
        }
        if (kind == 1 || n == 0u || written + n + 1u > cap) {
            continue;
        }
        for (uint32_t i = 0; i < n; ++i) {
            out[written++] = text[start + i];
        }
        out[written++] = '\n';
    }
    return written;
}

int keyring_hex_prefix_match(const char* hex, uint32_t hex_len, const uint8_t* bytes,
                             uint32_t bytes_len) {
    if (!hex || !bytes || hex_len < 8u || hex_len > 2u * bytes_len) {
        return -1;
    }
    int match = 1;
    for (uint32_t i = 0; i < hex_len; ++i) {
        int v = hex_value(hex[i]);
        if (v < 0) {
            return -1;
        }
        uint8_t b = bytes[i / 2u];
        int nibble = (i & 1u) ? (b & 15) : (b >> 4);
        if (v != nibble) {
            match = 0;
        }
    }
    return match;
}

uint32_t keyring_listing_usable(const char* listing, uint32_t len, int cut) {
    if (!cut || !listing) {
        return cut ? 0u : len;
    }
    while (len > 0u && listing[len - 1u] != '\n') {
        --len;
    }
    return len;
}

int keyring_listing_chunk(int span_refused, int32_t bytes, int32_t next, uint32_t cap,
                          uint32_t* held) {
    if (span_refused) {
        return *held > 0u ? KEYRING_LISTING_CUT : KEYRING_LISTING_BAD;
    }
    if (bytes < 0 || next < 0 || *held > cap || (uint32_t)bytes > cap - *held) {
        return KEYRING_LISTING_BAD;
    }
    *held += (uint32_t)bytes;
    if (next == 0) {
        return KEYRING_LISTING_WHOLE;
    }
    return bytes == 0 || *held == cap ? KEYRING_LISTING_CUT : KEYRING_LISTING_MORE;
}
