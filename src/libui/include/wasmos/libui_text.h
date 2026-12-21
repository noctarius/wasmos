#ifndef WASMOS_LIBUI_TEXT_H
#define WASMOS_LIBUI_TEXT_H

#include "wasmos/libui_icons.h"

/* libui_text.h - text without blocking: the run cache and its fetch pipeline.
 *
 * Layout and render never wait for the font service. Every text run a frame
 * draws or measures is looked up in the context's run cache (ui_text_cache_t),
 * keyed by (font handle, UTF-8 string). A ready run draws from its own copy of
 * the coverage mask; a run the cache does not hold yet is queued, counted as a
 * miss for the frame (ctx->text_misses), and drawn as nothing, with width 0.
 *
 * A run's font handle is that of the window's own font or of one of its other
 * faces (ui_font_face_t), so text in several faces shares one cache.
 *
 * The queue is fetched one run at a time through the context's two scratch
 * transfer buffers, which this client owns and lends the font service (the
 * text buffer READ, the mask buffer WRITE): FONT_IPC_MEASURE_GLYPH_REQ, then,
 * for a run with ink, FONT_IPC_RASTER_GLYPH_INTO_REQ. Each request is an intent
 * on the context's loop, and its answer sends the next; one in flight at a time
 * because both requests name the same buffers. A finished run marks the window
 * dirty, so the next frame lays out and draws with it.
 *
 * Ready runs are kept in least-recently-drawn order and evicted from the old
 * end once their masks exceed UI_TEXT_CACHE_BYTES; an evicted run is simply
 * fetched again the next time it is drawn. A run the service refused stays
 * FAILED (drawn as nothing) rather than being retried every frame.
 *
 * Included by libui.h after the types it uses; defined in
 * src/libui/src/libui_text.c. */

/* FNV-1a over the handle and the bytes of the run. */
uint32_t ui_text_hash(int32_t handle, const char* text, int32_t len);

/* Unlink `run` from the doubly linked list (head, tail) it is on. */
void ui_text_list_remove(ui_text_run_t** head, ui_text_run_t** tail, ui_text_run_t* run);

void ui_text_list_push_front(ui_text_run_t** head, ui_text_run_t** tail, ui_text_run_t* run);

void ui_text_list_push_back(ui_text_run_t** head, ui_text_run_t** tail, ui_text_run_t* run);

/* Remove `run` from the cache entirely and free it. The run must not be the one
 * being fetched. */
void ui_text_run_free(ui_text_cache_t* cache, ui_text_run_t* run);

/* Evict least recently drawn runs until the masks fit the cache's budget. */
void ui_text_evict(ui_text_cache_t* cache);

/* Set the bytes of coverage masks `ctx`'s run cache keeps before it evicts
 * (UI_TEXT_CACHE_BYTES unless set): an app whose heap is small sets a lower
 * budget once its window is open. A budget of 0 or below restores the
 * default; a cache already above a lower budget shrinks at its next draw. */
void ui_set_text_cache_budget(ui_context_t* ctx, int32_t bytes);

/* The run being fetched is settled (ready or failed): move it to the LRU list,
 * redraw, and fetch the next queued run. */
void ui_text_fetch_done(ui_context_t* ctx, ui_run_state_t state);

/* The answer to a request whose run was abandoned by ui_text_cache_clear():
 * dropped, and the scratch buffers are free for the next queued run. */
void ui_text_abandoned_answered(ui_context_t* ctx);

void ui_text_on_raster(void* user, const wasmos_ipc_message_t* reply);

void ui_text_on_measure(void* user, const wasmos_ipc_message_t* reply);

/* Start fetching the oldest queued run, unless a request is in flight or the
 * font is not open yet. */
void ui_text_pump(ui_context_t* ctx);

/* The cached run for `text` (the first `len` bytes) at font `handle`, queued
 * for fetching when the cache does not hold it; NULL only when memory runs out.
 * A ready run becomes the most recently drawn. */
ui_text_run_t* ui_text_run_get(ui_context_t* ctx, int32_t handle, const char* text, int32_t len);

/* --- Faces ------------------------------------------------------------------ */
/* A window draws in its own font (ctx->font_handle) and in any number of other
 * faces (ui_font_face_t, libui.h). A face is opened with OPEN_FONT and then
 * GET_METRICS, both intents like every other font request, once the window's
 * own font is open (the service is then known to answer this endpoint); the
 * frame that needed a face counts a miss until it is READY. Everything that
 * takes a `const ui_font_face_t*` reads NULL as the window's own font. */

void ui_font_face_on_metrics(void* user, const wasmos_ipc_message_t* reply);

void ui_font_face_on_open(void* user, const wasmos_ipc_message_t* reply);

/* Send OPEN_FONT for `face` unless it was sent already or the window's own
 * font is not open yet (ui_font_faces_open sends it then). */
void ui_font_face_open(ui_context_t* ctx, ui_font_face_t* face);

/* Open every face asked for before the window's own font was open. */
void ui_font_faces_open(ui_context_t* ctx);

