/* vt_keymap.h - the vt's keyboard layout: set-1 scancodes to characters.
 *
 * The vt is the system's only scancode decoder (doc 19, "Keyboard Scancode
 * Handling"). A layout is four layers -- plain, Shift, AltGr, Shift+AltGr,
 * XKB's levels 1-4 -- indexed by the PS/2 set-1 make code of a key without
 * the 0xE0 prefix (0x00..0x7F, so the ISO key 0x56 and F11/F12 are in range).
 * Each entry is a Unicode code point, 0 for a key that types nothing in that
 * layer. With AltGr held the AltGr layers decide where they have a character
 * (Shift picking Shift+AltGr's); where they have none the key types as
 * without AltGr, as a key of XKB type TWO_LEVEL ignores level 3.
 *
 * vt_keymap_init installs the built-in US layout; vt_keymap_parse applies a
 * layout file (scripts/system/keymaps/<name>.kmap, generated from the XKB
 * layouts by scripts/gen_keymaps.py) on top of what is there:
 *
 *     # comment
 *     name de-nodeadkeys
 *     <scancode> <plain> <shift> <altgr> [<shift+altgr>]
 *
 * every value hex with a 0x prefix, the characters code points (0x20ac for
 * the euro sign); a row without the fifth value has no Shift+AltGr
 * character. A row whose scancode is out of range or whose character is not
 * a Unicode scalar value (above U+10FFFF, or a surrogate) is skipped, as is a
 * row with a malformed fifth value and every line that is not a row. A
 * layout is parsed whole into a vt_keymap_t the caller owns, so a layout read
 * at any time replaces the one in use only once it is parsed;
 * vt_keymap_replace makes a file the whole layout, as the vt applies one.
 *
 * Which layout: a name (wasmos/keymap.h, VT_KEYMAP_NAME_MAX characters of
 * A-Z a-z 0-9 '_' '-', the first a letter or a digit) names the file
 * VT_KEYMAP_DIR/<name>.kmap. The boot configuration (VT_KEYMAP_CONFIG_PATH)
 * names one with a `layout <name>` line, and VT_IPC_SET_KEYMAP_REQ with a
 * vt_keymap_request_t; both are checked here before a path is built. */
#ifndef WASMOS_VT_KEYMAP_H
#define WASMOS_VT_KEYMAP_H

#include <stdint.h>

#include "wasmos/keymap.h"

/* Scancodes a layout covers: the set-1 make codes 0x00..0x7F. */
#define VT_KEYMAP_KEYS 128u

typedef struct {
    uint32_t plain[VT_KEYMAP_KEYS];
    uint32_t shift[VT_KEYMAP_KEYS];
    uint32_t altgr[VT_KEYMAP_KEYS];
    uint32_t shift_altgr[VT_KEYMAP_KEYS];
} vt_keymap_t;

/* Install the built-in US layout (AltGr layers empty). */
void vt_keymap_init(vt_keymap_t* km);

/* Apply the rows of a layout file to `km`. Returns the number of rows
 * applied; a file without one leaves `km` as it was. */
int vt_keymap_parse(vt_keymap_t* km, const char* data, uint32_t len);

/* Replace `km` with the layout a file describes: the file is parsed into
 * `scratch`, emptied first, so a key without a row types nothing in any
 * layer, and `scratch` is copied over `km` once it has a row. Returns the
 * number of rows; 0 leaves `km` as it was. */
int vt_keymap_replace(vt_keymap_t* km, vt_keymap_t* scratch, const char* data, uint32_t len);

/* The code point `scancode` types with the modifiers held, 0 for none. */
uint32_t vt_keymap_decode(const vt_keymap_t* km, uint32_t scancode, int shift, int altgr);

/* The control character Ctrl+`scancode` types: the low five bits of the
 * key's plain character when that is a letter or one of '@' '[' '\' ']' '^'
 * '_' (Ctrl+A is 0x01, Ctrl+[ is ESC), as a Linux console does; 0 for any
 * other key. Following the plain layer keeps Ctrl+Z on the key labelled Z in
 * every layout. */
uint32_t vt_keymap_control(const vt_keymap_t* km, uint32_t scancode);

/* Whether `len` bytes at `name` are a layout name. */
int vt_keymap_name_valid(const char* name, uint32_t len);

/* The layout a boot configuration file names, copied NUL-terminated into
 * `out` (`cap` bytes, at least VT_KEYMAP_NAME_MAX + 1). Lines end at '\n'
 * (a '\r' before it is ignored); a line that is empty or blank, or whose
 * first non-blank character is '#', is a comment. The first other line must
 * be `layout`, blanks, the name and optional trailing blanks. Returns the
 * name's length; 0 when the file has no line but comments;
 * WASMOS_ERR_VT_KEYMAP_BAD_CONFIG when that line is not a layout line;
 * WASMOS_ERR_VT_KEYMAP_BAD_NAME when its name is not a layout name. */
int32_t vt_keymap_config_parse(const char* data, uint32_t len, char* out, uint32_t cap);

/* Read `len` bytes at `offset` of transfer buffer `buffer` into `dst`, only
 * when the requester lent it READ (xfer_buffer_lent_by, doc 12): 0, or the
 * code that refused it. */
typedef int32_t (*vt_keymap_read_fn)(void* user, int32_t buffer, void* dst, uint32_t len,
                                     uint32_t offset);

/* The layout a VT_IPC_SET_KEYMAP_REQ names (wasmos/keymap.h): the request's
 * buffer, offset and size (arg0..arg2), `authorized` whether its sender holds
 * keymap.set, and `read` (with `user`) its buffer. Copies the name
 * NUL-terminated into `out` (`cap` bytes, at least VT_KEYMAP_NAME_MAX + 1) and
 * returns its length. Checked in this order, the first failure the answer:
 *   WASMOS_ERR_VT_KEYMAP_NOT_AUTHORIZED  the sender lacks keymap.set;
 *   WASMOS_ERR_VT_KEYMAP_BAD_REQUEST     a negative offset, a size smaller than
 *                                        the header or past INT32_MAX, a
 *                                        buffer the sender did not lend READ,
 *                                        another version, or a name_len other
 *                                        than size less the header;
 *   WASMOS_ERR_VT_KEYMAP_BAD_NAME        a name that is not a layout name,
 *                                        its length included.
 * Nothing past the header is read before the header is checked. */
int32_t vt_keymap_request_take(int authorized, int32_t buffer, int32_t offset, int32_t size,
                               vt_keymap_read_fn read, void* user, char* out, uint32_t cap);

/* The layout name a layout file gives itself: the value of its first line
 * `name <name>` (scripts/gen_keymaps.py writes the file's own name there,
 * spelled as the file is), copied NUL-terminated into `out` (`cap` bytes, at
 * least VT_KEYMAP_NAME_MAX + 1). Returns its length, or 0 when the file has
 * no such line or its value is not a layout name. */
int32_t vt_keymap_file_name(const char* data, uint32_t len, char* out, uint32_t cap);

/* Whether two NUL-terminated names are equal ignoring ASCII case, as FAT
 * looks names up. */
int vt_keymap_name_equal_nocase(const char* a, const char* b);

/* The path of layout `name` (a valid name), VT_KEYMAP_DIR "/<name>.kmap",
 * into `out` (`cap` bytes). Returns its length, or
 * WASMOS_ERR_VT_KEYMAP_BAD_NAME when the name is not valid or the path does
 * not fit. */
int32_t vt_keymap_path(const char* name, char* out, uint32_t cap);

#endif
