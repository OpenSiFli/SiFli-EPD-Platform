/* SPDX-License-Identifier: Apache-2.0 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ui_settings.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

typedef struct fake_obj {
    char text[96];
    bool selected;
    bool disabled;
    bool hidden;
    bool pressed;
    int slider_val;
    int y;
    unsigned invalidations;
} lv_obj_t;

typedef struct { uint32_t dummy; } epd_service_t;
typedef int rt_err_t;
#define RT_EOK 0
#define LV_STATE_PRESSED 1u
#define LV_OBJ_FLAG_HIDDEN 2u
#define LV_ANIM_OFF 0
#define LV_MIN(a, b) ((a) < (b) ? (a) : (b))

#define WIDTH 684
#define HEIGHT 1216
#define CONTENT_WIDTH 620
#define UI_PAGE_READER 1
#define UI_READER_PAGE_MAX 99999u
#define READER_MENU (-212)
#define NAV_BACK (-2)
#define BOOKS_MENU_BACK (-500)
#define BOOKS_MENU_AI (-503)
#define READING_FONT_LIMIT 16
#define BOOKS_MARK_LIMIT 4
#define STORAGE_SD 1
#define BOOKS_CHROME_FULL 0
#define BOOKS_CHROME_FOOTER 1
#define BOOKS_CHROME_PURE 2
#define BOOKS_TAP_RIGHT 0
#define BOOKS_TAP_LEFT 1
#define BOOKS_TAP_SWIPE 2
#define BOOKS_TAP_CURL 3
#define BOOKS_TAP_VSCROLL 4
#define BOOKS_AUTOTURN_COUNT 5u
#define READING_FONT_FAILED 2

typedef enum { FRONTLIGHT_COOL = 0, FRONTLIGHT_MIXED = 1, FRONTLIGHT_WARM = 2 } frontlight_mode_t;
typedef struct {
    bool available, locked, mode_available;
    uint8_t committed_percent;
    frontlight_mode_t mode;
} frontlight_snapshot_t;
typedef struct { uint32_t id; bool available, selected; char name[32]; } reading_font_info_t;
typedef struct { bool busy; unsigned phase; } reading_font_status_t;
typedef struct { unsigned unit, chapter, offset, skip_utf8; } document_anchor_t;
typedef struct { unsigned record, byte; } document_cursor_t;
typedef struct { document_anchor_t source; unsigned percent; char excerpt[32]; char note[32]; } books_mark_t;
typedef struct { uint8_t tap_zone, chrome_mode, key_swap; } books_prefs_t;
typedef struct {
    unsigned id;
    bool foreground, reader_landscape, reader_reflow_pending;
    lv_obj_t *screen, *reader_panel, *popup;
} books_page_t;
typedef struct { unsigned page, pages, percent; char error[16]; bool ready, indexing; } ui_reader_view_t;

typedef enum { INTENT_NONE = 0, INTENT_REPAINT = 5 } view_intent_t;
typedef struct { unsigned appearance; } view_frame_t;
typedef struct { bool ready; int error_code; } reader_info_t;

static struct {
    view_frame_t *bound, *ready;
    reader_info_t info;
    bool appearance_pending;
    unsigned requested_appearance;
} ui;
static struct { void *context; } font_request;

static uint8_t g_settings[UI_SETTING_COUNT];
static unsigned g_repaint_requests;
static unsigned g_last_repaint_appearance;
static bool g_fail_command;
static bool g_settings_changed;

unsigned ui_settings_index(ui_setting_id_t id) { return g_settings[id]; }
bool ui_settings_set(ui_setting_id_t id, unsigned v) { g_settings[id] = (uint8_t)v; return true; }
const char *ui_settings_value(ui_setting_id_t id) { (void)id; return "40px"; }
static bool epd_reader_settings_changed(void) { return g_settings_changed; }
static bool ui_reader_settings_changed(void) { return g_settings_changed; }
static bool ui_command_at(view_intent_t kind, int value, document_cursor_t cursor, const document_anchor_t *source)
{
    (void)cursor; (void)source;
    CHECK(kind == INTENT_REPAINT);
    if (g_fail_command) return false;
    ++g_repaint_requests;
    g_last_repaint_appearance = (unsigned)value;
    return true;
}

#include "reader_appearance.inc"

static books_page_t g_page;
static books_page_t *current = &g_page;
static epd_service_t g_service;
static epd_service_t *books_service = &g_service;
static lv_obj_t g_screen, g_panel, g_head, g_sheet, g_keyboard, g_chapter;
static lv_obj_t g_aa_btn, g_guides[3], g_w_aa, g_w_neg, g_w_chrome, g_w_key_swap;
static lv_obj_t g_slider, g_light_val, g_tones[3], g_taps[5], g_autoturn[BOOKS_AUTOTURN_COUNT];
static uint8_t g_autoturn_sec;
static ui_reader_view_t g_view = {.page = 1, .pages = 10, .percent = 10, .ready = true};
static books_prefs_t g_prefs;
static uint32_t g_tick = 1000u;
static bool g_refresh_done = true;
static bool g_can_prepare = true;
static bool g_reader_waiting = false;
static unsigned g_note_count = 0;
static unsigned g_build_calls = 0;
static unsigned g_notice_calls = 0;
static char g_last_notice[64];
static unsigned g_toast_calls = 0;
static char g_last_toast[64];
static unsigned g_ui_requests = 0;
static unsigned g_rotate_calls = 0;
static bool g_last_rotate_landscape = false;
static bool g_pagination_requested = false;
static uint32_t g_locale_rev = 1u;

/* Bookmarks mock supporting cross-book switch & async load */
static const char *g_reader_file = "/sdcard/book/a.epub";
static char g_marks_loaded_file[64];
static bool g_marks_ready = false;
static bool g_marks_busy = false;
static bool g_marks_failed = false;
static bool g_marks_changed_once = false;
static books_mark_t g_marks[BOOKS_MARK_LIMIT];
static unsigned g_marks_count = 0;
static unsigned g_marks_submit_calls = 0;
static char g_marks_last_submit_file[64];
static document_anchor_t g_cur_pos = {.unit = 2, .chapter = 1, .offset = 100, .skip_utf8 = 0};

