#ifndef WASMOS_LIBUI_MENU_ITEM_H
#define WASMOS_LIBUI_MENU_ITEM_H

/* libui_menu_item.h - Menu item component: tree-based popup system.
 *
 * Every MENU_ITEM is a node.  Leaves carry an on_click callback.  Non-leaves
 * open their own popup window on hover (preview, no focus) and hand it focus
 * on click.  Depth is arbitrary — each non-leaf item manages one popup window
 * that lists its direct children.
 *
 * A popup is a real compositor window with its own shared buffer, not an
 * overlay in the bar window. Two consequences run through this file: popup
 * pointer events arrive already in popup-local coordinates and are routed by
 * window id (so ui_menu_item_popup_contains() must answer false for bar-window
 * coordinates), and a popup row's component bounds are republished in SCREEN
 * coordinates by ui_menu_item_popup_render() so a sub-popup can be positioned
 * against them.
 *
 * Rows are a fixed 22 px tall and popups are at least 160 px wide. A row may
 * carry an icon (ui_menu_item_set_icon), drawn UI_MENU_ICON_PX square at the
 * row's left; the labels of a popup with any icon start past that column. A
 * row may also carry a badge (ui_menu_item_set_badge), drawn UI_MENU_ICON_PX
 * square at the row's right end (UI_MENU_BADGE_RIGHT), left of the sub-menu
 * arrow when the row has one.
 *
 * A context menu is a MENU_ITEM never appended to the tree: ui_menu_popup()
 * opens its popup at a point of the window, which is the only way it shows.
 * Its entries behave like a bar item's.
 */

#define UI_MENU_ICON_PX 16
#define UI_MENU_ICON_COLOR 0xFFAABBCCu
/* Pixels between a popup row's badge and the row's right edge, and the width
 * of the sub-menu arrow column at that edge, which a badge stays left of. */
#define UI_MENU_BADGE_RIGHT 6
#define UI_MENU_ARROW_W 14

/* The x of the badge of a popup row `popup_w` wide, `submenu` when the row
 * opens a sub-menu. */
static inline int32_t ui_menu_badge_x(int32_t popup_w, int32_t submenu) {
    return popup_w - UI_MENU_BADGE_RIGHT - UI_MENU_ICON_PX - (submenu ? UI_MENU_ARROW_W : 0);
}

static inline void ui_menu_item_popup_close(ui_context_t* ctx, ui_component_t* mi);
static inline void ui_menu_item_dismiss_popup(ui_context_t* ctx, ui_component_t* mi);
static inline void ui_menu_item_popup_open(ui_context_t* ctx, ui_component_t* mi);
static inline void ui_menu_item_popup_render(ui_context_t* ctx, ui_component_t* mi,
                                             int32_t hovered_row);
static inline void ui_menu_item_popup_present(ui_context_t* ctx, ui_menu_item_data_t* d);

/* Count direct children of a MENU_ITEM component. Zero means the item is a
 * leaf and has no popup; the count also sets the popup's height. */
static inline int32_t ui_menu_item_child_count(const ui_context_t* ctx, const ui_component_t* mi) {
    int32_t n = 0;
    int32_t cid = mi->first_child_id;
    while (cid > 0) {
        const ui_component_t* c = ui_component_by_id(ptr_cast(ui_context_t, ctx), cid);
        if (!c)
            break;
        ++n;
        cid = c->next_sibling_id;
    }
    return n;
}

/* Return the child component at zero-based row index, or NULL if out of range.
 * Row order is sibling order, which is the order the popup paints them in. */
static inline ui_component_t* ui_menu_item_child_at_row(ui_context_t* ctx, const ui_component_t* mi,
                                                        int32_t row) {
    int32_t n = 0;
    int32_t cid = mi->first_child_id;
    while (cid > 0) {
        ui_component_t* c = ui_component_by_id(ctx, cid);
        if (!c)
            break;
        if (n == row)
            return c;
        ++n;
        cid = c->next_sibling_id;
    }
    return NULL;
}

/* Render op for UI_COMPONENT_MENU_ITEM, drawing only the item's own label in
 * the window it lives in (the bar for a top-level item), with a highlight fill
 * while it is open or pressed. Its entries are children painted into the popup
 * window by ui_menu_item_popup_render(), which is why the core stops here and
 * does not descend. */
static inline void ui_render_menu_item(ui_context_t* ctx, const ui_component_t* c,
                                       ui_rect_t draw_bounds, ui_rect_t clip, int32_t offset_y) {
    const ui_font_face_t* face = ui_component_face(ctx, c);
    (void)offset_y;
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)c->component_data;
    if (d && (d->dropdown_open || c->pressed)) {
        ui_fill_rect_clip(ctx->mapped_base,
                          ctx->width,
                          ctx->height,
                          draw_bounds.x + 1,
                          draw_bounds.y + 1,
                          draw_bounds.w - 2,
                          draw_bounds.h - 2,
                          0xFF2A4060u,
                          clip);
    }
    ui_draw_text_in(ctx,
                    face,
                    draw_bounds.x + (c->padding_px > 0 ? c->padding_px : 8),
                    draw_bounds.y + (draw_bounds.h - ui_face_px(ctx, face)) / 2,
                    (d && d->text.text) ? d->text.text : "",
                    c->fg_color ? c->fg_color : 0xFFDDE8F0u,
                    clip);
    /* Only the bar/row label is drawn here; the popup has its own window. */
}

/* Compute the screen position/size for the popup window of mi: at its anchor
 * for a context menu (ui_menu_popup), to the right of its row if the parent is
 * another MENU_ITEM, below the item otherwise (a bar item).
 *
 * Width is max(mi->bounds.w, 160) and height is child_count * 22. All four
 * out-parameters are optional. Placement reads mi->bounds, which for a sub-menu
 * is the row rect published by ui_menu_item_popup_render() — so that render
 * must have run since the row moved, or the popup lands at a stale position.
 *
 * When the display's size is known (ui_context_t.display_w/display_h) the
 * popup is kept inside it: a sub-menu that would cross the right edge opens to
 * the left of its row, a context menu that would cross the bottom edge opens
 * upward from its anchor, and any other overflow is shifted back onto the
 * display. With the size unknown the popup can lie partly off-screen. */
