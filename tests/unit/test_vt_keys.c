/* test_vt_keys.c - the vt's keyboard state (src/services/vt/vt_keys.c;
 * contract in vt_keys.h).
 *
 * Modifier keys set and clear their flag whatever layout is loaded, so a
 * modifier held across a layout switch stays held and decodes with the new
 * layout; a key's release carries the character its press carried, so a key
 * held across a switch -- or across a modifier change -- releases with what it
 * typed, not with what the new state would type. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vt_keys.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define SC_LSHIFT 0x2A
#define SC_RSHIFT 0x36
#define SC_CTRL 0x1D
#define SC_ALT 0x38
#define SC_Y 0x15
#define SC_Z 0x2C
#define SC_SEMI 0x27
#define SC_Q 0x10

/* A German-like layout: Y and Z swapped, 0x27 ö Ö, AltGr+Q @. */
static void german(vt_keymap_t* km) {
    static const char text[] = "0x15 0x7a 0x5a 0x00\n"
                               "0x2c 0x79 0x59 0x00\n"
                               "0x27 0xf6 0xd6 0x00\n"
                               "0x10 0x71 0x51 0x40\n";
    vt_keymap_t scratch;
    vt_keymap_init(km);
    (void)vt_keymap_replace(km, &scratch, text, (uint32_t)strlen(text));
}

static vt_key_t press(vt_keys_t* k, const vt_keymap_t* km, int32_t sc) {
    return vt_keys_event(k, km, sc, 0, 0);
}

static vt_key_t release(vt_keys_t* k, const vt_keymap_t* km, int32_t sc) {
    return vt_keys_event(k, km, sc, 1, 0);
}

/* Modifier keys are flags and type nothing; Ctrl is left or extended right,
 * Shift left or right, AltGr only the extended right Alt. */
static void test_modifier_keys_are_flags(void) {
    vt_keymap_t us;
    vt_keys_t k;
    vt_keymap_init(&us);
    vt_keys_init(&k);
    vt_key_t e = press(&k, &us, SC_LSHIFT);
    CHECK(e.modifier && e.cp == 0 && k.shift, "left Shift down");
    e = release(&k, &us, SC_LSHIFT);
    CHECK(e.modifier && !k.shift, "left Shift up");
    CHECK(press(&k, &us, SC_RSHIFT).modifier && k.shift, "right Shift down");
    (void)release(&k, &us, SC_RSHIFT);
    CHECK(press(&k, &us, SC_CTRL).modifier && k.ctrl, "left Ctrl");
    (void)release(&k, &us, SC_CTRL);
    CHECK(vt_keys_event(&k, &us, SC_CTRL, 0, 1).modifier && k.ctrl, "right Ctrl (extended)");
    (void)vt_keys_event(&k, &us, SC_CTRL, 1, 1);
    CHECK(vt_keys_event(&k, &us, SC_ALT, 0, 1).modifier && k.altgr, "AltGr (extended Alt)");
    (void)vt_keys_event(&k, &us, SC_ALT, 1, 1);
    e = press(&k, &us, SC_ALT);
    CHECK(!e.modifier && !k.altgr, "the left Alt is no AltGr");
    CHECK(!k.ctrl && !k.shift && !k.altgr, "every flag cleared by its release");
}

/* A press decodes with the modifiers held; its release carries the same
 * character. */
static void test_a_release_carries_the_press(void) {
    vt_keymap_t us;
    vt_keys_t k;
    vt_keymap_init(&us);
    vt_keys_init(&k);
    CHECK(press(&k, &us, SC_Y).cp == 'y', "y");
    CHECK(release(&k, &us, SC_Y).cp == 'y', "its release carries y");
    CHECK(release(&k, &us, SC_Y).cp == 0, "a release of a key not down carries nothing");
    (void)press(&k, &us, SC_LSHIFT);
    CHECK(press(&k, &us, SC_Y).cp == 'Y', "Shift+y");
    (void)release(&k, &us, SC_LSHIFT);
    CHECK(release(&k, &us, SC_Y).cp == 'Y', "released after Shift: still Y");
    CHECK(vt_keys_event(&k, &us, 0x48, 0, 1).cp == 0, "an extended key types nothing here");
}

/* A modifier held across a layout switch stays held and applies to the new
 * layout's keys. */
static void test_a_held_modifier_survives_a_switch(void) {
    vt_keymap_t us;
    vt_keymap_t de;
    vt_keys_t k;
    vt_keymap_init(&us);
    german(&de);
    vt_keys_init(&k);
    (void)press(&k, &us, SC_LSHIFT);
    (void)vt_keys_event(&k, &us, SC_ALT, 0, 1);
    /* the layout switches to de here */
    CHECK(k.shift && k.altgr, "Shift and AltGr stay held");
    CHECK(press(&k, &de, SC_SEMI).cp == 0xD6, "Shift+0x27 types the new layout's Ö");
    (void)release(&k, &de, SC_SEMI);
    (void)release(&k, &de, SC_LSHIFT);
    CHECK(press(&k, &de, SC_Q).cp == '@', "AltGr+Q types the new layout's @");
    (void)release(&k, &de, SC_Q);
    (void)vt_keys_event(&k, &de, SC_ALT, 1, 1);
    CHECK(!k.shift && !k.altgr, "both released under the new layout");
}

/* A key held across a switch releases with the character its press typed in
 * the old layout; its next press decodes with the new one. */
static void test_a_held_key_releases_with_its_press(void) {
    vt_keymap_t us;
    vt_keymap_t de;
    vt_keys_t k;
    vt_keymap_init(&us);
    german(&de);
    vt_keys_init(&k);
    CHECK(press(&k, &us, SC_Z).cp == 'z', "US z down");
    CHECK(press(&k, &us, SC_SEMI).cp == ';', "US ; down");
    /* the layout switches to de here */
    CHECK(release(&k, &de, SC_Z).cp == 'z', "z releases as z, not de's y");
    CHECK(release(&k, &de, SC_SEMI).cp == ';', "; releases as ;, not de's ö");
    CHECK(press(&k, &de, SC_Z).cp == 'y', "the next press decodes with de");
    CHECK(release(&k, &de, SC_Z).cp == 'y', "and releases with it");
}

/* An auto-repeated press (a make code while down) decodes again, and the
 * release carries the last press. */
static void test_a_repeat_decodes_again(void) {
    vt_keymap_t us;
    vt_keymap_t de;
    vt_keys_t k;
    vt_keymap_init(&us);
    german(&de);
    vt_keys_init(&k);
    CHECK(press(&k, &us, SC_Y).cp == 'y', "y down");
    CHECK(press(&k, &de, SC_Y).cp == 'z', "a repeat after a switch types de's z");
    CHECK(release(&k, &de, SC_Y).cp == 'z', "the release carries the last press");
}

int main(void) {
    test_modifier_keys_are_flags();
    test_a_release_carries_the_press();
    test_a_held_modifier_survives_a_switch();
    test_a_held_key_releases_with_its_press();
    test_a_repeat_decodes_again();
    if (g_failures) {
        printf("test_vt_keys: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_keys: ok\n");
    return 0;
}
