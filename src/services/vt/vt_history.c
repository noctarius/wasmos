/* vt_history.c - the lines that scrolled off a pseudo slot (vt_history.h). */
#include "vt_history.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos_status.h"

void vt_history_init(vt_history_t* history, uint32_t capacity) {
    memset(history, 0, sizeof(*history));
    history->capacity = capacity;
}

void vt_history_clear(vt_history_t* history) {
    if (history->lines) {
        for (uint32_t i = 0; i < history->capacity; ++i) {
            free(history->lines[i].cells);
        }
        free(history->lines);
    }
    vt_history_init(history, history->capacity);
}

int vt_history_push(vt_history_t* history, const vt_cell_t* row, uint16_t cols) {
    if (history->capacity == 0u || !row || cols == 0u) {
        return WASMOS_OK;
    }
    if (!history->lines) {
        history->lines = (vt_history_line_t*)calloc(history->capacity, sizeof(vt_history_line_t));
        if (!history->lines) {
            return WASMOS_NOMEM;
        }
    }
    vt_history_line_t* line;
    if (history->count == history->capacity) {
        /* Full: the oldest line drops out, and its record -- now the one
         * just past the newest line -- takes the new line. */
        line = &history->lines[history->oldest];
        history->oldest = (history->oldest + 1u) % history->capacity;
        history->count--;
    } else {
        line = &history->lines[(history->oldest + history->count) % history->capacity];
    }
    if (line->cells && line->cols != cols) {
        free(line->cells);
        line->cells = NULL;
    }
    if (!line->cells) {
        line->cells = (vt_cell_t*)malloc((uint32_t)cols * (uint32_t)sizeof(vt_cell_t));
        if (!line->cells) {
            /* The record is the one just past the newest line either way, so
             * it stays there empty, uncounted, for the next push. */
            line->cols = 0;
            return WASMOS_NOMEM;
        }
    }
    line->cols = cols;
    memcpy(line->cells, row, (uint32_t)cols * (uint32_t)sizeof(vt_cell_t));
    history->count++;
    return WASMOS_OK;
}

const vt_history_line_t* vt_history_line(const vt_history_t* history, uint32_t back) {
    if (back == 0u || back > history->count) {
        return NULL;
    }
    uint32_t index = (history->oldest + history->count - back) % history->capacity;
    return &history->lines[index];
}
