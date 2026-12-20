/* SPDX-License-Identifier: Apache-2.0 */
#include "ui_user_guide.h"
#include "ui_internal.h"
#include "ui_shell.h"
#include "bloom_style.h"
#include "platform/epd_app.h"
#include "platform/epd_input.h"
#include "platform/epd_refresh.h"
#include "storage.h"
#include "storage_file.h"
#include "../../../modules/common/image/raster.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "src/misc/cache/instance/lv_image_header_cache.h"

#define GUIDE_PAGE_COUNT 8u
#define GUIDE_TOP_PAD 14
#define GUIDE_TOP_H 66
#define GUIDE_IMG_Y 84
#define GUIDE_IMG_W 684
#define GUIDE_IMG_H 1040
#define GUIDE_BAR_H 64
#define GUIDE_SWIPE_MIN_PX 60
#define GUIDE_QR_SIZE 240
#define GUIDE_ONLINE_URL "https://epd.sifli.com/docs/user-guide"

/* Non-negative action tags (0..7) jump directly to chapters; negative tags are controls. */
enum { ACT_BACK = -1, ACT_TOC_OPEN = -2, ACT_TOC_CLOSE = -3, ACT_PREV = -4, ACT_NEXT = -5 };

typedef struct
{
    lv_obj_t *title_lbl, *toc_btn, *toc_lbl;
    lv_obj_t *img, *bar, *nav_btn[2], *page_lbl;
    lv_obj_t *toc_scrim, *fb_card, *fb_lbl, *fb_url;
    lv_image_dsc_t dsc;
    void *pixel_alloc;
    size_t pixel_cap;
    unsigned page_index;
    uint32_t loaded_locale, scale_rev;
    int32_t bottom, swipe_x, swipe_y;
    bool swipe_tracking, loaded, fallback_mode;
} guide_view_t;

static const lv_ext_str_id_t chapter_ids[GUIDE_PAGE_COUNT] = {
    LV_EXT_STR_ID(guide_ch_1), LV_EXT_STR_ID(guide_ch_2),
    LV_EXT_STR_ID(guide_ch_3), LV_EXT_STR_ID(guide_ch_4),
    LV_EXT_STR_ID(guide_ch_5), LV_EXT_STR_ID(guide_ch_6),
    LV_EXT_STR_ID(guide_ch_7), LV_EXT_STR_ID(guide_ch_8)
};

static void guide_click_cb(lv_event_t *event);
static void guide_load_page(guide_view_t *view, unsigned idx);

static inline lv_color_t guide_gray(uint8_t g) { return (lv_color_t){g, g, g}; }

static guide_view_t *guide_view(void) { return current ? current->feature : NULL; }

static guide_view_t *guide_ready(void)
{
    return current && current->foreground && !current->popup &&
           !ui_shell_modal_visible() && !storage_changing() ? current->feature : NULL;
}

static int32_t guide_touch(int32_t base, int32_t cap)
{
    int32_t v = epd_ui_touch(base);
    return v < cap ? v : cap;
}

static __attribute__((noinline)) const lv_font_t *guide_bold(const lv_font_t *f)
{
    return ui_font_style(f, UI_FONT_STYLE_BOLD);
}

static lv_obj_t *guide_obj(lv_obj_t *parent, int32_t w, int32_t h)
{
    lv_obj_t *o = lv_obj_create(parent);
    epd_obj_init(o);
    lv_obj_set_size(o, w, h);
    return o;
}