#define BR(x) (#x)
static uint32_t lv_tick_get(void) { return g_tick; }
static uint32_t lv_tick_elaps(uint32_t prev) { return g_tick - prev; }
static bool epd_app_refresh_done(void) { return g_refresh_done; }
static bool epd_app_refresh_can_prepare(void) { return g_can_prepare; }
static void epd_service_ui_request(epd_service_t *s, uint32_t ms) { (void)s; (void)ms; ++g_ui_requests; }
static void lv_obj_invalidate(lv_obj_t *o) { if (o) ++o->invalidations; }
static void lv_obj_set_y(lv_obj_t *o, int y) { if (o) o->y = y; }
static void lv_obj_add_flag(lv_obj_t *o, unsigned fl) { if (o && fl == LV_OBJ_FLAG_HIDDEN) o->hidden = true; }
static bool lv_obj_has_state(lv_obj_t *o, unsigned st) { return o && st == LV_STATE_PRESSED ? o->pressed : false; }
static bool lv_obj_has_flag(lv_obj_t *o, unsigned fl) { return o && fl == LV_OBJ_FLAG_HIDDEN ? o->hidden : false; }
static int lv_slider_get_value(lv_obj_t *o) { return o ? o->slider_val : 0; }
static void lv_slider_set_value(lv_obj_t *o, int v, int anim) { (void)anim; if (o) o->slider_val = v; }
static const char *lv_label_get_text(lv_obj_t *o) { return o ? o->text : ""; }
static const char *lv_textarea_get_text(lv_obj_t *o) { return o ? o->text : ""; }
static void disable(lv_obj_t *o, bool d) { if (o) o->disabled = d; }
static void text_update(lv_obj_t *o, const char *s) { if (o && s) snprintf(o->text, sizeof(o->text), "%s", s); }
static void choice_set_text(lv_obj_t *o, const char *s) { text_update(o, s); }
static void choice_set_selected(lv_obj_t *o, bool sel) { if (o) o->selected = sel; }
static void options_sync(lv_obj_t *const *btns, ui_setting_id_t s, const unsigned *idx, unsigned n)
{ (void)btns; (void)s; (void)idx; (void)n; }
static void notice(const char *s)
{
    snprintf(g_last_notice, sizeof(g_last_notice), "%s", s ? s : "");
    if (s && s[0]) ++g_notice_calls;
}
static void epd_app_toast(const char *s, unsigned ms)
{ (void)ms; ++g_toast_calls; snprintf(g_last_toast, sizeof(g_last_toast), "%s", s ? s : ""); }
static void epd_app_free(void *p) { free(p); }
static uint32_t epd_locale_revision(void) { return g_locale_rev; }
static void epd_app_request_full_refresh(void) {}
static bool epd_app_open_font_install(void) { return true; }
static bool epd_app_open_reading_fonts(void) { return true; }
static bool storage_available(int v) { (void)v; return true; }
static rt_err_t reading_font_select(uint32_t id, uint32_t *t) { (void)id; (void)t; return RT_EOK; }
static bool reading_font_job_status(uint32_t t, reading_font_status_t *s) { (void)t; memset(s, 0, sizeof(*s)); return false; }
static void frontlight_get(frontlight_snapshot_t *s)
{ *s = (frontlight_snapshot_t){.available = true, .mode_available = true, .committed_percent = 50, .mode = FRONTLIGHT_MIXED}; }
static bool frontlight_set_mode(frontlight_mode_t m) { (void)m; return true; }
static bool frontlight_commit(uint8_t v) { (void)v; return true; }
static const books_prefs_t *books_prefs_get(void) { return &g_prefs; }
static void books_prefs_set_tap_zone(uint8_t z) { g_prefs.tap_zone = z; }
static void books_prefs_set_key_swap(bool k) { g_prefs.key_swap = k; }
static void books_prefs_set_chrome(uint8_t c) { g_prefs.chrome_mode = c; }
static void books_prefs_flush(void) {}
static uint8_t books_autoturn_seconds(void) { return g_autoturn_sec; }
static void books_autoturn_set(uint8_t s, bool show_toast) { (void)show_toast; g_autoturn_sec = s; }
static void books_autoturn_reset(void) {}
static void reader_apply_chrome_mode(void) {}
static bool books_reader_request_rotation(bool l) { ++g_rotate_calls; g_last_rotate_landscape = l; return true; }
static void epd_reader_pagination_request(bool a) { g_pagination_requested = a; }
static int epd_reader_toc_prepare(bool a) { (void)a; return 0; }
static unsigned document_view_toc_count(void) { return 0; }
static unsigned epd_reader_note_count(void) { return g_note_count; }
static bool ui_reader_waiting(void) { return g_reader_waiting; }
static bool epd_reader_position(document_anchor_t *a) { *a = g_cur_pos; return true; }
static bool epd_reader_page_excerpt(char *s, size_t n) { snprintf(s, n, "excerpt"); return true; }
static bool epd_reader_chapter_title(char *s, size_t n, unsigned *i) { (void)s; (void)n; (void)i; return false; }
static const ui_reader_view_t *ui_reader_view(void) { return &g_view; }
static const char *ui_reader_file(void) { return g_reader_file; }
static void ui_reader_background_pause(bool p) { (void)p; }
static bool books_marks_process(void)
{
    bool ch = g_marks_changed_once;
    g_marks_changed_once = false;
    return ch;
}
static bool books_marks_ready(void) { return g_marks_ready; }
static bool books_marks_busy(void) { return g_marks_busy; }
static bool books_marks_failed(void) { return g_marks_failed; }
static const books_mark_t *books_marks_list(unsigned *c) { *c = g_marks_count; return g_marks_ready ? g_marks : NULL; }
static bool books_marks_submit(epd_service_t *s, unsigned i, const books_mark_t *m)
{
    (void)s;
    if (!g_marks_ready || i > g_marks_count || i >= BOOKS_MARK_LIMIT || !m) return false;
    g_marks[i] = *m;
    if (i == g_marks_count) ++g_marks_count;
    ++g_marks_submit_calls;
    snprintf(g_marks_last_submit_file, sizeof(g_marks_last_submit_file), "%s", g_marks_loaded_file);
    return true;
}
static bool books_marks_request(const char *f, epd_service_t *s)
{
    (void)s;
    if (!f || !f[0]) return false;
    if (g_marks_ready && strcmp(g_marks_loaded_file, f) == 0) return true;
    if (g_marks_busy) return false;
    /* Switching books evicts resident immediately and starts async load. */
    g_marks_ready = false;
    g_marks_busy = true;
    g_marks_failed = false;
    g_marks_count = 0;
    snprintf(g_marks_loaded_file, sizeof(g_marks_loaded_file), "%s", f);
    return true;
}
static void books_ai_cancel(void) {}
static void books_ai_ui_process(void) {}
static bool books_ai_ui_action(int t) { (void)t; return false; }
static bool books_ai_ui_back(void) { return false; }
static void close_ai_host(void) {}
static void destroy_panel(void) { current->reader_panel = NULL; }
static bool notes_action(int t) { (void)t; return false; }
static bool mark_action(int t) { (void)t; return false; }
static int parent_tab(void) { return 0; }
static void books_menu_open(void) {}
static void request_navigation(int t, unsigned v) { (void)t; (void)v; }
static bool progress_uses_percent(const ui_reader_view_t *v) { return !v->page || !v->pages || v->pages > UI_READER_PAGE_MAX; }

