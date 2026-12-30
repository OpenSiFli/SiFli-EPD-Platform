#include "weather_ui.h"
#include "weather_store.h"
#include "storage.h"
#include "services/cloud/epd_eval.h"

#define CITY_SEARCH_DEBOUNCE_MS 500

typedef struct
{
    lv_obj_t *list;
    lv_obj_t *status;
    lv_obj_t *rows[WEATHER_SEARCH_MAX];
    lv_obj_t *names[WEATHER_SEARCH_MAX];
    lv_obj_t *subtitles[WEATHER_SEARCH_MAX];
    lv_timer_t *debounce;
    weather_search_state_t state;
    uint32_t rendered_revision;
    uint32_t rendered_locale;
    char last_auto_query[WEATHER_SEARCH_QUERY_MAX];
    bool force_render;
} city_search_view_t;

static void set_visible(lv_obj_t *obj, bool visible)
{
    if (!obj) return;
    bool hidden = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    if (visible && hidden) lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else if (!visible && !hidden) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static bool strip_utf8_suffix(char *buf, size_t *len, const char *suffix)
{
    size_t slen = strlen(suffix);
    if (*len >= slen && memcmp(buf + *len - slen, suffix, slen) == 0)
    {
        *len -= slen;
        buf[*len] = '\0';
        return true;
    }
    return false;
}

static size_t normalize_search_query(const char *raw, char *out, size_t cap)
{
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!raw) return 0;
    while (*raw && (unsigned char)*raw <= ' ') ++raw;
    size_t len = 0;
    while (raw[len])
    {
        unsigned char c = (unsigned char)raw[len];
        size_t n = 1;
        if ((c & 0xE0u) == 0xC0u) n = 2;
        else if ((c & 0xF0u) == 0xE0u) n = 3;
        else if ((c & 0xF8u) == 0xF0u) n = 4;
        for (size_t k = 1; k < n; ++k)
            if (!raw[len + k]) { n = k; break; }
        if (len + n >= cap) break;
        memcpy(out + len, raw + len, n);
        len += n;
    }
    out[len] = '\0';

    /* Trim trailing whitespace and ASCII/Chinese punctuation (often appended by voice ASR). */
    while (len > 0)
    {
        unsigned char last = (unsigned char)out[len - 1];
        if (last <= ' ' || last == '.' || last == ',' || last == '!' ||
            last == '?' || last == ';' || last == ':')
        {
            out[--len] = '\0';
            continue;
        }
        if (strip_utf8_suffix(out, &len, "\xE3\x80\x82") || /* 。 */
            strip_utf8_suffix(out, &len, "\xE3\x80\x81") || /* 、 */
            strip_utf8_suffix(out, &len, "\xEF\xBC\x8C") || /* ， */
            strip_utf8_suffix(out, &len, "\xEF\xBC\x81") || /* ！ */
            strip_utf8_suffix(out, &len, "\xEF\xBC\x9F") || /* ？ */
            strip_utf8_suffix(out, &len, "\xEF\xBC\x9B") || /* ； */
            strip_utf8_suffix(out, &len, "\xEF\xBC\x9A"))   /* ： */
            continue;
        break;
    }
    return len;
}

static bool should_auto_search(const char *query)
{
    if (!query || !query[0]) return false;
    bool all_digits = true;
    bool has_non_ascii = false;
    size_t len = 0;
    for (const unsigned char *p = (const unsigned char *)query; *p; ++p, ++len)
    {
        if (*p >= 0x80u) { has_non_ascii = true; all_digits = false; }
        else if (*p < '0' || *p > '9') all_digits = false;
    }
    if (has_non_ascii) return true;
    if (all_digits) return len >= 9;
    return len >= 2;
}

static void format_candidate_subtitle(const weather_city_candidate_t *c, char *buf, size_t cap)
{
    const char *parts[3];
    unsigned count = 0;

    if (c->adm2[0] && strcmp(c->adm2, c->name) != 0)
    {
        size_t adm2_len = strlen(c->adm2);
        bool redundant_prefix = c->adm1[0] && strncmp(c->adm1, c->adm2, adm2_len) == 0;
        if (!redundant_prefix) parts[count++] = c->adm2;
    }
    if (c->adm1[0] && strcmp(c->adm1, c->name) != 0)
        parts[count++] = c->adm1;
    if (c->country[0] &&
        (count == 0 || (strcmp(c->country, "\xE4\xB8\xAD\xE5\x9B\xBD") != 0 && strcmp(c->country, "China") != 0)))
        parts[count++] = c->country;

    if (count == 0)
    {
        snprintf(buf, cap, "%s", c->city_id);
        return;
    }
    size_t pos = 0;
    buf[0] = '\0';
    for (unsigned i = 0; i < count && pos + 1 < cap; ++i)
    {
        int n = snprintf(buf + pos, cap - pos, "%s%s", i ? " · " : "", parts[i]);
        if (n <= 0) break;
        pos += (size_t)n >= cap - pos ? cap - pos - 1 : (size_t)n;
    }
}