/* The window's face for `font_id` at `px`, created (and its open started) on
 * first use. NULL for a non-positive id or size, or when memory runs out. */
ui_font_face_t* ui_font_face(ui_context_t* ctx, int32_t font_id, int32_t px);

/* Free every face record. An OPEN_FONT or GET_METRICS still in flight names its
 * face as the intent's user, so this runs only where the loop is torn down
 * with it (ui_destroy). The handles themselves are the font service's,
 * reclaimed when this client's endpoint ends. */
void ui_font_faces_free(ui_context_t* ctx);

/* Whether text in `face` is drawn in the window's own font instead: NULL, or a
 * face the font service refused. */
int32_t ui_face_is_window_font(const ui_font_face_t* face);

/* The pixel size text in `face` is drawn at, which is also its line height. */
int32_t ui_face_px(const ui_context_t* ctx, const ui_font_face_t* face);

/* Pixels from the top of a line of `face` to its baseline; an estimate until
 * the face is READY. */
int32_t ui_face_ascent(const ui_context_t* ctx, const ui_font_face_t* face);

/* The ready run for `text` in `face`, or NULL after counting a miss for the
 * frame being rendered (also while the face itself is not open yet). */
const ui_text_run_t* ui_text_ready_in(ui_context_t* ctx, const ui_font_face_t* face,
                                      const char* text);

/* ui_text_ready_in() in the window's own font. */
const ui_text_run_t* ui_text_ready(ui_context_t* ctx, const char* text);

/* Free every run and empty the cache. Every run, queued, in flight or ready,
 * is on a hash chain, so freeing the chains frees them all. A fetch in flight
 * is abandoned: its answer finds no run and is dropped, and the cache stays
 * busy until then, so a run queued meanwhile is not sent over scratch buffers
 * the service may still be using. */
void ui_text_cache_clear(ui_context_t* ctx);

/* Blend a ready run's coverage mask into ctx->mapped_base with its top-left at
 * (x, y) in `color`, clipped to `clip` and to the context's width/height. */
void ui_blit_run(ui_context_t* ctx, const ui_text_run_t* run, int32_t x, int32_t y, uint32_t color,
                 ui_rect_t clip);

/* Draw `text` in `face` into ctx->mapped_base as a line whose top-left is
 * (x, y): the pen starts at x on the face's baseline (ui_face_ascent) below y,
 * and the run's mask is placed at its own bearing from there (x0, y0), so
 * every run drawn at one y in one face shares a baseline whatever its letters.
 * Alpha-blended with `color` through the coverage mask and clipped to both
 * `clip` and the context's width/height. A run the cache does not hold yet
 * draws nothing this frame (and is counted in ctx->text_misses).
 *
 * The destination is always ctx->mapped_base at ctx->width x ctx->height, never
 * a caller-supplied surface — painting into a different framebuffer means
 * temporarily repointing those three fields (ui_menu_item_popup_render() does
 * exactly that). */
void ui_draw_text_in(ui_context_t* ctx, const ui_font_face_t* face, int32_t x, int32_t y,
                     const char* text, uint32_t color, ui_rect_t clip);

/* ui_draw_text_in() in the window's own font. */
void ui_draw_text_clip(ui_context_t* ctx, int32_t x, int32_t y, const char* text, uint32_t color,
                       ui_rect_t clip);

/* --- Icons ------------------------------------------------------------------ */
/* An icon is one glyph of the icon font (FONT_ID_ICONS, libui_icons.h) drawn
 * through the run cache like any text run, in the face of that font at the
 * size asked for (ui_font_face). The frame that needed the face counts a miss
 * until it is open; an icon face the service refused does not fall back to
 * the window's font, whose glyphs are not icons. Icon values with
 * UI_ICON_SVG_BIT set name vector icons registered with the window
 * (wasmos/libui_svg.h) and are drawn by that backend through
 * ui_context_t.svg_draw. */

/* Icon values with this bit set name registered vector (SVG) icons, the low
 * bits their registration index; font codepoints never have it. */
#define UI_ICON_SVG_BIT 0x80000000u

/* Draw `icon` (a UI_ICON_* codepoint) centred in the `size_px` square whose
 * top-left is (x, y), in `color`, clipped like ui_draw_text_clip. The glyph is
 * rendered at `size_px`; its ink box is centred in the square, so icons of one
 * size line up regardless of each glyph's own bearings.
 *
 * Returns WASMOS_ERR_NONE when the icon was drawn or will be drawn by a later
 * frame (its face or glyph is still being fetched, counted in
 * ctx->text_misses). A UI_ICON_SVG_BIT value is drawn by the vector backend,
 * which answers as ui_svg_draw() does; in a window that registered no vector
 * icon it is WASMOS_ERR_UI_ICON_UNKNOWN. Otherwise the font service's packed
 * code when it refused the face or the glyph, and WASMOS_INVAL for
 * UI_ICON_NONE or a size below 1. */
int32_t ui_draw_icon(ui_context_t* ctx, uint32_t icon, int32_t x, int32_t y, int32_t size_px,
                     uint32_t color, ui_rect_t clip);