static inline void ui_menu_item_popup_position(const ui_context_t* ctx, const ui_component_t* mi,
                                               int32_t child_count, int32_t* out_x, int32_t* out_y,
                                               int32_t* out_w, int32_t* out_h) {
    const int32_t item_h = 22;
    const int32_t min_w = 160;
    int32_t px, py, pw, ph;

    pw = mi->bounds.w > min_w ? mi->bounds.w : min_w;
    ph = child_count * item_h;

    /* Determine placement based on parent type */
    const ui_component_t* parent = ui_component_by_id(ptr_cast(ui_context_t, ctx), mi->parent_id);
    const ui_menu_item_data_t* d = (const ui_menu_item_data_t*)mi->component_data;
    const int32_t sub_menu = parent && parent->type == UI_COMPONENT_MENU_ITEM;
    const int32_t anchored = !parent && d && d->anchored;
    if (anchored) {
        px = d->anchor_x;
        py = d->anchor_y;
    } else if (sub_menu) {
        /* Sub-menu: open to the right of this item's row in its parent's popup.
         * mi->bounds is updated by popup_render to the row rect in screen coords. */
        px = mi->bounds.x + mi->bounds.w;
        py = mi->bounds.y;
    } else {
        /* Top-level bar item: open below it */
        px = mi->bounds.x;
        py = mi->bounds.y + mi->bounds.h;
    }
    if (ctx->display_w > 0 && px + pw > ctx->display_w)
        px = sub_menu ? mi->bounds.x - pw : ctx->display_w - pw;
    if (ctx->display_h > 0 && py + ph > ctx->display_h)
        py = anchored ? py - ph : ctx->display_h - ph;
    if (px < 0)
        px = 0;
    if (py < 0)
        py = 0;

    if (out_x)
        *out_x = px;
    if (out_y)
        *out_y = py;
    if (out_w)
        *out_w = pw;
    if (out_h)
        *out_h = ph;
}

/* Always false, by design. The popup is a separate compositor window, so its
 * events arrive with coordinates relative to that window and are routed by
 * window id in ui_loop_handle_event. The core find_*_at walkers only ever pass
 * bar-window coordinates, and answering true here would map them onto popup
 * rows. The vtable slot stays filled so the core keeps asking the component. */
static inline bool ui_menu_item_popup_contains(const ui_context_t* ctx, const ui_component_t* c,
                                               int32_t x, int32_t y) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)c->component_data;
    if (!d || !d->dropdown_open || d->popup_win_id == 0)
        return false;
    (void)ctx;
    (void)x;
    (void)y;
    return false;
}

/* Repaint the popup's own framebuffer: one row per direct child, the hovered
 * row highlighted, and a '>' marker on rows that have children of their own.
 * Also republishes every child's bounds as its row rect in SCREEN coordinates,
 * which is what ui_menu_item_popup_position() reads to place a sub-popup — so
 * this must run before opening one.
 *
 * TODO: a popup draws into its one surface, which the compositor shows while
 * this runs, so a hover repaint can be seen half drawn; give popups the
 * surface pair main windows have (libui.h, the surface exchange). */
static inline void ui_menu_item_popup_render(ui_context_t* ctx, ui_component_t* mi,
                                             int32_t hovered_row) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (!d || !d->popup_base)
        return;

    const int32_t item_h = 22;
    const ui_rect_t full = {0, 0, d->popup_w, d->popup_h};
    d->popup_text_gen = ctx->text.generation;

    ui_fill_rect(d->popup_base, d->popup_w, d->popup_h, 0, 0, d->popup_w, d->popup_h, 0xFF1A2840u);
    ui_stroke_rect_clip(d->popup_base, d->popup_w, d->popup_h, full, 1, 0xFF4A6080u, full);

    /* ui_draw_text_in() always draws into ctx->mapped_base at ctx->width x
     * ctx->height, so point the context at the popup framebuffer for the
     * duration and restore it before returning. */
    uint8_t* saved_base = ctx->mapped_base;
    int32_t saved_w = ctx->width;
    int32_t saved_h = ctx->height;
    ctx->mapped_base = d->popup_base;
    ctx->width = d->popup_w;
    ctx->height = d->popup_h;

    int32_t popup_screen_x = 0, popup_screen_y = 0;

    int32_t pw2 = 0, ph2 = 0;
    const int32_t nc = ui_menu_item_child_count(ctx, mi);
    ui_menu_item_popup_position(ctx, mi, nc, &popup_screen_x, &popup_screen_y, &pw2, &ph2);

    /* Labels start past the icon column when any row has an icon. */
    int32_t label_x = 8;
    for (int32_t id = mi->first_child_id; id > 0;) {
        const ui_component_t* child = ui_component_by_id(ctx, id);
        if (!child)
            break;
        const ui_menu_item_data_t* cd = (const ui_menu_item_data_t*)child->component_data;
        if (cd && cd->icon != UI_ICON_NONE) {
            label_x = 8 + UI_MENU_ICON_PX + 6;
            break;
        }
        id = child->next_sibling_id;
    }

    int32_t row = 0;
    int32_t cid = mi->first_child_id;
    while (cid > 0) {
        ui_component_t* child = ui_component_by_id(ctx, cid);
        if (!child)
            break;

        const int32_t row_y = row * item_h;

        child->bounds.x = popup_screen_x;
        child->bounds.y = popup_screen_y + row_y;
        child->bounds.w = d->popup_w;
        child->bounds.h = item_h;

        if (row == hovered_row) {
            ui_fill_rect(d->popup_base,
                         d->popup_w,
                         d->popup_h,
                         1,
                         row_y,
                         d->popup_w - 2,
                         item_h,
                         0xFF2F5C88u);
        }

        const ui_menu_item_data_t* cd = (const ui_menu_item_data_t*)child->component_data;
        const char* label = (cd && cd->text.text) ? cd->text.text : "";
        /* Each row is a child component and draws in that child's face. */
        const ui_font_face_t* face = ui_component_face(ctx, child);
        const int32_t text_y = row_y + (item_h - ui_face_px(ctx, face)) / 2;
        if (cd && cd->icon != UI_ICON_NONE)
            (void)ui_draw_icon(ctx,
                               cd->icon,
                               8,
                               row_y + (item_h - UI_MENU_ICON_PX) / 2,
                               UI_MENU_ICON_PX,
                               UI_MENU_ICON_COLOR,
                               full);
        ui_draw_text_in(ctx, face, label_x, text_y, label, 0xFFFFFFFFu, full);

        if (child->first_child_id > 0) {
            ui_draw_text_in(
                ctx, face, d->popup_w - UI_MENU_ARROW_W, text_y, ">", 0xFFAABBCCu, full);
        }
        if (cd && cd->badge != UI_BADGE_NONE)
            (void)ui_draw_badge(ctx,
                                cd->badge,
                                ui_menu_badge_x(d->popup_w, child->first_child_id > 0),
                                row_y + (item_h - UI_MENU_ICON_PX) / 2,
                                UI_MENU_ICON_PX,
                                full);

        ++row;
        cid = child->next_sibling_id;
    }

    ctx->mapped_base = saved_base;
    ctx->width = saved_w;
    ctx->height = saved_h;
}