static void build(void);
#include "controls_aa.inc"

static void build(void)
{
    ++g_build_calls;
    menu.built_tab = menu.tab;
    if (menu.tab == TYPE) sync_type();
    else if (menu.tab == DISPLAY) sync_display();
    else if (menu.tab == PROGRESS || menu.tab == READER_MENU) {
        menu.progress_by_percent = progress_uses_percent(&g_view);
        menu.displayed_page = g_view.page;
        menu.displayed_pages = g_view.pages;
        menu.displayed_percent = g_view.percent;
        menu.displayed_notes = menu.tab == PROGRESS ? g_note_count : 0;
    }
}

static view_frame_t g_bound_frame;

static void reset_env(bool landscape, unsigned initial_appearance)
{
    memset(&ui, 0, sizeof(ui));
    memset(&g_settings, 0, sizeof(g_settings));
    memset(&menu, 0, sizeof(menu));
    memset(&g_page, 0, sizeof(g_page));
    memset(&g_head, 0, sizeof(g_head));
    memset(&g_sheet, 0, sizeof(g_sheet));
    memset(&g_keyboard, 0, sizeof(g_keyboard));
    memset(&g_chapter, 0, sizeof(g_chapter));
    memset(&g_aa_btn, 0, sizeof(g_aa_btn));
    memset(&g_guides, 0, sizeof(g_guides));
    memset(&g_w_aa, 0, sizeof(g_w_aa));
    memset(&g_w_neg, 0, sizeof(g_w_neg));
    memset(&g_w_chrome, 0, sizeof(g_w_chrome));
    memset(&g_w_key_swap, 0, sizeof(g_w_key_swap));
    memset(&g_light_val, 0, sizeof(g_light_val));
    memset(&g_tones, 0, sizeof(g_tones));
    memset(&g_taps, 0, sizeof(g_taps));
    memset(&g_autoturn, 0, sizeof(g_autoturn));
    g_autoturn_sec = 0u;
    memset(&g_prefs, 0, sizeof(g_prefs));
    g_bound_frame.appearance = initial_appearance;
    ui.bound = &g_bound_frame;
    ui.info.ready = true;
    g_view = (ui_reader_view_t){.page = 1, .pages = 10, .percent = 10, .ready = true};
    g_settings[UI_SETTING_READER_APPEARANCE] = (uint8_t)initial_appearance;
    g_page.id = UI_PAGE_READER;
    g_page.foreground = true;
    g_page.reader_landscape = landscape;
    g_page.screen = &g_screen;
    g_page.reader_panel = &g_panel;
    menu.touch = true;
    menu.locale = g_locale_rev;
    menu.head = &g_head;
    menu.sheet = &g_sheet;
    menu.chapter = &g_chapter;
    menu.type_aa_btn = &g_aa_btn;
    for (unsigned i = 0; i < 3; ++i) {
        menu.type_guides[i] = &g_guides[i];
        menu.disp_tones[i] = &g_tones[i];
    }
    for (unsigned i = 0; i < 5; ++i) {
        menu.disp_taps[i] = &g_taps[i];
    }
    for (unsigned i = 0; i < BOOKS_AUTOTURN_COUNT; ++i) {
        menu.disp_autoturn[i] = &g_autoturn[i];
    }
    menu.disp_light_val = &g_light_val;
    menu.disp_w_aa = &g_w_aa;
    menu.disp_w_neg = &g_w_neg;
    menu.disp_w_chrome = &g_w_chrome;
    menu.disp_w_key_swap = &g_w_key_swap;
    menu.disp_light_slider = &g_slider;
    g_repaint_requests = 0;
    g_last_repaint_appearance = 0;
    g_fail_command = false;
    g_settings_changed = false;
    g_refresh_done = true;
    g_can_prepare = true;
    g_reader_waiting = false;
    g_note_count = 0;
    g_build_calls = g_notice_calls = g_toast_calls = g_ui_requests = g_rotate_calls = 0;
    g_last_notice[0] = g_last_toast[0] = 0;
    g_pagination_requested = false;
    g_tick = 1000u;
    g_reader_file = "/sdcard/book/a.epub";
    g_marks_loaded_file[0] = g_marks_last_submit_file[0] = 0;
    g_marks_ready = g_marks_busy = g_marks_failed = g_marks_changed_once = false;
    g_marks_count = g_marks_submit_calls = 0;
}

