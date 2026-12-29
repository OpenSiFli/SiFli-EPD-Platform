/* SPDX-License-Identifier: Apache-2.0 */
#include "reader_autoturn.h"
#include "books_ui.h"
#include "books_prefs.h"
#include "reader_controls.h"
#include "reader_curl.h"
#include "reader_vscroll.h"
#include "reader_aloud.h"
#include "../common/reader/reader.h"
#include "../common/reader/reader_note_ui.h"
#include "storage.h"
#include <rtthread.h>
#include <string.h>

enum {
    AUTOTURN_TURN_POLL_MS      = 200u,
    AUTOTURN_PAUSED_POLL_MS    = 1000u,
    AUTOTURN_FIRE_SLOP_MS      = 30u,
    AUTOTURN_EOF_SETTLE_MS     = 1200u,
    AUTOTURN_TURN_MAX_MS       = 5000u,
    AUTOTURN_UNATTENDED_MAX_MS = 30u * 60u * 1000u
};

static struct {
    uint8_t interval_sec;
    lv_timer_t *timer;
    uint32_t accum_ms;
    uint32_t last_tick;
    uint32_t last_user_tick;
    bool turning;
    uint32_t turn_started_tick;
    unsigned pre_page;
    uint32_t pre_revision;
    bool pre_has_anchor;
    document_anchor_t pre_anchor;
    char bound_identity[128];
} s_at;

static uint8_t sanitize_seconds(uint8_t seconds)
{
    switch (seconds) {
    case 5u:
    case 10u:
    case 15u:
    case 20u:
        return seconds;
    default:
        return 0u;
    }
}

static void timer_destroy(void)
{
    if (s_at.timer) {
        lv_timer_delete(s_at.timer);
        s_at.timer = NULL;
    }
}

static void autoturn_schedule(uint32_t delay_ms)
{
    if (!s_at.timer) return;
    if (delay_ms < 20u) delay_ms = 20u;
    lv_timer_set_period(s_at.timer, delay_ms);
    lv_timer_reset(s_at.timer);
    lv_timer_resume(s_at.timer);
}

static void snapshot_position(void)
{
    const ui_reader_view_t *v = ui_reader_view();
    s_at.pre_page = v->page;
    s_at.pre_revision = v->revision;
    s_at.pre_has_anchor = epd_reader_position(&s_at.pre_anchor);
}

static bool position_changed(void)
{
    const ui_reader_view_t *v = ui_reader_view();
    if (v->revision != s_at.pre_revision) return true;
    if (v->page && v->page != s_at.pre_page) return true;
    if (s_at.pre_has_anchor) {
        document_anchor_t cur;
        if (epd_reader_position(&cur) &&
            memcmp(&cur, &s_at.pre_anchor, sizeof(cur)) != 0)
            return true;
    }
    return false;
}

static void stop_internal(bool show_toast, const char *custom_toast)
{
    bool was_active = s_at.interval_sec != 0u;
    timer_destroy();
    s_at.interval_sec = 0u;
    s_at.accum_ms = 0u;
    s_at.last_tick = 0u;
    s_at.last_user_tick = 0u;
    s_at.turning = false;
    s_at.turn_started_tick = 0u;
    s_at.pre_has_anchor = false;
    s_at.bound_identity[0] = '\0';
    if (was_active) {
        reader_footer_refresh();
        if (custom_toast && custom_toast[0])
            epd_app_toast(custom_toast, 2200);
        else if (show_toast)
            epd_app_toast(BR(autoturn_stopped), 1600);
    }
}

static void autoturn_curl_commit_cb(int dir, void *user)
{
    (void)user;
    if (!current || !current->foreground || current->id != UI_PAGE_READER || current->reader_panel)
        return;
    if (!books_aloud_turn(dir))
        ui_reader_turn(dir);
    reader_pipe_commit_bind();
    if (books_service)
        epd_service_ui_request(books_service, 0);
}

static bool is_user_modal_paused(void)
{
    if (!current) return false;
    return current->reader_panel != NULL || current->popup != NULL ||
           epd_reader_note_visible() || reader_curl_active() || reader_vscroll_active();
}