/* --- Badges ----------------------------------------------------------------- */
/* A badge is a mark drawn over the corner of an icon (ui_draw_icon_badged) or
 * beside it (menu rows) that says something about what the icon stands for.
 * Each is made of icon-font glyphs in fixed colors, every glyph ringed by a
 * one-pixel UI_BADGE_OUTLINE halo, so it reads over any icon and any
 * background. A badge value is at most one trust mark (docs/architecture/
 * 10-capability-and-policy.md, "Signed Packages"), optionally combined with
 * UI_BADGE_LINK:
 *
 * UI_BADGE_UNVERIFIED  an open padlock in amber: no trusted key signed the
 *                      package (unsigned, or let start with `trust allow`).
 * UI_BADGE_ALTERED     a padlock struck through, in red: the package is signed
 *                      but no trusted key verifies it; the process manager
 *                      refuses to start it.
 * UI_BADGE_LINK        an arrow pointing up and right, in UI_BADGE_LINK_COLOR:
 *                      the entry is a symbolic link, shown as what it leads
 *                      to (docs/architecture/18-filesystem-stack.md, "Symbolic
 *                      Links"). A flag: OR it with a trust mark. Over an icon
 *                      it takes the bottom-left corner, the trust mark the
 *                      bottom-right one. */
#define UI_BADGE_NONE 0u
#define UI_BADGE_UNVERIFIED 1u
#define UI_BADGE_ALTERED 2u
#define UI_BADGE_LINK 0x100u

#define UI_BADGE_OUTLINE 0xFF14181Eu
#define UI_BADGE_AMBER 0xFFF5A524u
#define UI_BADGE_RED 0xFFE5484Du
#define UI_BADGE_LINK_COLOR 0xFFF2F5F8u

/* A corner badge's edge: UI_BADGE_CORNER_PERCENT of the icon's edge, never
 * below UI_BADGE_MIN_PX nor above the icon's own. */
#define UI_BADGE_CORNER_PERCENT 40
#define UI_BADGE_MIN_PX 10

/* Whether `badge` is a UI_BADGE_* value: UI_BADGE_NONE, one trust mark, or
 * either with UI_BADGE_LINK. */
int32_t ui_badge_valid(uint32_t badge);

/* One badge glyph: `icon` in UI_BADGE_OUTLINE at the eight one-pixel offsets,
 * then in `color` on top. Answers as ui_draw_icon(); a glyph not yet fetched
 * draws nothing and counts one miss. */
int32_t ui_badge_glyph(ui_context_t* ctx, uint32_t icon, int32_t x, int32_t y, int32_t size_px,
                       uint32_t color, ui_rect_t clip);

/* Draw one mark of `badge` (UI_BADGE_*) in the `size_px` square whose
 * top-left is (x, y), clipped like ui_draw_icon: its trust mark when it has
 * one, else the link arrow when it carries UI_BADGE_LINK. The outline reaches
 * one pixel past the square. A mark is drawn whole or not at all: until every
 * glyph of it is fetched, none is drawn and the frame counts a miss per
 * missing glyph, so a struck-through padlock never shows as a plain one.
 * Returns WASMOS_ERR_NONE when the mark was drawn, will be drawn by a later
 * frame, or `badge` is UI_BADGE_NONE; WASMOS_INVAL for a value that is not a
 * UI_BADGE_* or a size below 1; otherwise what ui_draw_icon() answered for
 * one of its glyphs. */
int32_t ui_draw_badge(ui_context_t* ctx, uint32_t badge, int32_t x, int32_t y, int32_t size_px,
                      ui_rect_t clip);

/* The square a corner badge takes over an icon drawn `icon_px` square at
 * (x, y): flush with the icon's bottom-right corner. */
ui_rect_t ui_badge_corner(int32_t x, int32_t y, int32_t icon_px);

/* ui_draw_icon(), then `badge`'s trust mark over the icon's bottom-right
 * corner (ui_badge_corner) and its link arrow (UI_BADGE_LINK) over the
 * bottom-left one, a square of the same size. The badge is drawn even when
 * the icon is not, so what it marks is never hidden by an icon that failed.
 * UI_ICON_NONE draws the badge alone. Returns the icon's answer, or the
 * first mark's that failed when the icon drew or was UI_ICON_NONE. */
int32_t ui_draw_icon_badged(ui_context_t* ctx, uint32_t icon, uint32_t badge, int32_t x, int32_t y,
                            int32_t size_px, uint32_t color, ui_rect_t clip);

/* Advance width of `text` in `face`, in pixels, for centring and caret
 * placement: 0 for an empty string, a refused run, and a run the cache does
 * not hold yet (counted in ctx->text_misses; the frame that has it lays out
 * again). */
int32_t ui_measure_text_in(ui_context_t* ctx, const ui_font_face_t* face, const char* text);

/* ui_measure_text_in() in the window's own font. */
int32_t ui_measure_text_width(ui_context_t* ctx, const char* text);

#endif /* WASMOS_LIBUI_TEXT_H */
