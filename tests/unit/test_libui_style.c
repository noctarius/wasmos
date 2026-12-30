/* Host unit test for libui's styling primitives: the row views
 * (src/libui/include/wasmos/libui_rows.h) -- the geometry, hover, column and
 * style rules LIST_VIEW and TREE_VIEW share -- the rounded fill, rounded
 * components, icon buttons with a hover fill, and the trust badges drawn over
 * icons and beside menu rows (libui_text.h, "Badges").
 *
 * libui (src/libui/src) is compiled straight into this binary; components are
 * created in a context that was never opened, so no message is exchanged
 * except the font requests text drawing queues, which the faked transport
 * records and never answers (cells draw as missing text). Rendering goes into a
 * host framebuffer the cases read back. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "wasmos/libui.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* ---- the faked transport --------------------------------------------------- */

/* GFX_IPC_FETCH_EVENTS requests sent, and the records the next fetch's
 * buffer holds (wasmos_xfer_buffer_read). */
static int32_t g_fetches;
static gfx_event_record_t g_fetch_records[4];

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    (void)dest;
    (void)src;
    (void)request_id;
    if (type == GFX_IPC_FETCH_EVENTS)
        g_fetches++;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    return 0;
}
int32_t wasmos_ipc_create_endpoint(void) {
    return -1;
}
int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    return -1;
}
int32_t wasmos_proc_notify_ready(void) {
    return 0;
}
int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_ipc_last_field(int32_t field) {
    (void)field;
    return -1;
}
int32_t wasmos_ipc_select_create(void) {
    return -1;
}
int32_t wasmos_ipc_select_add(int32_t s, int32_t e) {
    (void)s;
    (void)e;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t s) {
    (void)s;
    return -1;
}
int32_t wasmos_xfer_buffer_acquire(int32_t n) {
    (void)n;
    return -1;
}
int32_t wasmos_xfer_buffer_borrow(int32_t e, int32_t b, int32_t f) {
    (void)e;
    (void)b;
    (void)f;
    return -1;
}
int32_t wasmos_xfer_buffer_map(int32_t b) {
    (void)b;
    return -1;
}
int32_t wasmos_xfer_buffer_unmap(int32_t b) {
    (void)b;
    return -1;
}
int32_t wasmos_xfer_buffer_release(int32_t b) {
    (void)b;
    return -1;
}
int32_t wasmos_xfer_buffer_read(int32_t b, void* dst, int32_t len, int32_t off) {
    (void)b;
    if (off != 0 || len < 0 || (size_t)len > sizeof(g_fetch_records))
        return -1;
    memcpy(dst, g_fetch_records, (size_t)len);
    return 0;
}
/* ui_destroy stops the service watches of a window that never started any. */
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}

/* ---- the context under test -------------------------------------------------- */

#define FB_W 64
#define FB_H 64
static ui_context_t g_ctx;
static uint32_t g_fb[FB_W * FB_H];

/* A context with a component pool, a host framebuffer and no font (text is
 * never fetched: font_handle stays 0). */
static void setup(void) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    memset(g_fb, 0, sizeof(g_fb));
    g_ctx.next_component_id = 1;
    g_ctx.font_endpoint = -1;
    g_ctx.font_px = 14;
    g_ctx.mapped_base = (uint8_t*)g_fb;
    g_ctx.width = FB_W;
    g_ctx.height = FB_H;
    ui_init_component_ops();
    expect(ui_components_reserve(&g_ctx, UI_COMPONENTS_INITIAL_CAP) == 0, "the pool is reserved");
}

static void teardown(void) {
    g_ctx.mapped_base = NULL;
    ui_destroy(&g_ctx);
}

static ui_component_t* make_view(ui_component_type_t type, int32_t rows, int32_t x, int32_t y,
                                 int32_t w, int32_t h) {
    const int32_t id = ui_component_alloc(&g_ctx, type);
    expect(id > 0, "a row view is created");
    for (int32_t i = 0; i < rows; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "row%d", (int)i);
        expect(ui_component_list_append(&g_ctx, id, name) == i, "a row is appended");
    }
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    c->bounds.x = x;
    c->bounds.y = y;
    c->bounds.w = w;
    c->bounds.h = h;
    c->padding_px = 0;
    c->border_px = 0;
    return c;
}

static uint32_t px(int32_t x, int32_t y) {
    return g_fb[y * FB_W + x];
}

static ui_rect_t full(void) {
    ui_rect_t r = {0, 0, FB_W, FB_H};
    return r;
}

/* ---- cases ------------------------------------------------------------------- */

static void test_a_zeroed_style_is_the_classic_look(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 3, 0, 0, 64, 64);
    ui_rows_layout(c);
    expect(ui_rows_index_at(c, 5, 19) == 0 && ui_rows_index_at(c, 5, 20) == 1,
           "rows are 20 px tall");
    ui_rows_render(&g_ctx, c, c->bounds, full());
    expect(px(30, 10) == UI_ROWS_DEFAULT_SELECTED, "the selected first row is filled square");
    expect(px(0, 0) == UI_ROWS_DEFAULT_SELECTED, "to its very corner");
    expect(px(30, 30) == UI_ROWS_DEFAULT_STRIPE_ODD, "the second row is an odd stripe");
    expect(px(30, 50) == UI_ROWS_DEFAULT_STRIPE_EVEN, "the third an even one");
    teardown();
}

static void test_row_height_and_header_shape_the_hit_test(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 10, 0, 0, 64, 64);
    ui_row_style_t s = ui_row_style_modern();
    s.row_h = 10;
    expect(ui_component_set_row_style(&g_ctx, c->id, &s) == 0, "the style is applied");
    const ui_list_column_t cols[2] = {{(char*)"Name", 0, 0}, {(char*)"Size", 20, 1}};
    expect(ui_list_view_set_columns(&g_ctx, c->id, cols, 2) == 0, "columns are set");
    c = ui_component_by_id(&g_ctx, c->id);
    ui_rows_layout(c);
    expect(ui_rows_index_at(c, 5, 5) == -1, "the header row is no item");
    expect(ui_rows_index_at(c, 5, 10) == 0 && ui_rows_index_at(c, 5, 19) == 0,
           "the first item starts below the header");
    expect(ui_rows_index_at(c, 5, 20) == 1, "and is row_h tall");
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    expect(d->scroll_max == 10 * 10 - (64 - 10), "the scroll range excludes the header");
    d->scroll_y = 1000;
    ui_rows_layout(c);
    expect(d->scroll_y == d->scroll_max, "the offset is clamped into range");
    expect(ui_rows_index_at(c, 5, 63) == 9, "the last row is reachable when scrolled");
    expect(ui_rows_index_at(c, 70, 30) == -1, "a point outside the view hits nothing");
    teardown();
}

