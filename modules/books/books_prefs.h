/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BOOKS_PREFS_H
#define BOOKS_PREFS_H

#include <stdbool.h>
#include <stdint.h>

enum {
    BOOKS_VIEW_GRID = 0, /* 3x3 Cover Wall (Factory Default) */
    BOOKS_VIEW_LIST = 1  /* 4-row Detailed List */
};

enum {
    BOOKS_SORT_RECENT = 0,
    BOOKS_SORT_NAME = 1,
    BOOKS_SORT_SIZE = 2,
    BOOKS_SORT_UNREAD = 3,
    BOOKS_SORT_COUNT = 4
};

#define BOOKS_PIN_MAX 8u

enum {
    BOOKS_TAP_RIGHT   = 0, /* Tap turn: Right-hand ergonomic (Left 28% Prev / Center Menu / Right & Bottom Next; no horizontal swipe) */
    BOOKS_TAP_LEFT    = 1, /* Tap turn: Left-hand mirror (no horizontal swipe) */
    BOOKS_TAP_SWIPE   = 2, /* Swipe turn: Horizontal swipe only (center tap still opens menu; no edge tap) */
    BOOKS_TAP_CURL    = 3, /* Flat Page Lift: 2D 1:1 finger-following book page lift (no curl) */
    BOOKS_TAP_VSCROLL = 4  /* Continuous Vertical Scroll: 85.4 Hz Ring-LUT seamless scroll reading */
};

enum {
    BOOKS_CHROME_FULL   = 0, /* Header + Progress + Footer */
    BOOKS_CHROME_FOOTER = 1, /* Progress + Footer only */
    BOOKS_CHROME_PURE   = 2  /* Pure immersive reading canvas */
};

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t shelf_view;
    uint8_t shelf_sort;
    uint8_t tap_zone;
    uint8_t key_swap;
    uint8_t chrome_mode;
    uint8_t pinned_count;
    uint8_t reader_landscape;
    uint64_t pinned_hashes[BOOKS_PIN_MAX];
} books_prefs_t;

const books_prefs_t *books_prefs_get(void);
void books_prefs_set_view(uint8_t view);
void books_prefs_set_sort(uint8_t sort);
void books_prefs_set_tap_zone(uint8_t zone);
void books_prefs_set_key_swap(bool swap);
void books_prefs_set_chrome(uint8_t mode);
void books_prefs_set_landscape(bool landscape);
void books_prefs_flush(void);
int books_prefs_pin_rank(const char *path);
bool books_prefs_is_pinned(const char *path);
bool books_prefs_toggle_pin(const char *path);

#endif
