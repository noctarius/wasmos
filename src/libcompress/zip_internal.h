#ifndef LIBCOMPRESS_ZIP_INTERNAL_H
#define LIBCOMPRESS_ZIP_INTERNAL_H

/* zip_internal.h - what zip.c tells the codec streams of zip_codec.c beyond
 * minizip-ng's own MZ_STREAM_PROP_* properties (mz_strm.h, 1..12). */

/* A decoding codec stream's memory limit in bytes, which zip.c sets on every
 * entry it opens (the archive's, wasmos_compress_zip_set_limit). */
#define LC_ZIP_PROP_LIMIT 0x4c43
/* A zip-method-14 entry's uncompressed size, which zip.c sets on an entry
 * without an end marker (general purpose bit 1 clear, APPNOTE 4.4.4), where
 * the size is the only end of its data. */
#define LC_ZIP_PROP_KNOWN_SIZE 0x4c44

#endif /* LIBCOMPRESS_ZIP_INTERNAL_H */