static void test_fixed_columns_leave_the_rest_to_fill_columns(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 1, 0, 0, 64, 64);
    const ui_list_column_t cols[3] = {
        {(char*)"Name", 0, 0}, {(char*)"Kind", 100, 0}, {(char*)"Size", 60, 1}};
    expect(ui_list_view_set_columns(&g_ctx, c->id, cols, 3) == 0, "columns are set");
    ui_rows_ref_t r;
    expect(ui_rows_ref(ui_component_by_id(&g_ctx, c->id), &r) == 0, "the view resolves");
    int32_t w[3];
    ui_rows_column_widths(&r, 400, w);
    expect(w[0] == 240 && w[1] == 100 && w[2] == 60, "the fill column takes what is left");
    ui_rows_column_widths(&r, 100, w);
    expect(w[0] == 0, "and never goes negative");
    expect(strcmp(r.columns[0].title, "Name") == 0 && r.columns[0].title != cols[0].title,
           "titles are owned copies");
    expect(ui_list_view_set_columns(&g_ctx, c->id, NULL, 0) == 0, "columns can be removed");
    teardown();
}

static void test_hover_is_tracked_only_with_a_hover_color(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_TREE_VIEW, 3, 0, 0, 64, 64);
    ui_rows_layout(c);
    expect(ui_rows_set_hover(c, 1, 5, 25) == 0, "a classic view does not track hover");
    ui_row_style_t s = ui_row_style_modern();
    s.row_h = 20;
    expect(ui_component_set_row_style(&g_ctx, c->id, &s) == 0, "the style is applied");
    c = ui_component_by_id(&g_ctx, c->id);
    ui_tree_view_data_t* d = (ui_tree_view_data_t*)c->component_data;
    expect(ui_rows_set_hover(c, 1, 5, 25) == 1 && d->hovered == 1, "hover follows the row");
    expect(ui_rows_set_hover(c, 1, 6, 26) == 0, "moving within the row changes nothing");
    expect(ui_rows_set_hover(c, 0, 0, 0) == 1 && d->hovered == -1, "leaving clears it");
    expect(ui_rows_set_hover(c, 1, 5, 25) == 1, "hover returns");
    ui_component_collection_clear(&g_ctx, c->id);
    expect(d->hovered == -1, "clearing the rows clears the hover");
    teardown();
}

static void test_a_rounded_selection_leaves_its_corners(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 2, 0, 0, 64, 64);
    ui_row_style_t s = ui_row_style_modern();
    s.row_h = 20;
    s.radius = 6;
    s.inset_px = 4;
    expect(ui_component_set_row_style(&g_ctx, c->id, &s) == 0, "the style is applied");
    c = ui_component_by_id(&g_ctx, c->id);
    ui_rows_layout(c);
    ui_rows_render(&g_ctx, c, c->bounds, full());
    expect(px(30, 10) == s.selected_bg, "the selection fills its row");
    expect(px(2, 10) == s.bg, "inset from the row's edges");
    expect(px(4, 1) == s.bg, "with its corner cut away");
    expect(px(4, 1) != px(10, 1), "while the straight edge is filled");
    expect(px(30, 30) == s.bg, "a flat style draws no stripes");
    teardown();
}

static void test_the_round_fill_is_antialiased_and_symmetric(void) {
    setup();
    ui_fill_round_rect_clip((uint8_t*)g_fb, FB_W, FB_H, 10, 10, 20, 12, 5, 0xFFFFFFFFu, full());
    expect(px(20, 16) == 0xFFFFFFFFu, "the middle is filled");
    expect(px(10, 10) == 0, "the outermost corner pixel is clear");
    const uint32_t edge = px(11, 11) & 0xFFu;
    expect(edge > 0 && edge < 0xFFu, "a pixel on the arc is blended");
    expect(px(11, 11) == px(28, 11) && px(11, 11) == px(11, 20) && px(11, 11) == px(28, 20),
           "the four corners mirror each other");
    expect(px(9, 16) == 0 && px(30, 16) == 0 && px(20, 9) == 0 && px(20, 22) == 0,
           "nothing is drawn outside the rectangle");
    memset(g_fb, 0, sizeof(g_fb));
    const ui_rect_t clip = {0, 0, 20, FB_H};
    ui_fill_round_rect_clip((uint8_t*)g_fb, FB_W, FB_H, 10, 10, 20, 12, 5, 0xFFFFFFFFu, clip);
    expect(px(25, 16) == 0 && px(15, 16) != 0, "the clip is respected");
    teardown();
}

static void test_icons_belong_to_rows_and_clear_with_them(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 3, 0, 0, 64, 64);
    expect(ui_component_list_set_icon(&g_ctx, c->id, 3, UI_ICON_FOLDER, 0) == -1,
           "an index past the rows is refused");
    expect(ui_component_list_set_icon(&g_ctx, c->id, 1, UI_ICON_FOLDER, 0xFF112233u) == 0,
           "a row is given an icon");
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    expect(d->list.icons[1].icon == UI_ICON_FOLDER && d->list.icons[1].color == 0xFF112233u,
           "it is stored with its color");
    expect(d->list.icons[0].icon == UI_ICON_NONE, "other rows have none");
    for (int32_t i = 3; i < 40; ++i)
        expect(ui_component_list_append(&g_ctx, c->id, "more") == i, "rows keep growing");
    expect(ui_component_list_set_icon(&g_ctx, c->id, 39, UI_ICON_FILE, 0) == 0,
           "a row appended later can be given one");
    expect(d->list.icons[1].icon == UI_ICON_FOLDER, "and earlier icons survive the growth");
    ui_component_collection_clear(&g_ctx, c->id);
    expect(ui_component_list_append(&g_ctx, c->id, "again") == 0, "rows are appended again");
    expect(d->list.icons[0].icon == UI_ICON_NONE && d->list.icons[1].icon == UI_ICON_NONE,
           "clearing the rows cleared their icons");
    teardown();
}

static void test_a_rounded_component_paints_a_rounded_border(void) {
    setup();
    const int32_t id = ui_component_create_panel(&g_ctx);
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    c->bounds = (ui_rect_t){8, 8, 40, 30};
    c->bg_color = 0xFF102030u;
    c->border_px = 1;
    c->border_color = 0xFF808080u;
    c->radius = 6;
    g_ctx.root_id = id;
    ui_render_component(&g_ctx, id);
    expect(px(28, 22) == 0xFF102030u, "the inside is the background");
    expect(px(28, 8) == 0xFF808080u && px(8, 22) == 0xFF808080u, "the edges are the border");
    expect(px(8, 8) == 0 && px(47, 37) == 0, "the corners are left to the parent");
    teardown();
}

