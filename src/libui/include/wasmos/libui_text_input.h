#ifndef WASMOS_LIBUI_TEXT_INPUT_H
#define WASMOS_LIBUI_TEXT_INPUT_H

/* libui_text_input.h - Text input component specific rendering. */

/* Render op for UI_COMPONENT_TEXT_INPUT. Draws the field, its text in white,
 * and — while this component holds keyboard focus — a highlighted outline plus
 * a caret bar after the last character. The text is never scrolled or clipped
 * to the field: a string wider than the component is clipped only by the clip
 * rectangle the core passes in. */
static inline void ui_render_text_input(ui_context_t* ctx, const ui_component_t* c,
                                        ui_rect_t draw_bounds, ui_rect_t clip, int32_t offset_y) {
    const ui_font_face_t* face = ui_component_face(ctx, c);
    (void)offset_y;
    ui_text_data_t* td = (ui_text_data_t*)c->component_data;
    const int32_t active = (ctx->focused_component_id == c->id);
    const uint32_t inner = active ? 0xFF1F3148u : 0xFF1C2738u;
    const uint32_t outline = active ? 0xFF89C9FFu : c->border_color;
    ui_fill_rect_clip(ctx->mapped_base,
                      ctx->width,
                      ctx->height,
                      draw_bounds.x + 1,
                      draw_bounds.y + 1,
                      draw_bounds.w - 2,
                      draw_bounds.h - 2,
                      inner,
                      clip);
    ui_stroke_rect_clip(ctx->mapped_base, ctx->width, ctx->height, draw_bounds, 1, outline, clip);
    const int32_t tx = draw_bounds.x + c->padding_px;
    const int32_t ty = draw_bounds.y + (draw_bounds.h - ui_face_px(ctx, face)) / 2;
    ui_draw_text_in(ctx, face, tx, ty, (td && td->text) ? td->text : "", 0xFFFFFFFFu, clip);
    if (active) {
        const int32_t caret_x =
            tx + ui_measure_text_in(ctx, face, (td && td->text) ? td->text : "");
        ui_fill_rect_clip(ctx->mapped_base,
                          ctx->width,
                          ctx->height,
                          caret_x,
                          ty - 1,
                          1,
                          ui_face_px(ctx, face) + 2,
                          0xFFFFFFFFu,
                          clip);
    }
}

/* Component-owned key handler for focused text input.
 * Core dispatches here for the specific editing behavior (backspace, append printable).
 *
 * `key` is the packed GFX_EVENT_KEY code, decoded with ui_key_char(). Backspace
 * and delete (8, 127) remove one whole UTF-8 character; characters from 32 up
 * are appended, growing the buffer by doubling. Enter (13 or 10) submits the
 * text: it fires the component's on_click (ui_component_set_button_action),
 * if any, and changes nothing. Other control characters below 32 and keys with
 * no character at all (arrows, function keys, which decode to 0) are ignored.
 * The text is edited in place with no caret motion — insertion is always at
 * the end. An allocation failure drops the keystroke silently. */
static inline void ui_text_input_handle_key(ui_context_t* ctx, ui_component_t* c, uint32_t key) {
    ui_text_data_t* td = (ui_text_data_t*)c->component_data;
    if (!td)
        return;

    /* The event code packs scancode:character; only the character edits text.
     * Keys without a character (arrows, function keys) decode to 0 and are
     * ignored here rather than inserted as a bogus codepoint. */
    const uint32_t ch = ui_key_char(key);

    if (ch == 13u || ch == 10u) {
        if (c->on_click)
            c->on_click(ctx, c->id, c->on_click_user);
        return;
    }
    if (ch == 8u || ch == 127u) {
        if (td->text_len > 0) {
            td->text_len = ui_utf8_prev_boundary(td->text, td->text_len);
            td->text[td->text_len] = '\0';
            ui_mark_dirty(ctx);
        }
    } else if (ch >= 32u) {
        uint8_t enc[4];
        const int32_t enc_len = ui_utf8_encode(ch, enc);
        if (enc_len <= 0)
            return;
        const int32_t need = td->text_len + enc_len + 1;
        if (td->text_cap < need) {
            int32_t new_cap = td->text_cap > 0 ? td->text_cap : UI_TEXT_INITIAL_CAP;
            while (new_cap < need)
                new_cap *= 2;
            char* new_text = (char*)malloc((size_t)new_cap);
            if (new_text) {
                if (td->text)
                    memcpy(new_text, td->text, (size_t)td->text_len + 1);
                if (td->text)
                    free(td->text);
                td->text = new_text;
                td->text_cap = new_cap;
            }
        }
        if (td->text_cap >= need) {
            memcpy(td->text + td->text_len, enc, (size_t)enc_len);
            td->text_len += enc_len;
            td->text[td->text_len] = '\0';
            ui_mark_dirty(ctx);
        }
    }
}

#endif /* WASMOS_LIBUI_TEXT_INPUT_H */