static void test_portrait_type_aa_instant_update(void)
{
    reset_env(false, UI_READER_GUIDE_DOTTED);
    menu.tab = TYPE;
    menu.dirty = true;
    books_menu_process();
    CHECK(menu.displayed_appearance == UI_READER_GUIDE_DOTTED);
    CHECK(!g_aa_btn.selected && strstr(g_aa_btn.text, "off") != NULL);
    CHECK(g_guides[2].selected && !g_guides[0].selected && !g_guides[1].selected);

    /* Tap AA: button updates on first frame without triggering immediate background repaint. */
    CHECK(books_menu_action(ANTIALIAS));
    CHECK(g_repaint_requests == 0);
    CHECK(menu.appearance_queued);
    CHECK(ui_settings_index(UI_SETTING_READER_APPEARANCE) == UI_READER_GUIDE_DOTTED);
    books_menu_process();
    CHECK(g_aa_btn.selected && strstr(g_aa_btn.text, "on") != NULL);
    CHECK(menu.displayed_appearance == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));
    CHECK(g_repaint_requests == 0 && books_menu_reflow_deferred());

    /* Arm post-refresh idle timer once display finishes, then flush after debounce window. */
    books_menu_process();
    CHECK(g_repaint_requests == 0 && books_menu_reflow_deferred());
    g_tick += MENU_RESTYLE_DEBOUNCE_MS - 1u;
    books_menu_process();
    CHECK(g_repaint_requests == 0 && books_menu_reflow_deferred());
    g_tick += 1u;
    books_menu_process();
    CHECK(!menu.appearance_queued && !books_menu_reflow_deferred());
    CHECK(g_repaint_requests == 1);
    CHECK(g_last_repaint_appearance == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));
    CHECK(epd_reader_appearance() == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));

    g_settings[UI_SETTING_READER_APPEARANCE] = (uint8_t)(UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS);
    ui.appearance_pending = false;
    books_menu_process();
    CHECK(g_aa_btn.selected && epd_reader_appearance() == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));
    books_menu_close();
}