static void test_a_button_hover_follows_the_pointer(void) {
    setup();
    const int32_t root = ui_component_create_panel(&g_ctx);
    const int32_t plain = ui_component_create_button(&g_ctx);
    const int32_t hover = ui_component_create_button(&g_ctx);
    g_ctx.root_id = root;
    ui_component_by_id(&g_ctx, root)->bounds = (ui_rect_t){0, 0, 64, 64};
    ui_component_append_child(&g_ctx, root, plain);
    ui_component_append_child(&g_ctx, root, hover);
    ui_component_t* p = ui_component_by_id(&g_ctx, plain);
    p->bounds = (ui_rect_t){0, 0, 32, 20};
    p->clickable = 1;
    ui_component_t* h = ui_component_by_id(&g_ctx, hover);
    h->bounds = (ui_rect_t){32, 0, 32, 20};
    h->clickable = 1;
    h->bg_color = 0xFF000010u;
    expect(ui_component_set_button_icon(&g_ctx, hover, UI_ICON_REFRESH, 16, 0xFF203040u) == 0,
           "a button is given an icon and a hover fill");
    expect(ui_component_set_button_icon(&g_ctx, root, UI_ICON_REFRESH, 16, 0) == -1,
           "only a button takes one");

    g_ctx.pointer_x = 10;
    g_ctx.pointer_y = 10;
    g_ctx.dirty = 0;
    ui_button_track_hover(&g_ctx, 1);
    expect(g_ctx.hover_button_id == 0 && g_ctx.dirty == 0,
           "a button without a hover fill draws no hover");
    g_ctx.pointer_x = 40;
    ui_button_track_hover(&g_ctx, 1);
    expect(g_ctx.hover_button_id == hover && g_ctx.dirty == 1, "the hover button lights up");
    ui_render_component(&g_ctx, root);
    expect(px(34, 2) == 0xFF203040u, "in its hover fill");
    g_ctx.dirty = 0;
    ui_button_track_hover(&g_ctx, 0);
    expect(g_ctx.hover_button_id == 0 && g_ctx.dirty == 1, "and goes dark when left");
    ui_render_component(&g_ctx, root);
    expect(px(34, 2) == 0xFF000010u, "back to its background");
    teardown();
}

static int32_t g_selected = -1;
static void on_select(ui_context_t* ctx, int32_t id, int32_t index, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    g_selected = index;
}

static void test_a_press_selects_and_reports_the_row(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_TREE_VIEW, 3, 0, 0, 64, 64);
    ui_component_set_list_view_select_action(&g_ctx, c->id, on_select, NULL);
    ui_rows_layout(c);
    g_selected = -1;
    ui_tree_view_handle_pointer_press(&g_ctx, c, 5, 45);
    expect(((ui_tree_view_data_t*)c->component_data)->list.selected == 2 && g_selected == 2,
           "a press selects the row and reports it");
    g_selected = -1;
    ui_tree_view_handle_pointer_press(&g_ctx, c, 5, 63);
    expect(g_selected == -1, "a press below the rows reports nothing");
    teardown();
}

static void test_a_view_can_keep_no_selection(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 3, 0, 0, 64, 64);
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    ui_rows_layout(c);
    expect(d->list.selected == 0, "a classic view always shows a selection");
    d->style.keep_unselected = 1;
    d->list.selected = -1;
    ui_rows_layout(c);
    expect(d->list.selected == -1, "keep_unselected leaves it unselected");
    ui_rows_render(&g_ctx, c, c->bounds, full());
    expect(px(30, 10) == UI_ROWS_DEFAULT_STRIPE_EVEN, "and no row is highlighted");
    teardown();
}

static void test_replacing_a_row_keeps_selection_and_scroll(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 10, 0, 0, 64, 64);
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    ui_rows_layout(c);
    d->list.selected = 4;
    d->scroll_y = 30;
    expect(ui_component_list_set_icon(&g_ctx, c->id, 4, UI_ICON_FILE, 0) == 0, "an icon is set");
    expect(ui_component_list_set_item(&g_ctx, c->id, 4, "renamed") == 0, "a row is replaced");
    expect(strcmp(d->list.items[4], "renamed") == 0, "with a copy of the new text");
    expect(d->list.selected == 4 && d->scroll_y == 30, "keeping the selection and the scroll");
    expect(d->list.icons[4].icon == UI_ICON_FILE, "and the row's icon");
    expect(ui_component_list_set_item(&g_ctx, c->id, 10, "x") == -1,
           "a row past the end is refused");
    teardown();
}

static int32_t g_crumb_level = -2;
static void on_crumb(ui_context_t* ctx, int32_t id, int32_t level, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    g_crumb_level = level;
}

/* Every text run measures 0 in this context (no font), so a segment is just
 * its padding: the root 16 + 2 * 6 = 28 px, a name 12 px, a chevron 16 px. */
static void test_a_breadcrumb_maps_clicks_to_levels(void) {
    setup();
    const int32_t id = ui_component_create_breadcrumb(&g_ctx);
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    c->bounds = (ui_rect_t){0, 0, 200, 30};
    ui_component_set_text(&g_ctx, id, "/boot//apps/");
    expect(ui_component_set_breadcrumb_action(&g_ctx, id, on_crumb, NULL, 0, 0, 0) == 0,
           "a breadcrumb takes a segment callback");
    c = ui_component_by_id(&g_ctx, id);
    expect(c->clickable, "and answers clicks");
    /* Root at x 6..34, chevron 34..50, "boot" 50..62, chevron 62..78, "apps" 78..90. */
    expect(ui_breadcrumb_level_at(&g_ctx, c, 10, 10) == 0, "the root icon is level 0");
    expect(ui_breadcrumb_level_at(&g_ctx, c, 55, 10) == 1, "the first name is level 1");
    expect(ui_breadcrumb_level_at(&g_ctx, c, 80, 10) == 2, "empty components are skipped");
    expect(ui_breadcrumb_level_at(&g_ctx, c, 40, 10) == -1, "a chevron is no segment");
    expect(ui_breadcrumb_level_at(&g_ctx, c, 150, 10) == -1, "nor is the space after the path");
    g_ctx.pointer_x = 55;
    g_ctx.pointer_y = 10;
    g_crumb_level = -2;
    ui_breadcrumb_handle_pointer_release(&g_ctx, c);
    expect(g_crumb_level == 1, "a click reports the segment's level");
    teardown();
}