static bool is_paused(void)
{
    if (!current || !current->foreground || current->id != UI_PAGE_READER) return true;
    if (is_user_modal_paused()) return true;
    if (current->reader_rotating || current->reader_rotate_pending || current->reader_reflow_pending)
        return true;
    if (books_aloud_active()) return true;
    if (storage_changing() || pending_page != NAV_IDLE) return true;
    const ui_reader_view_t *v = ui_reader_view();
    if (!v->ready || ui_reader_waiting()) return true;
    return false;
}

static void autoturn_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_at.interval_sec) {
        timer_destroy();
        return;
    }
    if (!reader_session || !current || current->id != UI_PAGE_READER) {
        stop_internal(false, NULL);
        return;
    }
    const ui_reader_view_t *v = ui_reader_view();
    if (v->error[0]) {
        stop_internal(false, NULL);
        return;
    }
    const char *ident = ui_reader_identity();
    if (s_at.bound_identity[0] && ident && strcmp(s_at.bound_identity, ident) != 0) {
        stop_internal(false, NULL);
        return;
    }

    uint32_t now = lv_tick_get();
    uint32_t target_ms = (uint32_t)s_at.interval_sec * 1000u;

    /* While waiting for our triggered page turn to commit and settle: */
    if (s_at.turning) {
        if (!current->foreground || current->reader_panel || current->popup ||
            current->reader_rotating || current->reader_rotate_pending ||
            epd_reader_note_visible() || books_aloud_active()) {
            s_at.turning = false;
            s_at.accum_ms = 0u;
            s_at.last_tick = now;
            if (is_user_modal_paused()) s_at.last_user_tick = now;
            autoturn_schedule(AUTOTURN_PAUSED_POLL_MS);
            return;
        }
        if (reader_curl_active() || reader_vscroll_active() || ui_reader_waiting() || !v->ready) {
            if (lv_tick_elaps(s_at.turn_started_tick) >= AUTOTURN_TURN_MAX_MS) {
                s_at.turning = false;
                s_at.accum_ms = 0u;
                s_at.last_tick = now;
                autoturn_schedule(target_ms);
            } else {
                autoturn_schedule(AUTOTURN_TURN_POLL_MS);
            }
            return;
        }
        if (position_changed()) {
            s_at.turning = false;
            s_at.accum_ms = 0u;
            s_at.last_tick = now;
            /* Enter full unbroken sleep interval (5/10/15/20 s) for DEEP standby. */
            autoturn_schedule(target_ms);
            return;
        }
        if ((lv_refreshing_done() && lv_tick_elaps(s_at.turn_started_tick) >= AUTOTURN_EOF_SETTLE_MS) ||
            lv_tick_elaps(s_at.turn_started_tick) >= AUTOTURN_TURN_MAX_MS) {
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
            rt_kprintf("books autoturn: eof page=%u\n", v->page);
#endif
            stop_internal(false, BR(autoturn_eof));
            return;
        }
        autoturn_schedule(AUTOTURN_TURN_POLL_MS);
        return;
    }

    /* Hold & reset countdown cleanly while modal/menu/popup/rotation/curl is active. */
    if (is_paused()) {
        if (is_user_modal_paused()) s_at.last_user_tick = now;
        s_at.accum_ms = 0u;
        s_at.last_tick = now;
        autoturn_schedule(AUTOTURN_PAUSED_POLL_MS);
        return;
    }

    /* Fall-asleep safety cap: stop after 30 min with no user interaction so
     * Auto-Lock and system Deep Sleep can engage instead of draining the battery. */
    if (s_at.last_user_tick && lv_tick_elaps(s_at.last_user_tick) >= AUTOTURN_UNATTENDED_MAX_MS) {
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
        rt_kprintf("books autoturn: unattended timeout page=%u\n", v->page);
#endif
        stop_internal(false, BR(autoturn_timeout));
        return;
    }

    if (!s_at.last_tick) {
        s_at.last_tick = now;
        autoturn_schedule(target_ms);
        return;
    }
    uint32_t dt = now - s_at.last_tick;
    s_at.last_tick = now;
    if (dt > target_ms) dt = target_ms;
    s_at.accum_ms += dt;

    if (s_at.accum_ms + AUTOTURN_FIRE_SLOP_MS < target_ms) {
        autoturn_schedule(target_ms - s_at.accum_ms);
        return;
    }

    /* Fast end-of-book check before firing a turn. */
    if (v->pages > 0u && !v->indexing && v->page >= v->pages) {
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
        rt_kprintf("books autoturn: eof page=%u/%u\n", v->page, v->pages);
#endif
        stop_internal(false, BR(autoturn_eof));
        return;
    }

    /* Wait until panel refresh is idle unless curl keep-alive pipe is ready. */
    if (!lv_refreshing_done() && !epd_app_direct_pipe_active()) {
        autoturn_schedule(AUTOTURN_TURN_POLL_MS);
        return;
    }

    /* Refresh LVGL inactivity once per page turn (5..20 s < 60 s min lock timeout)
     * so Screen Lock doesn't interrupt without needing any mid-interval wakeups. */
    lv_display_trigger_activity(NULL);

    snapshot_position();
    bool dispatched_curl = false;
    if (books_prefs_get()->tap_zone == BOOKS_TAP_CURL &&
        current->screen && current->reader_body) {
        dispatched_curl = reader_curl_animate_turn_ex(
            current->screen, current->reader_body, +1,
            (lv_obj_get_height(current->screen) * 78) / 100, true,
            autoturn_curl_commit_cb, NULL);
        if (!dispatched_curl) {
            bool at_edge = false;
            epd_reader_page_surface_t nbr;
            (void)epd_reader_neighbor_acquire(+1, &nbr, &at_edge);
            epd_reader_neighbor_release();
            if (at_edge) {
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
                rt_kprintf("books autoturn: eof edge page=%u\n", v->page);
#endif
                stop_internal(false, BR(autoturn_eof));
                return;
            }
        }
    }
    if (!dispatched_curl) {
        reader_vscroll_cancel(false);
        ui_reader_turn(+1);
        if (books_service) epd_service_ui_request(books_service, 0);
    }
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    rt_kprintf("books autoturn: turn page=%u interval=%us curl=%u\n",
               v->page, (unsigned)s_at.interval_sec, (unsigned)dispatched_curl);