void settings_city_committed(void)
{
    current->city_committed = true;
}

static bool city_input_render_internal(bool force)
{
    if (!current || current->id != UI_PAGE_CITY_INPUT || !current->search_view) return true;
    city_search_view_t *view = current->search_view;
    uint32_t rev = weather_search_revision();
    uint32_t locale_rev = epd_locale_revision();
    if (!force && !view->force_render &&
        rev == view->rendered_revision && locale_rev == view->rendered_locale)
        return true;

    weather_search_status_t prev_status = view->state.status;
    unsigned prev_count = view->state.count;
    char prev_query[WEATHER_SEARCH_QUERY_MAX];
    memcpy(prev_query, view->state.query, sizeof(prev_query));
    weather_get_search_state(&view->state);

    bool status_changed = view->state.status != prev_status || view->state.count != prev_count ||
                          strcmp(view->state.query, prev_query) != 0;
    view->rendered_revision = view->state.revision;
    view->rendered_locale = locale_rev;
    view->force_render = false;

    bool translated = true;
    if (current->city_input)
        lv_textarea_set_placeholder_text(current->city_input, epd_get_str(weather_search_placeholder));

    if (view->state.status == WEATHER_SEARCH_OK && view->state.count > 0)
    {
        set_visible(view->status, false);
        for (unsigned i = 0; i < WEATHER_SEARCH_MAX; ++i)
        {
            bool visible = i < view->state.count;
            set_visible(view->rows[i], visible);
            if (!visible) continue;
            char sub[128];
            format_candidate_subtitle(&view->state.items[i], sub, sizeof(sub));
            text_update(view->names[i], view->state.items[i].name);
            text_update(view->subtitles[i], sub);
        }
        if (status_changed && view->list)
            lv_obj_scroll_to_y(view->list, 0, LV_ANIM_OFF);
        return translated;
    }

    for (unsigned i = 0; i < WEATHER_SEARCH_MAX; ++i)
        set_visible(view->rows[i], false);
    set_visible(view->status, true);

    char msg[192];
    switch (view->state.status)
    {
    case WEATHER_SEARCH_LOADING:
        snprintf(msg, sizeof(msg), "%s", epd_get_str(weather_searching));
        break;
    case WEATHER_SEARCH_EMPTY:
        snprintf(msg, sizeof(msg), "%s", epd_get_str(weather_search_empty));
        break;
    case WEATHER_SEARCH_NO_CONFIG:
        snprintf(msg, sizeof(msg), "%s", epd_get_str(weather_config_required));
        break;
    case WEATHER_SEARCH_NO_NETWORK:
        snprintf(msg, sizeof(msg), "%s", epd_get_str(weather_network_unavailable));
        break;
    case WEATHER_SEARCH_FAILED:
        snprintf(msg, sizeof(msg), "%s", epd_get_str(weather_search_failed));
        break;
    case WEATHER_SEARCH_IDLE:
    default:
    {
        weather_config_t cfg;
        weather_get_config(&cfg);
        if (cfg.city[0])
            EPD_FMT_weather_search_hint_current(msg, sizeof(msg), cfg.city);
        else
            snprintf(msg, sizeof(msg), "%s", epd_get_str(weather_search_hint));
        break;
    }
    }
    translated = text_update(view->status, msg) && translated;
    if (view->list) lv_obj_scroll_to_y(view->list, 0, LV_ANIM_OFF);
    return translated;
}

void city_input_render(void)
{
    (void)city_input_render_internal(false);
}

bool city_input_translate(void)
{
    return city_input_render_internal(true);
}

void city_input_resume(void)
{
    if (!current || current->id != UI_PAGE_CITY_INPUT) return;
    city_search_view_t *view = current->search_view;
    if (view) view->force_render = true;
    (void)city_input_render_internal(true);
}