static void test_a_narrow_breadcrumb_keeps_the_root_and_the_deepest(void) {
    setup();
    ui_breadcrumb_seg_t segs[8];
    int32_t elided = 0;
    /* Root 28, then three 12 px names each behind a 16 px chevron: 112 px in
     * all. 110 px fits the root, a chevron, an ellipsis (10), and two names
     * behind their chevrons. */
    const int32_t n = ui_breadcrumb_layout(&g_ctx, NULL, "/a/b/c", 0, 110, segs, 8, &elided, 10);
    expect(elided == 1, "a path too wide is elided");
    expect(n == 3 && segs[0].level == 0 && segs[1].level == 2 && segs[2].level == 3,
           "keeping the root and the deepest segments");
    expect(segs[1].x == 28 + 16 + 10 + 16, "after the ellipsis and its chevron");
    const int32_t one = ui_breadcrumb_layout(&g_ctx, NULL, "/a/b/c", 0, 90, segs, 8, &elided, 10);
    expect(one == 2 && segs[1].level == 3, "narrower still, only the deepest stays");
    const int32_t all = ui_breadcrumb_layout(&g_ctx, NULL, "/a/b/c", 0, 200, segs, 8, &elided, 10);
    expect(all == 4 && elided == 0, "a path that fits is drawn whole");
    teardown();
}

static void test_rows_appended_after_an_icon_have_none(void) {
    /* Regression: 2026-12-06-row-icons-read-past-capacity -- the icon array
     * grew only in set_icon, while appending grew the item array alone; a row
     * appended past the icon array's capacity was drawn by reading its icon
     * from beyond the allocation (an ASan build reports the read). */
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 1, 0, 0, 64, 64);
    ui_row_style_t s = ui_row_style_modern();
    s.row_h = 4;
    expect(ui_component_set_row_style(&g_ctx, c->id, &s) == 0, "the style is applied");
    expect(ui_component_list_set_icon(&g_ctx, c->id, 0, UI_ICON_FILE, 0) == 0, "row 0 has an icon");
    for (int32_t i = 1; i < 12; ++i)
        expect(ui_component_list_append(&g_ctx, c->id, "more") == i, "rows are appended");
    c = ui_component_by_id(&g_ctx, c->id);
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    expect(d->list.icon_capacity < d->list.count, "the icon array is shorter than the rows");
    ui_rows_layout(c);
    ui_rows_render(&g_ctx, c, c->bounds, full());
    expect(d->list.icons[0].icon == UI_ICON_FILE, "row 0 keeps its icon");
    teardown();
}

static void test_the_deepest_segment_stays_visible_when_little_fits(void) {
    /* Regression: 2026-12-06-breadcrumb-deepest-off-component -- elision
     * stopped at the root and the deepest segment even when those two still
     * did not fit, laying the deepest out past the component's edge, where it
     * was neither drawn nor clickable. */
    setup();
    ui_breadcrumb_seg_t segs[8];
    int32_t elided = 0;
    const int32_t n = ui_breadcrumb_layout(&g_ctx, NULL, "/a/b/c", 0, 60, segs, 8, &elided, 10);
    expect(n >= 1 && segs[n - 1].level == 3, "the deepest segment is laid out");
    expect(segs[n - 1].x + segs[n - 1].w <= 60, "inside the width it was given");
    teardown();
}

static void test_selecting_from_code_scrolls_the_row_into_view(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 10, 0, 0, 64, 64);
    ui_rows_layout(c);
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    g_selected = -1;
    expect(ui_component_list_select(&g_ctx, c->id, 8) == 0 && d->list.selected == 8,
           "row 8 is selected");
    expect(g_selected == -1, "without the select callback firing");
    expect(d->scroll_y == 9 * 20 - 64, "and scrolled just far enough to show it whole");
    expect(ui_component_list_select(&g_ctx, c->id, 1) == 0 && d->scroll_y == 20,
           "a row above the view scrolls up to its top");
    expect(ui_component_list_select(&g_ctx, c->id, 2) == 0 && d->scroll_y == 20,
           "a row already shown does not scroll");
    expect(ui_component_list_select(&g_ctx, c->id, 10) == -1 && d->list.selected == 2,
           "an index past the rows is refused");
    teardown();
}

static int32_t g_submits;
static void on_submit(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    g_submits++;
}

static void test_enter_submits_a_text_input(void) {
    setup();
    const int32_t id = ui_component_create_text_input(&g_ctx);
    expect(ui_component_set_submit_action(&g_ctx, id, on_submit, NULL) == 0,
           "a text input takes a submit action");
    ui_component_t* c = ui_component_by_id(&g_ctx, id);
    expect(!c->clickable, "and stays unclickable");
    g_submits = 0;
    ui_text_input_handle_key(&g_ctx, c, ui_key_pack('a', 0x1E));
    ui_text_input_handle_key(&g_ctx, c, ui_key_pack(13u, 0x1C));
    expect(g_submits == 1, "Enter fires the submit action");
    expect(strcmp(ui_component_get_text(&g_ctx, id), "a") == 0, "and leaves the text as typed");
    teardown();
}

/* ---- slider ----------------------------------------------------------------- */

static int32_t g_slider_value = -1, g_slider_final = -1, g_slider_calls;
static void on_slider(ui_context_t* ctx, int32_t id, int32_t value, int32_t final, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    g_slider_value = value;
    g_slider_final = final;
    g_slider_calls++;
}

/* The compositor's endpoint: notifications and fetch replies come from it. */
#define GFX_EP 9

/* A window (id 7) whose root holds one slider at x 4..59, y 20..39, over
 * 0..1000, with the change callback recording into g_slider_*. The knob's
 * centre travels from x 9 (value 0) to x 54 (value 1000). */
static int32_t make_slider(void) {
    const int32_t root = ui_component_create_panel(&g_ctx);
    const int32_t sl = ui_component_create_slider(&g_ctx);
    expect(root > 0 && sl > 0, "a slider is created");
    g_ctx.root_id = root;
    g_ctx.window_id = 7;
    g_ctx.gfx_endpoint = GFX_EP;
    ui_component_by_id(&g_ctx, root)->bounds = (ui_rect_t){0, 0, FB_W, FB_H};
    ui_component_append_child(&g_ctx, root, sl);
    ui_component_by_id(&g_ctx, sl)->bounds = (ui_rect_t){4, 20, 56, 20};
    expect(ui_slider_set_range(&g_ctx, sl, 1000, 0) == 0, "its range is set");
    expect(ui_slider_set_action(&g_ctx, sl, on_slider, NULL) == 0, "its action is set");
    g_slider_value = g_slider_final = -1;
    g_slider_calls = 0;
    return sl;
}

/* A pointer event as the compositor delivers it: the window's content-local
 * position and the buttons held. */
static gfx_event_record_t pointer_event(int32_t x, int32_t y, uint32_t buttons) {
    gfx_event_record_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = 7;
    ev.event_type = GFX_EVENT_POINTER;
    ev.arg1 = 7;
    ev.arg2 = (uint32_t)x | ((uint32_t)y << 12) | (buttons << 24);
    return ev;
}

static void pointer(int32_t x, int32_t y, uint32_t buttons) {
    const gfx_event_record_t ev = pointer_event(x, y, buttons);
    (void)ui_loop_handle_event(&g_ctx, &ev);
}

