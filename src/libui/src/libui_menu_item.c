#include "wasmos/libui.h"

int32_t ui_menu_badge_x(int32_t popup_w, int32_t submenu) {
    return popup_w - UI_MENU_BADGE_RIGHT - UI_MENU_ICON_PX - (submenu ? UI_MENU_ARROW_W : 0);
}

int32_t ui_menu_item_child_count(const ui_context_t* ctx, const ui_component_t* mi) {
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

ui_component_t* ui_menu_item_child_at_row(ui_context_t* ctx, const ui_component_t* mi,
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

void ui_render_menu_item(ui_context_t* ctx, const ui_component_t* c, ui_rect_t draw_bounds,
                         ui_rect_t clip, int32_t offset_y) {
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

void ui_menu_item_popup_position(const ui_context_t* ctx, const ui_component_t* mi,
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

bool ui_menu_item_popup_contains(const ui_context_t* ctx, const ui_component_t* c, int32_t x,
                                 int32_t y) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)c->component_data;
    if (!d || !d->dropdown_open || d->popup_win_id == 0)
        return false;
    (void)ctx;
    (void)x;
    (void)y;
    return false;
}

void ui_menu_item_popup_render(ui_context_t* ctx, ui_component_t* mi, int32_t hovered_row) {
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

void ui_popup_teardown_released(void* user, const wasmos_ipc_message_t* reply) {
    ui_popup_teardown_t* t = (ui_popup_teardown_t*)user;
    (void)reply;
    if (t->buf_id > 0) {
        (void)wasmos_xfer_buffer_unmap(t->buf_id);
        (void)wasmos_xfer_buffer_release(t->buf_id);
    }
    free(t);
}

void ui_popup_teardown_destroyed(void* user, const wasmos_ipc_message_t* reply) {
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

void ui_popup_teardown(ui_context_t* ctx, int32_t win_id, int32_t buf_id) {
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

int32_t ui_popup_request(ui_menu_item_data_t* d, int32_t opcode, int32_t a0, int32_t a1, int32_t a2,
                         int32_t a3, void (*on_reply)(void* user, const wasmos_ipc_message_t*)) {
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

void ui_popup_cancel_requests(ui_context_t* ctx, ui_menu_item_data_t* d) {
    for (int32_t j = 0; j < WASMOS_SYS_INTENT_MAX; ++j) {
        if (ui_ctx_loop(ctx)->intents[j].in_use && ui_ctx_loop(ctx)->intents[j].user == d)
            wasmos_sys_intent_cancel(ui_ctx_loop(ctx), ui_ctx_loop(ctx)->intents[j].request_id);
    }
}

void ui_popup_reset(ui_context_t* ctx, ui_menu_item_data_t* d) {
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

int32_t ui_popup_continue(ui_menu_item_data_t* d, const wasmos_ipc_message_t* reply) {
    if (d->popup_close_wanted || ui_gfx_status(reply) != WASMOS_ERR_NONE) {
        ui_popup_reset(d->ctx, d);
        return 0;
    }
    return 1;
}

void ui_popup_on_revealed(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    (void)reply;
}

void ui_popup_on_present(void* user, const wasmos_ipc_message_t* reply) {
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

void ui_menu_item_popup_present(ui_context_t* ctx, ui_menu_item_data_t* d) {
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

void ui_popup_on_attach(void* user, const wasmos_ipc_message_t* reply) {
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

void ui_popup_on_spec(void* user, const wasmos_ipc_message_t* reply) {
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

void ui_popup_on_move(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    d->popup_step = UI_POPUP_SPEC;
    if (ui_popup_request(d, GFX_IPC_GET_SURFACE_SPEC, d->popup_win_id, 0, 0, 0, ui_popup_on_spec) !=
        0)
        ui_popup_reset(d->ctx, d);
}

void ui_popup_on_flags(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    d->popup_step = UI_POPUP_MOVING;
    if (ui_popup_request(
            d, GFX_IPC_MOVE_WINDOW, d->popup_win_id, d->popup_x, d->popup_y, 0, ui_popup_on_move) !=
        0)
        ui_popup_reset(d->ctx, d);
}

void ui_popup_on_create(void* user, const wasmos_ipc_message_t* reply) {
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

void ui_menu_item_popup_close(ui_context_t* ctx, ui_component_t* mi) {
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

void ui_menu_item_popup_open(ui_context_t* ctx, ui_component_t* mi) {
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

void ui_menu_item_open_dropdown(ui_context_t* ctx, ui_component_t* mi) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (!d)
        return;
    if (mi->first_child_id > 0) {
        d->dropdown_open = 1;
        ui_mark_dirty(ctx);
    }
}

void ui_menu_item_close_dropdown(ui_context_t* ctx, ui_component_t* mi) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)mi->component_data;
    if (d) {
        d->dropdown_open = 0;
        ui_mark_dirty(ctx);
    }
}

void ui_menu_item_sync_popup(ui_context_t* ctx, ui_component_t* mi) {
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

void ui_menu_item_handle_popup_event(ui_context_t* ctx, ui_component_t* mi,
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

void ui_menu_item_handle_pointer_release(ui_context_t* ctx, int32_t x, int32_t y) {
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

void ui_menu_item_dismiss_popup(ui_context_t* ctx, ui_component_t* mi) {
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

void ui_popup_on_display(void* user, const wasmos_ipc_message_t* reply) {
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

void ui_popup_on_position(void* user, const wasmos_ipc_message_t* reply) {
    ui_menu_item_data_t* d = (ui_menu_item_data_t*)user;
    if (!ui_popup_continue(d, reply))
        return;
    d->anchor_x += reply->arg1;
    d->anchor_y += reply->arg2;
    if (ui_popup_request(d, GFX_IPC_GET_DISPLAY_INFO, 0, 0, 0, 0, ui_popup_on_display) != 0)
        ui_popup_reset(d->ctx, d);
}

int32_t ui_menu_popup(ui_context_t* ctx, int32_t menu_id, int32_t x, int32_t y) {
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

int32_t ui_menu_popup_rect(ui_context_t* ctx, int32_t menu_id, ui_rect_t* out) {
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

void ui_menu_item_destroy_data(ui_component_t* c) {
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
