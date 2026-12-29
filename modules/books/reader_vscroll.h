/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BOOKS_READER_VSCROLL_H
#define BOOKS_READER_VSCROLL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READER_VSCROLL_RING_WORDS 64u /* 64 * 64 = 4096 px (~3.7 pages) 1-bit ring */
#define READER_VSCROLL_RING_PX    (READER_VSCROLL_RING_WORDS * 64u)
#define READER_VSCROLL_RING_MASK  (READER_VSCROLL_RING_PX - 1u)
#define READER_VSCROLL_MAX_WIDTH  684u
#define READER_VSCROLL_ORIGIN_Y   (1 << 20) /* 1,048,576 px (aligned to 64) */

typedef struct {
    const uint8_t *pixels; /* L8 source pixels (NULL if unloaded) */
    int32_t stride;
    int32_t width;
    int32_t height;        /* Full L8 bitmap height */
    int32_t off_x;         /* Horizontal offset inside [0..vw) */
    bool full_picture;     /* true -> 8x8 Bayer dithering + fixed page gap */
    bool negative;         /* true -> black paper (0) + white ink (1) */
} reader_vscroll_page_t;

typedef struct {
    bool valid;            /* Geometry [y0, y1) placed in world_y */
    bool has_pixels;       /* page.pixels currently pinned and readable */
    int32_t y0;
    int32_t y1;
    reader_vscroll_page_t page;
} reader_vscroll_slot_t;

typedef struct {
    int32_t vw;
    int32_t vh;
    bool negative;
    reader_vscroll_slot_t prev;
    reader_vscroll_slot_t cur;
    reader_vscroll_slot_t next;
    bool prev_edge;        /* true = beginning of book */
    bool next_edge;        /* true = end of book */
    int32_t scroll_y;
    int32_t last_scroll_y; /* Previous scroll_y observed by check_commit() */
    int32_t last_commit_y; /* scroll_y of most recent page-boundary commit */
    int8_t scroll_dir;     /* +1 moving down, -1 moving up, 0 neutral */
    int8_t last_commit_dir;/* Direction of most recent commit (+1/-1/0) */
    int32_t win_top;       /* Packed ring window [win_top, win_bot) */
    int32_t win_bot;
} reader_vscroll_stream_t;

/* Measure deterministic stitched vertical height for one page.
 * When is_initial_cur is true (resting page at offset 0), preserves exact
 * page->height so Frame 0 matches LVGL pixel-for-pixel with zero pop. */
int32_t reader_vscroll_measure_height(const reader_vscroll_page_t *page,
                                      int32_t viewport_h,
                                      bool is_initial_cur);

/* Pack world rows [wy_from, wy_to) from a page (or pure paper outside it) into
 * column-major ring_bits (vw columns x ring_words uint64_t words; bit 1 = white,
 * bit 0 = black). col32_scratch must hold at least vw uint32_t entries. */
void reader_vscroll_pack_band(uint64_t *ring_bits,
                              uint32_t *col32_scratch,
                              uint16_t vw,
                              uint16_t ring_words,
                              bool negative,
                              const reader_vscroll_page_t *page,
                              int32_t page_y0,
                              int32_t page_y1,
                              int32_t wy_from,
                              int32_t wy_to);

/* Pure 3-slot sliding page stream operations (host-testable). */
void reader_vscroll_stream_init(reader_vscroll_stream_t *s,
                                int32_t vw, int32_t vh, bool negative,
                                const reader_vscroll_page_t *cur,
                                int32_t initial_offset_y,
                                int32_t forced_cur_h);

void reader_vscroll_stream_set_prev(reader_vscroll_stream_t *s,
                                    const reader_vscroll_page_t *prev,
                                    bool at_edge,
                                    int32_t forced_h);

void reader_vscroll_stream_set_next(reader_vscroll_stream_t *s,
                                    const reader_vscroll_page_t *next,
                                    bool at_edge,
                                    int32_t forced_h);

void reader_vscroll_stream_set_cur_pixels(reader_vscroll_stream_t *s,
                                          const reader_vscroll_page_t *cur);

void reader_vscroll_stream_clear_pixels(reader_vscroll_stream_t *s);

void reader_vscroll_stream_bounds(const reader_vscroll_stream_t *s,
                                  int32_t *out_min_y, int32_t *out_max_y);

/* True when the stream currently has scrollable slack in dir (+1 down, -1 up,
 * 0 either). When false, *out_blocked_on_neighbor is true iff the neighbor page
 * in that direction is still rendering (false means at BOF/EOF edge). */
bool reader_vscroll_stream_can_move(const reader_vscroll_stream_t *s,
                                    int dir,
                                    bool *out_blocked_on_neighbor);

/* Check viewport midpoint with 64 px hysteresis; returns +1, -1, or 0 and shifts
 * slots in continuous world_y while clearing raw pixel pointers for re-pinning. */
int reader_vscroll_stream_check_commit(reader_vscroll_stream_t *s);

/* Ensure ring_bits covers visible [scroll_y, scroll_y + vh) plus lookahead pad,
 * packing only rows backed by currently pinned pages. */
void reader_vscroll_stream_ensure_window(reader_vscroll_stream_t *s,
                                         uint64_t *ring_bits,
                                         uint32_t *col32_scratch,
                                         uint16_t ring_words);

#ifndef READER_VSCROLL_HOST_ONLY
#include "lvgl.h"

typedef void (*reader_vscroll_commit_cb_t)(int dir, void *user);

/* True while actively dragging, coasting, or animating vertical scroll. */
bool reader_vscroll_active(void);

/* True while vscroll owns the body glass (direct pipe open or mid-page rest). */
bool reader_vscroll_suppress_body_inv(void);

/* Notify vscroll when reader_bind_body() replaces the bound page widget. */
void reader_vscroll_on_page_bound(void);

/* Hook LV_EVENT_DRAW_MAIN_BEGIN on reader_body so unlock/toast/full-redraw
 * resets any resting mid-page offset cleanly without half-screen tearing. */
void reader_vscroll_on_body_draw(lv_event_t *event);

/* Cancel active drag/coast/pipe and optionally force a clean body redraw if
 * resting at a non-zero mid-page offset (e.g. menu open, key turn, rotate). */
void reader_vscroll_cancel(bool invalidate_if_offset);

/* Handle pointer down/move/up/cancel in BOOKS_TAP_VSCROLL mode.
 * Returns true if the event was consumed by the vertical scroll engine. */
bool reader_vscroll_handle_touch(lv_obj_t *screen, lv_obj_t *reader_body,
                                 int phase, int32_t x, int32_t y,
                                 reader_vscroll_commit_cb_t on_commit, void *user);

/* Trigger an 85.4 Hz smooth viewport step (dir = +1 down / -1 up, ~86% screen
 * height for reading continuity) on edge tap in BOOKS_TAP_VSCROLL portrait mode. */
bool reader_vscroll_animate_step(lv_obj_t *screen, lv_obj_t *reader_body,
                                 int dir,
                                 reader_vscroll_commit_cb_t on_commit, void *user);

#endif /* !READER_VSCROLL_HOST_ONLY */

#ifdef __cplusplus
}
#endif

#endif /* BOOKS_READER_VSCROLL_H */