static void focus_lost(void) {
    gfx_event_record_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = 7;
    ev.event_type = GFX_EVENT_FOCUS_LOST;
    ev.arg1 = 7;
    (void)ui_loop_handle_event(&g_ctx, &ev);
}

static void key(uint32_t scancode) {
    gfx_event_record_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = 7;
    ev.event_type = GFX_EVENT_KEY;
    ev.arg2 = UI_KEY_FLAG_DOWN | UI_KEY_FLAG_EXTENDED;
    ev.arg3 = (int32_t)scancode;
    (void)ui_loop_handle_event(&g_ctx, &ev);
}

static void test_a_slider_follows_a_drag_and_reports_its_end(void) {
    setup();
    const int32_t sl = make_slider();
    pointer(31, 30, 1);
    expect(g_slider_calls == 1 && g_slider_final == 0 && g_slider_value == 489,
           "a press moves the knob to the pointer, not yet final");
    expect(g_ctx.drag_component_id == sl, "and captures the pointer");
    pointer(200, 90, 1);
    expect(g_slider_value == 1000 && g_slider_final == 0,
           "a drag past the end, outside the slider, clamps to max");
    pointer(0, 0, 1);
    expect(g_slider_value == 0, "and before its start to 0");
    const int32_t calls = g_slider_calls;
    pointer(1, 1, 1);
    expect(g_slider_calls == calls, "a move that does not change the value reports nothing");
    pointer(37, 5, 0);
    expect(g_slider_final == 1 && g_slider_value == 0 && g_ctx.drag_component_id == 0,
           "the release reports the value as final and ends the capture");
    pointer(50, 30, 0);
    expect(g_slider_final == 1 && g_slider_value == 0, "moves without the button do nothing");
    expect(ui_slider_get_value(&g_ctx, sl) == 0, "the value is kept");
    teardown();
}

/* A window's events reach it only through its own fetch from the compositor.
 *
 * Regression: review of #541 -- libui took a pushed window event from any
 * sender, and the file chooser publishes its window's endpoint as its service
 * endpoint, so any process could type into the dialog or close it. Only the
 * compositor's GFX_IPC_EVENTS_PENDING starts a fetch, and the loop takes the
 * fetch's reply only from the compositor. */
static void test_only_the_compositor_s_notification_starts_a_fetch(void) {
    setup();
    (void)make_slider();
    wasmos_sys_event_loop_t loop;
    memset(&loop, 0, sizeof(loop));
    wasmos_sys_event_loop_init(&loop, 5, UI_REQ_BASE);
    wasmos_gfx_events_t ev;
    expect(wasmos_gfx_events_init(&ev, &loop, 5, ui_on_gfx_event, &g_ctx) == 0,
           "an event pump is set up on the window's loop");
    /* Regression: #658: a missing argument is named, not a bare -1. */
    expect(wasmos_gfx_events_init(&ev, &loop, -1, ui_on_gfx_event, &g_ctx) ==
               WASMOS_ERR_LIBSYS_BAD_ARGS,
           "a pump without an endpoint is refused as BAD_ARGS");
    ev.gfx_endpoint = GFX_EP;
    ev.buffer_id = 3;
    g_fetches = 0;

    wasmos_ipc_message_t pending;
    memset(&pending, 0, sizeof(pending));
    pending.type = GFX_IPC_EVENTS_PENDING;
    pending.source = GFX_EP + 1;
    wasmos_gfx_events_on_pending(&ev, &pending);
    expect(g_fetches == 0 && ev.fetch_request_id == 0,
           "a notification from another endpoint fetches nothing");
    pending.source = GFX_EP;
    wasmos_gfx_events_on_pending(&ev, &pending);
    expect(g_fetches == 1 && ev.fetch_request_id != 0, "the compositor's starts a fetch");
    wasmos_gfx_events_on_pending(&ev, &pending);
    expect(g_fetches == 1, "and another waits for the one already out");

    g_fetch_records[0] = pointer_event(31, 30, 1);
    wasmos_ipc_message_t reply;
    memset(&reply, 0, sizeof(reply));
    reply.type = GFX_IPC_RESP;
    reply.source = GFX_EP;
    reply.destination = 5;
    reply.request_id = ev.fetch_request_id;
    reply.arg0 = WASMOS_ERR_NONE;
    reply.arg1 = 1;
    reply.arg2 = 0;
    wasmos_sys_event_loop_dispatch(&loop, &reply);
    expect(g_slider_calls == 1 && g_ctx.drag_component_id != 0,
           "the fetched press reaches the window's slider");
    expect(ev.fetch_request_id == 0 && g_fetches == 1,
           "and with nothing left queued, no fetch follows");
    reply.arg2 = 3;
    reply.request_id = 0;
    wasmos_sys_event_loop_dispatch(&loop, &reply);
    expect(g_slider_calls == 1, "a reply to no fetch of the pump's is not taken as one");
    wasmos_gfx_events_on_pending(&ev, &pending);
    expect(g_fetches == 2, "the next notification starts the next fetch");
    g_fetch_records[0] = pointer_event(200, 30, 1);
    reply.request_id = ev.fetch_request_id;
    wasmos_sys_event_loop_dispatch(&loop, &reply);
    expect(g_fetches == 3 && ev.fetch_request_id != 0,
           "a reply saying more are queued fetches again");

    /* A pump unbound with a fetch out leaves nothing on the loop that could
     * hand a late reply to it: its struct may be freed or bound again. */
    wasmos_gfx_events_unbind(&ev);
    int left = 0;
    for (int32_t i = 0; i < WASMOS_SYS_INTENT_MAX; ++i)
        left += loop.intents[i].in_use && loop.intents[i].user == &ev;
    expect(left == 0 && ev.fetch_request_id == 0, "unbinding cancels the fetch still out");
    teardown();
}

/* A release outside the window never arrives: losing the focus ends a drag.
 *
 * Regression: review of #541 -- a seek released outside the player's window
 * left the slider dragging; the next click anywhere moved the knob there and
 * its release sought to that unrelated position. */
static void test_losing_the_focus_ends_a_drag(void) {
    setup();
    const int32_t sl = make_slider();
    pointer(31, 30, 1);
    focus_lost();
    expect(g_slider_final == 1 && g_slider_value == 489 && g_ctx.drag_component_id == 0,
           "the drag ends with its last value, final");
    pointer(54, 5, 1);
    pointer(54, 5, 0);
    expect(ui_slider_get_value(&g_ctx, sl) == 489, "a later click elsewhere moves nothing");
    teardown();
}

