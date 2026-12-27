#include "reader_aloud.h"
#include "books_ui.h"
#include "reader_controls.h"
#include "reader_ai.h"
#include "reader_autoturn.h"
#include "document/document_view.h"
#include "../common/reader/reader.h"
#include "platform/epd_locale.h"
#include "platform/epd_memory.h"
#include "platform/epd_activity_work.h"
#include "platform/epd_speech.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define ALOUD_MAX_CONSECUTIVE_SKIPS 10u
#define ALOUD_START_RETRY_MS 1500u
#define ALOUD_TURN_EOF_MS 450u
#define ALOUD_TURN_TIMEOUT_MS 8000u
#define ALOUD_SEND_BUF_BYTES 2304u
#define ALOUD_DEFAULT_SAMPLES_PER_CHAR 3000u
#define ALOUD_TAIL_WAIT_PLAYING_MS 600u
#define ALOUD_TAIL_WAIT_FIRST_MS 120u
#define ALOUD_IDLE_FALLBACK_MS 1500u

typedef struct {
    uint32_t unit_id;
    size_t chars;
    bool flips_page;
    size_t chars_before_flip;
    bool page_flipped;
} aloud_unit_plan_t;

typedef enum {
    ALOUD_IDLE = 0,
    ALOUD_STARTING,
    ALOUD_SPEAKING,
    ALOUD_PAUSED,
    ALOUD_TURNING,
    ALOUD_STOPPING,
    ALOUD_ERROR
} aloud_phase_t;

static struct {
    aloud_phase_t phase;
    books_aloud_timer_t timer_mode;
    uint32_t timer_deadline_tick;
    bool timer_deadline_set;
    epd_speech_session_t session;
    epd_speech_snapshot_t snap;
    epd_speech_error_t last_error;
    char *text_buf;
    size_t text_len;
    size_t text_offset;
    size_t page_break_offset;
    char *send_buf;
    size_t send_len;
    size_t send_offset;
    bool input_finished;
    bool next_page_appended;
    bool next_page_eof;
    bool next_page_unreadable;
    uint32_t fed_unit;
    uint32_t cur_playing_unit;
    uint64_t unit_start_samples;
    uint32_t samples_per_char;
    unsigned seamless_turns_pending;
    uint32_t tail_wait_since;
    uint32_t idle_buffer_since;
    aloud_unit_plan_t units[4];
    bool restart_after_stop;
    bool stopping_to_idle;
    bool page_changed_while_paused;
    bool resume_after_rotation;
    bool rotation_waiting_settle;
    bool rotation_started;
    uint32_t rotation_suspend_tick;
    uint32_t rotation_reaped_tick;
    bool resume_after_nav;
    bool nav_waiting_settle;
    uint32_t nav_suspend_tick;
    uint32_t nav_reaped_tick;
    int turn_delta;
    bool turn_dispatched;
    bool turn_resume_paused;
    uint32_t turn_reaped_tick;
    uint32_t turn_hold_ms;
    unsigned consecutive_skips;
    uint32_t start_retry_since;
    uint32_t turn_started_tick;
    document_anchor_t bound_anchor;
    bool bound_has_anchor;
    unsigned bound_page;
    uint32_t bound_revision;
    char bound_identity[256];
    /* Floating mini control bar on current->screen */
    lv_obj_t *bar_screen;
    lv_obj_t *bar;
    lv_obj_t *btn_pause;
    lv_obj_t *lbl_status;
    lv_obj_t *btn_timer;
    lv_obj_t *btn_stop;
    int bar_sw, bar_sh;
    uint32_t ui_locale_rev;
    aloud_phase_t ui_phase;
    epd_speech_state_t ui_speech_state;
    epd_speech_error_t ui_error;
    books_aloud_timer_t ui_timer_mode;
    unsigned ui_timer_min;
    unsigned ui_page;
    uint32_t last_keepawake_tick;
    bool ui_dirty;
} aloud;

static bool is_ascii_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool is_fullwidth_space(const unsigned char *p, size_t rem)
{
    return rem >= 3u && p[0] == 0xE3u && p[1] == 0x80u && p[2] == 0x80u;
}

static bool line_ends_sentence(const char *s, size_t n)
{
    if (!n) return false;
    unsigned char last = (unsigned char)s[n - 1u];
    if (last == '.' || last == '!' || last == '?' || last == ':' ||
        last == ';' || last == '"' || last == '\'' || last == ')' || last == ']')
        return true;
    if (n >= 3u)
    {
        const unsigned char *p = (const unsigned char *)(s + n - 3u);
        /* 。(E3 80 82), 」(E3 80 8D), 』(E3 80 8F), 》(E3 80 8B) */
        if (p[0] == 0xE3u && p[1] == 0x80u &&
            (p[2] == 0x82u || p[2] == 0x8Du || p[2] == 0x8Fu || p[2] == 0x8Bu))
            return true;
        /* ”(E2 80 9D), ’(E2 80 99), …(E2 80 A6) */
        if (p[0] == 0xE2u && p[1] == 0x80u &&
            (p[2] == 0x9Du || p[2] == 0x99u || p[2] == 0xA6u))
            return true;
        /* ！(EF BC 81), ）(EF BC 89), ：(EF BC 9A), ；(EF BC 9B), ？(EF BC 9F) */
        if (p[0] == 0xEFu && p[1] == 0xBCu &&
            (p[2] == 0x81u || p[2] == 0x89u || p[2] == 0x9Au || p[2] == 0x9Bu || p[2] == 0x9Fu))
            return true;
    }
    return false;
}

static uint32_t utf8_decode_one(const unsigned char *p, size_t rem, size_t *step)
{
    if (!rem) { *step = 0; return 0; }
    unsigned char c = p[0];
    if (c < 0x80u) { *step = 1; return c; }
    if ((c & 0xE0u) == 0xC0u && rem >= 2u) {
        *step = 2;
        return ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
    }
    if ((c & 0xF0u) == 0xE0u && rem >= 3u) {
        *step = 3;
        return ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
    }
    if ((c & 0xF8u) == 0xF0u && rem >= 4u) {
        *step = 4;
        return ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
               ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
    }
    *step = 1;
    return 0;
}

static bool cp_is_speakable(uint32_t cp)
{
    if (cp == 0) return false;
    if (cp < 0x80u) return isalnum((int)cp) != 0;
    /* General punctuation, CJK symbols/punctuation, box drawing, geometric shapes, fullwidth punct */
    if ((cp >= 0x2000u && cp <= 0x206Fu) ||
        (cp >= 0x2500u && cp <= 0x25FFu) ||
        (cp >= 0x3000u && cp <= 0x303Fu) ||
        (cp >= 0xFE10u && cp <= 0xFE6Fu) ||
        (cp >= 0xFF00u && cp <= 0xFF0Fu) ||
        (cp >= 0xFF1Au && cp <= 0xFF20u) ||
        (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
        (cp >= 0xFF5Bu && cp <= 0xFF65u) ||
        cp == 0x00B7u || cp == 0x00A0u)
        return false;
    return true;
}

static bool span_has_speakable(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len)
    {
        size_t step = 0;
        uint32_t cp = utf8_decode_one((const unsigned char *)(s + i), len - i, &step);
        if (!step) break;
        if (cp_is_speakable(cp)) return true;
        i += step;
    }
    return false;
}

size_t books_aloud_clean_text(const char *src, char *dst, size_t dst_cap)
{
    if (!dst || !dst_cap) return 0;
    dst[0] = '\0';
    if (!src || !*src) return 0;
    size_t out = 0;
    size_t limit = dst_cap - 1u;
    const char *p = src;
    bool have_prev = false;

    while (*p && out < limit)
    {
        const char *line_start = p;
        while (*p && *p != '\n' && *p != '\r') ++p;
        const char *line_end = p;
        if (*p == '\r') ++p;
        if (*p == '\n') ++p;

        /* Trim leading ASCII spaces and U+3000 fullwidth spaces */
        while (line_start < line_end)
        {
            if (is_ascii_space((unsigned char)*line_start)) ++line_start;
            else if (is_fullwidth_space((const unsigned char *)line_start, (size_t)(line_end - line_start)))
                line_start += 3;
            else break;
        }
        /* Trim trailing ASCII spaces and U+3000 fullwidth spaces */
        while (line_end > line_start)
        {
            if (is_ascii_space((unsigned char)line_end[-1])) --line_end;
            else if (line_end - line_start >= 3 &&
                     is_fullwidth_space((const unsigned char *)(line_end - 3), 3u))
                line_end -= 3;
            else break;
        }

        size_t len = (size_t)(line_end - line_start);
        if (!len || !span_has_speakable(line_start, len))
            continue;

        if (have_prev && out > 0)
        {
            if (line_ends_sentence(dst, out))
            {
                if (out < limit) dst[out++] = '\n';
            }
            else if (out >= 2u && dst[out - 1u] == '-' &&
                     isalpha((unsigned char)dst[out - 2u]) &&
                     isalpha((unsigned char)line_start[0]))
            {
                /* English hyphenated line break: merge word cleanly */
                --out;
            }
            else if ((unsigned char)dst[out - 1u] < 0x80u &&
                     (unsigned char)line_start[0] < 0x80u)
            {
                /* Both ASCII/Latin: preserve word spacing across visual line wrap */
                if (out < limit) dst[out++] = ' ';
            }
            /* Otherwise CJK soft wrap: join directly with zero extra space */
        }

        size_t copy_len = len;
        if (copy_len > limit - out)
        {
            copy_len = limit - out;
            while (copy_len && (((unsigned char)line_start[copy_len] & 0xC0u) == 0x80u))
                --copy_len;
        }
        if (copy_len)
        {
            memcpy(dst + out, line_start, copy_len);
            out += copy_len;
            have_prev = true;
        }
    }

    dst[out] = '\0';
    if (!span_has_speakable(dst, out))
    {
        dst[0] = '\0';
        return 0;
    }
    return out;
}

