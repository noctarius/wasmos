/* libcompress_probe - checks of libcompress.wlp (wasmos/libcompress.h;
 * docs/architecture/41-dynamic-libraries.md): a position-independent main
 * module that takes the library from the sysroot (-lcompress), and with it
 * the codec libraries libcompress.wlp needs.
 *
 * Prints "libcompress_probe: methods 0x<mask>", then
 * "libcompress_probe: <name> ok" for each check that matched its expected
 * answer, "libcompress_probe: <name> FAIL rc <code> <value>" with what it got
 * for one that did not, and then "libcompress_probe: <passed> passed
 * <failed> failed". A method the build does not carry is checked for
 * WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD under the same name, so the checks
 * are the same in every configuration. The file checks write under
 * /tmp/lcprobe (the tmpfs root) and remove what they wrote. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wasmos/api.h"
#include "wasmos/libcompress.h"

#define DATA_LEN 16384u
#define DIR "/tmp/lcprobe"

static int g_passed;
static int g_failed;

static uint8_t g_data[DATA_LEN];
static uint8_t g_z[DATA_LEN * 2u];
static uint8_t g_back[DATA_LEN];

/* Records check `name`: passed when `rc` is `want_rc` and `ok` holds; `value`
 * is printed with a failure. */
static void check(const char* name, int32_t rc, int32_t want_rc, int ok, uint32_t value) {
    if (rc == want_rc && ok) {
        ++g_passed;
        printf("libcompress_probe: %s ok\n", name);
        return;
    }
    ++g_failed;
    printf("libcompress_probe: %s FAIL rc %d %u\n", name, (int)rc, (unsigned)value);
}

static int carried(uint32_t method) {
    return (wasmos_compress_methods() & (1u << method)) != 0u;
}

/* Compresses g_data with `method` at level 1 (xz's preset 6 encoder alone
 * needs about 94 MiB) and decompresses it again, one shot; a method the
 * build lacks must answer UNSUPPORTED_METHOD. */
static void round_trip(const char* name, uint32_t method) {
    uint32_t len = 0u, n = 0u;
    int32_t rc = wasmos_compress_compress(method, 1, g_data, DATA_LEN, g_z, sizeof(g_z), &len);
    if (!carried(method)) {
        check(name, rc, WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD, len == 0u, len);
        return;
    }
    if (rc != WASMOS_ERR_NONE) {
        check(name, rc, WASMOS_ERR_NONE, 0, len);
        return;
    }
    rc = wasmos_compress_decompress(method, g_z, len, g_back, sizeof(g_back), &n);
    check(name, rc, WASMOS_ERR_NONE, n == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0, n);
}

/* A gzip stream compressed and decompressed by streams, 100 bytes in and 64
 * out per step, decoded through AUTO. */
static void streams(void) {
    wasmos_compress_stream_t* s = NULL;
    uint32_t in = 0u, out = 0u;
    int32_t rc = wasmos_compress_new(
        WASMOS_COMPRESS_GZIP, WASMOS_COMPRESS_ENCODE, WASMOS_COMPRESS_LEVEL_DEFAULT, &s);
    while (rc == WASMOS_ERR_NONE) {
        uint32_t give = DATA_LEN - in < 100u ? DATA_LEN - in : 100u;
        uint32_t mode = in + give == DATA_LEN ? WASMOS_COMPRESS_FINISH : WASMOS_COMPRESS_RUN;
        uint32_t room = sizeof(g_z) - out < 64u ? (uint32_t)sizeof(g_z) - out : 64u;
        uint32_t c = 0u, p = 0u;
        rc = wasmos_compress_step(s, g_data + in, give, &c, g_z + out, room, &p, mode);
        in += c;
        out += p;
    }
    wasmos_compress_free(s);
    check("stream-compress", rc, WASMOS_COMPRESS_END, in == DATA_LEN, out);
    uint32_t zlen = out;
    s = NULL;
    in = 0u;
    out = 0u;
    rc = wasmos_compress_new(WASMOS_COMPRESS_AUTO, WASMOS_COMPRESS_DECODE, 0, &s);
    while (rc == WASMOS_ERR_NONE) {
        uint32_t give = zlen - in < 100u ? zlen - in : 100u;
        uint32_t mode = in + give == zlen ? WASMOS_COMPRESS_FINISH : WASMOS_COMPRESS_RUN;
        uint32_t room = DATA_LEN - out < 64u ? DATA_LEN - out : 64u;
        uint32_t c = 0u, p = 0u;
        rc = wasmos_compress_step(s, g_z + in, give, &c, g_back + out, room, &p, mode);
        in += c;
        out += p;
    }
    uint32_t method = 0u;
    (void)wasmos_compress_method(s, &method);
    wasmos_compress_free(s);
    check("stream-decompress",
          rc,
          WASMOS_COMPRESS_END,
          out == DATA_LEN && method == WASMOS_COMPRESS_GZIP &&
              memcmp(g_back, g_data, DATA_LEN) == 0,
          out);
}

