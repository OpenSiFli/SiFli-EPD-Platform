/* SPDX-License-Identifier: Apache-2.0 */
#ifndef COMMON_READER_GEOMETRY_H
#define COMMON_READER_GEOMETRY_H
#include "platform/epd_app.h"

typedef struct { int width, top, bottom, height; } reader_geometry_t;

static inline reader_geometry_t reader_geometry(void)
{
    lv_obj_t *screen = lv_screen_active();
    int width = screen ? lv_obj_get_width(screen) : 684;
    int height = screen ? lv_obj_get_height(screen) : 1216;
#ifdef BOOKS_READER_UI
    /* 8-pixel aligned top/bottom (56..1168, height 1112) hits packed EPD fast path. */
    reader_geometry_t area = {width, 56, height - 48, height};
#else
    reader_geometry_t area = {width, epd_ui_touch(56) + epd_ui_px(8),
                             height - epd_ui_touch(64), height};
#endif
    return area;
}

static inline reader_geometry_t reader_geometry_for(bool landscape)
{
    lv_obj_t *screen = lv_screen_active();
    int raw_w = screen ? lv_obj_get_width(screen) : 684;
    int raw_h = screen ? lv_obj_get_height(screen) : 1216;
    int width = landscape ? (raw_w > raw_h ? raw_w : raw_h) : (raw_w < raw_h ? raw_w : raw_h);
    int height = landscape ? (raw_w < raw_h ? raw_w : raw_h) : (raw_w > raw_h ? raw_w : raw_h);
#ifdef BOOKS_READER_UI
    reader_geometry_t area = {width, 56, height - 48, height};
#else
    reader_geometry_t area = {width, epd_ui_touch(56) + epd_ui_px(8),
                             height - epd_ui_touch(64), height};
#endif
    return area;
}
#endif