static bool timer_expired(void)
{
    if (!aloud.timer_deadline_set ||
        aloud.timer_mode == ALOUD_TIMER_OFF ||
        aloud.timer_mode == ALOUD_TIMER_PAGE)
        return false;
    return (int32_t)(lv_tick_get() - aloud.timer_deadline_tick) >= 0;
}

static unsigned timer_remaining_minutes(void)
{
    if (!aloud.timer_deadline_set) return 0;
    int32_t rem = (int32_t)(aloud.timer_deadline_tick - lv_tick_get());
    if (rem <= 0) return 0;
    return (unsigned)((rem + 59999) / 60000);
}

static void timer_arm(books_aloud_timer_t mode)
{
    aloud.timer_mode = mode;
    uint32_t mins = mode == ALOUD_TIMER_15M ? 15u :
                    mode == ALOUD_TIMER_30M ? 30u :
                    mode == ALOUD_TIMER_60M ? 60u : 0u;
    if (mins)
    {
        aloud.timer_deadline_tick = lv_tick_get() + mins * 60000u;
        aloud.timer_deadline_set = true;
    }
    else
    {
        aloud.timer_deadline_tick = 0;
        aloud.timer_deadline_set = false;
    }
    aloud.ui_dirty = true;
}

static void bar_clicked(lv_event_t *event)
{
    if (storage_changing() || !current || !current->foreground ||
        pending_page != NAV_IDLE)
        return;
    pending_page = (int)(intptr_t)lv_event_get_user_data(event);
    if (books_service) epd_service_ui_request(books_service, 0);
}

static void bar_destroy(void)
{
    if (aloud.bar)
    {
        lv_obj_delete(aloud.bar);
        aloud.bar = NULL;
    }
    aloud.bar_screen = NULL;
    aloud.btn_pause = NULL;
    aloud.lbl_status = NULL;
    aloud.btn_timer = NULL;
    aloud.btn_stop = NULL;
    aloud.bar_sw = aloud.bar_sh = 0;
}

