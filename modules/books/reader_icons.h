#ifndef BOOKS_READER_ICONS_H
#define BOOKS_READER_ICONS_H
#include <stdbool.h>
#include "lvgl.h"
typedef enum {
    BOOK_ICON_BACK, BOOK_ICON_DOWN, BOOK_ICON_CLOSE, BOOK_ICON_LIST,
    BOOK_ICON_PROGRESS, BOOK_ICON_AI, BOOK_ICON_SUN, BOOK_ICON_TYPE,
    BOOK_ICON_MINUS, BOOK_ICON_PLUS, BOOK_ICON_MIC, BOOK_ICON_SEND,
    BOOK_ICON_SPEAKER, BOOK_ICON_STOP, BOOK_ICON_NEXT, BOOK_ICON_REFRESH,
    BOOK_ICON_COUNT
} book_icon_t;
const lv_image_dsc_t *book_icon_source(book_icon_t icon);
const lv_image_dsc_t *book_icon_source_inverted(book_icon_t icon, bool inverted);
#endif