/* A zstd frame whose header asks for a 1 GiB window: TOO_LARGE under the
 * default limit, or UNSUPPORTED_METHOD without zstd. */
static void limit(void) {
    static const uint8_t k_frame[] = {
        0x28, 0xb5, 0x2f, 0xfd, 0x00, 20u << 3, 0x09, 0x00, 0x00, 'z'};
    uint32_t n = 0u;
    int32_t rc =
        wasmos_compress_decompress(WASMOS_COMPRESS_ZSTD, k_frame, sizeof(k_frame), g_back, 64u, &n);
    check("limit",
          rc,
          carried(WASMOS_COMPRESS_ZSTD) ? WASMOS_ERR_COMPRESS_TOO_LARGE
                                        : WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD,
          1,
          n);
}

/* The zip methods, each added to the archive when carried and refused with
 * UNSUPPORTED_METHOD when not. */
static const uint32_t k_zip_methods[] = {
    WASMOS_COMPRESS_ZIP_STORE,
    WASMOS_COMPRESS_ZIP_DEFLATE,
    WASMOS_COMPRESS_ZIP_BZIP2,
    WASMOS_COMPRESS_ZIP_LZMA,
    WASMOS_COMPRESS_ZIP_ZSTD,
    WASMOS_COMPRESS_ZIP_XZ,
};
#define ZIP_METHODS (sizeof(k_zip_methods) / sizeof(k_zip_methods[0]))

/* Writes the archive, every entry at level 1; returns a malloc'd copy of its
 * bytes. */
static uint8_t* zip_write(uint32_t* len, uint32_t* added) {
    wasmos_compress_zip_t* zip = NULL;
    int32_t rc = wasmos_compress_zip_create(&zip);
    int ok = 1;
    *added = 0u;
    for (size_t i = 0; rc == WASMOS_ERR_NONE && i < ZIP_METHODS; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "m%u.bin", (unsigned)k_zip_methods[i]);
        int32_t r = wasmos_compress_zip_add(
            zip, name, (uint32_t)strlen(name), g_data, DATA_LEN, k_zip_methods[i], 1, 1700000000);
        if (r == WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD) {
            continue;
        }
        rc = r;
        ++*added;
    }
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_add(
            zip, "../evil.txt", 11u, g_data, 10u, WASMOS_COMPRESS_ZIP_DEFLATE, 1, 0);
    }
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_finish(zip);
    }
    const uint8_t* data = NULL;
    uint8_t* copy = NULL;
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_data(zip, &data, len);
    }
    if (rc == WASMOS_ERR_NONE) {
        copy = malloc(*len);
        ok = copy != NULL;
        if (ok) {
            memcpy(copy, data, *len);
        }
    }
    wasmos_compress_zip_free(zip);
    check("zip-write", rc, WASMOS_ERR_NONE, ok, *added);
    return copy;
}

/* Patches the 32-bit field at `at` of every local and central header. */
static void patch_headers(uint8_t* z, uint32_t len, uint32_t local_at, uint32_t central_at,
                          uint32_t width, uint32_t value) {
    for (uint32_t k = 0; k + 46u <= len; ++k) {
        uint32_t sig = (uint32_t)z[k] | (uint32_t)z[k + 1] << 8 | (uint32_t)z[k + 2] << 16 |
                       (uint32_t)z[k + 3] << 24;
        uint32_t at = sig == 0x04034b50u ? local_at : sig == 0x02014b50u ? central_at : 0u;
        for (uint32_t b = 0; at != 0u && b < width; ++b) {
            z[k + at + b] = (uint8_t)(value >> (8u * b));
        }
    }
}