static void bar_ensure(void)
{
    if (!current || current->id != UI_PAGE_READER || !current->screen)
        return;
    int sw = (int)lv_obj_get_width(current->screen);
    int sh = (int)lv_obj_get_height(current->screen);
    if (sw <= 0 || sh <= 0) return;

    if (aloud.bar && (aloud.bar_screen != current->screen || aloud.bar_sw != sw || aloud.bar_sh != sh))
        bar_destroy();

    if (!aloud.bar)
    {
        bool wide = sw > sh;
        int bw = wide ? 620 : LV_MIN(620, sw - 48);
        int bh = wide ? 68 : 76;
        int bx = (sw - bw) / 2;
        int by = sh - (wide ? 108 : 122);
        lv_obj_t *bar = panel_create(current->screen, bx, by, bw, bh);
        if (!bar) return;
        lv_obj_set_style_bg_color(bar, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 2, 0);
        lv_obj_set_style_border_color(bar, lv_color_black(), 0);
        lv_obj_set_style_radius(bar, bh / 2, 0);
        lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);

        int pad = 10;
        int btn_h = bh - 16;
        int btn_y = (bh - btn_h) / 2;
        int pause_w = 112;
        int stop_w = btn_h;
        int timer_w = 112;
        int stop_x = bw - pad - stop_w;
        int timer_x = stop_x - 8 - timer_w;
        int status_x = pad + pause_w + 12;
        int status_w = LV_MAX(40, timer_x - status_x - 10);

        lv_obj_t *bp = epd_app_button(bar, pad, btn_y, pause_w, btn_h, BR(aloud_pause),
                                      bar_clicked, (void *)(intptr_t)READER_ALOUD_PAUSE);
        lv_obj_set_style_radius(bp, btn_h / 2, 0);
        lv_obj_set_style_bg_color(bp, lv_color_black(), 0);
        lv_obj_set_style_border_width(bp, 0, 0);
        lv_obj_t *bp_lbl = lv_obj_get_child(bp, 0);
        if (bp_lbl)
        {
            lv_obj_set_style_text_font(bp_lbl, ui_font_small(), 0);
            lv_obj_set_style_text_color(bp_lbl, lv_color_white(), 0);
        }

        const lv_font_t *sf = ui_font_small();
        lv_obj_t *st = label_create(bar, "", status_x, (bh - (int)sf->line_height) / 2, status_w, sf);
        lv_label_set_long_mode(st, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(st, lv_color_black(), 0);

        lv_obj_t *bt = epd_app_button(bar, timer_x, btn_y, timer_w, btn_h, BR(aloud_timer),
                                      bar_clicked, (void *)(intptr_t)READER_ALOUD_TIMER);
        lv_obj_set_style_radius(bt, btn_h / 2, 0);
        lv_obj_set_style_bg_color(bt, lv_color_white(), 0);
        lv_obj_set_style_border_width(bt, 1, 0);
        lv_obj_set_style_border_color(bt, lv_color_hex(0x555555), 0);
        lv_obj_t *bt_lbl = lv_obj_get_child(bt, 0);
        if (bt_lbl)
        {
            lv_obj_set_style_text_font(bt_lbl, ui_font_caption(), 0);
            lv_obj_set_style_text_color(bt_lbl, lv_color_black(), 0);
        }

        lv_obj_t *bs = epd_app_button(bar, stop_x, btn_y, stop_w, btn_h, NULL,
                                      bar_clicked, (void *)(intptr_t)READER_ALOUD_STOP);
        lv_obj_set_style_radius(bs, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(bs, lv_color_white(), 0);
        lv_obj_set_style_border_width(bs, 1, 0);
        lv_obj_set_style_border_color(bs, lv_color_hex(0x555555), 0);
        lv_obj_t *bs_ico = icon_create(bs, book_icon_source(BOOK_ICON_CLOSE), 0, 0);
        if (bs_ico) lv_obj_center(bs_ico);

        aloud.bar = bar;
        aloud.bar_screen = current->screen;
        aloud.btn_pause = bp;
        aloud.lbl_status = st;
        aloud.btn_timer = bt;
        aloud.btn_stop = bs;
        aloud.bar_sw = sw;
        aloud.bar_sh = sh;
        aloud.ui_dirty = true;
    }
}

static const char *aloud_error_text(epd_speech_error_t err)
{
    switch (err)
    {
    case EPD_SPEECH_NOT_CONFIGURED: return BR(ai_speech_setup);
    case EPD_SPEECH_BUSY: return BR(ai_speech_busy);
    case EPD_SPEECH_AUTH: return BR(ai_err_auth);
    case EPD_SPEECH_QUOTA: return BR(ai_speech_quota);
    case EPD_SPEECH_NO_NETWORK:
    case EPD_SPEECH_CONNECT: return BR(ai_err_network);
    case EPD_SPEECH_TLS: return BR(ai_err_tls);
    case EPD_SPEECH_NO_MEMORY: return BR(ai_err_memory);
    case EPD_SPEECH_TEXT_TOO_LONG: return BR(ai_speech_full);
    case EPD_SPEECH_TIMEOUT:
    case EPD_SPEECH_OUTPUT_TIMEOUT: return BR(ai_err_timeout);
    default: return BR(ai_speech_failed);
    }
}

static void bar_sync(void)
{
    bool show_bar = aloud.phase != ALOUD_IDLE &&
                    current && current->foreground && current->id == UI_PAGE_READER &&
                    !current->reader_panel && !current->popup && !epd_reader_note_visible() &&
                    !current->reader_rotating;
    if (!show_bar)
    {
        if (aloud.bar) object_visible(aloud.bar, false);
        return;
    }
    bar_ensure();
    if (!aloud.bar) return;
    object_visible(aloud.bar, true);
    lv_obj_move_foreground(aloud.bar);

    uint32_t loc = epd_locale_revision();
    unsigned rem_min = timer_remaining_minutes();
    unsigned page = ui_reader_view()->page;
    bool changed = aloud.ui_dirty || aloud.ui_locale_rev != loc ||
                   aloud.ui_phase != aloud.phase ||
                   aloud.ui_speech_state != aloud.snap.state ||
                   aloud.ui_error != aloud.last_error ||
                   aloud.ui_timer_mode != aloud.timer_mode ||
                   aloud.ui_timer_min != rem_min ||
                   aloud.ui_page != page;
    if (!changed) return;

    const char *pause_txt = aloud.phase == ALOUD_ERROR ? BR(retry) :
                            aloud.phase == ALOUD_PAUSED ? BR(aloud_resume) :
                            BR(aloud_pause);
    if (aloud.btn_pause) text_update(lv_obj_get_child(aloud.btn_pause, 0), pause_txt);

    char status[128];
    if (aloud.phase == ALOUD_ERROR)
    {
        snprintf(status, sizeof(status), "%s", aloud_error_text(aloud.last_error));
    }
    else if (aloud.phase == ALOUD_PAUSED)
    {
        snprintf(status, sizeof(status), "%s", BR(aloud_paused));
    }
    else if (aloud.phase == ALOUD_TURNING)
    {
        snprintf(status, sizeof(status), "%s",
                 aloud.consecutive_skips ? BR(aloud_skipping) : BR(aloud_turning));
    }
    else if (aloud.phase == ALOUD_STARTING || aloud.phase == ALOUD_STOPPING ||
             aloud.snap.state == EPD_SPEECH_PREPARING || aloud.snap.state == EPD_SPEECH_BUFFERING)
    {
        snprintf(status, sizeof(status), "%s", BR(aloud_buffering));
    }
    else if (page)
    {
        snprintf(status, sizeof(status), "%s · %s %u", BR(aloud_playing), BR(page), page);
    }
    else
    {
        snprintf(status, sizeof(status), "%s", BR(aloud_playing));
    }
    if (aloud.lbl_status) text_update(aloud.lbl_status, status);

    char timer_txt[32];
    bool en = !strcmp(epd_locale_get(), "en_us");
    if (aloud.timer_mode == ALOUD_TIMER_OFF)
        snprintf(timer_txt, sizeof(timer_txt), "%s", BR(aloud_timer));
    else if (aloud.timer_mode == ALOUD_TIMER_PAGE)
        snprintf(timer_txt, sizeof(timer_txt), "%s", BR(aloud_timer_page));
    else
        snprintf(timer_txt, sizeof(timer_txt), en ? "%um" : "%u分", rem_min ? rem_min : 1u);
    if (aloud.btn_timer)
    {
        bool active_timer = aloud.timer_mode != ALOUD_TIMER_OFF;
        lv_obj_set_style_border_width(aloud.btn_timer, active_timer ? 2 : 1, 0);
        lv_obj_set_style_border_color(aloud.btn_timer,
            active_timer ? lv_color_black() : lv_color_hex(0x555555), 0);
        text_update(lv_obj_get_child(aloud.btn_timer, 0), timer_txt);
    }

    aloud.ui_locale_rev = loc;
    aloud.ui_phase = aloud.phase;
    aloud.ui_speech_state = aloud.snap.state;
    aloud.ui_error = aloud.last_error;
    aloud.ui_timer_mode = aloud.timer_mode;
    aloud.ui_timer_min = rem_min;
    aloud.ui_page = page;
    aloud.ui_dirty = false;
}

static void reset_stream_state(void)
{
    aloud.text_len = aloud.text_offset = 0;
    aloud.page_break_offset = SIZE_MAX;
    aloud.send_len = aloud.send_offset = 0;
    aloud.input_finished = false;
    aloud.next_page_appended = false;
    aloud.next_page_eof = false;
    aloud.next_page_unreadable = false;
    aloud.fed_unit = 0;
    aloud.cur_playing_unit = 0;
    aloud.unit_start_samples = 0;
    aloud.seamless_turns_pending = 0;
    aloud.tail_wait_since = 0;
    aloud.idle_buffer_since = 0;
    memset(aloud.units, 0, sizeof(aloud.units));
    if (!aloud.samples_per_char) aloud.samples_per_char = ALOUD_DEFAULT_SAMPLES_PER_CHAR;
}

static void release_buffer(void)
{
    epd_app_free(aloud.text_buf);
    aloud.text_buf = NULL;
    epd_app_free(aloud.send_buf);
    aloud.send_buf = NULL;
    reset_stream_state();
}

static void go_idle(void)
{
    aloud.phase = ALOUD_IDLE;
    aloud.session = 0;
    memset(&aloud.snap, 0, sizeof(aloud.snap));
    aloud.last_error = EPD_SPEECH_OK;
    aloud.restart_after_stop = false;
    aloud.stopping_to_idle = false;
    aloud.page_changed_while_paused = false;
    aloud.consecutive_skips = 0;
    aloud.turn_delta = 0;
    aloud.turn_dispatched = false;
    aloud.turn_resume_paused = false;
    aloud.turn_reaped_tick = 0;
    aloud.turn_hold_ms = 0;
    if (!aloud.resume_after_rotation && !aloud.resume_after_nav)
    {
        aloud.timer_mode = ALOUD_TIMER_OFF;
        aloud.timer_deadline_set = false;
    }
    release_buffer();
    ui_reader_aloud_prefetch(false);
    ui_reader_aloud_active(aloud.resume_after_rotation || aloud.resume_after_nav);
    bar_destroy();
}

static bool snapshot_position(document_anchor_t *anchor, bool *has_anchor, unsigned *page, uint32_t *rev)
{
    const ui_reader_view_t *v = ui_reader_view();
    if (!v || !v->ready || v->error[0]) return false;
    memset(anchor, 0, sizeof(*anchor));
    *has_anchor = document_view_active() && epd_reader_position(anchor);
    *page = v->page;
    *rev = v->revision;
    return true;
}

static bool position_changed_since_bound(void)
{
    document_anchor_t cur_anchor;
    bool cur_has = false;
    unsigned cur_page = 0;
    uint32_t cur_rev = 0;
    if (!snapshot_position(&cur_anchor, &cur_has, &cur_page, &cur_rev)) return false;
    if (aloud.bound_has_anchor && cur_has)
        return memcmp(&cur_anchor, &aloud.bound_anchor, sizeof(cur_anchor)) != 0;
    return cur_page != aloud.bound_page || cur_rev != aloud.bound_revision;
}

static bool unit_closer(uint32_t c)
{
    return c == '"' || c == '\'' || c == ')' || c == ']' || c == '}' ||
           c == 0x2019u || c == 0x201Du || c == 0x3009u || c == 0x300Bu ||
           c == 0x300Du || c == 0x300Fu || c == 0xFF09u || c == 0x3011u;
}

static bool unit_punct(uint32_t c)
{
    return c == '.' || c == '!' || c == '?' || c == 0x3002u || c == 0xFF01u || c == 0xFF1Fu;
}

static bool unit_ws(uint32_t c)
{
    return (c >= 0x09u && c <= 0x0Du) || c == 0x20u || c == 0x85u || c == 0xA0u ||
           c == 0x1680u || (c >= 0x2000u && c <= 0x200Au) || c == 0x2028u ||
           c == 0x2029u || c == 0x202Fu || c == 0x205Fu || c == 0x3000u;
}

static bool unit_first_break(const char *text, size_t bytes, size_t at, uint32_t c, size_t chars)
{
    if (c == 0xFF1Au || c == 0xFF1Bu || c == ';') return chars >= 16u;
    if (c == 0xFF0Cu) return chars >= 36u;
    if (c == ',' && chars >= 36u)
    {
        bool prev_digit = at > 0 && text[at - 1u] >= '0' && text[at - 1u] <= '9';
        bool next_digit = at + 1u < bytes && text[at + 1u] >= '0' && text[at + 1u] <= '9';
        if (prev_digit && next_digit) return false;
        return true;
    }
    return false;
}

static size_t utf8_char_count(const char *s, size_t len)
{
    size_t i = 0, count = 0;
    while (i < len)
    {
        size_t step = 0;
        (void)utf8_decode_one((const unsigned char *)(s + i), len - i, &step);
        if (!step) break;
        i += step;
        ++count;
    }
    return count;
}

/* Deterministic unit slicer aligned with speech_text_unit_ex().
 * Assumes leading whitespace has already been skipped. Returns byte length
 * of one TTS unit, or 0 if only an incomplete sentence fragment remains and
 * force_flush is false. */
static size_t aloud_next_unit_len(const char *text, size_t bytes, bool first_unit, bool force_flush)
{
    if (!text || !bytes) return 0;
    const size_t min_merge = first_unit ? 16u : 80u;
    const size_t soft_cap = first_unit ? 80u : 160u;
    const size_t hard_cap = 512u;
    size_t at = 0, chars = 0, boundary = 0;
    bool pending = false, pending_cjk = false;

    while (at < bytes)
    {
        size_t step = 0;
        uint32_t c = utf8_decode_one((const unsigned char *)(text + at), bytes - at, &step);
        if (!step) break;
        if (pending && !unit_closer(c) && !unit_punct(c))
        {
            boundary = at;
            if (chars >= min_merge) return boundary;
            pending = false;
            pending_cjk = false;
        }
        ++chars;
        if (chars > hard_cap)
            return boundary ? boundary : at;
        bool cjk_stop = (c == 0x3002u || c == 0xFF01u || c == 0xFF1Fu);
        bool stop = cjk_stop || c == '!' || c == '?';
        if (c == '.')
        {
            size_t look = at + step;
            while (look < bytes)
            {
                size_t w = 0;
                uint32_t nxt = utf8_decode_one((const unsigned char *)(text + look), bytes - look, &w);
                if (!w || !unit_closer(nxt)) break;
                look += w;
            }
            bool next_space = look < bytes && (text[look] == ' ' || text[look] == '\n' || text[look] == '\r');
            bool last = (look == bytes) && force_flush;
            stop = next_space || last;
        }
        bool confirm = (c == '\n') || (first_unit && unit_first_break(text, bytes, at, c, chars));
        at += step;
        if (confirm)
        {
            boundary = at;
            pending = false;
            pending_cjk = false;
            if (chars >= min_merge) return boundary;
        }
        else if (stop)
        {
            pending = true;
            pending_cjk = cjk_stop;
        }
        if (pending && unit_closer(c)) continue;
        if (chars >= soft_cap && boundary) return boundary;
    }
    if (force_flush) return bytes;
    if (boundary) return boundary;
    if (pending && pending_cjk) return bytes;
    return 0;
}

static void begin_turn_next(bool skipping);

static void dispatch_seamless_turn(aloud_unit_plan_t *plan)
{
    if (!plan || plan->page_flipped) return;
    plan->page_flipped = true;
    if (aloud.timer_mode == ALOUD_TIMER_PAGE)
    {
        books_aloud_stop();
        epd_app_toast(BR(aloud_done_page), 2200);
        return;
    }
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    rt_kprintf("books_aloud seamless_turn unit=%lu chars_before=%u\n",
               (unsigned long)plan->unit_id, (unsigned)plan->chars_before_flip);
#endif
    aloud.seamless_turns_pending++;
    ui_reader_aloud_prefetch(false);
    ui_reader_turn(+1);
    aloud.ui_dirty = true;
    if (books_service) epd_service_ui_request(books_service, 40);
}

static void sync_speech_progress(void)
{
    if (!books_service || !aloud.session || aloud.phase != ALOUD_SPEAKING) return;
    epd_speech_snapshot_t snap;
    if (epd_speech_snapshot(books_service, aloud.session, &snap) != EPD_SPEECH_OK)
        return;
    if (snap.state != aloud.snap.state) aloud.ui_dirty = true;
    aloud.snap = snap;

    if (snap.unit > aloud.cur_playing_unit)
    {
        if (aloud.cur_playing_unit > 0)
        {
            aloud_unit_plan_t *prev = &aloud.units[aloud.cur_playing_unit & 3u];
            if (prev->unit_id == aloud.cur_playing_unit)
            {
                if (prev->chars >= 12u && snap.submitted_samples > aloud.unit_start_samples)
                {
                    uint64_t rate = (snap.submitted_samples - aloud.unit_start_samples) / prev->chars;
                    if (rate < 1200u) rate = 1200u;
                    if (rate > 9000u) rate = 9000u;
                    aloud.samples_per_char = (uint32_t)((aloud.samples_per_char + rate) / 2u);
                }
                if (prev->flips_page && !prev->page_flipped)
                {
                    dispatch_seamless_turn(prev);
                    if (aloud.phase != ALOUD_SPEAKING) return;
                }
            }
        }
        aloud.cur_playing_unit = snap.unit;
        aloud.unit_start_samples = snap.submitted_samples;
        aloud.idle_buffer_since = 0;
    }

    if (aloud.cur_playing_unit > 0)
    {
        aloud_unit_plan_t *cur = &aloud.units[aloud.cur_playing_unit & 3u];
        if (cur->unit_id == aloud.cur_playing_unit && cur->flips_page && !cur->page_flipped)
        {
            if (cur->chars_before_flip == 0)
            {
                dispatch_seamless_turn(cur);
            }
            else
            {
                uint64_t played = snap.submitted_samples >= aloud.unit_start_samples ?
                    (snap.submitted_samples - aloud.unit_start_samples) : 0u;
                uint64_t target = (uint64_t)cur->chars_before_flip * (uint64_t)aloud.samples_per_char;
                if (played >= target)
                    dispatch_seamless_turn(cur);
            }
        }
    }
}

static void try_prefetch_next_page(void)
{
    if (aloud.phase != ALOUD_SPEAKING || !aloud.text_buf || aloud.seamless_turns_pending > 0)
        return;
    if (!document_view_active()) return;

    if (aloud.next_page_appended)
        return;
    if (aloud.timer_mode == ALOUD_TIMER_PAGE || aloud.page_break_offset != SIZE_MAX)
        return;

    epd_reader_next_page_t info;
    if (!epd_reader_next_page_text(NULL, 0, &info) || !info.ready)
        return;

    if (info.eof)
    {
        aloud.next_page_eof = true;
        aloud.next_page_appended = true;
        return;
    }
    if (info.full_picture)
    {
        aloud.next_page_unreadable = true;
        aloud.next_page_appended = true;
        return;
    }

    char *raw = epd_app_alloc(4096u, EPD_APP_PSRAM);
    char *cleaned = raw ? epd_app_alloc(4096u, EPD_APP_PSRAM) : NULL;
    if (!raw || !cleaned)
    {
        epd_app_free(cleaned);
        epd_app_free(raw);
        return;
    }
    bool ok = epd_reader_next_page_text(raw, 4096u, &info) && info.ready && !info.eof && !info.full_picture;
    size_t clen = ok ? books_aloud_clean_text(raw, cleaned, 4096u) : 0;
    epd_app_free(raw);
    if (!ok)
    {
        epd_app_free(cleaned);
        return;
    }
    if (clen == 0)
    {
        aloud.next_page_unreadable = true;
        aloud.next_page_appended = true;
        epd_app_free(cleaned);
        return;
    }

    if (aloud.text_offset > 0)
    {
        size_t rem = aloud.text_len - aloud.text_offset;
        if (rem) memmove(aloud.text_buf, aloud.text_buf + aloud.text_offset, rem);
        aloud.text_len = rem;
        aloud.text_offset = 0;
    }
    if (aloud.text_len + 2u + clen + 1u > EPD_SPEECH_TEXT_BYTES)
    {
        epd_app_free(cleaned);
        return;
    }

    if (aloud.text_len > 0)
    {
        if (line_ends_sentence(aloud.text_buf, aloud.text_len))
        {
            aloud.text_buf[aloud.text_len++] = '\n';
        }
        else if (aloud.text_len >= 2u && aloud.text_buf[aloud.text_len - 1u] == '-' &&
                 isalpha((unsigned char)aloud.text_buf[aloud.text_len - 2u]) &&
                 isalpha((unsigned char)cleaned[0]))
        {
            --aloud.text_len;
        }
        else if ((unsigned char)aloud.text_buf[aloud.text_len - 1u] < 0x80u &&
                 (unsigned char)cleaned[0] < 0x80u)
        {
            aloud.text_buf[aloud.text_len++] = ' ';
        }
    }
    aloud.page_break_offset = aloud.text_len;
    memcpy(aloud.text_buf + aloud.text_len, cleaned, clen);
    aloud.text_len += clen;
    aloud.text_buf[aloud.text_len] = '\0';
    aloud.next_page_appended = true;
    aloud.tail_wait_since = 0;
    aloud.idle_buffer_since = 0;
    epd_app_free(cleaned);
}

static bool flush_send_buf(void)
{
    if (!books_service || !aloud.session || !aloud.send_buf) return true;
    while (aloud.send_offset < aloud.send_len)
    {
        int n = epd_speech_append(books_service, aloud.session,
                                  aloud.send_buf + aloud.send_offset,
                                  aloud.send_len - aloud.send_offset);
        if (n > 0)
        {
            aloud.send_offset += (size_t)n;
        }
        else if (n == 0)
        {
            return false;
        }
        else
        {
            epd_speech_error_t err = (epd_speech_error_t)(-n);
            if (aloud.last_error == EPD_SPEECH_OK) aloud.last_error = err;
            (void)epd_speech_stop(books_service, aloud.session);
            return false;
        }
    }
    aloud.send_len = aloud.send_offset = 0;
    return true;
}

static void feed_session(void)
{
    if (!books_service || !aloud.session || !aloud.text_buf || !aloud.send_buf) return;
    if (aloud.input_finished || aloud.phase != ALOUD_SPEAKING) return;

    if (!flush_send_buf()) return;

    /* Strict 1-unit-ahead invariant: only feed unit K+1 once unit K has
     * started playing (or K==0 at startup), guaranteeing s->text in
     * speech_core is empty so unit K+1 maps 1:1 to snap.unit == K+1. */
    if (aloud.fed_unit > aloud.cur_playing_unit) return;

    /* Skip leading whitespace without losing page_break_offset */
    while (aloud.text_offset < aloud.text_len)
    {
        size_t step = 0;
        uint32_t c = utf8_decode_one((const unsigned char *)(aloud.text_buf + aloud.text_offset),
                                     aloud.text_len - aloud.text_offset, &step);
        if (!step || !unit_ws(c)) break;
        aloud.text_offset += step;
        if (aloud.page_break_offset != SIZE_MAX && aloud.page_break_offset < aloud.text_offset)
            aloud.page_break_offset = aloud.text_offset;
    }

    if (aloud.text_offset < aloud.text_len)
    {
        size_t rem = aloud.text_len - aloud.text_offset;
        bool first = (aloud.fed_unit == 0);
        bool can_wait_next = (aloud.page_break_offset == SIZE_MAX) &&
                             !aloud.next_page_appended && !aloud.next_page_eof &&
                             !aloud.next_page_unreadable &&
                             aloud.timer_mode != ALOUD_TIMER_PAGE &&
                             aloud.seamless_turns_pending == 0 &&
                             document_view_active();

        size_t ulen = aloud_next_unit_len(aloud.text_buf + aloud.text_offset, rem, first, false);
        if (ulen == 0)
        {
            if (can_wait_next)
            {
                if (!aloud.tail_wait_since) aloud.tail_wait_since = lv_tick_get();
                uint32_t wait_limit = first ? ALOUD_TAIL_WAIT_FIRST_MS : ALOUD_TAIL_WAIT_PLAYING_MS;
                if (lv_tick_elaps(aloud.tail_wait_since) < wait_limit)
                {
                    if (books_service) epd_service_ui_request(books_service, 50);
                    return;
                }
            }
            ulen = aloud_next_unit_len(aloud.text_buf + aloud.text_offset, rem, first, true);
        }
        if (ulen == 0) return;

        aloud.tail_wait_since = 0;
        aloud.idle_buffer_since = 0;
        if (ulen > ALOUD_SEND_BUF_BYTES - 2u)
        {
            ulen = ALOUD_SEND_BUF_BYTES - 2u;
            while (ulen && (((unsigned char)aloud.text_buf[aloud.text_offset + ulen] & 0xC0u) == 0x80u))
                --ulen;
        }
        if (ulen == 0) return;

        bool flips = false;
        size_t chars_before = 0;
        if (aloud.page_break_offset != SIZE_MAX &&
            aloud.page_break_offset < aloud.text_offset + ulen)
        {
            flips = true;
            if (aloud.page_break_offset > aloud.text_offset)
                chars_before = utf8_char_count(aloud.text_buf + aloud.text_offset,
                                               aloud.page_break_offset - aloud.text_offset);
            aloud.page_break_offset = SIZE_MAX;
        }

        memcpy(aloud.send_buf, aloud.text_buf + aloud.text_offset, ulen);
        size_t slen = ulen;
        if (aloud.send_buf[slen - 1u] != '\n')
            aloud.send_buf[slen++] = '\n';
        aloud.send_len = slen;
        aloud.send_offset = 0;

        uint32_t uid = aloud.fed_unit + 1u;
        aloud_unit_plan_t *plan = &aloud.units[uid & 3u];
        plan->unit_id = uid;
        plan->chars = utf8_char_count(aloud.text_buf + aloud.text_offset, ulen);
        plan->flips_page = flips;
        plan->chars_before_flip = chars_before;
        plan->page_flipped = false;

        aloud.text_offset += ulen;
        aloud.fed_unit = uid;
        (void)flush_send_buf();
        return;
    }

    /* No more buffered text to feed */
    if (aloud.timer_mode == ALOUD_TIMER_PAGE || aloud.next_page_eof || !document_view_active())
    {
        epd_speech_error_t err = epd_speech_finish(books_service, aloud.session);
        if (err == EPD_SPEECH_OK)
        {
            aloud.input_finished = true;
        }
        else
        {
            if (aloud.last_error == EPD_SPEECH_OK) aloud.last_error = err;
            (void)epd_speech_stop(books_service, aloud.session);
        }
        return;
    }

    /* If speech drained into BUFFERING while waiting for a next page that
     * couldn't prefetch (pure image / blank page / slow cross-chapter),
     * gracefully fall back to foreground turn_next. */
    if (aloud.fed_unit > 0 && aloud.cur_playing_unit == aloud.fed_unit &&
        aloud.snap.state == EPD_SPEECH_BUFFERING)
    {
        if (!aloud.idle_buffer_since) aloud.idle_buffer_since = lv_tick_get();
        if (aloud.next_page_unreadable || lv_tick_elaps(aloud.idle_buffer_since) >= ALOUD_IDLE_FALLBACK_MS)
        {
            begin_turn_next(false);
        }
        else if (books_service)
        {
            epd_service_ui_request(books_service, 60);
        }
    }
}

static bool aloud_mem_settled(uint32_t *reaped_tick, uint32_t started_tick, uint32_t hold_ms)
{
    /* Wait up to 4.5 s so speech teardown and audio_server speaker close fully
     * release internal SRAM before dispatching heavy cross-chapter/TOC/rotation work. */
    if (lv_tick_elaps(started_tick) >= 4500u)
        return true;
    if (aloud.session)
    {
        *reaped_tick = 0;
        return false;
    }
    epd_speech_capability_t cap;
    if (epd_speech_capability(EPD_SPEECH_TTS, &cap) == EPD_SPEECH_OK && cap.busy)
    {
        *reaped_tick = 0;
        return false;
    }
    /* Ensure both PSRAM (96 KiB) and internal SRAM (16 KiB) are uncommitted
     * after audio_server (~36 KiB SRAM) and speech teardown finish. Reader
     * view_activity (4 KiB) + cross-chapter document_convert (8.2 KiB) need
     * >12.2 KiB SRAM concurrently; checking 16 KiB guarantees audio_server
     * has finished releasing its speaker SRAM before navigation/rotation runs. */
    epd_activity_capacity_t mem = {0};
    int cres = epd_activity_work_capacity(EPD_RESOURCE_INTERACTIVE, 0,
                                          96u * 1024u, 16u * 1024u, &mem);
    if (cres == EPD_RESOURCE_BUSY || (cres == EPD_RESOURCE_OK && !mem.ready))
    {
        *reaped_tick = 0;
        return false;
    }
    if (hold_ms)
    {
        if (!*reaped_tick)
        {
            *reaped_tick = lv_tick_get();
            if (!*reaped_tick) *reaped_tick = 1u;
            return false;
        }
        if (lv_tick_elaps(*reaped_tick) < hold_ms)
            return false;
    }
    return true;
}

static void begin_turn_next(bool skipping)
{
    const ui_reader_view_t *v = ui_reader_view();
    if (!v || !v->ready || v->error[0])
    {
        go_idle();
        return;
    }
    if (v->pages && v->page && v->page >= v->pages)
    {
        go_idle();
        epd_app_toast(BR(aloud_end_of_book), 2200);
        return;
    }
    snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                      &aloud.bound_page, &aloud.bound_revision);
    if (skipping) ++aloud.consecutive_skips;
    aloud.phase = ALOUD_TURNING;
    aloud.turn_delta = +1;
    aloud.turn_dispatched = false;
    aloud.turn_resume_paused = false;
    aloud.turn_started_tick = lv_tick_get();
    aloud.turn_reaped_tick = 0;
    aloud.turn_hold_ms = skipping ? 0u : 40u;
    aloud.seamless_turns_pending = 0;
    aloud.page_break_offset = SIZE_MAX;
    aloud.ui_dirty = true;
    if (books_service && aloud.session)
    {
        if (epd_speech_stop(books_service, aloud.session) != EPD_SPEECH_OK)
            aloud.session = 0;
    }
    if (!aloud.session &&
        aloud_mem_settled(&aloud.turn_reaped_tick, aloud.turn_started_tick, aloud.turn_hold_ms))
    {
        aloud.turn_dispatched = true;
        aloud.turn_started_tick = lv_tick_get();
        ui_reader_turn(aloud.turn_delta);
        aloud.turn_delta = 0;
    }
    if (books_service) epd_service_ui_request(books_service, 40);
}