static lv_obj_t *guide_bg(lv_obj_t *o, uint8_t gray, int32_t r)
{
    lv_obj_set_style_bg_color(o, guide_gray(gray), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    if (r) lv_obj_set_style_radius(o, r, 0);
    return o;
}

static void guide_flex(lv_obj_t *o, lv_flex_flow_t flow)
{
    lv_obj_set_flex_flow(o, flow);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
}

static lv_obj_t *guide_btn(lv_obj_t *o, int32_t r, uint8_t press_gray, int act)
{
    lv_obj_set_style_radius(o, r, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(o, guide_gray(press_gray), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(o, guide_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)act);
    return o;
}

static __attribute__((noinline)) void guide_border(lv_obj_t *o, int32_t w, uint8_t gray, lv_style_selector_t sel)
{
    lv_obj_set_style_border_width(o, w, sel);
    lv_obj_set_style_border_color(o, guide_gray(gray), sel);
}

static __attribute__((noinline)) lv_obj_t *guide_pill(lv_obj_t *parent, int32_t w, int32_t h, int act)
{
    lv_obj_t *p = guide_btn(panel_create(parent, 0, 0, w, h), LV_RADIUS_CIRCLE, 0xEEu, act);
    guide_border(p, 2, (uint8_t)BLOOM_HEX_INK_PRESS, 0);
    guide_flex(p, LV_FLEX_FLOW_ROW);
    return p;
}

static lv_obj_t *guide_col_card(lv_obj_t *parent, int32_t w, int32_t r_dp, int32_t pad)
{
    lv_obj_t *c = panel_create(parent, 0, 0, w, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(c, epd_ui_px(r_dp), 0);
    guide_flex(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(c, pad, 0);
    return c;
}

/* w > 0: single-line ellipsized width; w < 0: centered width (-w). */
static lv_obj_t *guide_lbl(lv_obj_t *parent, const char *txt, const lv_font_t *f, int32_t w)
{
    lv_obj_t *l = lv_label_create(parent);
    epd_obj_init(l);
    if (f) lv_obj_set_style_text_font(l, f, 0);
    if (w > 0)
    {
        lv_obj_set_width(l, w);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    else if (w < 0)
    {
        lv_obj_set_width(l, -w);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    if (txt) text_update(l, txt);
    return l;
}

static void guide_drop_cache(guide_view_t *view)
{
    lv_draw_wait_for_finish();
    if (view->dsc.data)
    {
        lv_image_cache_drop(&view->dsc);
        lv_image_header_cache_drop(&view->dsc);
    }
}

static void guide_release_pixels(guide_view_t *view)
{
    if (view->img) lv_image_set_src(view->img, NULL);
    guide_drop_cache(view);
    epd_app_free(view->pixel_alloc);
    view->pixel_alloc = NULL;
    view->pixel_cap = 0u;
    view->dsc.data = NULL;
    view->loaded = false;
}

static void guide_toc_close(guide_view_t *view)
{
    if (!view->toc_scrim) return;
    lv_obj_delete(view->toc_scrim);
    view->toc_scrim = NULL;
}

static void guide_update_pager(guide_view_t *view)
{
    char txt[12];
    snprintf(txt, sizeof(txt), "%u / %u", view->page_index + 1u, GUIDE_PAGE_COUNT);
    text_update(view->page_lbl, txt);
    for (int i = 0; i < 2; ++i)
    {
        bool en = i ? view->page_index + 1u < GUIDE_PAGE_COUNT : view->page_index > 0u;
        lv_obj_set_state(view->nav_btn[i], LV_STATE_DISABLED, !en);
    }
}

static void guide_show_fallback(guide_view_t *view, bool show)
{
    view->fallback_mode = show;
    if (show) guide_toc_close(view);
    object_visible(view->img, !show);
    object_visible(view->toc_btn, !show);
    object_visible(view->bar, !show);
    if (!show)
    {
        if (view->fb_card)
        {
            lv_obj_delete(view->fb_card);
            view->fb_card = view->fb_lbl = view->fb_url = NULL;
        }
        return;
    }
    if (!view->fb_card)
    {
        lv_obj_t *c = guide_col_card(current->screen, 460, BLOOM_RADIUS_CARD, 36);
        lv_obj_set_style_pad_row(c, 18, 0);
        lv_obj_align(c, LV_ALIGN_CENTER, 0, GUIDE_IMG_Y / 2);
        view->fb_card = c;

        lv_obj_t *qr = lv_qrcode_create(c);
        lv_qrcode_set_size(qr, GUIDE_QR_SIZE);
        lv_qrcode_set_quiet_zone(qr, true);
        if (lv_qrcode_update(qr, GUIDE_ONLINE_URL, sizeof(GUIDE_ONLINE_URL) - 1u) == LV_RESULT_OK)
            epd_app_clean_draw_buffer(lv_canvas_get_draw_buf(qr));

        view->fb_lbl = guide_lbl(c, epd_get_str(guide_online_scan), NULL, -388);
        view->fb_url = guide_lbl(c, "epd.sifli.com", ui_font_small(), 0);
        lv_obj_set_style_text_color(view->fb_url, guide_gray(0x55u), 0);
    }
}

static bool guide_decode_page(guide_view_t *view, unsigned idx)
{
    static const char *const roots[2] = {
        STORAGE_FLASH_ROOT "/system/guide",
        STORAGE_SD_ROOT "/.epd/guide"
    };
    bool en = strcmp(epd_locale_get(), "en_us") == 0;
    raster_decoder_t dec;
    bool decoded = false;
    char path[48];

    for (unsigned k = en ? 0u : 2u; k < 4u && !decoded; ++k)
    {
        snprintf(path, sizeof(path), "%s/%s_%02u.png", roots[k & 1u], (k >> 1) ? "zh" : "en", idx + 1u);
        memset(&dec, 0, sizeof(dec));
        dec.fd = -1;
        dec.path = path;
        dec.max_width = GUIDE_IMG_W;
        dec.max_height = GUIDE_IMG_H;
        if (raster_io_open(&dec) && raster_decode(&dec)) decoded = true;
        else raster_decoder_clear(&dec);
    }
    if (!decoded) return false;

    unsigned w = dec.width, h = dec.height, stride = RT_ALIGN(w, 4u);
    size_t bytes = (size_t)stride * h, cap = RT_ALIGN(bytes, 32u);

    guide_drop_cache(view);
    if (cap > view->pixel_cap)
    {
        lv_image_set_src(view->img, NULL);
        epd_app_free(view->pixel_alloc);
        view->dsc.data = NULL;
        view->pixel_alloc = epd_app_alloc(cap + 31u, EPD_APP_PSRAM);
        view->pixel_cap = view->pixel_alloc ? cap : 0u;
        if (!view->pixel_alloc) { raster_decoder_clear(&dec); return false; }
    }

    uint8_t *data = (uint8_t *)RT_ALIGN((uintptr_t)view->pixel_alloc, 32u);
    for (unsigned y = 0; y < h; ++y)
    {
        uint8_t *row = data + (size_t)y * stride;
        memcpy(row, dec.gray + (size_t)y * w, w);
        if (stride > w) memset(row + w, 0xFF, stride - w);
    }
    raster_decoder_clear(&dec);

    view->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    view->dsc.header.cf = LV_COLOR_FORMAT_L8;
    view->dsc.header.w = w;
    view->dsc.header.h = h;
    view->dsc.header.stride = stride;
    view->dsc.data_size = bytes;
    view->dsc.data = data;

    lv_draw_buf_t buf;
    buf.data = data;
    buf.data_size = bytes;
    epd_app_clean_draw_buffer(&buf);
    lv_image_set_src(view->img, &view->dsc);
    return true;
}

static void guide_load_page(guide_view_t *view, unsigned idx)
{
    view->page_index = idx;
    view->loaded_locale = epd_locale_revision();
    bool ok = guide_decode_page(view, idx);
    if (!ok) guide_release_pixels(view);
    view->loaded = true;
    guide_show_fallback(view, !ok);
    if (ok)
    {
        guide_update_pager(view);
        epd_refresh_request_full();
    }
}

static void guide_step(guide_view_t *view, int delta)
{
    int next = (int)view->page_index + delta;
    if (!view->fallback_mode && next >= 0 && next < (int)GUIDE_PAGE_COUNT)
        guide_load_page(view, (unsigned)next);
}

static void guide_toc_open(guide_view_t *view)
{
    if (view->fallback_mode || view->toc_scrim) return;
    lv_obj_t *scrim = guide_obj(current->screen, WIDTH, HEIGHT);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scrim, guide_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)ACT_TOC_CLOSE);
    epd_app_input_group(scrim);
    epd_app_input_back(scrim, scrim);
    view->toc_scrim = scrim;

    int32_t bottom = ui_shell_content_bottom();
    int32_t cap = (bottom - GUIDE_IMG_Y - 170) / (int32_t)GUIDE_PAGE_COUNT;
    int32_t sw = WIDTH - 32, rw = sw - 40, rh = guide_touch(72, cap < 82 ? cap : 82), cr = epd_ui_px(BLOOM_RADIUS_CTRL);
    lv_obj_t *sheet = guide_col_card(scrim, sw, BLOOM_RADIUS_SHEET, 20);
    guide_border(sheet, 2, 0x00u, 0);
    lv_obj_set_style_pad_row(sheet, 6, 0);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(sheet, LV_ALIGN_BOTTOM_MID, 0, -(HEIGHT - bottom + epd_ui_px(12)));

    guide_bg(guide_obj(sheet, 48, 5), 0x66u, LV_RADIUS_CIRCLE);
    guide_lbl(sheet, epd_get_str(guide_toc), guide_bold(ui_font_settings_value()), rw);
    guide_bg(guide_obj(sheet, rw, 1), 0xDDu, 0);

    const lv_font_t *rb = guide_bold(ui_font_body());
    for (unsigned i = 0; i < GUIDE_PAGE_COUNT; ++i)
    {
        bool act = i == view->page_index;
        lv_obj_t *row = guide_btn(guide_obj(sheet, rw, rh), cr, 0xDDu, (int)i);
        char line[96];
        snprintf(line, sizeof(line), "%u. %s", i + 1u, LV_EXT_STR_GET(chapter_ids[i]));
        lv_obj_align(guide_lbl(row, line, act ? rb : NULL, rw - (act ? 56 : 36)), LV_ALIGN_LEFT_MID, 18, 0);
        if (act)
        {
            guide_bg(row, 0xEEu, 0);
            lv_obj_align(guide_bg(guide_obj(row, 10, 10), 0x00u, LV_RADIUS_CIRCLE), LV_ALIGN_RIGHT_MID, -18, 0);
        }
    }
}

static void guide_click_cb(lv_event_t *event)
{
    int act = (int)(intptr_t)lv_event_get_user_data(event);
    if (act == ACT_TOC_CLOSE)
    {
        guide_view_t *view = guide_view();
        if (view && lv_event_get_target_obj(event) == lv_event_get_current_target_obj(event))
            guide_toc_close(view);
        return;
    }
    guide_view_t *view = guide_ready();
    if (!view) return;
    if (act >= 0)
    {
        guide_toc_close(view);
        if ((unsigned)act < GUIDE_PAGE_COUNT && (unsigned)act != view->page_index)
            guide_load_page(view, (unsigned)act);
    }
    else if (act == ACT_BACK) epd_input_back();
    else if (act == ACT_TOC_OPEN) guide_toc_open(view);
    else if (!view->toc_scrim) guide_step(view, act == ACT_PREV ? -1 : 1);
}

static void guide_swipe_cb(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
    guide_view_t *view = guide_ready();
    lv_indev_t *indev = lv_indev_active();
    if (!view || view->toc_scrim || view->fallback_mode || !indev || code == LV_EVENT_PRESS_LOST)
    {
        if (view) view->swipe_tracking = false;
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    if (code == LV_EVENT_PRESSED) { view->swipe_tracking = true; view->swipe_x = pt.x; view->swipe_y = pt.y; }
    else if (view->swipe_tracking)
    {
        view->swipe_tracking = false;
        int32_t dx = pt.x - view->swipe_x, dy = pt.y - view->swipe_y;
        int32_t adx = LV_ABS(dx);
        if (adx >= GUIDE_SWIPE_MIN_PX && adx > LV_ABS(dy))
            guide_step(view, dx < 0 ? 1 : -1);
    }
}

static void guide_key_cb(epd_app_key_t key, epd_app_key_event_t event, void *data)
{
    guide_view_t *view = guide_ready();
    if (event == EPD_APP_KEY_CLICKED && view && view == data && !view->toc_scrim)
        guide_step(view, key == EPD_APP_KEY2 ? -1 : 1);
}

static void guide_layout(guide_view_t *view)
{
    int32_t bottom = ui_shell_content_bottom();
    if (view->bottom == bottom) return;
    view->bottom = bottom;
    int32_t img_h = bottom - GUIDE_BAR_H - GUIDE_IMG_Y - 4;
    lv_obj_set_size(view->img, GUIDE_IMG_W, img_h > 0 ? img_h : 1);
    lv_obj_set_y(view->bar, bottom - GUIDE_BAR_H);
}

static void guide_refresh(guide_view_t *view)
{
    guide_layout(view);
    view->scale_rev = epd_ui_scale_revision();
    const lv_font_t *sf = ui_font_small();
    lv_obj_set_style_text_font(view->title_lbl, guide_bold(ui_font_settings_value()), 0);
    text_update(view->title_lbl, epd_get_str(settings_manual));
    lv_obj_set_style_text_font(view->toc_lbl, guide_bold(sf), 0);
    text_update(view->toc_lbl, epd_get_str(guide_toc));
    lv_obj_set_style_text_font(view->bar, ui_font_title(), 0);
    lv_obj_set_style_text_font(view->page_lbl, guide_bold(ui_font_body()), 0);
    if (view->fb_url) lv_obj_set_style_text_font(view->fb_url, sf, 0);
    if (view->fb_lbl) text_update(view->fb_lbl, epd_get_str(guide_online_scan));
    if (!view->loaded || view->loaded_locale != epd_locale_revision())
        guide_load_page(view, view->page_index);
}

void ui_user_guide_process(void)
{
    if (!current || !current->foreground || current->id != UI_PAGE_USER_GUIDE ||
        current->popup || !lv_refreshing_done()) return;
    guide_view_t *view = guide_view();
    if (!view) return;
    if (view->loaded_locale != epd_locale_revision() || view->scale_rev != epd_ui_scale_revision())
    {
        guide_toc_close(view);
        guide_refresh(view);
        return;
    }
    int32_t bottom = ui_shell_content_bottom();
    if (view->bottom != bottom)
    {
        guide_toc_close(view);
        guide_layout(view);
    }
}

void ui_user_guide_create(lv_obj_t *screen)
{
    lv_obj_set_style_text_color(screen, guide_gray(0x00u), 0);

    guide_view_t *view = lv_malloc_zeroed(sizeof(*view));
    current->feature = view;
    if (!view) return;

    lv_obj_t *top = guide_obj(screen, WIDTH, GUIDE_TOP_H);
    lv_obj_set_y(top, GUIDE_TOP_PAD);
    int32_t bsz = guide_touch(56, 60);
    lv_obj_t *back = guide_btn(guide_obj(top, bsz, bsz), LV_RADIUS_CIRCLE, 0xEEu, ACT_BACK);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, epd_ui_px(16), 0);
    lv_obj_set_ext_click_area(back, 12);
    lv_obj_center(icon_create(back, &ui_icon_nav_back, 0, 0));

    view->title_lbl = guide_lbl(top, NULL, NULL, -336);
    lv_label_set_long_mode(view->title_lbl, LV_LABEL_LONG_DOT);
    lv_obj_align(view->title_lbl, LV_ALIGN_CENTER, 0, 0);

    view->toc_btn = guide_pill(top, LV_SIZE_CONTENT, guide_touch(46, 54), ACT_TOC_OPEN);
    lv_obj_set_style_pad_hor(view->toc_btn, 20, 0);
    lv_obj_align(view->toc_btn, LV_ALIGN_RIGHT_MID, -20, 0);
    view->toc_lbl = guide_lbl(view->toc_btn, NULL, NULL, 0);

    lv_obj_set_y(guide_bg(guide_obj(screen, WIDTH, 1), (uint8_t)BLOOM_HEX_BORDER_CRISP, 0),
                 GUIDE_TOP_PAD + GUIDE_TOP_H + 2);

    view->img = lv_image_create(screen);
    epd_obj_init(view->img);
    lv_obj_set_y(view->img, GUIDE_IMG_Y);
    lv_image_set_inner_align(view->img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_add_flag(view->img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(view->img, guide_swipe_cb, LV_EVENT_ALL, NULL);

    view->bar = guide_obj(screen, WIDTH, GUIDE_BAR_H);
    guide_flex(view->bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(view->bar, 16, 0);

    int32_t pw = guide_touch(84, 96);
    for (int i = 0; i < 2; ++i)
    {
        char g[2] = {i ? '>' : '<', '\0'};
        lv_obj_t *b = guide_pill(view->bar, pw, bsz, i ? ACT_NEXT : ACT_PREV);
        guide_border(b, 1, 0x88u, LV_STATE_DISABLED);
        lv_obj_set_style_text_color(b, guide_gray(0x88u), LV_STATE_DISABLED);
        guide_lbl(b, g, NULL, 0);
        view->nav_btn[i] = b;
    }
    view->page_lbl = guide_lbl(view->bar, NULL, NULL, -108);
    lv_obj_move_to_index(view->page_lbl, 1);

    epd_app_input_listen(screen, guide_key_cb, view);
    guide_refresh(view);
}

void ui_user_guide_resume(void)
{
    guide_view_t *view = guide_view();
    if (!view) return;
    if (current->back_button) object_visible(current->back_button, false);
    epd_app_input_listen(current->screen, guide_key_cb, view);
    guide_refresh(view);
}

void ui_user_guide_pause(void)
{
    guide_view_t *view = guide_view();
    if (!view) return;
    epd_app_input_unlisten(current->screen);
    view->swipe_tracking = false;
    guide_toc_close(view);
    guide_release_pixels(view);
}

void ui_user_guide_stop(void)
{
    guide_view_t *view = guide_view();
    if (!view) return;
    ui_user_guide_pause();
    lv_free(view);
    current->feature = NULL;
}

void ui_user_guide_retranslate(void)
{
    guide_view_t *view = guide_view();
    if (!view) return;
    guide_toc_close(view);
    guide_refresh(view);
}

bool ui_user_guide_action(int *target)
{
    guide_view_t *view = guide_view();
    if (!view || !target || *target != NAV_BACK || !view->toc_scrim) return false;
    guide_toc_close(view);
    return true;
}
