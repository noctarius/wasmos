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
 * vt_keymap_replace makes a file the whole layout, as the vt applies one. */
#ifndef WASMOS_VT_KEYMAP_H
#define WASMOS_VT_KEYMAP_H

#include <stdint.h>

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

#endif