static void begin_current_page(void)
{
    if (!books_service || !reader_session || !current || current->id != UI_PAGE_READER)
    {
        go_idle();
        return;
    }
    const ui_reader_view_t *v = ui_reader_view();
    if (!v || !v->ready || v->error[0] || ui_reader_waiting())
    {
        aloud.phase = ALOUD_STARTING;
        aloud.ui_dirty = true;
        epd_service_ui_request(books_service, 60);
        return;
    }

    snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                      &aloud.bound_page, &aloud.bound_revision);
    const char *ident = ui_reader_identity();
    snprintf(aloud.bound_identity, sizeof(aloud.bound_identity), "%s", ident ? ident : "");

    if (!aloud.text_buf)
    {
        aloud.text_buf = epd_app_alloc(EPD_SPEECH_TEXT_BYTES, EPD_APP_PSRAM);
        if (!aloud.text_buf)
        {
            aloud.phase = ALOUD_ERROR;
            aloud.last_error = EPD_SPEECH_NO_MEMORY;
            aloud.ui_dirty = true;
            return;
        }
    }
    if (!aloud.send_buf)
    {
        aloud.send_buf = epd_app_alloc(ALOUD_SEND_BUF_BYTES, EPD_APP_PSRAM);
        if (!aloud.send_buf)
        {
            aloud.phase = ALOUD_ERROR;
            aloud.last_error = EPD_SPEECH_NO_MEMORY;
            aloud.ui_dirty = true;
            return;
        }
    }

    size_t clean_len = 0;
    bool full_pic = document_view_active() && epd_reader_full_picture();
    if (!full_pic)
    {
        char *raw = epd_app_alloc(EPD_SPEECH_TEXT_BYTES, EPD_APP_PSRAM);
        if (!raw)
        {
            aloud.phase = ALOUD_ERROR;
            aloud.last_error = EPD_SPEECH_NO_MEMORY;
            aloud.ui_dirty = true;
            return;
        }
        raw[0] = '\0';
        bool extracted = false;
        if (document_view_active())
            extracted = epd_reader_page_text(raw, EPD_SPEECH_TEXT_BYTES);
        else if (v->text && v->text[0])
        {
            snprintf(raw, EPD_SPEECH_TEXT_BYTES, "%s", v->text);
            extracted = true;
        }
        if (extracted)
            clean_len = books_aloud_clean_text(raw, aloud.text_buf, EPD_SPEECH_TEXT_BYTES);
        epd_app_free(raw);
    }

    if (clean_len == 0)
    {
        if (aloud.consecutive_skips < ALOUD_MAX_CONSECUTIVE_SKIPS)
        {
            begin_turn_next(true);
            return;
        }
        go_idle();
        epd_app_toast(BR(aloud_no_text), 2200);
        return;
    }

    aloud.consecutive_skips = 0;
    reset_stream_state();
    aloud.text_len = clean_len;
    aloud.last_error = EPD_SPEECH_OK;
    aloud.page_changed_while_paused = false;

    epd_speech_request_t req;
    memset(&req, 0, sizeof(req));
    req.struct_size = sizeof(req);
    req.version = EPD_SPEECH_VERSION;
    req.language = EPD_SPEECH_ZH_EN;
    req.background = true;
    const char *title = (v->title && v->title[0]) ? v->title : BR(aloud_title);
    snprintf(req.title, sizeof(req.title), "%s", title);

    epd_speech_session_t sess = 0;
    epd_speech_error_t err = epd_speech_start(books_service, EPD_SPEECH_TTS, &req, &sess);
    if (err == EPD_SPEECH_BUSY && lv_tick_elaps(aloud.start_retry_since) < ALOUD_START_RETRY_MS)
    {
        aloud.phase = ALOUD_STARTING;
        aloud.ui_dirty = true;
        epd_service_ui_request(books_service, 100);
        return;
    }
    if (err != EPD_SPEECH_OK)
    {
        aloud.phase = ALOUD_ERROR;
        aloud.last_error = err;
        aloud.ui_dirty = true;
        return;
    }

    aloud.session = sess;
    memset(&aloud.snap, 0, sizeof(aloud.snap));
    aloud.snap.session = sess;
    aloud.snap.kind = EPD_SPEECH_TTS;
    aloud.snap.state = EPD_SPEECH_PREPARING;
    aloud.phase = ALOUD_SPEAKING;
    aloud.ui_dirty = true;
    try_prefetch_next_page();
    feed_session();
}