#endif
    s_at.turning = true;
    s_at.turn_started_tick = now;
    s_at.accum_ms = 0u;
    s_at.last_tick = now;
    autoturn_schedule(AUTOTURN_TURN_POLL_MS);
}

uint8_t books_autoturn_seconds(void)
{
    return s_at.interval_sec;
}

bool books_autoturn_active(void)
{
    return s_at.interval_sec != 0u;
}

void books_autoturn_set(uint8_t seconds, bool show_toast)
{
    uint8_t clean = sanitize_seconds(seconds);
    if (!clean) {
        stop_internal(show_toast, NULL);
        return;
    }
    if (!reader_session || !current || current->id != UI_PAGE_READER) {
        stop_internal(false, NULL);
        return;
    }
    if (books_aloud_active())
        books_aloud_stop();

    uint32_t now = lv_tick_get();
    s_at.interval_sec = clean;
    s_at.accum_ms = 0u;
    s_at.last_tick = now;
    s_at.last_user_tick = now;
    s_at.turning = false;
    s_at.turn_started_tick = 0u;
    s_at.pre_has_anchor = false;
    const char *ident = ui_reader_identity();
    snprintf(s_at.bound_identity, sizeof(s_at.bound_identity), "%s", ident ? ident : "");

    lv_display_trigger_activity(NULL);
    uint32_t init_delay = is_paused() ? AUTOTURN_PAUSED_POLL_MS : (uint32_t)clean * 1000u;
    if (!s_at.timer)
        s_at.timer = lv_timer_create(autoturn_tick_cb, init_delay, NULL);
    else
        autoturn_schedule(init_delay);

    reader_footer_refresh();
#if !defined(BUILD_DLMODULE) || (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    rt_kprintf("books autoturn: set=%us\n", (unsigned)clean);
#endif
    if (show_toast) {
        char msg[64];
        EPD_FMT_books_reader_autoturn_started(msg, sizeof(msg), (unsigned)clean);
        epd_app_toast(msg, 1800);
    }
}

void books_autoturn_stop(bool show_toast)
{
    stop_internal(show_toast, NULL);
}

void books_autoturn_reset(void)
{
    if (!s_at.interval_sec) return;
    uint32_t now = lv_tick_get();
    s_at.accum_ms = 0u;
    s_at.last_tick = now;
    s_at.last_user_tick = now;
    s_at.turning = false;
    uint32_t delay = is_paused() ? AUTOTURN_PAUSED_POLL_MS : (uint32_t)s_at.interval_sec * 1000u;
    autoturn_schedule(delay);
}
