/* vt_keys.h - the vt's keyboard state: the modifiers held and the character
 * each held key typed.
 *
 * The vt decodes a key with the layout and the modifiers held when it is
 * pressed (vt_keymap.h). The layout can change while keys are held
 * (VT_IPC_SET_KEYMAP_REQ), and so can the modifiers, so a key's release does
 * not decode again: it carries the character its press carried, which keeps
 * every press and release a receiver sees (VT_IPC_KEY_FORWARD) a pair. A
 * modifier key is never decoded: its state is the scancode's, whatever layout
 * is loaded, so modifiers held across a layout change stay held.
 *
 *   modifier keys: 0x1D Ctrl (left, and the extended right), 0x2A and 0x36
 *   Shift (left, right), extended 0x38 AltGr (right Alt). Each is one flag
 *   its key's press sets and release clears.
 *
 * An auto-repeated press (a make code while the key is down) decodes again,
 * with what is held then, and its release carries the last press's
 * character. Extended keys other than AltGr type no character here (the vt
 * handles the two that type one on a text slot itself). The vt is
 * single-threaded; nothing locks. */
#ifndef WASMOS_VT_KEYS_H
#define WASMOS_VT_KEYS_H

#include <stdint.h>

#include "vt_keymap.h"

typedef struct {
    uint8_t ctrl;
    uint8_t shift;
    uint8_t altgr;
    /* The character each non-extended key's last press typed, while down. */
    uint8_t down[VT_KEYMAP_KEYS];
    uint32_t typed[VT_KEYMAP_KEYS];
} vt_keys_t;

typedef struct {
    int modifier; /* the key is a modifier key: it types nothing */
    uint32_t cp;  /* the character the event carries, 0 for none */
} vt_key_t;

/* Nothing held. */
void vt_keys_init(vt_keys_t* keys);

/* Record the key event of set-1 `scancode` (`keyup` its release, `extended`
 * prefixed 0xE0) and return what it carries: for a press, the character `km`
 * types with the modifiers held now, which the key keeps while down; for a
 * release, the character its press carried. A release of a key not down
 * carries 0. */
vt_key_t vt_keys_event(vt_keys_t* keys, const vt_keymap_t* km, int32_t scancode, int keyup,
                       int extended);

#endif