static void request_stop_session(bool restart, bool to_idle)
{
    aloud.restart_after_stop = restart;
    aloud.stopping_to_idle = to_idle;
    if (books_service && aloud.session)
    {
        epd_speech_error_t err = epd_speech_stop(books_service, aloud.session);
        if (err == EPD_SPEECH_OK)
        {
            aloud.phase = ALOUD_STOPPING;
            aloud.ui_dirty = true;
            epd_service_ui_request(books_service, 50);
            return;
        }
        aloud.session = 0;
    }
    if (to_idle) go_idle();
    else if (restart)
    {
        aloud.restart_after_stop = false;
        aloud.start_retry_since = lv_tick_get();
        begin_current_page();
    }
}

static void poll_speech(void)
{
    if (!books_service) return;
    epd_speech_event_t ev;
    for (unsigned i = 0; i < 16u && epd_speech_poll(books_service, &ev) == EPD_SPEECH_OK; ++i)
    {
        bool match = aloud.session && ev.snapshot.session == aloud.session;
        if (match)
        {
            aloud.snap = ev.snapshot;
            aloud.ui_dirty = true;
            if (ev.kind == EPD_SPEECH_EVENT_WRITABLE && aloud.phase == ALOUD_SPEAKING)
            {
                feed_session();
            }
            else if (ev.kind == EPD_SPEECH_EVENT_STATE)
            {
                if (aloud.phase == ALOUD_SPEAKING || aloud.phase == ALOUD_PAUSED)
                {
                    if (ev.snapshot.state == EPD_SPEECH_PAUSED || ev.snapshot.state == EPD_SPEECH_PAUSING)
                        aloud.phase = ALOUD_PAUSED;
                    else if (ev.snapshot.state == EPD_SPEECH_PLAYING ||
                             ev.snapshot.state == EPD_SPEECH_BUFFERING ||
                             ev.snapshot.state == EPD_SPEECH_DRAINING)
                        aloud.phase = ALOUD_SPEAKING;
                }
            }
            else if (ev.kind == EPD_SPEECH_EVENT_TERMINAL)
            {
                aloud.session = 0;
                epd_speech_state_t st = ev.snapshot.state;
                epd_speech_error_t err = ev.snapshot.error;
                if (aloud.stopping_to_idle)
                {
                    go_idle();
                }
                else if (aloud.phase == ALOUD_TURNING && !aloud.turn_dispatched)
                {
                    /* Queued manual/auto page turn is waiting for audio/speech
                     * SRAM release before dispatching ui_reader_turn(). */
                    aloud.ui_dirty = true;
                }
                else if (aloud.restart_after_stop)
                {
                    aloud.restart_after_stop = false;
                    aloud.start_retry_since = lv_tick_get();
                    begin_current_page();
                }
                else if (aloud.phase == ALOUD_PAUSED && aloud.page_changed_while_paused)
                {
                    /* Stay paused on the new page until user taps Resume */
                    aloud.ui_dirty = true;
                }
                else if (st == EPD_SPEECH_COMPLETED && err == EPD_SPEECH_OK)
                {
                    if (aloud.timer_mode == ALOUD_TIMER_PAGE)
                    {
                        go_idle();
                        epd_app_toast(BR(aloud_done_page), 2200);
                    }
                    else if (timer_expired())
                    {
                        go_idle();
                        epd_app_toast(BR(aloud_done_timer), 2200);
                    }
                    else if (aloud.next_page_eof)
                    {
                        go_idle();
                        epd_app_toast(BR(aloud_end_of_book), 2200);
                    }
                    else
                    {
                        begin_turn_next(false);
                    }
                }
                else if (st == EPD_SPEECH_STOPPED || err == EPD_SPEECH_CANCELLED)
                {
                    go_idle();
                }
                else
                {
                    aloud.phase = ALOUD_ERROR;
                    aloud.last_error = (err != EPD_SPEECH_OK) ? err :
                        (aloud.last_error != EPD_SPEECH_OK ? aloud.last_error : EPD_SPEECH_PROTOCOL);
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
                    rt_kprintf("books_aloud terminal_error=%d state=%d\n", (int)aloud.last_error, (int)st);
#endif
                    aloud.ui_dirty = true;
                }
            }
        }
        epd_speech_event_release(&ev);
    }

    /* Advance seamless unit progress, prefetch next page, and feed 1 unit ahead */
    if (aloud.session && aloud.phase == ALOUD_SPEAKING)
    {
        sync_speech_progress();
        if (aloud.session && aloud.phase == ALOUD_SPEAKING)
        {
            try_prefetch_next_page();
            if (!aloud.input_finished) feed_session();
        }
    }
    if (aloud.session && aloud.phase == ALOUD_STOPPING)
    {
        epd_speech_snapshot_t snap;
        if (epd_speech_snapshot(books_service, aloud.session, &snap) == EPD_SPEECH_NOT_FOUND)
        {
            aloud.session = 0;
            if (aloud.stopping_to_idle) go_idle();
            else if (aloud.restart_after_stop)
            {
                aloud.restart_after_stop = false;
                aloud.start_retry_since = lv_tick_get();
                begin_current_page();
            }
            else go_idle();
        }
    }
}

