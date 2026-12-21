#ifndef WASMOS_LIBUI_MENU_BAR_H
#define WASMOS_LIBUI_MENU_BAR_H

/* libui_menu_bar.h - Menu bar component specific rendering. */

/* Render op for UI_COMPONENT_MENU_BAR: a 1 px separator along the bottom edge,
 * every child menu item through the core clip walker, then the clock text
 * right-aligned with a 10 px inset (skipped when it would start at or left of
 * x = 0). Descends into children itself, so the core skips its generic border
 * and child pass. */
void ui_render_menu_bar(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                        ui_rect_t clip, int32_t offset_y);

/* Set the menu bar's right-aligned status text and mark the context dirty.
 * Type-checked: does nothing unless `id` is a MENU_BAR. A NULL `text` clears
 * the string. Longer input is truncated to 23 bytes, not refused, and the cut
 * is by byte, so it can split a multi-byte UTF-8 sequence. The application owns
 * `text`; a copy is stored. libui never updates this by itself — the caller
 * decides when to re-read a clock and push the new string. */
void ui_menu_bar_set_clock(ui_context_t* ctx, int32_t id, const char* text);

/* Layout op for UI_COMPONENT_MENU_BAR: places children left to right from the
 * bar's left padding, separated by gap_px, each spanning the bar's full height.
 * A child's preferred_h is read as its WIDTH here — 0 means hidden (the item is
 * skipped, keeping whatever bounds it last had, so it stays hit-testable at its
 * old position), and any value of 4 or less falls back to 80 px. Children are
 * not recursed into; a menu item's own entries live in its popup window. */
void ui_layout_menu_bar(ui_context_t* ctx, ui_component_t* p);

#endif /* WASMOS_LIBUI_MENU_BAR_H */