void city_input_pause(void)
{
    if (!current || !current->search_view) return;
    city_search_view_t *view = current->search_view;
    if (view->debounce) lv_timer_pause(view->debounce);
}

void city_input_stop(void)
{
    if (!current) return;
    city_search_view_t *view = current->search_view;
    if (view)
    {
        if (view->debounce) lv_timer_delete(view->debounce);
        lv_free(view);
        current->search_view = NULL;
    }
    weather_search_clear();
}

static void city_run_search(const char *query)
{
    city_search_view_t *view = current ? current->search_view : NULL;
    if (!view || !query || !query[0]) return;
    snprintf(view->last_auto_query, sizeof(view->last_auto_query), "%s", query);
    (void)weather_search_cities(query);
    city_input_render();
}

static void city_debounce_cb(lv_timer_t *timer)
{
    weather_page_t *page = lv_timer_get_user_data(timer);
    lv_timer_pause(timer);
    if (!page || page != current || !page->foreground || page->id != UI_PAGE_CITY_INPUT ||
        storage_changing() || page->weather_popup_phase || page->popup || !page->city_input)
        return;
    city_search_view_t *view = page->search_view;
    if (!view) return;
    char query[WEATHER_SEARCH_QUERY_MAX];
    if (!normalize_search_query(lv_textarea_get_text(page->city_input), query, sizeof(query)))
        return;
    if (!should_auto_search(query) || !strcmp(query, view->last_auto_query))
        return;
    city_run_search(query);
}

static void city_textarea_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
    if (!current || current->id != UI_PAGE_CITY_INPUT || !current->foreground ||
        storage_changing() || current->weather_popup_phase || !current->search_view || !current->city_input)
        return;
    city_search_view_t *view = current->search_view;
    char query[WEATHER_SEARCH_QUERY_MAX];
    size_t len = normalize_search_query(lv_textarea_get_text(current->city_input), query, sizeof(query));
    if (len == 0)
    {
        if (view->debounce) lv_timer_pause(view->debounce);
        view->last_auto_query[0] = '\0';
        weather_search_clear();
        city_input_render();
        return;
    }
    if (should_auto_search(query))
    {
        if (strcmp(query, view->last_auto_query) != 0 && view->debounce)
        {
            lv_timer_set_period(view->debounce, CITY_SEARCH_DEBOUNCE_MS);
            lv_timer_reset(view->debounce);
            lv_timer_resume(view->debounce);
        }
    }
    else if (view->debounce)
    {
        lv_timer_pause(view->debounce);
    }
}

static void city_submit(bool from_enter)
{
    if (!current || current->id != UI_PAGE_CITY_INPUT || !current->city_input) return;
    city_search_view_t *view = current->search_view;
    if (view && view->debounce) lv_timer_pause(view->debounce);

    char query[WEATHER_SEARCH_QUERY_MAX];
    if (!normalize_search_query(lv_textarea_get_text(current->city_input), query, sizeof(query)))
    {
        weather_popup_code(WEATHER_RESULT_CITY_ID_REQUIRED);
        return;
    }

    if (from_enter && view && view->state.status == WEATHER_SEARCH_OK &&
        view->state.count == 1 && !strcmp(view->state.query, query))
    {
        weather_select_candidate_start(&view->state.items[0]);
        return;
    }

    if (from_enter && weather_city_id_valid(query) && strlen(query) >= 9)
    {
        snprintf(current->city_digits, sizeof(current->city_digits), "%.*s",
                 (int)(sizeof(current->city_digits) - 1), query);
        weather_action_start(WEATHER_JOB_CITY);
        return;
    }

    city_run_search(query);
}

bool city_action(int target)
{
    if (launcher_current_page() != UI_PAGE_CITY_INPUT) return false;
    if (target == CITY_CONFIRM)
    {
        city_submit(false);
        return true;
    }
    if (target >= CITY_CANDIDATE_BASE && target < CITY_CANDIDATE_BASE + WEATHER_SEARCH_MAX)
    {
        city_search_view_t *view = current->search_view;
        unsigned idx = (unsigned)(target - CITY_CANDIDATE_BASE);
        if (view)
        {
            if (view->debounce) lv_timer_pause(view->debounce);
            if (view->state.status == WEATHER_SEARCH_OK && idx < view->state.count &&
                view->state.items[idx].city_id[0])
                weather_select_candidate_start(&view->state.items[idx]);
        }
        return true;
    }
    return false;
}