/* --- The popup lifecycle on the window's loop ------------------------------
 *
 * A popup opens through a chain of intents, each the continuation of the
 * previous reply: CREATE_WINDOW (from the event endpoint, so the popup's events
 * reach the window's loop), SET_WINDOW_FLAGS (INVISIBLE while it has no
 * content), MOVE_WINDOW, GET_SURFACE_SPEC, then acquire + lend READ + map and
 * ATTACH_SURFACE. Once attached it is painted and presented; the first
 * successful present reveals it (flags without INVISIBLE) and, when it should
 * have focus, focuses it. At most one present is in flight; a repaint meanwhile
 * presents again after the reply.
 *
 * A context menu first asks where its window is (GET_WINDOW_POSITION) and how
 * large the display is (GET_DISPLAY_INFO), which turn its anchor into a screen
 * position, and then opens like any popup.
 *
 * Closing never waits either. An open popup's window and surface are handed to
 * a teardown record (DESTROY_WINDOW, then DETACH_SURFACE, then release), and the
 * item's fields are reset at once, so it can open a new popup immediately. A
 * close that arrives while the popup is still opening is remembered
 * (popup_close_wanted) and carried out when the step in flight answers. */

typedef enum {
    UI_POPUP_CLOSED = 0,
    UI_POPUP_LOCATING, /* a context menu: its window's position and the display asked */
    UI_POPUP_CREATING,
    UI_POPUP_FLAGS,
    UI_POPUP_MOVING,
    UI_POPUP_SPEC,
    UI_POPUP_ATTACHING,
    UI_POPUP_OPEN,
} ui_popup_step_t;

/* What a closed popup still owes the compositor. Freed when done. It copies the
 * loop and endpoints its requests use rather than pointing at the window, which
 * may be gone first: an app window (ui_app_open) is destroyed while the app's
 * loop runs on, and the teardown finishes on it. */
typedef struct {
    wasmos_sys_event_loop_t* loop;
    int32_t gfx_endpoint;
    int32_t event_endpoint;
    int32_t win_id;
    int32_t buf_id;
} ui_popup_teardown_t;

static inline void ui_popup_teardown_released(void* user, const wasmos_ipc_message_t* reply) {
    ui_popup_teardown_t* t = (ui_popup_teardown_t*)user;
    (void)reply;
    if (t->buf_id > 0) {
        (void)wasmos_xfer_buffer_unmap(t->buf_id);
        (void)wasmos_xfer_buffer_release(t->buf_id);
    }
    free(t);
}

static inline void ui_popup_teardown_destroyed(void* user, const wasmos_ipc_message_t* reply) {
    ui_popup_teardown_t* t = (ui_popup_teardown_t*)user;
    (void)reply;
    /* The window is gone; the surface is released once the compositor has
     * acknowledged the detach and dropped its mapping. */
    if (t->buf_id <= 0 || wasmos_sys_intent_send(t->loop,
                                                 t->gfx_endpoint,
                                                 t->event_endpoint,
                                                 GFX_IPC_DETACH_SURFACE,
                                                 t->win_id,
                                                 t->buf_id,
                                                 0,
                                                 0,
                                                 ui_popup_teardown_released,
                                                 t,
                                                 NULL) != 0) {
        ui_popup_teardown_released(t, reply);
    }
}

/* Hand a window and a surface (either may be 0) to a teardown record. */
static inline void ui_popup_teardown(ui_context_t* ctx, int32_t win_id, int32_t buf_id) {
    if (win_id <= 0 && buf_id <= 0)
        return;
    ui_popup_teardown_t* t = (ui_popup_teardown_t*)malloc(sizeof(*t));
    if (t) {
        t->loop = ui_ctx_loop(ctx);
        t->gfx_endpoint = ctx->gfx_endpoint;
        t->event_endpoint = ctx->event_endpoint;
        t->win_id = win_id;
        t->buf_id = buf_id;
        if (win_id > 0 && wasmos_sys_intent_send(ui_ctx_loop(ctx),
                                                 ctx->gfx_endpoint,
                                                 ctx->event_endpoint,
                                                 GFX_IPC_DESTROY_WINDOW,
                                                 win_id,
                                                 0,
                                                 0,
                                                 0,
                                                 ui_popup_teardown_destroyed,
                                                 t,
                                                 NULL) == 0)
            return;
        free(t);
    }
    /* No record or no request: release the surface now (the borrow is revoked
     * with it) and leave the window to the compositor's orphan cleanup. */
    if (buf_id > 0) {
        (void)wasmos_xfer_buffer_unmap(buf_id);
        (void)wasmos_xfer_buffer_release(buf_id);
    }
}

