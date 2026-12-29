/* test_libterm_nomem.c - what a wasmos_term_resize that cannot allocate
 * leaves (wasmos/libterm.h): WASMOS_NOMEM, the old geometry and the cursor
 * where it was, also when the resize had already cut the rows below the
 * cursor.
 *
 * libtsm and libterm.c are compiled for this suite with malloc, calloc and
 * realloc renamed to the counting allocator below (tests/unit/BUILD.py), which
 * fails every allocation while g_fail is set. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/libterm.h"

#undef malloc
#undef calloc
#undef realloc
void* malloc(size_t size);
void* calloc(size_t count, size_t size);
void* realloc(void* ptr, size_t size);

static int g_fail;
static unsigned g_refused;

void* nomem_malloc(size_t size) {
    if (g_fail) {
        g_refused++;
        return NULL;
    }
    return malloc(size);
}

void* nomem_calloc(size_t count, size_t size) {
    if (g_fail) {
        g_refused++;
        return NULL;
    }
    return calloc(count, size);
}

void* nomem_realloc(void* ptr, size_t size) {
    if (g_fail) {
        g_refused++;
        return NULL;
    }
    return realloc(ptr, size);
}

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, what);                                \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

typedef struct {
    char bytes[64];
    uint32_t len;
} replies_t;

static void on_reply(void* user, const uint8_t* bytes, uint32_t len) {
    replies_t* r = (replies_t*)user;
    for (uint32_t i = 0; i < len && r->len + 1u < sizeof(r->bytes); ++i) {
        r->bytes[r->len++] = (char)bytes[i];
    }
    r->bytes[r->len] = '\0';
}

static void feed(wasmos_term_t* t, const char* s) {
    wasmos_term_input(t, (const uint8_t*)s, (uint32_t)strlen(s));
}

/* The screen's size, as the terminal reports the cursor clamped into its
 * bottom-right corner (DSR), into "rows;cols". */
static void screen_size(wasmos_term_t* t, replies_t* r, char* out, size_t out_len) {
    r->len = 0;
    r->bytes[0] = '\0';
    feed(t, "\0337\033[999;999H\033[6n\0338"); /* DECSC, CUP, DSR, DECRC */
    snprintf(out, out_len, "%s", r->bytes);
}

static void test_a_wider_resize_that_cannot_allocate_keeps_the_old_screen(void) {
    replies_t r = {{0}, 0};
    wasmos_term_t* t = NULL;
    if (wasmos_term_open(&t, 10, 4, 0, on_reply, &r) != WASMOS_OK) {
        CHECK(0, "open");
        return;
    }
    feed(t, "top\r\nab");
    g_fail = 1;
    int32_t rc = wasmos_term_resize(t, 20, 4);
    g_fail = 0;
    CHECK(rc == WASMOS_NOMEM, "the resize reports WASMOS_NOMEM");
    char size[32];
    screen_size(t, &r, size, sizeof(size));
    CHECK(strcmp(size, "\x1b[4;10R") == 0, "the screen keeps 4 rows of 10 columns");
    wasmos_term_cell_t cells[10u * 4u];
    wasmos_term_cursor_t cursor;
    (void)wasmos_term_draw(t, 0, cells, &cursor);
    CHECK(cells[0].ch == 't' && cells[10].ch == 'a', "the text stays");
    CHECK(cursor.row == 1u && cursor.col == 2u, "the cursor stays");
    wasmos_term_close(t);
}

/* Fewer rows with the cursor on row 1 cuts the two rows below it before the
 * screen widens; when widening cannot allocate, the old height comes back. */
static void test_a_cut_followed_by_a_failed_resize_restores_the_height(void) {
    replies_t r = {{0}, 0};
    wasmos_term_t* t = NULL;
    if (wasmos_term_open(&t, 10, 4, 0, on_reply, &r) != WASMOS_OK) {
        CHECK(0, "open");
        return;
    }
    feed(t, "\x1b[4;1Hbottom\x1b[1;1Htop\r\nab");
    g_refused = 0;
    g_fail = 1;
    int32_t rc = wasmos_term_resize(t, 20, 2);
    g_fail = 0;
    CHECK(rc == WASMOS_NOMEM, "the resize reports WASMOS_NOMEM");
    CHECK(g_refused != 0u, "the widening asked for memory");
    char size[32];
    screen_size(t, &r, size, sizeof(size));
    CHECK(strcmp(size, "\x1b[4;10R") == 0, "the screen keeps 4 rows of 10 columns");
    wasmos_term_cell_t cells[10u * 4u];
    wasmos_term_cursor_t cursor;
    (void)wasmos_term_draw(t, 0, cells, &cursor);
    CHECK(cells[0].ch == 't' && cells[10].ch == 'a', "the rows down to the cursor's stay");
    CHECK(cells[30].ch == 0u, "the cut rows below the cursor are blank");
    CHECK(cursor.row == 1u && cursor.col == 2u, "the cursor stays");
    CHECK(wasmos_term_scrollback(t) == 0u, "nothing scrolled off");
    CHECK(wasmos_term_resize(t, 20, 2) == WASMOS_OK, "the same resize succeeds with memory");
    screen_size(t, &r, size, sizeof(size));
    CHECK(strcmp(size, "\x1b[2;20R") == 0, "and gives 2 rows of 20 columns");
    wasmos_term_close(t);
}

int main(void) {
    test_a_wider_resize_that_cannot_allocate_keeps_the_old_screen();
    test_a_cut_followed_by_a_failed_resize_restores_the_height();
    if (g_failures != 0) {
        printf("test_libterm_nomem: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_libterm_nomem: ok\n");
    return 0;
}