bool books_aloud_active(void)
{
    return aloud.phase != ALOUD_IDLE && !aloud.stopping_to_idle;
}

bool books_aloud_lean_mode(void)
{
    return aloud.phase == ALOUD_STARTING || aloud.phase == ALOUD_SPEAKING ||
           aloud.phase == ALOUD_TURNING || aloud.phase == ALOUD_STOPPING ||
           aloud.nav_waiting_settle || aloud.rotation_waiting_settle ||
           aloud.resume_after_nav || aloud.resume_after_rotation;
}

bool books_aloud_speaking(void)
{
    if (aloud.phase == ALOUD_STOPPING || aloud.phase == ALOUD_STARTING ||
        aloud.phase == ALOUD_TURNING ||
        aloud.nav_waiting_settle || aloud.rotation_waiting_settle)
        return true;
    /* During active speaking, let reader_view pre-layout the single
     * immediately-next page (text-only, zero pixel frames), then pause
     * all speculative background work until the next seamless turn commits. */
    if (aloud.phase == ALOUD_SPEAKING &&
        (aloud.next_page_appended || aloud.seamless_turns_pending > 0))
        return true;
    return false;
}

bool books_aloud_need_next(void)
{
    return aloud.phase == ALOUD_SPEAKING && !aloud.next_page_appended &&
           aloud.seamless_turns_pending == 0 &&
           aloud.timer_mode != ALOUD_TIMER_PAGE &&
           document_view_active();
}

bool books_aloud_start(void)
{
    if (!books_service || !reader_session || !current || current->id != UI_PAGE_READER)
        return false;
    if (!ui_reader_view()->ready || ui_reader_view()->error[0])
        return false;
    books_ai_cancel();
    books_autoturn_stop(false);
    books_menu_close();
    aloud.consecutive_skips = 0;
    aloud.start_retry_since = lv_tick_get();
    aloud.stopping_to_idle = false;
    aloud.restart_after_stop = false;
    if (aloud.session)
    {
        request_stop_session(true, false);
        return true;
    }
    begin_current_page();
    bar_sync();
    return aloud.phase != ALOUD_IDLE;
}

void books_aloud_toggle(void)
{
    if (books_aloud_active())
    {
        books_aloud_stop();
        epd_app_toast(BR(aloud_stopped), 1600);
    }
    else
    {
        (void)books_aloud_start();
    }
}