/* Send a popup request as an intent whose user is the popup's record. */
static inline int32_t ui_popup_request(ui_menu_item_data_t* d, int32_t opcode, int32_t a0,
                                       int32_t a1, int32_t a2, int32_t a3,
                                       void (*on_reply)(void* user, const wasmos_ipc_message_t*)) {
    ui_context_t* ctx = d->ctx;
    return wasmos_sys_intent_send(ui_ctx_loop(ctx),
                                  ctx->gfx_endpoint,
                                  ctx->event_endpoint,
                                  opcode,
                                  a0,
                                  a1,
                                  a2,
                                  a3,
                                  on_reply,
                                  d,
                                  NULL);
}

/* Forget every request still in flight for this popup record: their answers
 * then match no intent and are dropped. */
static inline void ui_popup_cancel_requests(ui_context_t* ctx, ui_menu_item_data_t* d) {
    for (int32_t j = 0; j < WASMOS_SYS_INTENT_MAX; ++j) {
        if (ui_ctx_loop(ctx)->intents[j].in_use && ui_ctx_loop(ctx)->intents[j].user == d)
            wasmos_sys_intent_cancel(ui_ctx_loop(ctx), ui_ctx_loop(ctx)->intents[j].request_id);
    }
}

/* Reset the popup fields to CLOSED, handing what it held to a teardown. */
static inline void ui_popup_reset(ui_context_t* ctx, ui_menu_item_data_t* d) {
    ui_popup_cancel_requests(ctx, d);
    ui_popup_teardown(ctx, d->popup_win_id, d->popup_buf_id);
    d->popup_step = UI_POPUP_CLOSED;
    d->popup_close_wanted = 0;
    d->popup_win_id = 0;
    d->popup_buf_id = 0;
    d->popup_borrow_id = 0;
    d->popup_base = NULL;
    d->popup_w = 0;
    d->popup_h = 0;
    d->popup_hovered = -1;
    d->popup_prev_buttons = 0;
    d->popup_has_focus = 0;
    d->popup_revealed = 0;
    d->popup_present_inflight = 0;
    d->popup_present_again = 0;
}

/* The step in flight answered: whether the chain goes on. A close asked for in
 * the meantime, or a failed step, ends it here. */
static inline int32_t ui_popup_continue(ui_menu_item_data_t* d, const wasmos_ipc_message_t* reply) {
    if (d->popup_close_wanted || ui_gfx_status(reply) != WASMOS_ERR_NONE) {
        ui_popup_reset(d->ctx, d);
        return 0;
    }
    return 1;
}

static inline void ui_popup_on_revealed(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
}

static inline void ui_popup_on_present(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    d->popup_present_inflight = 0;
    if (d->popup_step != UI_POPUP_OPEN)
        return;
    if (!d->popup_revealed && ui_gfx_status(reply) == WASMOS_ERR_NONE) {
        d->popup_revealed = 1;
        /* Reveal now that the surface has content, so no placeholder frame
         * flashes. A top-level popup takes focus so it receives pointer events;
         * a hover-opened sub-menu stays a preview until its row is clicked,
         * since focus would trap the pointer and its parent would stop
         * tracking hover over sibling rows. */
        (void)ui_popup_request(d,
                               GFX_IPC_SET_WINDOW_FLAGS,
                               d->popup_win_id,
                               (int32_t)(GFX_WINDOW_FLAG_TOPMOST | GFX_WINDOW_FLAG_NO_CHROME |
                                         GFX_WINDOW_FLAG_NO_TASK_LIST),
                               0,
                               0,
                               ui_popup_on_revealed);
        if (d->popup_take_focus) {
            (void)ui_popup_request(
                d, GFX_IPC_FOCUS_WINDOW, d->popup_win_id, 0, 0, 0, ui_popup_on_revealed);
            d->popup_has_focus = 1;
        }
    }
    if (d->popup_present_again) {
        d->popup_present_again = 0;
        ui_menu_item_popup_present(d->ctx, d);
    }
}

/* Present the popup's surface (already painted). At most one present is in
 * flight; a repaint meanwhile presents again when it is answered. */
static inline void ui_menu_item_popup_present(ui_context_t* ctx, ui_menu_item_data_t* d) {
    (void)ctx;
    if (!d || d->popup_step != UI_POPUP_OPEN || !d->popup_base)
        return;
    if (d->popup_present_inflight) {
        d->popup_present_again = 1;
        return;
    }
    /* No write-back: the mapping IS the surface's frames on both runtimes
     * (tests/test_xfer_map_alias.py). */
    if (ui_popup_request(d,
                         GFX_IPC_PRESENT_WINDOW,
                         d->popup_win_id,
                         d->popup_buf_id,
                         0,
                         0,
                         ui_popup_on_present) == 0)
        d->popup_present_inflight = 1;
}

static inline void ui_popup_on_attach(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    ui_context_t* ctx = d->ctx;
    ui_component_t* mi = ui_component_by_id(ctx, d->owner_id);
    d->popup_step = UI_POPUP_OPEN;
    d->popup_base = ptr_cast(uint8_t, (uint32_t)d->popup_mapped);
    d->popup_hovered = -1;
    d->popup_prev_buttons = 0;
    d->popup_flushing = 1; /* discard stale button-down events from before the popup opened */
    if (!mi) {
        ui_popup_reset(ctx, d);
        return;
    }
    ui_menu_item_popup_render(ctx, mi, -1);
    ui_menu_item_popup_present(ctx, d);
}