static void test_rapid_double_toggle_no_inversion(void)
{
    reset_env(false, UI_READER_GUIDE_DOTTED);
    menu.tab = TYPE;
    menu.dirty = true;
    books_menu_process();

    CHECK(books_menu_action(ANTIALIAS));
    books_menu_process();
    CHECK(g_aa_btn.selected && menu_appearance() == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));
    CHECK(g_repaint_requests == 0);

    /* Toggling back to original within debounce window cancels repaint completely (0 repaints!). */
    g_tick += 200u;
    CHECK(books_menu_action(ANTIALIAS));
    books_menu_process();
    CHECK(!g_aa_btn.selected && strstr(g_aa_btn.text, "off") != NULL);
    CHECK(menu_appearance() == UI_READER_GUIDE_DOTTED);
    CHECK(g_repaint_requests == 0);

    /* Even after debounce expires, no redundant INTENT_REPAINT is issued. */
    books_menu_process();
    g_tick += MENU_RESTYLE_DEBOUNCE_MS;
    books_menu_process();
    CHECK(!menu.appearance_queued && g_repaint_requests == 0);
    CHECK(!g_aa_btn.selected && epd_reader_appearance() == UI_READER_GUIDE_DOTTED);
    books_menu_close();
}

static void test_guide_night_and_rollback_sync(void)
{
    reset_env(false, UI_READER_GUIDE_DOTTED);
    menu.tab = TYPE;
    menu.dirty = true;
    books_menu_process();

    CHECK(books_menu_action(GUIDE_SOLID));
    books_menu_process();
    CHECK(g_guides[1].selected && !g_guides[2].selected);
    books_menu_process();
    g_tick += MENU_RESTYLE_DEBOUNCE_MS;
    books_menu_process();
    CHECK(g_repaint_requests == 1);

    ui.appearance_pending = false;
    books_menu_process();
    CHECK(g_guides[2].selected && !g_guides[1].selected);
    CHECK(menu.displayed_appearance == UI_READER_GUIDE_DOTTED);

    g_settings[UI_SETTING_READER_APPEARANCE] = UI_READER_GUIDE_SOLID | UI_READER_ANTIALIAS;
    books_menu_process();
    CHECK(g_aa_btn.selected && g_guides[1].selected);

    menu.tab = PROGRESS;
    menu.built_tab = PROGRESS;
    menu.displayed_appearance = UI_READER_GUIDE_SOLID | UI_READER_ANTIALIAS;
    CHECK(books_menu_action(NEGATIVE));
    unsigned inv_before = g_head.invalidations;
    books_menu_process();
    CHECK(g_head.invalidations > inv_before);
    CHECK(menu.displayed_appearance == (UI_READER_GUIDE_SOLID | UI_READER_ANTIALIAS | UI_READER_NEGATIVE));
    /* On PROGRESS tab (non-preview), appearance stays deferred until menu close / pause. */
    g_tick += 2000u;
    books_menu_process();
    CHECK(menu.appearance_queued && g_repaint_requests == 1);
    /* Pause persists queued appearance so it is never lost on sleep/exit. */
    books_menu_pause();
    CHECK(!menu.appearance_queued);
    CHECK(ui_settings_index(UI_SETTING_READER_APPEARANCE) ==
          (UI_READER_GUIDE_SOLID | UI_READER_ANTIALIAS | UI_READER_NEGATIVE));
}