static void zips(void) {
    uint32_t len = 0u, added = 0u;
    uint8_t* bytes = zip_write(&len, &added);
    if (!bytes) {
        return;
    }
    wasmos_compress_zip_t* zip = NULL;
    uint32_t count = 0u;
    int32_t rc = wasmos_compress_zip_open(bytes, len, &zip);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_count(zip, &count);
    }
    int same = rc == WASMOS_ERR_NONE && count == added + 1u;
    for (uint32_t i = 0; same && i < added; ++i) {
        uint32_t n = 0u;
        rc = wasmos_compress_zip_read(zip, i, g_back, sizeof(g_back), &n);
        same = rc == WASMOS_ERR_NONE && n == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0;
    }
    check("zip-read", rc, WASMOS_ERR_NONE, same, count);

    /* The deflate entry (index 1) in 1000-byte entry reads. */
    uint32_t total = 0u;
    rc = wasmos_compress_zip_entry_open(zip, 1u);
    while (rc == WASMOS_ERR_NONE) {
        uint32_t p = 0u;
        rc = wasmos_compress_zip_entry_read(
            zip, g_back + total, DATA_LEN - total < 1000u ? DATA_LEN - total : 1000u, &p);
        total += p;
    }
    wasmos_compress_zip_entry_close(zip);
    check("zip-entry-read",
          rc,
          WASMOS_COMPRESS_END,
          total == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0,
          total);

    /* Extraction: the safe entry, read back from the file; the "../" one
     * refused before anything is created. */
    (void)mkdir("/tmp", 0755);
    (void)mkdir(DIR, 0755);
    rc = wasmos_compress_zip_extract(zip, 1u, DIR, (uint32_t)strlen(DIR));
    size_t got = 0u;
    if (rc == WASMOS_ERR_NONE) {
        FILE* f = fopen(DIR "/m8.bin", "rb");
        if (f) {
            got = fread(g_back, 1u, sizeof(g_back), f);
            fclose(f);
        }
        (void)remove(DIR "/m8.bin");
    }
    check("zip-extract",
          rc,
          WASMOS_ERR_NONE,
          got == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0,
          (uint32_t)got);
    rc = wasmos_compress_zip_extract(zip, added, DIR, (uint32_t)strlen(DIR));
    struct stat st;
    check("zip-slip", rc, WASMOS_ERR_COMPRESS_UNSAFE_NAME, stat("/tmp/evil.txt", &st) != 0, 0u);
    wasmos_compress_zip_free(zip);

    /* The deflate entry's declared size lowered to 100 bytes: decoding
     * stops at the 101st byte, before the CRC is compared. */
    uint8_t* bomb = malloc(len);
    if (bomb) {
        memcpy(bomb, bytes, len);
        uint32_t n = 0u;
        /* Every entry: compressed size untouched, uncompressed 100. */
        patch_headers(bomb, len, 22u, 24u, 4u, 100u);
        rc = wasmos_compress_zip_open(bomb, len, &zip);
        if (rc == WASMOS_ERR_NONE) {
            rc = wasmos_compress_zip_read(zip, 1u, g_back, sizeof(g_back), &n);
            wasmos_compress_zip_free(zip);
        }
        check("zip-bomb", rc, WASMOS_ERR_COMPRESS_OVERSIZE, n == 0u, n);
        /* Encrypted (general purpose bit 0) and an unknown method (98). */
        memcpy(bomb, bytes, len);
        patch_headers(bomb, len, 6u, 8u, 2u, 1u);
        rc = wasmos_compress_zip_open(bomb, len, &zip);
        if (rc == WASMOS_ERR_NONE) {
            rc = wasmos_compress_zip_read(zip, 1u, g_back, sizeof(g_back), &n);
            wasmos_compress_zip_free(zip);
        }
        check("zip-encrypted", rc, WASMOS_ERR_COMPRESS_ENCRYPTED, 1, n);
        memcpy(bomb, bytes, len);
        patch_headers(bomb, len, 8u, 10u, 2u, 98u);
        rc = wasmos_compress_zip_open(bomb, len, &zip);
        if (rc == WASMOS_ERR_NONE) {
            rc = wasmos_compress_zip_read(zip, 1u, g_back, sizeof(g_back), &n);
            wasmos_compress_zip_free(zip);
        }
        check("zip-unsupported", rc, WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD, 1, n);
        /* The archive without its last byte. */
        zip = NULL;
        rc = wasmos_compress_zip_open(bytes, len - 1u, &zip);
        check("zip-truncated", rc, WASMOS_ERR_COMPRESS_FORMAT, zip == NULL, 0u);
        free(bomb);
    }

    /* An archive written to a file and read from it. */
    rc = wasmos_compress_zip_create_path(DIR "/a.zip", (uint32_t)strlen(DIR "/a.zip"), &zip);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_add(zip,
                                     "f",
                                     1u,
                                     g_data,
                                     DATA_LEN,
                                     WASMOS_COMPRESS_ZIP_DEFLATE,
                                     WASMOS_COMPRESS_LEVEL_DEFAULT,
                                     0);
    }
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_finish(zip);
    }
    wasmos_compress_zip_free(zip);
    zip = NULL;
    uint32_t n = 0u;
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_open_path(DIR "/a.zip", (uint32_t)strlen(DIR "/a.zip"), &zip);
    }
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_compress_zip_read(zip, 0u, g_back, sizeof(g_back), &n);
    }
    wasmos_compress_zip_free(zip);
    (void)remove(DIR "/a.zip");
    (void)rmdir(DIR);
    check(
        "zip-path", rc, WASMOS_ERR_NONE, n == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0, n);
    free(bytes);
}