static inline void ui_popup_on_spec(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    ui_context_t* ctx = d->ctx;
    const int32_t surface_bytes = reply->arg2;
    if (surface_bytes <= 0) {
        ui_popup_reset(ctx, d);
        return;
    }
    /* The popup surface is OWNED here and lent READ to the compositor, the same
     * ownership the main window uses: a server cannot own a buffer it hands to
     * a client. */
    const int32_t buf_id = wasmos_xfer_buffer_acquire(surface_bytes);
    if (buf_id <= 0) {
        ui_popup_reset(ctx, d);
        return;
    }
    d->popup_buf_id = buf_id;
    const int32_t borrow_id =
        wasmos_xfer_buffer_borrow(ctx->gfx_endpoint, buf_id, WASMOS_BUFFER_GRANT_READ);
    const int32_t mapped = borrow_id > 0 ? wasmos_xfer_buffer_map(buf_id) : -1;
    if (mapped < 0) {
        ui_popup_reset(ctx, d);
        return;
    }
    d->popup_borrow_id = borrow_id;
    d->popup_mapped = mapped;
    d->popup_step = UI_POPUP_ATTACHING;
    if (ui_popup_request(
            d, GFX_IPC_ATTACH_SURFACE, d->popup_win_id, buf_id, borrow_id, 0, ui_popup_on_attach) !=
        0)
        ui_popup_reset(ctx, d);
}

static inline void ui_popup_on_move(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    d->popup_step = UI_POPUP_SPEC;
    if (ui_popup_request(d, GFX_IPC_GET_SURFACE_SPEC, d->popup_win_id, 0, 0, 0, ui_popup_on_spec) !=
        0)
        ui_popup_reset(d->ctx, d);
}

static inline void ui_popup_on_flags(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    d->popup_step = UI_POPUP_MOVING;
    if (ui_popup_request(
            d, GFX_IPC_MOVE_WINDOW, d->popup_win_id, d->popup_x, d->popup_y, 0, ui_popup_on_move) !=
        0)
        ui_popup_reset(d->ctx, d);
}

static inline void ui_popup_on_create(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (ui_gfx_status(reply) == WASMOS_ERR_NONE && reply->arg1 > 0)
        d->popup_win_id = reply->arg1; /* known now, so a teardown destroys it */
    if (!ui_popup_continue(d, reply))
        return;
    d->popup_step = UI_POPUP_FLAGS;
    /* INVISIBLE during setup prevents the placeholder flash before the first present. */
    if (ui_popup_request(d,
                         GFX_IPC_SET_WINDOW_FLAGS,
                         d->popup_win_id,
                         (int32_t)(GFX_WINDOW_FLAG_TOPMOST | GFX_WINDOW_FLAG_NO_CHROME |
                                   GFX_WINDOW_FLAG_NO_TASK_LIST | GFX_WINDOW_FLAG_INVISIBLE),
                         0,
                         0,
                         ui_popup_on_flags) != 0)
        ui_popup_reset(d->ctx, d);
}

/* Close mi's popup and, recursively, every descendant's (clearing their
 * dropdown_open too). Never waits: an open popup's window and surface go to a
 * teardown record and the fields reset at once; a popup still opening is
 * closed when its step in flight answers.
 *
 * mi's own dropdown_open is deliberately left alone, so a caller that closes
 * the window without clearing the flag will see ui_menu_item_sync_popup()
 * reopen it on the next drain. */
static inline void ui_menu_item_popup_close(ui_context_t* ctx, ui_component_t* mi) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (!d)
        return;
    int32_t cid = mi->first_child_id;
    while (cid > 0) {
        ui_component_t* child = ui_component_by_id(ctx, cid);
        if (!child)
            break;
        ui_menu_item_data_t* cd = (ui_menu_item_data_t*)child->component_data;
        if (cd) {
            cd->dropdown_open = 0;
            if (cd->popup_step != UI_POPUP_CLOSED)
                ui_menu_item_popup_close(ctx, child);
        }
        cid = child->next_sibling_id;
    }
    if (d->popup_step == UI_POPUP_CLOSED)
        return;
    if (d->popup_step == UI_POPUP_OPEN) {
        ui_popup_reset(ctx, d);
        return;
    }
    d->popup_close_wanted = 1;
}

/* Start opening mi's popup. Requires dropdown_open to be set already and does
 * nothing for a leaf item or a popup that already exists or is opening (a close
 * asked for meanwhile is withdrawn instead). Whether the popup takes focus
 * depends on the parent: a top-level item (parent is the MENU_BAR) and a
 * context menu focus their popup, a sub-menu opened by hover stays a
 * focus-less preview until clicked. A context menu whose anchor is not on
 * screen yet is not opened here but by ui_menu_popup(), and its request is
 * dropped. */
static inline void ui_menu_item_popup_open(ui_context_t* ctx, ui_component_t* mi) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (!d || !d->dropdown_open)
        return;
    if (d->popup_step != UI_POPUP_CLOSED) {
        d->popup_close_wanted = 0;
        return;
    }
    if (mi->parent_id == 0 && d->anchored && !d->anchor_located) {
        d->dropdown_open = 0;
        return;
    }
    const int32_t child_count = ui_menu_item_child_count(ctx, mi);
    if (child_count <= 0 || ctx->gfx_endpoint < 0)
        return;
    const ui_component_t* parent = ui_component_by_id(ctx, mi->parent_id);
    d->ctx = ctx;
    d->owner_id = mi->id;
    d->popup_take_focus =
        (parent && parent->type == UI_COMPONENT_MENU_BAR) || (!parent && d->anchored);
    ui_menu_item_popup_position(
        ctx, mi, child_count, &d->popup_x, &d->popup_y, &d->popup_w, &d->popup_h);
    d->popup_step = UI_POPUP_CREATING;
    /* Source the popup window from the event endpoint so it becomes the popup's
     * owner: the compositor then pushes the popup's pointer/focus events to the
     * window's loop. */
    if (ui_popup_request(d,
                         GFX_IPC_CREATE_WINDOW,
                         d->popup_w,
                         d->popup_h,
                         (int32_t)GFX_IPC_ABI_MAGIC,
                         (int32_t)gfx_ipc_header_pack(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
                         ui_popup_on_create) != 0)
        ui_popup_reset(ctx, d);
}