static void test_issue1_quick_mark_cross_book_and_limit(void)
{
    reset_env(false, UI_READER_GUIDE_DOTTED);
    menu.tab = READER_MENU;
    menu.dirty = true;
    books_menu_process();

    /* Book A already loaded in marks cache */
    g_reader_file = "/sdcard/book/a.epub";
    snprintf(g_marks_loaded_file, sizeof(g_marks_loaded_file), "%s", g_reader_file);
    g_marks_ready = true;
    g_marks_count = 1;

    /* Switch to Book B and tap QUICK_MARK: MUST reload Book B, NEVER write into Book A! */
    g_reader_file = "/sdcard/book/b.epub";
    CHECK(books_menu_action(QUICK_MARK));
    CHECK(strcmp(g_marks_loaded_file, "/sdcard/book/b.epub") == 0);
    CHECK(g_marks_busy && !g_marks_ready);
    CHECK(g_marks_submit_calls == 0);

    /* Finish async load of Book B -> submit goes to Book B */
    g_marks_busy = false;
    g_marks_ready = true;
    g_marks_changed_once = true;
    books_menu_process();
    CHECK(g_marks_submit_calls == 1);
    CHECK(strcmp(g_marks_last_submit_file, "/sdcard/book/b.epub") == 0);
    CHECK(strcmp(g_last_toast, "bookmarked") == 0);

    /* Reaching mark limit surfaces mark_limit notice + toast */
    g_marks_count = BOOKS_MARK_LIMIT;
    g_cur_pos.offset = 999;
    g_notice_calls = 0;
    CHECK(books_menu_action(QUICK_MARK));
    CHECK(g_notice_calls == 1 && strcmp(g_last_notice, "mark_limit") == 0);
    CHECK(strcmp(g_last_toast, "mark_limit") == 0);
    books_menu_close();
}

static void test_issue2_keyboard_hide_restores_y_on_tab_switch(void)
{
    reset_env(false, 0);
    menu.tab = DISPLAY;
    menu.sheet_h = PORTRAIT_SHEET_STANDARD;
    menu.sheet_y = 112;
    g_sheet.y = 112;
    menu.keyboard = &g_keyboard;
    g_keyboard.hidden = false;
    keyboard_hide();
    CHECK(g_keyboard.hidden);
    CHECK(menu.sheet_y == HEIGHT - 108 - PORTRAIT_SHEET_STANDARD);
    CHECK(g_sheet.y == HEIGHT - 108 - PORTRAIT_SHEET_STANDARD);
    books_menu_close();
}

static void test_issue3_queued_appearance_and_rotate_during_reflow(void)
{
    reset_env(false, UI_READER_GUIDE_DOTTED);
    menu.tab = TYPE;
    menu.dirty = true;
    books_menu_process();

    /* Typography change in progress: settings_changed = true */
    g_settings_changed = true;
    CHECK(books_menu_action(ANTIALIAS));
    CHECK(g_notice_calls == 0); /* No spurious save_failed! */
    CHECK(g_repaint_requests == 0);
    CHECK(menu.appearance_queued && menu.queued_appearance == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));
    books_menu_process();
    CHECK(g_aa_btn.selected && strstr(g_aa_btn.text, "on") != NULL);

    /* Reflow finishes -> queued appearance submits after debounce window (or immediately on close). */
    g_settings_changed = false;
    books_menu_process();
    CHECK(menu.appearance_queued && g_repaint_requests == 0);
    g_tick += MENU_RESTYLE_DEBOUNCE_MS;
    books_menu_process();
    CHECK(!menu.appearance_queued);
    CHECK(g_repaint_requests == 1);
    CHECK(g_last_repaint_appearance == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));

    /* Rotation during deferred appearance flushes appearance immediately without deadlock. */
    menu.tab = DISPLAY;
    menu.dirty = true;
    books_menu_process();
    g_settings[UI_SETTING_READER_APPEARANCE] = (uint8_t)(UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS);
    ui.appearance_pending = false;
    CHECK(books_menu_action(NEGATIVE));
    books_menu_process();
    CHECK(menu.appearance_queued && books_menu_reflow_deferred());
    CHECK(books_menu_action(ROTATE));
    CHECK(g_notice_calls == 0 && g_rotate_calls == 0 && menu.rotate_queued);
    CHECK(!books_menu_reflow_deferred());
    books_menu_process();
    CHECK(!menu.appearance_queued && g_repaint_requests == 2 && g_rotate_calls == 1 && g_last_rotate_landscape);

    /* Rotation during reflow queues cleanly without open_failed */
    g_settings_changed = true;
    CHECK(books_menu_action(ROTATE));
    CHECK(g_notice_calls == 0 && g_rotate_calls == 1 && menu.rotate_queued);
    CHECK(!books_menu_reflow_deferred());
    g_settings_changed = false;
    books_menu_process();
    CHECK(!menu.rotate_queued && g_rotate_calls == 2 && g_last_rotate_landscape);
    books_menu_close();
}