int main(void) {
    uint32_t x = 2463534242u;
    for (uint32_t i = 0; i < DATA_LEN; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        g_data[i] = (i % 61u) < 40u ? (uint8_t)("wasmos libcompress "[i % 19u]) : (uint8_t)x;
    }
    printf("libcompress_probe: methods 0x%x\n", (unsigned)wasmos_compress_methods());

    round_trip("round-deflate", WASMOS_COMPRESS_DEFLATE);
    round_trip("round-zlib", WASMOS_COMPRESS_ZLIB);
    round_trip("round-gzip", WASMOS_COMPRESS_GZIP);
    round_trip("round-zstd", WASMOS_COMPRESS_ZSTD);
    round_trip("round-bzip2", WASMOS_COMPRESS_BZIP2);
    round_trip("round-xz", WASMOS_COMPRESS_XZ);
    round_trip("round-lzma", WASMOS_COMPRESS_LZMA);

    uint32_t zlen = 0u, n = 0u;
    int32_t rc = wasmos_compress_compress(
        WASMOS_COMPRESS_GZIP, 1, g_data, DATA_LEN, g_z, sizeof(g_z), &zlen);
    int32_t detected = wasmos_compress_detect(g_z, zlen);
    if (rc == WASMOS_ERR_NONE) {
        rc =
            wasmos_compress_decompress(WASMOS_COMPRESS_AUTO, g_z, zlen, g_back, sizeof(g_back), &n);
    }
    check(
        "auto", rc, WASMOS_ERR_NONE, detected == (int32_t)WASMOS_COMPRESS_GZIP && n == DATA_LEN, n);
    check("unknown",
          wasmos_compress_detect((const uint8_t*)"hello", 5u),
          WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT,
          1,
          0u);
    rc = wasmos_compress_decompress(
        WASMOS_COMPRESS_GZIP, g_z, zlen - 1u, g_back, sizeof(g_back), &n);
    check("truncated", rc, WASMOS_ERR_COMPRESS_TRUNCATED, n == 0u, n);
    rc = wasmos_compress_decompress(WASMOS_COMPRESS_GZIP, g_z, zlen, g_back, DATA_LEN - 1u, &n);
    check("no-space", rc, WASMOS_ERR_COMPRESS_NO_SPACE, n == 0u, n);
    streams();
    limit();
    zips();

    printf("libcompress_probe: %d passed %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