void books_aloud_pause_toggle(void)
{
    if (aloud.phase == ALOUD_IDLE) return;
    if (aloud.phase == ALOUD_ERROR)
    {
        aloud.start_retry_since = lv_tick_get();
        begin_current_page();
        bar_sync();
        return;
    }
    if (aloud.phase == ALOUD_PAUSED)
    {
        if (aloud.page_changed_while_paused || !aloud.session)
        {
            aloud.page_changed_while_paused = false;
            aloud.start_retry_since = lv_tick_get();
            begin_current_page();
        }
        else if (books_service)
        {
            epd_speech_error_t err = epd_speech_resume(books_service, aloud.session);
            if (err == EPD_SPEECH_OK)
            {
                aloud.phase = ALOUD_SPEAKING;
                aloud.ui_dirty = true;
            }
            else if (err == EPD_SPEECH_NOT_FOUND)
            {
                aloud.session = 0;
                aloud.start_retry_since = lv_tick_get();
                begin_current_page();
            }
            else
            {
                aloud.phase = ALOUD_ERROR;
                aloud.last_error = err;
                aloud.ui_dirty = true;
            }
        }
        bar_sync();
        return;
    }
    if (aloud.phase == ALOUD_SPEAKING && books_service && aloud.session)
    {
        epd_speech_error_t err = epd_speech_pause(books_service, aloud.session);
        if (err == EPD_SPEECH_OK)
        {
            aloud.phase = ALOUD_PAUSED;
            aloud.ui_dirty = true;
        }
        else if (err != EPD_SPEECH_NOT_FOUND)
        {
            aloud.phase = ALOUD_ERROR;
            aloud.last_error = err;
            aloud.ui_dirty = true;
        }
        bar_sync();
    }
}

void books_aloud_cycle_timer(void)
{
    if (aloud.phase == ALOUD_IDLE) return;
    books_aloud_timer_t next = (books_aloud_timer_t)((aloud.timer_mode + 1u) % ALOUD_TIMER_COUNT);
    timer_arm(next);
    if (next == ALOUD_TIMER_PAGE && aloud.page_break_offset != SIZE_MAX)
    {
        aloud.text_len = aloud.page_break_offset;
        if (aloud.text_offset > aloud.text_len) aloud.text_offset = aloud.text_len;
        if (aloud.text_buf) aloud.text_buf[aloud.text_len] = '\0';
        aloud.page_break_offset = SIZE_MAX;
        aloud.next_page_appended = false;
    }
    bar_sync();
}

void books_aloud_stop(void)
{
    if (aloud.phase == ALOUD_IDLE && !aloud.session)
    {
        bar_destroy();
        return;
    }
    aloud.timer_mode = ALOUD_TIMER_OFF;
    aloud.timer_deadline_set = false;
    aloud.resume_after_rotation = false;
    aloud.rotation_waiting_settle = false;
    aloud.rotation_started = false;
    aloud.rotation_reaped_tick = 0;
    aloud.resume_after_nav = false;
    aloud.nav_waiting_settle = false;
    aloud.nav_reaped_tick = 0;
    if (books_service && aloud.session)
    {
        aloud.stopping_to_idle = true;
        aloud.restart_after_stop = false;
        epd_speech_error_t err = epd_speech_stop(books_service, aloud.session);
        if (err == EPD_SPEECH_OK)
        {
            aloud.phase = ALOUD_STOPPING;
            bar_destroy();
            epd_service_ui_request(books_service, 50);
            return;
        }
    }
    go_idle();
}

void books_aloud_suspend_for_rotation(void)
{
    if (aloud.phase == ALOUD_IDLE && !aloud.session) return;
    bool should_resume = aloud.phase == ALOUD_SPEAKING ||
                         aloud.phase == ALOUD_STARTING ||
                         aloud.phase == ALOUD_TURNING;
    books_aloud_timer_t saved_timer = aloud.timer_mode;
    uint32_t saved_deadline = aloud.timer_deadline_tick;
    bool saved_deadline_set = aloud.timer_deadline_set;
    books_aloud_stop();
    if (should_resume)
    {
        aloud.timer_mode = saved_timer;
        aloud.timer_deadline_tick = saved_deadline;
        aloud.timer_deadline_set = saved_deadline_set;
    }
    aloud.resume_after_rotation = should_resume;
    aloud.rotation_waiting_settle = true;
    aloud.rotation_started = false;
    aloud.rotation_suspend_tick = lv_tick_get();
    aloud.rotation_reaped_tick = 0;
}

bool books_aloud_rotation_ready(void)
{
    if (!aloud.rotation_waiting_settle)
    {
        if (aloud.phase != ALOUD_IDLE || aloud.session) return false;
        epd_speech_capability_t cap;
        if (epd_speech_capability(EPD_SPEECH_TTS, &cap) == EPD_SPEECH_OK && cap.busy)
            return false;
        return true;
    }
    if (aloud.phase != ALOUD_IDLE)
    {
        aloud.rotation_reaped_tick = 0;
        return lv_tick_elaps(aloud.rotation_suspend_tick) >= 4500u;
    }
    if (!aloud_mem_settled(&aloud.rotation_reaped_tick, aloud.rotation_suspend_tick, 150u))
        return false;
    aloud.rotation_waiting_settle = false;
    return true;
}

void books_aloud_suspend_for_nav(void)
{
    if (aloud.phase == ALOUD_IDLE && !aloud.session) return;
    bool should_resume = !aloud.stopping_to_idle &&
                         (aloud.phase == ALOUD_SPEAKING ||
                          aloud.phase == ALOUD_STARTING ||
                          aloud.phase == ALOUD_TURNING);
    books_aloud_timer_t saved_timer = aloud.timer_mode;
    uint32_t saved_deadline = aloud.timer_deadline_tick;
    bool saved_deadline_set = aloud.timer_deadline_set;
    snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                      &aloud.bound_page, &aloud.bound_revision);
    books_aloud_stop();
    if (should_resume)
    {
        aloud.timer_mode = saved_timer;
        aloud.timer_deadline_tick = saved_deadline;
        aloud.timer_deadline_set = saved_deadline_set;
    }
    aloud.resume_after_nav = should_resume;
    aloud.nav_waiting_settle = true;
    aloud.nav_suspend_tick = lv_tick_get();
    aloud.nav_reaped_tick = 0;
}

bool books_aloud_nav_ready(void)
{
    if (!aloud.nav_waiting_settle)
        return true;
    if (aloud.phase != ALOUD_IDLE)
    {
        aloud.nav_reaped_tick = 0;
        return lv_tick_elaps(aloud.nav_suspend_tick) >= 4500u;
    }
    if (!aloud_mem_settled(&aloud.nav_reaped_tick, aloud.nav_suspend_tick, 120u))
        return false;
    aloud.nav_waiting_settle = false;
    return true;
}

void books_aloud_nav_dispatched(bool ok)
{
    bool resume = aloud.resume_after_nav;
    aloud.resume_after_nav = false;
    aloud.nav_waiting_settle = false;
    aloud.nav_reaped_tick = 0;
    if (!ok || !resume) return;
    aloud.consecutive_skips = 0;
    aloud.phase = ALOUD_TURNING;
    aloud.turn_delta = 0;
    aloud.turn_dispatched = true;
    aloud.turn_resume_paused = false;
    aloud.turn_started_tick = lv_tick_get();
    aloud.ui_dirty = true;
    if (books_service) epd_service_ui_request(books_service, 60);
}

bool books_aloud_turn(int delta)
{
    if (!delta) return false;
    if (aloud.phase == ALOUD_IDLE && !aloud.session)
        return false;
    if (aloud.stopping_to_idle || aloud.resume_after_rotation || aloud.rotation_waiting_settle)
        return false;
    if (aloud.phase == ALOUD_TURNING && !aloud.turn_dispatched)
    {
        int sum = aloud.turn_delta + delta;
        if (sum > 8) sum = 8;
        if (sum < -8) sum = -8;
        aloud.turn_delta = sum;
        if (books_service) epd_service_ui_request(books_service, 40);
        return true;
    }
    bool stay_paused = (aloud.phase == ALOUD_PAUSED);
    aloud.consecutive_skips = 0;
    aloud.stopping_to_idle = false;
    aloud.restart_after_stop = false;
    aloud.phase = ALOUD_TURNING;
    aloud.turn_delta = delta;
    aloud.turn_dispatched = false;
    aloud.turn_resume_paused = stay_paused;
    aloud.turn_started_tick = lv_tick_get();
    aloud.turn_reaped_tick = 0;
    aloud.turn_hold_ms = 100u;
    aloud.seamless_turns_pending = 0;
    aloud.page_break_offset = SIZE_MAX;
    aloud.ui_dirty = true;
    snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                      &aloud.bound_page, &aloud.bound_revision);
    if (books_service && aloud.session)
    {
        if (epd_speech_stop(books_service, aloud.session) != EPD_SPEECH_OK)
            aloud.session = 0;
    }
    if (!aloud.session &&
        aloud_mem_settled(&aloud.turn_reaped_tick, aloud.turn_started_tick, aloud.turn_hold_ms))
    {
        aloud.turn_dispatched = true;
        aloud.turn_started_tick = lv_tick_get();
        ui_reader_turn(aloud.turn_delta);
        aloud.turn_delta = 0;
    }
    if (books_service) epd_service_ui_request(books_service, 40);
    bar_sync();
    return true;
}

bool books_aloud_action(int target)
{
    if (target == READER_ALOUD_TOGGLE) { books_aloud_toggle(); return true; }
    if (target == READER_ALOUD_PAUSE) { books_aloud_pause_toggle(); return true; }
    if (target == READER_ALOUD_TIMER) { books_aloud_cycle_timer(); return true; }
    if (target == READER_ALOUD_STOP) { books_aloud_stop(); return true; }
    return false;
}