/* Flag-only open/close for a bar item. ui_loop_drain -> ui_menu_item_sync_popup
 * turns dropdown_open into the actual popup window.
 *
 * Open is refused for a leaf (an item with no children), so nothing is marked
 * dirty in that case. Close always sets the flag and marks dirty, whether or
 * not a popup exists. Neither issues any compositor IPC. */
static inline void ui_menu_item_open_dropdown(ui_context_t* ctx, ui_component_t* mi) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (!d)
        return;
    if (mi->first_child_id > 0) {
        d->dropdown_open = 1;
        ui_mark_dirty(ctx);
    }
}

static inline void ui_menu_item_close_dropdown(ui_context_t* ctx, ui_component_t* mi) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (d) {
        d->dropdown_open = 0;
        ui_mark_dirty(ctx);
    }
}

/* Reconcile the popup window with dropdown_open. Called for every MENU_ITEM
 * from ui_loop_drain, so a flag flipped anywhere takes effect on the next
 * repaint; a size change reopens the window.
 *
 * Closed with no window, or open with a window of the right height, are both
 * no-ops, except that an open popup is repainted and presented when text
 * runs have settled since it was last painted (ui_text_cache_t.generation).
 * The height comparison is how an item whose entries changed gets a correctly
 * sized popup; a change that leaves the child count the same is not detected
 * and the popup keeps its old contents until something else repaints it. */
static inline void ui_menu_item_sync_popup(ui_context_t* ctx, ui_component_t* mi) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (!d)
        return;
    if (!d->dropdown_open) {
        if (d->popup_step != UI_POPUP_CLOSED)
            ui_menu_item_popup_close(ctx, mi);
        return;
    }
    const int32_t child_count = ui_menu_item_child_count(ctx, mi);
    const int32_t expected_h = child_count * 22;
    if (d->popup_step == UI_POPUP_CLOSED) {
        ui_menu_item_popup_open(ctx, mi);
    } else if (d->popup_step == UI_POPUP_OPEN && d->popup_h != expected_h) {
        ui_menu_item_popup_close(ctx, mi);
        ui_menu_item_popup_open(ctx, mi);
    } else if (d->popup_step == UI_POPUP_OPEN && d->popup_text_gen != ctx->text.generation) {
        /* Text runs settled since the popup was painted: labels it drew as
         * missing can be drawn now. */
        ui_menu_item_popup_render(ctx, mi, d->popup_hovered);
        ui_menu_item_popup_present(ctx, d);
    }
}

/* Handle one GFX_EVENT_POINTER from mi's popup window. msg->arg3 carries
 * popup-window coordinates, so the row is py / item_h with no translation.
 * Hover moves open/close sub-popups as a preview; a left release activates a
 * leaf's on_click or hands the sub-popup focus.
 *
 * The caller must have routed the event to the component that owns the window
 * it came from; this function does not check the event's window id. Button-down
 * events queued before the popup existed are discarded until the first release
 * (popup_flushing), so the click that opened a menu cannot immediately pick a
 * row under the cursor. Activation happens on release, not press. A release
 * outside the popup does nothing — dismissal comes from FOCUS_LOST. */
static inline void ui_menu_item_handle_popup_event(ui_context_t* ctx, ui_component_t* mi,
                                                   const gfx_event_record_t* ev) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (!d || d->popup_win_id == 0)
        return;

    const int32_t px = ui_ptr_evt_x(ev->arg2);
    const int32_t py = ui_ptr_evt_y(ev->arg2);
    const uint32_t buttons = ui_ptr_evt_buttons(ev->arg2);
    (void)px;

    /* Flush stale button-down events queued before popup opened. */
    if (d->popup_flushing) {
        if (buttons & 1u) {
            return;
        }
        d->popup_flushing = 0;
        d->popup_prev_buttons = 0;
    }

    const int32_t left_now = (buttons & 1u) != 0;
    const int32_t left_prev = (d->popup_prev_buttons & 1u) != 0;
    d->popup_prev_buttons = buttons;

    const int32_t item_h = 22;
    const int32_t child_count = ui_menu_item_child_count(ctx, mi);
    const int32_t hovered = (py >= 0 && py < d->popup_h) ? (py / item_h) : -1;

    if (hovered != d->popup_hovered) {
        const int32_t old_row = d->popup_hovered;
        d->popup_hovered = hovered;

        /* Close sub-popup of previously-hovered child (if it has one). */
        if (old_row >= 0) {
            ui_component_t* old_child = ui_menu_item_child_at_row(ctx, mi, old_row);
            if (old_child && old_child->first_child_id > 0) {
                ui_menu_item_data_t* ocd = (ui_menu_item_data_t*)old_child->component_data;
                if (ocd) {
                    ocd->dropdown_open = 0;
                    if (ocd->popup_step != UI_POPUP_CLOSED)
                        ui_menu_item_popup_close(ctx, old_child);
                }
            }
        }

        /* Render first: this updates each child->bounds to its screen-space row rect,
         * which popup_position uses to place the sub-popup to the right. */
        ui_menu_item_popup_render(ctx, mi, hovered);
        ui_menu_item_popup_present(ctx, d);

        /* Open sub-popup for newly-hovered non-leaf child (bounds now correct). */
        if (hovered >= 0) {
            ui_component_t* new_child = ui_menu_item_child_at_row(ctx, mi, hovered);
            if (new_child && new_child->first_child_id > 0) {
                ui_menu_item_data_t* ncd = (ui_menu_item_data_t*)new_child->component_data;
                if (ncd && ncd->popup_step == UI_POPUP_CLOSED) {
                    ncd->dropdown_open = 1;
                    ui_menu_item_popup_open(ctx, new_child);
                }
            }
        }
    }

    if (!left_now && left_prev) {
        if (hovered >= 0 && hovered < child_count) {
            ui_component_t* child = ui_menu_item_child_at_row(ctx, mi, hovered);
            if (child) {
                if (child->first_child_id == 0) {
                    /* Leaf: dismiss the whole menu first -- every popup up to
                     * the bar, not just this one -- so the callback runs with
                     * the menu already closed, from values cached beforehand. */
                    ui_button_click_cb_t cb = child->on_click;
                    void* user_data = child->on_click_user;
                    const int32_t child_id = child->id;
                    ui_menu_item_dismiss_popup(ctx, mi);
                    if (cb)
                        cb(ctx, child_id, user_data);
                    ui_mark_dirty(ctx);
                } else {
                    /* Non-leaf: give sub-popup focus if preview is showing */
                    ui_menu_item_data_t* cd = (ui_menu_item_data_t*)child->component_data;
                    if (cd) {
                        if (cd->popup_step == UI_POPUP_CLOSED) {
                            /* Preview not yet open — open it now */
                            cd->dropdown_open = 1;
                            ui_menu_item_popup_open(ctx, child);
                        }
                        /* Hand it focus: now if it is showing, else when it is
                         * revealed. */
                        cd->popup_take_focus = 1;
                        if (cd->popup_step == UI_POPUP_OPEN && cd->popup_revealed) {
                            (void)ui_popup_request(cd,
                                                   GFX_IPC_FOCUS_WINDOW,
                                                   cd->popup_win_id,
                                                   0,
                                                   0,
                                                   0,
                                                   ui_popup_on_revealed);
                            cd->popup_has_focus = 1;
                        }
                    }
                }
            }
        }
        /* A release outside the popup deliberately does nothing: the popup is
         * dismissed by FOCUS_LOST once the click lands outside the whole menu
         * hierarchy. Closing here would also fire when the pointer merely
         * drifted a few pixels past the popup edge. */
    }
}