static void city_keyboard_event(lv_event_t *event)
{
    if (!current || !current->foreground || storage_changing() || current->weather_popup_phase)
        return;
    if (lv_event_get_code(event) == LV_EVENT_READY)
        city_submit(true);
}

void city_create(lv_obj_t *screen)
{
    city_input_create(screen);
}

void city_input_create(lv_obj_t *screen)
{
    weather_search_clear();
    weather_title(screen, weather_city_title, ui_font_title());

    city_search_view_t *view = lv_malloc_zeroed(sizeof(*view));
    current->search_view = view;
    if (!view)
    {
        current->form[0] = weather_centered(screen, weather_no_memory, MARGIN, 490, CONTENT_WIDTH, ui_font_body());
        return;
    }
    view->force_render = true;

    lv_obj_t *ta = lv_textarea_create(screen);
    epd_obj_init(ta);
    lv_obj_set_style_bg_color(ta, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ta, lv_color_black(), 0);
    lv_obj_set_style_border_width(ta, 2, 0);
    lv_obj_set_style_radius(ta, epd_ui_px(16), 0);
    lv_obj_set_style_text_color(ta, lv_color_black(), 0);
    lv_obj_set_style_text_font(ta, ui_font_body(), 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(0x777777), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_text_align(ta, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_anim_duration(ta, 0, 0);
    lv_obj_set_style_anim_duration(ta, 0, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(ta, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_obj_set_style_border_width(ta, 0, LV_PART_CURSOR);
    lv_obj_set_style_shadow_width(ta, 0, LV_PART_CURSOR);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, 24);
    lv_textarea_set_placeholder_text(ta, epd_get_str(weather_search_placeholder));
    lv_textarea_set_text(ta, "");
    lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_add_event_cb(ta, city_textarea_event, LV_EVENT_VALUE_CHANGED, NULL);
    current->city_input = ta;
    current->form[1] = ta;
    if (current->page_group) lv_group_add_obj(current->page_group, ta);

    current->form[2] = weather_button(screen, MARGIN + 504, PAGE_CONTENT_Y, 116, 68, weather_search, CITY_CONFIRM);

    lv_obj_t *list = panel_create(screen, MARGIN, PAGE_CONTENT_Y + 80, CONTENT_WIDTH, 400);
    lv_obj_remove_flag(list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_radius(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    view->list = list;

    view->status = centered_label(list, "", 0, 32, CONTENT_WIDTH, ui_font_small());
    lv_label_set_long_mode(view->status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(view->status, lv_color_hex(0x555555), 0);
    lv_obj_set_style_text_line_space(view->status, epd_ui_px(8), 0);

    for (unsigned i = 0; i < WEATHER_SEARCH_MAX; ++i)
    {
        lv_obj_t *row = button_create(list, 0, (int)i * 66, CONTENT_WIDTH, 58, NULL,
                                      CITY_CANDIDATE_BASE + (int)i);
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        view->rows[i] = row;
        view->names[i] = label_create(row, "", 20, 12, 260, ui_font_body());
        lv_obj_set_style_text_color(view->names[i], lv_color_black(), 0);
        view->subtitles[i] = label_create(row, "", 292, 16, 308, ui_font_small());
        lv_obj_set_style_text_color(view->subtitles[i], lv_color_hex(0x555555), 0);
        lv_obj_set_style_text_align(view->subtitles[i], LV_TEXT_ALIGN_RIGHT, 0);
    }

    static const epd_keyboard_config_t kb_cfg = {
        .mode = EPD_KEYBOARD_TEXT,
        .chinese = true,
        .voice = true
    };
    current->city_keyboard = epd_keyboard_create(screen, ta, &kb_cfg);
    if (current->city_keyboard)
        lv_obj_add_event_cb(current->city_keyboard, city_keyboard_event, LV_EVENT_READY, NULL);

    view->debounce = lv_timer_create(city_debounce_cb, CITY_SEARCH_DEBOUNCE_MS, current);
    if (view->debounce) lv_timer_pause(view->debounce);

    (void)city_input_render_internal(true);
}

bool weather_settings_render(void)
{
    if (!current || !current->weather_config_label) return true;
    weather_config_t cfg;
    char text[128];
    weather_get_config(&cfg);
    bool configured = weather_config_valid(&cfg);
    EPD_FMT_weather_config_status(text, sizeof(text),
             configured ? epd_get_str(weather_configured) : epd_get_str(weather_not_configured),
             cfg.city[0] ? cfg.city : epd_get_str(weather_not_set));
    memset(&cfg, 0, sizeof(cfg));
    const char *prev = lv_label_get_text(current->weather_config_label);
    bool changed = !prev || strcmp(prev, text) != 0;
    bool translated = text_update(current->weather_config_label, text);
    if (!translated) current->locale_retry = true;
    if (changed && current->form[0]) weather_settings_layout();
    return translated;
}

void weather_settings_create(lv_obj_t *screen)
{
    bool managed = epd_eval_is_weather_managed();
    weather_title(screen, weather_settings_title, ui_font_title());
    current->weather_config_label = centered_label(screen, "", MARGIN, 246, CONTENT_WIDTH, ui_font_small());
    lv_label_set_long_mode(current->weather_config_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(current->weather_config_label, lv_color_black(), 0);
    weather_settings_render();
    current->form[4] = managed ? NULL : weather_centered(screen, weather_portal_path, MARGIN, 300, CONTENT_WIDTH, ui_font_small());
    if (current->form[4])
    {
        lv_label_set_long_mode(current->form[4], LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(current->form[4], lv_color_hex(0x555555), 0);
    }
    current->form[0] = weather_button(screen, MARGIN, 348, CONTENT_WIDTH, 84, weather_auto_locate, WEATHER_AUTO_LOCATE);
    current->form[1] = weather_button(screen, MARGIN, 452, CONTENT_WIDTH, 84, weather_city_title, UI_PAGE_CITY_INPUT);
    current->form[2] = weather_button(screen, MARGIN, 556, CONTENT_WIDTH, 84, weather_history_title, UI_PAGE_CITY_HISTORY);
    current->form[3] = managed ? NULL : weather_button(screen, MARGIN, 660, CONTENT_WIDTH, 84, weather_import_config, WEATHER_IMPORT);
}

void weather_settings_layout(void)
{
    lv_area_t area;
    epd_ui_content_area(current->screen, &area);
    int width = area.x2 - area.x1 + 1;
    int gap = epd_ui_px(20);
    if (current->id == UI_PAGE_WEATHER_SETTINGS)
    {
        int small_h = ui_font_small()->line_height;
        int y = area.y1 + epd_ui_px(12);
        int label_height = small_h;
        {
            weather_config_t cfg;
            char status_buf[128];
            lv_point_t sz;
            weather_get_config(&cfg);
            bool configured = weather_config_valid(&cfg);
            EPD_FMT_weather_config_status(status_buf, sizeof(status_buf),
                     configured ? epd_get_str(weather_configured) : epd_get_str(weather_not_configured),
                     cfg.city[0] ? cfg.city : epd_get_str(weather_not_set));
            memset(&cfg, 0, sizeof(cfg));
            lv_text_get_size(&sz, status_buf, ui_font_small(), 0, 0, width, LV_TEXT_FLAG_NONE);
            if (sz.y > label_height) label_height = sz.y;
        }
        weather_label_layout(current->weather_config_label, area.x1, y, width, ui_font_small());
        lv_label_set_long_mode(current->weather_config_label, LV_LABEL_LONG_WRAP);
        lv_obj_set_height(current->weather_config_label, LV_SIZE_CONTENT);
        lv_obj_update_layout(current->weather_config_label);
        int actual_h = lv_obj_get_height(current->weather_config_label);
        if (actual_h > label_height) label_height = actual_h;
        y += label_height;
        if (current->form[4])
        {
            lv_point_t sz;
            lv_text_get_size(&sz, epd_get_str(weather_portal_path), ui_font_small(), 0, 0, width, LV_TEXT_FLAG_NONE);
            int hint_h = sz.y > small_h ? sz.y : small_h;
            y += epd_ui_px(8);
            weather_label_layout(current->form[4], area.x1, y, width, ui_font_small());
            lv_label_set_long_mode(current->form[4], LV_LABEL_LONG_WRAP);
            lv_obj_set_height(current->form[4], LV_SIZE_CONTENT);
            lv_obj_update_layout(current->form[4]);
            int actual_hint_h = lv_obj_get_height(current->form[4]);
            if (actual_hint_h > hint_h) hint_h = actual_hint_h;
            y += hint_h;
        }
        y += epd_ui_px(28);
        int btn_h = epd_ui_touch(84);
        for (unsigned i = 0; i < 4; ++i)
        {
            if (!current->form[i]) continue;
            weather_button_layout(current->form[i], area.x1, y, width, btn_h);
            lv_obj_set_style_radius(current->form[i], epd_ui_px(16), 0);
            lv_obj_set_style_border_color(current->form[i], lv_color_hex(0x666666), 0);
            lv_obj_set_style_border_width(current->form[i], 1, 0);
            y += btn_h + gap;
        }
    }
    else if (current->id == UI_PAGE_CITY_INPUT || current->id == UI_PAGE_CITY)
    {
        city_search_view_t *view = current->search_view;
        if (!view)
        {
            weather_label_layout(current->form[0], area.x1, (area.y1 + area.y2) / 2, width, ui_font_body());
            return;
        }
        const lv_font_t *body_font = ui_font_body();
        const lv_font_t *small_font = ui_font_small();
        int row_gap = epd_ui_px(12);
        int pad_h = epd_ui_px(16);
        int row_h = LV_MAX(epd_ui_touch(64), body_font->line_height + epd_ui_px(28));
        lv_point_t measured;
        lv_text_get_size(&measured, epd_get_str(weather_search), body_font, 0, 0, width, LV_TEXT_FLAG_NONE);
        int btn_w = LV_MAX(epd_ui_touch(112), measured.x + epd_ui_px(44));
        if (btn_w > width / 3) btn_w = width / 3;
        int input_w = LV_MAX(epd_ui_px(120), width - btn_w - row_gap);
        int y = area.y1;

        weather_box(current->city_input, area.x1, y, input_w, row_h);
        lv_obj_set_style_text_font(current->city_input, body_font, 0);
        int pad_v = LV_MAX(epd_ui_px(6), (row_h - body_font->line_height) / 2);
        lv_obj_set_style_pad_left(current->city_input, pad_h, 0);
        lv_obj_set_style_pad_right(current->city_input, pad_h, 0);
        lv_obj_set_style_pad_top(current->city_input, pad_v, 0);
        lv_obj_set_style_pad_bottom(current->city_input, pad_v, 0);
        lv_obj_set_style_radius(current->city_input, epd_ui_px(16), 0);

        weather_button_layout(current->form[2], area.x1 + input_w + row_gap, y, btn_w, row_h);
        lv_obj_set_style_radius(current->form[2], epd_ui_px(16), 0);

        int list_y = y + row_h + row_gap;
        int list_bottom = area.y2 + 1;
        if (current->city_keyboard)
        {
            epd_keyboard_refresh(current->city_keyboard);
            int kb_h = epd_keyboard_preferred_height(current->city_keyboard);
            int max_kb_h = LV_MAX(1, (area.y2 + 1) - (list_y + epd_ui_touch(80) + row_gap));
            if (kb_h > max_kb_h) kb_h = max_kb_h;
            int kb_y = area.y2 + 1 - kb_h;
            weather_box(current->city_keyboard, 0, kb_y, lv_obj_get_width(current->screen), kb_h);
            list_bottom = kb_y - row_gap;
        }

        int list_h = LV_MAX(1, list_bottom - list_y);
        weather_box(view->list, area.x1, list_y, width, list_h);

        int status_top = epd_ui_px(28);
        weather_label_layout(view->status, 0, status_top, width, small_font);
        lv_label_set_long_mode(view->status, LV_LABEL_LONG_WRAP);
        lv_obj_set_height(view->status, LV_MAX(small_font->line_height * 4, list_h - status_top - epd_ui_px(12)));

        int item_gap = epd_ui_px(8);
        int item_h = LV_MAX(epd_ui_touch(58), body_font->line_height + epd_ui_px(24));
        int item_pad = epd_ui_px(20);
        int name_w = (width - 2 * item_pad - row_gap) * 44 / 100;
        int sub_x = item_pad + name_w + row_gap;
        int sub_w = LV_MAX(epd_ui_px(40), width - item_pad - sub_x);
        for (unsigned i = 0; i < WEATHER_SEARCH_MAX; ++i)
        {
            weather_box(view->rows[i], 0, (int)i * (item_h + item_gap), width, item_h);
            lv_obj_set_style_radius(view->rows[i], epd_ui_px(14), 0);
            weather_label_layout(view->names[i], item_pad, (item_h - body_font->line_height) / 2, name_w, body_font);
            weather_label_layout(view->subtitles[i], sub_x, (item_h - small_font->line_height) / 2, sub_w, small_font);
            lv_obj_set_style_text_align(view->subtitles[i], LV_TEXT_ALIGN_RIGHT, 0);
        }
    }
}