void books_aloud_process(void)
{
    poll_speech();
    if (aloud.resume_after_rotation)
    {
        if (!reader_session || !current || current->id != UI_PAGE_READER || !current->foreground ||
            ui_reader_view()->error[0])
        {
            aloud.resume_after_rotation = false;
            aloud.rotation_waiting_settle = false;
            aloud.rotation_started = false;
            aloud.rotation_reaped_tick = 0;
            return;
        }
        if (current->reader_rotating) aloud.rotation_started = true;
        if (aloud.phase == ALOUD_IDLE && !aloud.session)
        {
            if (aloud.rotation_started && !current->reader_rotating &&
                !current->reader_rotate_pending && !ui_reader_waiting() &&
                ui_reader_view()->ready && lv_refreshing_done())
            {
                aloud.resume_after_rotation = false;
                aloud.rotation_waiting_settle = false;
                aloud.rotation_started = false;
                aloud.rotation_reaped_tick = 0;
                (void)books_aloud_start();
            }
            else if (lv_tick_elaps(aloud.rotation_suspend_tick) > 10000u)
            {
                aloud.resume_after_rotation = false;
                aloud.rotation_waiting_settle = false;
                aloud.rotation_started = false;
                aloud.rotation_reaped_tick = 0;
            }
            else if (books_service)
            {
                epd_service_ui_request(books_service, 60);
            }
        }
        else if (aloud.session && books_service)
        {
            epd_service_ui_request(books_service, 40);
        }
        return;
    }
    if (aloud.nav_waiting_settle)
    {
        if (!reader_session || !current || current->id != UI_PAGE_READER || !current->foreground ||
            ui_reader_view()->error[0] || lv_tick_elaps(aloud.nav_suspend_tick) > 10000u)
        {
            aloud.nav_waiting_settle = false;
            aloud.resume_after_nav = false;
            aloud.nav_reaped_tick = 0;
        }
        else if (books_service)
        {
            epd_service_ui_request(books_service, 40);
        }
        return;
    }
    if (aloud.phase == ALOUD_IDLE) return;
    if (aloud.stopping_to_idle)
    {
        if (aloud.session && books_service) epd_service_ui_request(books_service, 50);
        return;
    }

    /* Must stay on an active, healthy reader page */
    if (!reader_session || !current || current->id != UI_PAGE_READER || !current->foreground ||
        ui_reader_view()->error[0])
    {
        books_aloud_stop();
        return;
    }

    /* Check if book identity changed */
    const char *ident = ui_reader_identity();
    if (aloud.bound_identity[0] && ident && strcmp(aloud.bound_identity, ident) != 0)
    {
        books_aloud_stop();
        return;
    }

    /* Check sleep timer expiry while speaking */
    if ((aloud.phase == ALOUD_SPEAKING || aloud.phase == ALOUD_TURNING) && timer_expired())
    {
        books_aloud_stop();
        epd_app_toast(BR(aloud_done_timer), 2200);
        return;
    }

    /* Keep screen awake during active bright-screen reading aloud so Screen Sleep
     * does not auto-lock and pause playback mid-page. Paused/error states still sleep normally. */
    if (aloud.phase == ALOUD_SPEAKING || aloud.phase == ALOUD_STARTING || aloud.phase == ALOUD_TURNING)
    {
        if (!aloud.last_keepawake_tick || lv_tick_elaps(aloud.last_keepawake_tick) >= 10000u)
        {
            lv_display_trigger_activity(NULL);
            aloud.last_keepawake_tick = lv_tick_get();
        }
        if (books_service) epd_service_ui_request(books_service, 5000);
    }

    if (aloud.phase == ALOUD_STARTING)
    {
        if (!current->reader_rotating && !ui_reader_waiting() && ui_reader_view()->ready)
            begin_current_page();
        else if (books_service)
            epd_service_ui_request(books_service, 80);
    }
    else if (aloud.phase == ALOUD_TURNING)
    {
        const ui_reader_view_t *v = ui_reader_view();
        if (v->error[0])
        {
            books_aloud_stop();
            return;
        }
        if (!aloud.turn_dispatched)
        {
            if (aloud_mem_settled(&aloud.turn_reaped_tick, aloud.turn_started_tick, aloud.turn_hold_ms))
            {
                int delta = aloud.turn_delta;
                aloud.turn_delta = 0;
                aloud.turn_dispatched = true;
                aloud.turn_started_tick = lv_tick_get();
                if (delta)
                {
                    ui_reader_turn(delta);
                }
                else if (aloud.turn_resume_paused)
                {
                    aloud.phase = ALOUD_PAUSED;
                    aloud.ui_dirty = true;
                }
                else
                {
                    aloud.start_retry_since = lv_tick_get();
                    begin_current_page();
                }
            }
            if (books_service) epd_service_ui_request(books_service, 40);
            bar_sync();
            return;
        }
        bool settled = !current->reader_rotating && !ui_reader_waiting() && v->ready && lv_refreshing_done();
        if (settled && position_changed_since_bound())
        {
            if (aloud.turn_resume_paused)
            {
                aloud.turn_resume_paused = false;
                aloud.phase = ALOUD_PAUSED;
                aloud.page_changed_while_paused = true;
                snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                                  &aloud.bound_page, &aloud.bound_revision);
                aloud.ui_dirty = true;
            }
            else
            {
                aloud.start_retry_since = lv_tick_get();
                begin_current_page();
            }
        }
        else if ((settled && lv_tick_elaps(aloud.turn_started_tick) >= ALOUD_TURN_EOF_MS) ||
                 lv_tick_elaps(aloud.turn_started_tick) >= ALOUD_TURN_TIMEOUT_MS)
        {
            if (aloud.turn_resume_paused)
            {
                aloud.turn_resume_paused = false;
                aloud.phase = ALOUD_PAUSED;
                aloud.ui_dirty = true;
            }
            else
            {
                go_idle();
                epd_app_toast(BR(aloud_end_of_book), 2200);
                return;
            }
        }
        else if (books_service)
        {
            epd_service_ui_request(books_service, 60);
        }
    }
    else if (aloud.phase == ALOUD_SPEAKING)
    {
        if (aloud.seamless_turns_pending > 0 &&
            !current->reader_rotating && !ui_reader_waiting() && ui_reader_view()->ready &&
            position_changed_since_bound())
        {
            --aloud.seamless_turns_pending;
            snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                              &aloud.bound_page, &aloud.bound_revision);
            aloud.next_page_appended = false;
            aloud.next_page_eof = false;
            aloud.next_page_unreadable = false;
            aloud.ui_dirty = true;
            try_prefetch_next_page();
            if (!aloud.input_finished) feed_session();
        }
        else if (aloud.seamless_turns_pending == 0 &&
                 !current->reader_rotating && !ui_reader_waiting() && ui_reader_view()->ready &&
                 position_changed_since_bound())
        {
            /* Manual page turn / chapter jump / TOC seek / reflow detected! */
            aloud.consecutive_skips = 0;
            request_stop_session(true, false);
        }

        if (aloud.phase == ALOUD_SPEAKING && books_service)
        {
            bool tight = aloud.seamless_turns_pending > 0 || !aloud.next_page_appended ||
                         aloud.fed_unit <= aloud.cur_playing_unit;
            if (!tight && aloud.cur_playing_unit > 0)
            {
                aloud_unit_plan_t *cp = &aloud.units[aloud.cur_playing_unit & 3u];
                if (cp->unit_id == aloud.cur_playing_unit && cp->flips_page && !cp->page_flipped)
                    tight = true;
            }
            epd_service_ui_request(books_service, tight ? 80u : 250u);
        }
    }
    else if ((aloud.phase == ALOUD_PAUSED || aloud.phase == ALOUD_ERROR) &&
             !current->reader_rotating && !ui_reader_waiting() && ui_reader_view()->ready &&
             position_changed_since_bound())
    {
        /* Manual page turn / chapter jump / TOC seek / reflow detected! */
        aloud.consecutive_skips = 0;
        if (aloud.phase == ALOUD_PAUSED)
        {
            aloud.page_changed_while_paused = true;
            snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                              &aloud.bound_page, &aloud.bound_revision);
            if (books_service && aloud.session)
                (void)epd_speech_stop(books_service, aloud.session);
            aloud.ui_dirty = true;
        }
        else
        {
            snapshot_position(&aloud.bound_anchor, &aloud.bound_has_anchor,
                              &aloud.bound_page, &aloud.bound_revision);
            aloud.ui_dirty = true;
        }
    }

    if (aloud.timer_deadline_set && aloud.phase != ALOUD_IDLE && books_service)
        epd_service_ui_request(books_service, 5000);

    ui_reader_aloud_active(books_aloud_lean_mode());
    if (books_aloud_speaking())
    {
        ui_reader_aloud_prefetch(false);
        ui_reader_background_pause(true);
    }
    else if (books_aloud_need_next() && !books_menu_active() && !epd_reader_note_visible() &&
             !(current && current->popup && !lv_obj_has_flag(current->popup, LV_OBJ_FLAG_HIDDEN)))
    {
        ui_reader_aloud_prefetch(true);
    }

    bar_sync();
}

bool books_aloud_shutdown(void)
{
    poll_speech();
    if (aloud.phase == ALOUD_IDLE && !aloud.session)
    {
        bar_destroy();
        release_buffer();
        return true;
    }
    books_aloud_stop();
    poll_speech();
    if (!aloud.session)
    {
        go_idle();
        return true;
    }
    return false;
}

bool books_aloud_idle(void)
{
    return aloud.phase == ALOUD_IDLE && !aloud.session;
}