/* Pointer release inside the bar window: a leaf bar item fires its on_click,
 * a non-leaf toggles its own dropdown after closing its siblings. Popup rows
 * are handled by ui_menu_item_handle_popup_event instead.
 *
 * (x, y) are bar-window coordinates. Only items whose parent is a MENU_BAR are
 * considered, and the first one containing the point wins; a release that hits
 * none does nothing. Toggling only sets flags — the window itself follows on
 * the next ui_loop_drain(). */
static inline void ui_menu_item_handle_pointer_release(ui_context_t* ctx, int32_t x, int32_t y) {
    int32_t mi_id2 = -1;
    for (int32_t ci2 = 0; ci2 < ctx->component_count; ++ci2) {
        ui_component_t* mc = &ctx->components[ci2];
        if (!mc->in_use || mc->type != UI_COMPONENT_MENU_ITEM)
            continue;
        /* Only top-level bar items (parent is MENU_BAR or root) */
        const ui_component_t* par = ui_component_by_id(ctx, mc->parent_id);
        if (!par || par->type != UI_COMPONENT_MENU_BAR)
            continue;
        if (ui_point_in_bounds(x, y, mc->bounds)) {
            mi_id2 = mc->id;
            break;
        }
    }
    if (mi_id2 > 0) {
        ui_component_t* mi2 = ui_component_by_id(ctx, mi_id2);
        ui_menu_item_data_t* d2 = mi2 ? (ui_menu_item_data_t*)mi2->component_data : NULL;
        if (mi2 && d2 && ui_point_in_bounds(x, y, mi2->bounds)) {
            /* Check if this bar item is a pure leaf (no children) */
            if (mi2->first_child_id == 0) {
                /* Leaf bar item: fire its own on_click directly */
                if (mi2->on_click)
                    mi2->on_click(ctx, mi2->id, mi2->on_click_user);
                ui_mark_dirty(ctx);
            } else {
                /* Non-leaf: toggle dropdown open/close, close siblings first */
                const int32_t will_open = !d2->dropdown_open;
                for (int32_t ci3 = 0; ci3 < ctx->component_count; ++ci3) {
                    ui_component_t* sib = &ctx->components[ci3];
                    if (!sib->in_use || sib->type != UI_COMPONENT_MENU_ITEM)
                        continue;
                    const ui_component_t* sp = ui_component_by_id(ctx, sib->parent_id);
                    if (!sp || sp->type != UI_COMPONENT_MENU_BAR)
                        continue;
                    ui_menu_item_close_dropdown(ctx, sib);
                }
                if (will_open)
                    ui_menu_item_open_dropdown(ctx, mi2);
                ui_mark_dirty(ctx);
            }
        }
    }
}

/* Close every menu popup in the context. The mi argument is the component that
 * observed the focus loss and is not otherwise consulted: dismissal is
 * all-or-nothing across the whole menu hierarchy.
 *
 * Clears dropdown_open on every MENU_ITEM in the pool and closes any popup each
 * still owns or is opening, then marks the context dirty. Never waits. */
static inline void ui_menu_item_dismiss_popup(ui_context_t* ctx, ui_component_t* mi) {
    for (int32_t i = 0; i < ctx->component_count; ++i) {
        ui_component_t* c = &ctx->components[i];
        if (!c->in_use || c->type != UI_COMPONENT_MENU_ITEM)
            continue;
        ui_menu_item_data_t* cd = (ui_menu_item_data_t*)c->component_data;
        if (!cd)
            continue;
        cd->dropdown_open = 0;
        if (cd->popup_step != UI_POPUP_CLOSED)
            ui_menu_item_popup_close(ctx, c);
    }
    (void)mi;
    ui_mark_dirty(ctx);
}

static inline void ui_popup_on_display(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    ui_context_t* ctx = d->ctx;
    if (reply->arg1 > 0 && reply->arg2 > 0) {
        ctx->display_w = reply->arg1;
        ctx->display_h = reply->arg2;
    }
    ui_component_t* mi = ui_component_by_id(ctx, d->owner_id);
    d->popup_step = UI_POPUP_CLOSED;
    d->anchor_located = 1;
    if (mi)
        ui_menu_item_popup_open(ctx, mi);
}