static void test_the_application_cannot_move_a_knob_being_dragged(void) {
    setup();
    const int32_t sl = make_slider();
    expect(ui_slider_set_value(&g_ctx, sl, 250) == 0 && g_slider_calls == 0,
           "the application's own value is not reported back");
    expect(ui_slider_get_value(&g_ctx, sl) == 250, "and is stored");
    pointer(54, 30, 1);
    expect(ui_slider_set_value(&g_ctx, sl, 10) == 1 && ui_slider_get_value(&g_ctx, sl) == 1000,
           "while the user drags, the application's value is ignored");
    pointer(54, 30, 0);
    expect(ui_slider_set_value(&g_ctx, sl, 5000) == 0 && ui_slider_get_value(&g_ctx, sl) == 1000,
           "after the release it applies again, clamped to max");
    expect(ui_slider_set_value(&g_ctx, g_ctx.root_id, 1) == -1, "only a slider takes a value");
    teardown();
}

static void test_a_focused_slider_steps_with_the_keys(void) {
    setup();
    const int32_t sl = make_slider();
    pointer(9, 30, 1);
    pointer(9, 30, 0);
    expect(g_ctx.focused_component_id == sl, "a press gives the slider the keyboard");
    key(UI_SLIDER_SC_RIGHT);
    expect(g_slider_value == 50 && g_slider_final == 1, "Right steps by max / 20, final");
    key(UI_SLIDER_SC_END);
    expect(g_slider_value == 1000, "End jumps to max");
    key(UI_SLIDER_SC_RIGHT);
    expect(g_slider_value == 1000, "and Right stays there");
    expect(ui_slider_set_range(&g_ctx, sl, 1000, 300) == 0, "a step can be set");
    key(UI_SLIDER_SC_LEFT);
    expect(g_slider_value == 700, "Left steps back by it");
    key(UI_SLIDER_SC_HOME);
    expect(g_slider_value == 0, "Home jumps to 0");
    teardown();
}

static void test_a_slider_draws_its_fill_up_to_the_knob(void) {
    setup();
    const int32_t sl = make_slider();
    expect(ui_slider_set_value(&g_ctx, sl, 500) == 0, "the value is set");
    ui_render_component(&g_ctx, g_ctx.root_id);
    /* Value 500 puts the knob's centre at x 31. */
    expect(px(12, 30) == UI_SLIDER_DEFAULT_FILL, "left of the knob is the fill");
    expect(px(50, 30) == UI_SLIDER_DEFAULT_TRACK, "right of it the track");
    expect(px(31, 30) == UI_SLIDER_DEFAULT_KNOB, "the knob sits at the value");
    expect(px(12, 23) != UI_SLIDER_DEFAULT_FILL, "the track is thinner than the slider");
    teardown();
}

/* ---- badges ------------------------------------------------------------------ */

/* Make the icon face at `size_px` ready and put `cp` in the run cache as a
 * ready glyph of `w` x `h` pixels covered where `ink(x, y)` is set: what a
 * fetched glyph looks like to ui_draw_icon. */
static void glyph_ready(uint32_t cp, int32_t size_px, int32_t w, int32_t h,
                        int (*ink)(int32_t x, int32_t y)) {
    ui_font_face_t* face = ui_font_face(&g_ctx, FONT_ID_ICONS, size_px);
    expect(face != NULL, "the icon face exists");
    if (!face)
        return;
    face->state = UI_FACE_READY;
    face->handle = 100 + size_px;
    uint8_t utf8[4];
    const int32_t n = ui_utf8_encode(cp, utf8);
    ui_text_run_t* run = ui_text_run_get(&g_ctx, face->handle, (const char*)utf8, n);
    expect(run && run->state == UI_RUN_QUEUED, "the glyph is queued (no font is open)");
    if (!run || run->state != UI_RUN_QUEUED)
        return;
    ui_text_cache_t* cache = &g_ctx.text;
    ui_text_list_remove(&cache->queue_head, &cache->queue_tail, run);
    ui_text_list_push_front(&cache->lru_head, &cache->lru_tail, run);
    run->state = UI_RUN_READY;
    run->w = w;
    run->h = h;
    run->mask = (uint8_t*)malloc((size_t)w * (size_t)h);
    expect(run->mask != NULL, "the glyph's mask is allocated");
    if (!run->mask)
        return;
    for (int32_t y = 0; y < h; ++y)
        for (int32_t x = 0; x < w; ++x)
            run->mask[y * w + x] = ink(x, y) ? 0xFFu : 0u;
    cache->bytes += (size_t)w * (size_t)h;
}

static int ink_all(int32_t x, int32_t y) {
    (void)x;
    (void)y;
    return 1;
}

static void test_an_unverified_badge_is_an_outlined_amber_open_padlock(void) {
    setup();
    /* A 4 x 4 glyph centred in the 20 px square at (10, 10): 18..21. */
    glyph_ready(UI_ICON_LOCK_OPEN, 20, 4, 4, ink_all);
    expect(ui_draw_badge(&g_ctx, UI_BADGE_UNVERIFIED, 10, 10, 20, full()) == WASMOS_ERR_NONE,
           "the badge draws");
    expect(px(18, 18) == UI_BADGE_AMBER && px(21, 21) == UI_BADGE_AMBER,
           "the open padlock is amber");
    expect(px(17, 19) == UI_BADGE_OUTLINE && px(22, 19) == UI_BADGE_OUTLINE &&
               px(19, 17) == UI_BADGE_OUTLINE && px(19, 22) == UI_BADGE_OUTLINE,
           "ringed by the outline on every side");
    expect(px(17, 17) == UI_BADGE_OUTLINE && px(22, 22) == UI_BADGE_OUTLINE, "and at the corners");
    expect(px(16, 19) == 0 && px(23, 19) == 0, "one pixel wide");
    teardown();
}

/* The slash: a vertical bar two pixels wide down the middle of its box. */
static int ink_bar(int32_t x, int32_t y) {
    (void)y;
    return x == 3 || x == 4;
}

static void test_an_altered_badge_is_a_red_padlock_struck_through(void) {
    setup();
    /* Both glyphs are 8 x 8, centred in the 20 px square at (10, 10): 16..23;
     * the slash's bar is columns 19 and 20. */
    glyph_ready(UI_ICON_LOCK, 20, 8, 8, ink_all);
    glyph_ready(UI_ICON_SLASH, 20, 8, 8, ink_bar);
    expect(ui_draw_badge(&g_ctx, UI_BADGE_ALTERED, 10, 10, 20, full()) == WASMOS_ERR_NONE,
           "the badge draws");
    expect(px(16, 20) == UI_BADGE_RED && px(23, 20) == UI_BADGE_RED, "the padlock is red");
    expect(px(19, 20) == UI_BADGE_RED && px(20, 20) == UI_BADGE_RED, "and so is the slash");
    expect(px(18, 20) == UI_BADGE_OUTLINE && px(21, 20) == UI_BADGE_OUTLINE,
           "whose outline cuts it out of the padlock");
    expect(px(15, 20) == UI_BADGE_OUTLINE && px(14, 20) == 0, "the padlock is outlined too");
    teardown();
}