static void test_restyle_debounce_landscape_defer_and_coalesce(void)
{
    /* 1. Portrait rapid layout + appearance burst stays deferred, then merges on close. */
    reset_env(false, UI_READER_GUIDE_DOTTED);
    menu.tab = TYPE;
    menu.dirty = true;
    books_menu_process();

    g_settings_changed = true;
    CHECK(books_menu_action(SIZE_UP));
    books_menu_process();
    CHECK(books_menu_reflow_deferred());
    books_menu_process(); /* idle timer armed */
    g_tick += 400u;
    CHECK(books_menu_action(ANTIALIAS)); /* resets debounce window */
    books_menu_process();
    CHECK(books_menu_reflow_deferred() && menu.appearance_queued && g_repaint_requests == 0);
    books_menu_process();
    g_tick += 600u;
    books_menu_process();
    CHECK(books_menu_reflow_deferred()); /* still within 850ms of second tap */

    /* Closing menu immediately lifts defer and coalesces appearance into the single reflow. */
    books_menu_close();
    CHECK(!books_menu_reflow_deferred());
    books_menu_commit_appearance_for_reflow();
    CHECK(!menu.appearance_queued && g_repaint_requests == 0);
    CHECK(ui_settings_index(UI_SETTING_READER_APPEARANCE) == (UI_READER_GUIDE_DOTTED | UI_READER_ANTIALIAS));

    /* 2. Landscape (opaque full-screen menu) defers indefinitely until close or PROGRESS pagination. */
    reset_env(true, UI_READER_GUIDE_DOTTED);
    menu.tab = TYPE;
    menu.dirty = true;
    books_menu_process();
    g_settings_changed = true;
    CHECK(books_menu_action(SIZE_UP));
    CHECK(books_menu_action(ANTIALIAS));
    books_menu_process();
    g_tick += 5000u;
    books_menu_process();
    CHECK(books_menu_reflow_deferred() && menu.appearance_queued && g_repaint_requests == 0);

    /* Switching to PROGRESS lifts defer once pagination activates so page counts update. */
    menu.tab = PROGRESS;
    menu.built_tab = PROGRESS;
    menu.progress_paginating = false;
    CHECK(books_menu_reflow_deferred());
    menu.progress_paginating = true;
    CHECK(!books_menu_reflow_deferred());
    books_menu_close();
}

static void test_issue4_progress_sync_and_gl16_pagination_retry(void)
{
    reset_env(false, 0);
    menu.tab = PROGRESS;
    menu.built_tab = PROGRESS;
    menu.progress_opened_at = 1000u;
    menu.progress_paginating = false;
    g_refresh_done = false;
    g_tick = 1260u;
    g_ui_requests = 0;

    /* At 260ms GL16_FAST (410ms) is still running -> must reschedule retry! */
    books_menu_process();
    CHECK(!menu.progress_paginating && !g_pagination_requested && g_ui_requests > 0);

    /* Once GL16 finishes -> pagination starts! */
    g_refresh_done = true;
    g_tick = 1420u;
    books_menu_process();
    CHECK(menu.progress_paginating && g_pagination_requested);

    /* Reflow changes page/pages while staying in page mode -> triggers build()! */
    unsigned builds_before = g_build_calls;
    g_view.page = 3;
    g_view.pages = 24;
    books_menu_process();
    CHECK(g_build_calls == builds_before + 1);
    CHECK(menu.displayed_page == 3 && menu.displayed_pages == 24);

    /* READER_MENU also syncs when percent updates */
    menu.tab = READER_MENU;
    menu.dirty = true;
    books_menu_process();
    builds_before = g_build_calls;
    g_view.percent = 42;
    books_menu_process();
    CHECK(g_build_calls == builds_before + 1 && menu.displayed_percent == 42);
    books_menu_close();
}