static inline void ui_popup_on_position(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    d->anchor_x += reply->arg1;
    d->anchor_y += reply->arg2;
    if (ui_popup_request(d, GFX_IPC_GET_DISPLAY_INFO, 0, 0, 0, 0, ui_popup_on_display) != 0)
        ui_popup_reset(d->ctx, d);
}

/* Open MENU_ITEM `menu_id` as a context menu: its popup, listing its entries,
 * with its top-left corner at (x, y) in the window's content coordinates
 * (where a pointer event says the pointer is), kept inside the display
 * (ui_menu_item_popup_position). The menu must be a MENU_ITEM with entries that
 * was never appended to the tree (ui_component_create_menu_item, then
 * ui_menu_item_add_item for each entry). Any menu open in the window closes
 * first, this one included, so a second call moves the menu.
 *
 * Never waits: the window's position and the display's size are asked for
 * (GFX_IPC_GET_WINDOW_POSITION, GFX_IPC_GET_DISPLAY_INFO) and the popup opens
 * once both are answered; it takes the focus when it shows, and goes when the
 * focus leaves it (a click elsewhere) or an entry is chosen, which closes it
 * before the entry's on_click runs. A failed step leaves the menu closed.
 * The entries may be rebuilt while it is closed
 * (ui_component_remove_children, then ui_menu_item_add_item).
 *
 * Returns WASMOS_ERR_NONE when the menu is on its way, WASMOS_ERR_GFX_INVALID
 * for an id that is not such a menu or one without entries,
 * WASMOS_ERR_GFX_BUSY while the window is not open yet, and
 * WASMOS_ERR_GFX_NO_REPLY when the first request could not be sent. */
static inline int32_t ui_menu_popup(ui_context_t* ctx, int32_t menu_id, int32_t x, int32_t y) {
    ui_component_t* mi = ui_component_by_id(ctx, menu_id);
    ui_menu_item_data_t* d = mi ? (ui_menu_item_data_t*)mi->component_data : NULL;
    if (!d || mi->type != UI_COMPONENT_MENU_ITEM || mi->parent_id != 0 || mi->first_child_id == 0)
        return WASMOS_ERR_GFX_INVALID;
    if (ctx->window_id <= 0 || ctx->gfx_endpoint < 0)
        return WASMOS_ERR_GFX_BUSY;
    ui_menu_item_dismiss_popup(ctx, mi);
    /* A focus loss not settled yet is about the menus just dismissed: the
     * press that took the focus may be the one opening this menu. */
    ctx->menu_focus_left = 0;
    if (d->popup_step != UI_POPUP_CLOSED)
        ui_popup_reset(ctx, d);
    d->ctx = ctx;
    d->owner_id = mi->id;
    d->anchored = 1;
    d->anchor_located = 0;
    d->anchor_x = x;
    d->anchor_y = y;
    d->dropdown_open = 1;
    d->popup_step = UI_POPUP_LOCATING;
    const int32_t rc = ui_popup_request(
        d, GFX_IPC_GET_WINDOW_POSITION, ctx->window_id, 0, 0, 0, ui_popup_on_position);
    if (rc != 0) {
        ui_popup_reset(ctx, d);
        d->dropdown_open = 0;
        return WASMOS_ERR_GFX_NO_REPLY;
    }
    return WASMOS_ERR_NONE;
}

/* Where the popup of MENU_ITEM `menu_id` is on screen: 1 with `out` filled once
 * the popup shows (its first frame presented), 0 while it is closed or still
 * opening. */
static inline int32_t ui_menu_popup_rect(ui_context_t* ctx, int32_t menu_id, ui_rect_t* out) {
    const ui_component_t* mi = ui_component_by_id(ctx, menu_id);
    const ui_menu_item_data_t* d = mi && mi->type == UI_COMPONENT_MENU_ITEM
                                       ? (const ui_menu_item_data_t*)mi->component_data
                                       : NULL;
    if (!d || d->popup_step != UI_POPUP_OPEN || !d->popup_revealed)
        return 0;
    if (out) {
        out->x = d->popup_x;
        out->y = d->popup_y;
        out->w = d->popup_w;
        out->h = d->popup_h;
    }
    return 1;
}

/* destroy_data op for UI_COMPONENT_MENU_ITEM: frees the label, ends the popup
 * if one is open or opening, frees the data struct and clears component_data.
 * Tolerates already-cleared data; the component pointer itself must be
 * non-NULL.
 *
 * Requests still in flight for the popup are cancelled, since their
 * continuations name this record. Its window is destroyed without waiting
 * (DESTROY_WINDOW is sent and its answer is not awaited, because the context
 * may be going away with it) and its surface is released, which revokes the
 * compositor's borrow. */
static inline void ui_menu_item_destroy_data(ui_component_t* c) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)c->component_data;
    if (!d)
        return;
    if (d->text.text)
        free(d->text.text);
    if (d->ctx && d->popup_step != UI_POPUP_CLOSED) {
        ui_context_t* ctx = d->ctx;
        ui_popup_cancel_requests(ctx, d);
        if (d->popup_win_id > 0 && ctx->gfx_endpoint >= 0) {
            (void)wasmos_ipc_send(ctx->gfx_endpoint,
                                  ctx->event_endpoint,
                                  GFX_IPC_DESTROY_WINDOW,
                                  ctx->req_id++,
                                  d->popup_win_id,
                                  0,
                                  0,
                                  0);
        }
    }
    if (d->popup_buf_id > 0) {
        (void)wasmos_xfer_buffer_unmap(d->popup_buf_id);
        (void)wasmos_xfer_buffer_release(d->popup_buf_id);
    }
    free(d);
    c->component_data = NULL;
}

#endif /* WASMOS_LIBUI_MENU_ITEM_H */