static void test_a_badge_waits_for_its_glyphs(void) {
    setup();
    /* No icon face is open: each glyph counts one miss and draws nothing. */
    expect(ui_draw_badge(&g_ctx, UI_BADGE_UNVERIFIED, 10, 10, 20, full()) == WASMOS_ERR_NONE &&
               g_ctx.text_misses == 1,
           "a badge of one glyph counts one miss");
    expect(ui_draw_badge(&g_ctx, UI_BADGE_ALTERED, 10, 10, 20, full()) == WASMOS_ERR_NONE &&
               g_ctx.text_misses == 3,
           "a badge of two counts two");
    int drawn = 0;
    for (int32_t i = 0; i < FB_W * FB_H; ++i)
        drawn |= g_fb[i] != 0;
    expect(!drawn, "nothing is drawn before the glyphs are there");
    expect(ui_draw_badge(&g_ctx, UI_BADGE_NONE, 10, 10, 20, full()) == WASMOS_ERR_NONE &&
               g_ctx.text_misses == 3,
           "no badge draws nothing and misses nothing");
    expect(ui_draw_badge(&g_ctx, UI_BADGE_ALTERED + 1, 10, 10, 20, full()) == WASMOS_INVAL,
           "a value that is no badge is refused");
    expect(ui_draw_badge(&g_ctx, UI_BADGE_UNVERIFIED, 10, 10, 0, full()) == WASMOS_INVAL,
           "and so is an empty square");
    teardown();
}

static void test_a_struck_padlock_waits_for_its_slash(void) {
    setup();
    glyph_ready(UI_ICON_LOCK, 20, 8, 8, ink_all);
    expect(ui_draw_badge(&g_ctx, UI_BADGE_ALTERED, 10, 10, 20, full()) == WASMOS_ERR_NONE &&
               g_ctx.text_misses == 1,
           "the missing slash counts a miss");
    int drawn = 0;
    for (int32_t i = 0; i < FB_W * FB_H; ++i)
        drawn |= g_fb[i] != 0;
    expect(!drawn, "and the padlock is not drawn without it");
    teardown();
}

static void test_a_corner_badge_sits_flush_with_the_icon_s_corner(void) {
    ui_rect_t r = ui_badge_corner(0, 0, 40);
    expect(r.x == 24 && r.y == 24 && r.w == 16 && r.h == 16, "40% of a 40 px icon");
    r = ui_badge_corner(5, 7, 16);
    expect(r.x == 11 && r.y == 13 && r.w == UI_BADGE_MIN_PX && r.h == UI_BADGE_MIN_PX,
           "never below the minimum");
    r = ui_badge_corner(5, 7, 8);
    expect(r.x == 5 && r.y == 7 && r.w == 8 && r.h == 8, "never above the icon itself");
}

static void test_a_badge_survives_an_icon_that_does_not_draw(void) {
    setup();
    /* The icon is a vector icon of a window that registered none. */
    glyph_ready(UI_ICON_LOCK_OPEN, 16, 4, 4, ink_all);
    const int32_t rc = ui_draw_icon_badged(
        &g_ctx, UI_ICON_SVG_BIT | 3u, UI_BADGE_UNVERIFIED, 0, 0, 40, 0xFFFFFFFFu, full());
    expect(rc == WASMOS_ERR_UI_ICON_UNKNOWN, "the icon's failure is answered");
    /* The 16 px corner square at (24, 24) centres the glyph at 30..33. */
    expect(px(30, 30) == UI_BADGE_AMBER, "while the badge is drawn in its corner");
    teardown();
}

static void test_a_link_badge_takes_the_bottom_left_corner(void) {
    setup();
    glyph_ready(UI_ICON_ARROW_UP_RIGHT, 16, 4, 4, ink_all);
    glyph_ready(UI_ICON_LOCK_OPEN, 16, 4, 4, ink_all);
    const int32_t rc = ui_draw_icon_badged(
        &g_ctx, UI_ICON_NONE, UI_BADGE_LINK | UI_BADGE_UNVERIFIED, 0, 0, 40, 0xFFFFFFFFu, full());
    expect(rc == WASMOS_ERR_NONE, "a link that is also unverified draws");
    /* Both corner squares are 16 px: (0, 24) and (24, 24); each centres its
     * glyph at +6..+9. */
    expect(px(6, 30) == UI_BADGE_LINK_COLOR && px(9, 33) == UI_BADGE_LINK_COLOR,
           "the arrow is in the bottom-left corner");
    expect(px(5, 30) == UI_BADGE_OUTLINE, "outlined like every mark");
    expect(px(30, 30) == UI_BADGE_AMBER, "and the padlock keeps the bottom-right one");
    expect(ui_draw_badge(&g_ctx, UI_BADGE_LINK | UI_BADGE_ALTERED, 0, 0, 16, full()) ==
                   WASMOS_ERR_NONE &&
               g_ctx.text_misses == 2,
           "drawn as one mark, a link that is altered shows its struck padlock");
    expect(ui_badge_valid(UI_BADGE_LINK) && ui_badge_valid(UI_BADGE_LINK | UI_BADGE_ALTERED) &&
               !ui_badge_valid(UI_BADGE_LINK | (UI_BADGE_ALTERED + 1)) && !ui_badge_valid(0x200u),
           "the link flag combines with a trust mark and nothing else");
    teardown();
}

static void test_a_row_draws_its_badge_over_its_icon_s_corner(void) {
    setup();
    ui_component_t* c = make_view(UI_COMPONENT_LIST_VIEW, 3, 0, 0, 64, 64);
    ui_row_style_t s = ui_row_style_modern();
    s.row_h = 24;
    s.icon_px = 20;
    expect(ui_component_set_row_style(&g_ctx, c->id, &s) == 0, "the style has an icon column");
    expect(ui_component_list_set_badge(&g_ctx, c->id, 1, UI_BADGE_ALTERED + 1) == -1,
           "a value that is no badge is refused");
    expect(ui_component_list_set_badge(&g_ctx, c->id, 3, UI_BADGE_UNVERIFIED) == -1,
           "and so is an index past the rows");
    expect(ui_component_list_set_badge(&g_ctx, c->id, 1, UI_BADGE_UNVERIFIED) == 0,
           "a row without an icon is given a badge");
    /* Row 1's icon square is (6, 26, 20); its corner square (16, 36, 10)
     * centres the glyph at 19..22, 39..42. */
    glyph_ready(UI_ICON_LOCK_OPEN, 10, 4, 4, ink_all);
    c = ui_component_by_id(&g_ctx, c->id);
    ui_rows_layout(c);
    ui_rows_render(&g_ctx, c, c->bounds, full());
    expect(px(20, 40) == UI_BADGE_AMBER, "the badge is drawn over the icon square's corner");
    expect(px(18, 40) == UI_BADGE_OUTLINE, "outlined");
    expect(px(20, 16) != UI_BADGE_AMBER && px(18, 16) != UI_BADGE_OUTLINE,
           "a row without one has none");
    ui_list_view_data_t* d = (ui_list_view_data_t*)c->component_data;
    ui_component_collection_clear(&g_ctx, c->id);
    expect(ui_component_list_append(&g_ctx, c->id, "again") == 0 &&
               ui_component_list_append(&g_ctx, c->id, "again") == 1,
           "rows are appended again");
    expect(d->list.icons[1].badge == UI_BADGE_NONE, "clearing the rows cleared their badges");
    teardown();
}

