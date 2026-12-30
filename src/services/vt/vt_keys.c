/* vt_keys.c - the vt's keyboard state (vt_keys.h). */
#include "vt_keys.h"

void vt_keys_init(vt_keys_t* keys) {
    keys->ctrl = 0;
    keys->shift = 0;
    keys->altgr = 0;
    for (uint32_t i = 0; i < VT_KEYMAP_KEYS; ++i) {
        keys->down[i] = 0;
        keys->typed[i] = 0;
    }
}

vt_key_t vt_keys_event(vt_keys_t* keys, const vt_keymap_t* km, int32_t scancode, int keyup,
                       int extended) {
    vt_key_t out = {0, 0u};
    uint8_t* flag = 0;
    if (scancode == 0x1D) {
        flag = &keys->ctrl;
    } else if (scancode == 0x2A || scancode == 0x36) {
        flag = &keys->shift;
    } else if (extended && scancode == 0x38) {
        flag = &keys->altgr;
    }
    if (flag) {
        *flag = keyup ? 0u : 1u;
        out.modifier = 1;
        return out;
    }
    if (extended || scancode <= 0 || (uint32_t)scancode >= VT_KEYMAP_KEYS) {
        return out;
    }
    uint32_t sc = (uint32_t)scancode;
    if (keyup) {
        out.cp = keys->down[sc] ? keys->typed[sc] : 0u;
        keys->down[sc] = 0;
        keys->typed[sc] = 0;
        return out;
    }
    out.cp = vt_keymap_decode(km, sc, keys->shift, keys->altgr);
    keys->down[sc] = 1;
    keys->typed[sc] = out.cp;
    return out;
}