static void test_issue5_and_7_landscape_parity_and_header_no_page0(void)
{
    reset_env(true, UI_READER_GUIDE_DOTTED);
    menu.tab = TYPE;
    menu.dirty = true;
    books_menu_process();
    CHECK(g_guides[2].selected && !g_guides[1].selected);
    CHECK(books_menu_action(GUIDE_SOLID));
    books_menu_process();
    CHECK(g_guides[1].selected && !g_guides[2].selected);

    menu.tab = DISPLAY;
    menu.dirty = true;
    g_prefs.chrome_mode = BOOKS_CHROME_PURE;
    g_prefs.key_swap = 1;
    g_prefs.tap_zone = BOOKS_TAP_SWIPE;
    books_menu_process();
    CHECK(strcmp(g_w_aa.text, "off") == 0);
    CHECK(strcmp(g_w_chrome.text, "chrome_pure") == 0);
    CHECK(strcmp(g_w_key_swap.text, "on") == 0);
    CHECK(strcmp(g_light_val.text, "50%") == 0);
    CHECK(g_tones[1].selected && g_taps[2].selected && !g_taps[3].selected);
    CHECK(books_menu_action(TAP_CURL));
    books_menu_process();
    CHECK(g_prefs.tap_zone == BOOKS_TAP_CURL && g_taps[3].selected && !g_taps[2].selected);
    CHECK(books_menu_action(TAP_VSCROLL));
    books_menu_process();
    CHECK(g_prefs.tap_zone == BOOKS_TAP_VSCROLL && g_taps[4].selected && !g_taps[3].selected);

    /* Header must show percent instead of "page 0" when v->page == 0 */
    g_view.page = 0;
    g_view.percent = 7;
    chapter_update();
    CHECK(strcmp(g_chapter.text, "7%") == 0);
    g_view.page = 5;
    chapter_update();
    CHECK(strcmp(g_chapter.text, "page 5") == 0);
    books_menu_close();
}

static void test_autoturn_intervals_portrait_and_landscape(void)
{
    static const int acts[BOOKS_AUTOTURN_COUNT] = {
        AUTOTURN_OFF, AUTOTURN_5, AUTOTURN_10, AUTOTURN_15, AUTOTURN_20
    };
    static const uint8_t secs[BOOKS_AUTOTURN_COUNT] = { 0u, 5u, 10u, 15u, 20u };
    for (unsigned mode = 0; mode < 2u; ++mode) {
        reset_env(mode != 0u, 0);
        menu.tab = DISPLAY;
        menu.dirty = true;
        books_menu_process();
        CHECK(g_autoturn_sec == 0u && g_autoturn[0].selected);
        for (unsigned k = 1; k < BOOKS_AUTOTURN_COUNT; ++k) CHECK(!g_autoturn[k].selected);

        for (unsigned i = 1; i < BOOKS_AUTOTURN_COUNT; ++i) {
            CHECK(books_menu_action(acts[i]));
            books_menu_process();
            CHECK(g_autoturn_sec == secs[i]);
            CHECK(menu.displayed_autoturn == secs[i]);
            for (unsigned k = 0; k < BOOKS_AUTOTURN_COUNT; ++k)
                CHECK(g_autoturn[k].selected == (k == i));
        }

        /* External stop (e.g. starting Read Aloud) syncs DISPLAY pills back to Off. */
        g_autoturn_sec = 0u;
        books_menu_process();
        CHECK(menu.displayed_autoturn == 0u && g_autoturn[0].selected && !g_autoturn[4].selected);

        CHECK(books_menu_action(AUTOTURN_10));
        books_menu_process();
        CHECK(g_autoturn_sec == 10u && g_autoturn[2].selected);
        CHECK(books_menu_action(AUTOTURN_OFF));
        books_menu_process();
        CHECK(g_autoturn_sec == 0u && g_autoturn[0].selected && !g_autoturn[2].selected);
        books_menu_close();
    }
}

int main(void)
{
    test_portrait_type_aa_instant_update();
    test_rapid_double_toggle_no_inversion();
    test_guide_night_and_rollback_sync();
    test_issue1_quick_mark_cross_book_and_limit();
    test_issue2_keyboard_hide_restores_y_on_tab_switch();
    test_issue3_queued_appearance_and_rotate_during_reflow();
    test_issue4_progress_sync_and_gl16_pagination_retry();
    test_issue5_and_7_landscape_parity_and_header_no_page0();
    test_restyle_debounce_landscape_defer_and_coalesce();
    test_autoturn_intervals_portrait_and_landscape();
    printf("books_reader_antialias: PASS\n");
    return 0;
}