static void test_a_menu_row_s_badge_sits_at_its_right_end(void) {
    setup();
    const int32_t menu = ui_component_create_menu_item(&g_ctx);
    const int32_t leaf = ui_menu_item_add_item(&g_ctx, menu, "leaf");
    const int32_t sub = ui_menu_item_add_item(&g_ctx, menu, "sub");
    const int32_t label = ui_component_alloc(&g_ctx, UI_COMPONENT_LABEL);
    expect(menu > 0 && leaf > 0 && sub > 0 && label > 0, "a menu of a leaf and a sub-menu");
    expect(ui_menu_item_add_item(&g_ctx, sub, "inner") > 0, "the sub-menu has an entry");
    ui_menu_item_set_badge(&g_ctx, leaf, UI_BADGE_UNVERIFIED);
    ui_menu_item_set_badge(&g_ctx, sub, UI_BADGE_UNVERIFIED);
    ui_menu_item_set_badge(&g_ctx, leaf, UI_BADGE_ALTERED + 1);
    ui_menu_item_set_badge(&g_ctx, label, UI_BADGE_UNVERIFIED);
    ui_menu_item_set_badge(&g_ctx, 9999, UI_BADGE_UNVERIFIED);
    const ui_menu_item_data_t* ld =
        (const ui_menu_item_data_t*)ui_component_by_id(&g_ctx, leaf)->component_data;
    expect(ld->badge == UI_BADGE_UNVERIFIED, "a value that is no badge leaves the item's");

    /* The popup draws into its own framebuffer: two 22 px rows, 160 px wide. */
    static uint32_t popup[160 * 44];
    memset(popup, 0, sizeof(popup));
    ui_component_t* mc = ui_component_by_id(&g_ctx, menu);
    ui_menu_item_data_t* md = (ui_menu_item_data_t*)mc->component_data;
    md->popup_base = (uint8_t*)popup;
    md->popup_w = 160;
    md->popup_h = 44;
    glyph_ready(UI_ICON_LOCK_OPEN, UI_MENU_ICON_PX, 4, 4, ink_all);
    ui_menu_item_popup_render(&g_ctx, mc, -1);
    md->popup_base = NULL;
    expect(g_ctx.mapped_base == (uint8_t*)g_fb, "the window's framebuffer is restored");
    /* The leaf's badge square is (138, 3, 16): the glyph at 144..147, 9..12.
     * The sub-menu's moves left of the arrow column, to 124: 130..133, 31..34. */
    expect(popup[10 * 160 + 145] == UI_BADGE_AMBER, "the leaf's badge is at the row's right end");
    expect(popup[32 * 160 + 131] == UI_BADGE_AMBER, "the sub-menu's is left of its arrow");
    expect(popup[32 * 160 + 145] != UI_BADGE_AMBER, "and not where a leaf's would be");
    teardown();
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"a zeroed style is the classic look", test_a_zeroed_style_is_the_classic_look},
        {"row height and header shape the hit test", test_row_height_and_header_shape_the_hit_test},
        {"fixed columns leave the rest to fill columns",
         test_fixed_columns_leave_the_rest_to_fill_columns},
        {"hover is tracked only with a hover color", test_hover_is_tracked_only_with_a_hover_color},
        {"a rounded selection leaves its corners", test_a_rounded_selection_leaves_its_corners},
        {"the round fill is antialiased and symmetric",
         test_the_round_fill_is_antialiased_and_symmetric},
        {"icons belong to rows and clear with them", test_icons_belong_to_rows_and_clear_with_them},
        {"a rounded component paints a rounded border",
         test_a_rounded_component_paints_a_rounded_border},
        {"a button hover follows the pointer", test_a_button_hover_follows_the_pointer},
        {"a press selects and reports the row", test_a_press_selects_and_reports_the_row},
        {"a view can keep no selection", test_a_view_can_keep_no_selection},
        {"replacing a row keeps selection and scroll",
         test_replacing_a_row_keeps_selection_and_scroll},
        {"a breadcrumb maps clicks to levels", test_a_breadcrumb_maps_clicks_to_levels},
        {"a narrow breadcrumb keeps the root and the deepest",
         test_a_narrow_breadcrumb_keeps_the_root_and_the_deepest},
        {"rows appended after an icon have none", test_rows_appended_after_an_icon_have_none},
        {"the deepest segment stays visible when little fits",
         test_the_deepest_segment_stays_visible_when_little_fits},
        {"enter submits a text input", test_enter_submits_a_text_input},
        {"selecting from code scrolls the row into view",
         test_selecting_from_code_scrolls_the_row_into_view},
        {"a slider follows a drag and reports its end",
         test_a_slider_follows_a_drag_and_reports_its_end},
        {"only the compositor's notification starts a fetch; unbinding cancels it",
         test_only_the_compositor_s_notification_starts_a_fetch},
        {"losing the focus ends a drag", test_losing_the_focus_ends_a_drag},
        {"the application cannot move a knob being dragged",
         test_the_application_cannot_move_a_knob_being_dragged},
        {"a focused slider steps with the keys", test_a_focused_slider_steps_with_the_keys},
        {"a slider draws its fill up to the knob", test_a_slider_draws_its_fill_up_to_the_knob},
        {"an unverified badge is an outlined amber open padlock",
         test_an_unverified_badge_is_an_outlined_amber_open_padlock},
        {"an altered badge is a red padlock struck through",
         test_an_altered_badge_is_a_red_padlock_struck_through},
        {"a badge waits for its glyphs", test_a_badge_waits_for_its_glyphs},
        {"a struck padlock waits for its slash", test_a_struck_padlock_waits_for_its_slash},
        {"a corner badge sits flush with the icon's corner",
         test_a_corner_badge_sits_flush_with_the_icon_s_corner},
        {"a badge survives an icon that does not draw",
         test_a_badge_survives_an_icon_that_does_not_draw},
        {"a link badge takes the bottom-left corner",
         test_a_link_badge_takes_the_bottom_left_corner},
        {"a row draws its badge over its icon's corner",
         test_a_row_draws_its_badge_over_its_icon_s_corner},
        {"a menu row's badge sits at its right end", test_a_menu_row_s_badge_sits_at_its_right_end},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libui_style: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
