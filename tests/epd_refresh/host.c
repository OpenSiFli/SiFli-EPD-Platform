#include "epd_refresh.h"
#include "app_card.h"
#include "epd_waveform.h"
#ifdef LCD_USING_EPD_E0470A03_V10_57
#include "epd_display_chunks.h"
#endif
#include "gui_app_int.h"
#include "app_service_internal.h"
#include "platform/epd_memory_manager.h"
#include "epd_power.h"
#include "ui_shell.h"
#include "rtm.h"
#include "src/display/lv_display_private.h"
#include "src/misc/lv_timer_private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "%s:%d: %s (tick=%u, frames=%u)\n", __FILE__, __LINE__, \
            #condition, (unsigned)lv_tick_get(), frames); exit(1); } } while (0)

bool epd_app_reader_landscape(lv_obj_t *screen, bool enabled);
bool epd_app_animation_begin(lv_obj_t *screen);
bool epd_app_animation_begin_ex(lv_obj_t *screen, uint32_t flags);
void epd_app_animation_end(lv_obj_t *screen);
bool epd_app_direct_pipe_begin(lv_obj_t *screen, uint32_t flags);
bool epd_app_direct_pipe_active(void);
void epd_app_direct_pipe_blit_l8(const uint8_t *pixels, uint32_t stride,
                                 uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_app_direct_pipe_stroke(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                uint16_t radius, bool want_white,
                                int32_t clip_x0, int32_t clip_y0,
                                int32_t clip_x1, int32_t clip_y1);
uint32_t epd_app_direct_pipe_vscroll(uint16_t vx, uint16_t vy,
                                     uint16_t vw, uint16_t vh,
                                     const uint64_t *strip_bits,
                                     uint16_t strip_w,
                                     uint16_t ring_words,
                                     int32_t scroll_y);
void epd_app_direct_pipe_commit(void);
void epd_app_direct_pipe_end(lv_obj_t *screen, bool settle);

enum { WIDTH = 80, HEIGHT = 96, ROWS = 40 };
static lv_display_t *display;
static lv_obj_t *screen, *slider;
static lv_indev_t *pointer;
static host_lifecycle_t lifecycle;
static gui_runing_app_t active_app = {"Main"};
static unsigned frames, ready_calls, refresh_starts, chunks;
static unsigned portrait_chunks, landscape_chunks, sdk_flushes;
static bool panel_busy, pointer_down, queued_last;
static bool shell_modal, card_prompt;
static bool panel_succeeded = true;
static bool prepare_enabled;
static bool pipe_allow, pipe_on, pipe_aborting, pipe_abort_async, pipe_drop_after_first_chunk;
static bool pipe_dither_on;
static uint8_t pipe_last_b, pipe_last_w, pipe_last_pre;
static unsigned pipe_commits, pipe_ends, pipe_chunks, pipe_strokes, pipe_vscrolls, pipe_vshifts, pipe_clear_polish_calls;
static uint32_t pipe_l8_pixels;
static uint16_t vshift_last_vx, vshift_last_vy, vshift_last_vw, vshift_last_vh;
static int32_t vshift_last_dy;
static unsigned pending_chunks, discarded_frames;
static uint32_t last_rail_keepalive;
static EpdDrawMode last_mode;
#ifdef EPD_DISPLAY_CHUNKS
static epd_frame_transition_t last_transition;
#endif
static uint32_t submitted_at;
_Alignas(32) static uint8_t buffer_a[WIDTH * ROWS];
_Alignas(32) static uint8_t buffer_b[WIDTH * ROWS];

void app_schedule_set_anim_hook(host_lifecycle_t hook) { lifecycle = hook; }
gui_runing_app_t *gui_app_get_actived(void) { return &active_app; }
const subpage_node_t *app_schedule_get_this_page(void) { return NULL; }
epd_memory_owner_t app_module_owner_acquire(const char *id) { (void)id; return EPD_MEMORY_OWNER_INVALID; }
bool epd_memory_owner_is_current_account(epd_memory_owner_t owner) { (void)owner; return false; }
void epd_memory_owner_release_trusted(epd_memory_owner_t owner) { (void)owner; }
void *rt_thread_self(void) { return NULL; }
void *rt_thread_find(const char *name) { (void)name; return NULL; }
void app_service_ui_signal(uint32_t events) { CHECK(events == EPD_SERVICE_UI_DISPLAY); }
void epd_power_notify(void) {}
bool ui_shell_modal_visible(void) { return shell_modal; }
bool app_card_prompt_visible(void) { return card_prompt; }
bool lv_refreshing_done(void) { return !panel_busy; }
bool epd_panel_last_frame_succeeded(void) { CHECK(!panel_busy); return panel_succeeded; }
void epd_wave_submit_frame(EpdDrawMode mode) { last_mode = mode; }
#ifdef EPD_DISPLAY_CHUNKS
void epd_display_stage_frame(const uint8_t *phases, uint8_t count, epd_frame_transition_t transition)
{
    CHECK(!phases && !count);
    CHECK(transition >= EPD_FRAME_NORMAL && transition <= EPD_FRAME_READER_TURN);
    last_transition = transition;
}
#endif
void epd_display_set_pending(bool pending) {
#ifdef LCD_USING_EPD_E0470A03
    CHECK(0);
#endif
    (void)pending;
}
void epd_display_queue_chunk(const void *pixels, uint32_t stride, bool first, bool last)
{
#ifdef LCD_USING_EPD_E0470A03
    CHECK(0);
#endif
    CHECK(pixels && stride);
    (void)first;
    queued_last = last;
    ++chunks;
}
bool epd_display_prepare_init(void) { return prepare_enabled; }
bool epd_display_can_prepare(void) { return prepare_enabled && (!pipe_on || pipe_aborting); }
bool epd_display_can_direct(void) { return prepare_enabled && !panel_busy && !pipe_on; }
bool epd_display_prepared_in_flight(void) { return false; }
void epd_display_set_rail_keepalive_ms(uint32_t ms)
{
    CHECK(ms == 0 || ms == 250 || ms == 400 || ms == 1250);
    last_rail_keepalive = ms;
}
void epd_display_set_vcom_keepalive_ms(uint32_t ms)
{
    CHECK(ms == 0 || ms == 150);
}
static void prepare_chunk(const uint8_t *pixels, uint32_t stride,
                          uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1,
                          bool landscape, unsigned bytes_per_pixel)
{
    int32_t hor = lv_display_get_horizontal_resolution(display);
    int32_t ver = lv_display_get_vertical_resolution(display);
    CHECK(prepare_enabled && pixels && x0 <= x1 && y0 <= y1);
    CHECK(stride >= bytes_per_pixel * (uint32_t)(x1 - x0 + 1));
    CHECK((int32_t)x1 < hor && (int32_t)y1 < ver);
    CHECK(lv_display_get_rotation(display) == (landscape ? LV_DISPLAY_ROTATION_270 : LV_DISPLAY_ROTATION_0));
    ++pending_chunks;
    ++chunks;
}
void epd_display_prepare_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                    uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    prepare_chunk(pixels, stride, x0, y0, x1, y1, false, 1);
    ++portrait_chunks;
}
void epd_display_prepare_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                     uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    prepare_chunk(pixels, stride, x0, y0, x1, y1, true, 1);
    ++landscape_chunks;
}
void epd_display_direct_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                   uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    CHECK(epd_display_can_direct());
    epd_display_prepare_l8_portrait(pixels, stride, x0, y0, x1, y1);
}
void epd_display_direct_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                    uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    CHECK(epd_display_can_direct());
    epd_display_prepare_l8_landscape(pixels, stride, x0, y0, x1, y1);
}
void epd_display_discard_prepared(void)
{
    CHECK(prepare_enabled && pending_chunks);
    pending_chunks = 0;
    ++discarded_frames;
}
static unsigned prepare_binary_sets;
void epd_display_set_prepare_binary(bool enable) { if (enable) ++prepare_binary_sets; }
void epd_display_submit_prepared(EpdDrawMode mode)
{
    CHECK(prepare_enabled && pending_chunks && !panel_busy);
    pending_chunks = 0;
    panel_busy = true;
    last_mode = mode;
    submitted_at = lv_tick_get();
    ++frames;
}
bool epd_display_pipe_begin(uint8_t drive_b, uint8_t drive_w, uint8_t pre_b)
{
    if (!pipe_allow || panel_busy || pipe_on) return false;
    pipe_last_b = drive_b;
    pipe_last_w = drive_w;
    pipe_last_pre = pre_b;
    pipe_dither_on = false;
    pipe_on = true;
    return true;
}
bool epd_display_pipe_active(void) { return pipe_on; }
void epd_display_pipe_set_dither(bool enable) { if (pipe_on) pipe_dither_on = enable; }
void epd_display_pipe_set_continuous(bool enable) { (void)enable; }
void epd_display_pipe_set_dc_balanced(bool enable) { (void)enable; }
uint32_t epd_display_pipe_subframe(void) { return pipe_on ? 1u : 0u; }
bool epd_display_pipe_wait_vsync(uint32_t stride_sf, uint32_t timeout_ms)
{
    (void)stride_sf; (void)timeout_ms;
    return pipe_on;
}
void epd_display_pipe_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                  uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    CHECK(pixels && stride && x0 <= x1 && y0 <= y1);
    if (!pipe_on) return;
    ++pipe_chunks;
    pipe_l8_pixels += (uint32_t)(x1 - x0 + 1u) * (uint32_t)(y1 - y0 + 1u);
    if (pipe_drop_after_first_chunk) { pipe_on = false; pipe_drop_after_first_chunk = false; }
}
void epd_display_pipe_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                   uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    CHECK(pixels && stride && x0 <= x1 && y0 <= y1);
    if (!pipe_on) return;
    ++pipe_chunks;
    if (pipe_drop_after_first_chunk) { pipe_on = false; pipe_drop_after_first_chunk = false; }
}
void epd_display_pipe_stroke_portrait(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                      uint16_t radius, bool want_white,
                                      int32_t clip_x0, int32_t clip_y0,
                                      int32_t clip_x1, int32_t clip_y1)
{
    (void)x0; (void)y0; (void)x1; (void)y1; (void)radius; (void)want_white;
    (void)clip_x0; (void)clip_y0; (void)clip_x1; (void)clip_y1;
    if (!pipe_on) return;
    ++pipe_strokes;
}
void epd_display_pipe_stroke_landscape(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                       uint16_t radius, bool want_white,
                                       int32_t clip_x0, int32_t clip_y0,
                                       int32_t clip_x1, int32_t clip_y1)
{
    (void)x0; (void)y0; (void)x1; (void)y1; (void)radius; (void)want_white;
    (void)clip_x0; (void)clip_y0; (void)clip_x1; (void)clip_y1;
    if (!pipe_on) return;
    ++pipe_strokes;
}
#ifdef EPD_DISPLAY_CHUNKS
uint32_t epd_display_pipe_curl_frame(bool landscape, uint16_t canvas_x, uint16_t canvas_y,
                                     const epd_display_curl_geom_t *cur,
                                     const epd_display_curl_geom_t *prev,
                                     int dir,
                                     const epd_display_curl_page_t *top_page,
                                     const epd_display_curl_page_t *bot_page)
{
    (void)landscape; (void)canvas_x; (void)canvas_y; (void)cur; (void)prev;
    (void)dir; (void)top_page; (void)bot_page;
    if (!pipe_on) return 0u;
    ++pipe_chunks;
    return 1u;
}
uint32_t epd_display_pipe_vscroll_portrait(uint16_t vx, uint16_t vy,
                                           uint16_t vw, uint16_t vh,
                                           const uint64_t *strip_bits,
                                           uint16_t strip_w,
                                           uint16_t ring_words,
                                           int32_t scroll_y)
{
    (void)vx; (void)vy; (void)vw; (void)vh;
    (void)strip_bits; (void)strip_w; (void)ring_words; (void)scroll_y;
    if (!pipe_on) return 0u;
    ++pipe_vscrolls;
    return 1u;
}
bool epd_display_pipe_vshift_portrait(uint16_t vx, uint16_t vy,
                                      uint16_t vw, uint16_t vh,
                                      int32_t delta_y)
{
    if (!pipe_on || vw == 0u || vh == 0u || delta_y == 0) return false;
    ++pipe_vshifts;
    vshift_last_vx = vx;
    vshift_last_vy = vy;
    vshift_last_vw = vw;
    vshift_last_vh = vh;
    vshift_last_dy = delta_y;
    return true;
}
#endif
void epd_display_pipe_commit(void)
{
    if (!pipe_on) return;
    ++pipe_commits;
}
void epd_display_pipe_request_stop(bool polish_after) { (void)polish_after; }
void epd_display_pipe_abort(void)
{
    if (!pipe_on) return;
    if (pipe_abort_async) { pipe_aborting = true; ++pipe_ends; }
    else { pipe_on = false; pipe_aborting = false; ++pipe_ends; }
}
void epd_display_pipe_end(bool polish_after) { CHECK(pipe_on); (void)polish_after; pipe_on = false; ++pipe_ends; }
void epd_display_clear_fast_polish(void) { ++pipe_clear_polish_calls; }
void host_timer_ready(lv_timer_t *timer)
{
    ++ready_calls;
    lv_timer_ready(timer);
}
static void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *pixels)
{
    (void)pixels;
    CHECK(!panel_busy);
    CHECK(lv_display_get_rotation(disp) == LV_DISPLAY_ROTATION_0);
    CHECK(area->x1 >= 0 && area->y1 >= 0 && area->x2 < WIDTH && area->y2 < HEIGHT);
    ++sdk_flushes;
#ifdef LCD_USING_EPD_E0470A03
    queued_last = lv_display_flush_is_last(disp);
    ++chunks;
#endif
    CHECK(queued_last == (bool)lv_display_flush_is_last(disp));
    if (queued_last) {
        panel_busy = true;
        submitted_at = lv_tick_get();
        ++frames;
    } else lv_display_flush_ready(disp);
}
static void wait_flush(lv_display_t *disp)
{
    (void)disp;
    /* A normal gated refresh must never wait for a held final chunk. */
    CHECK(!panel_busy);
}
static void refresh_event(lv_event_t *event)
{
    (void)event;
    ++refresh_starts;
}
static lv_point_t pointer_pt = {30, 12};
static void read_pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = pointer_pt;
    data->state = pointer_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
static void tick(unsigned milliseconds)
{
    for (unsigned i = 0; i < milliseconds; ++i) {
        lv_tick_inc(1);
        (void)lv_timer_handler();
    }
}
static void complete(void)
{
    panel_busy = false;
    lv_display_flush_ready(display);
    epd_refresh_process();
}
static void fail_complete(void)
{
    panel_succeeded = false;
    panel_busy = false;
    lv_display_flush_ready(display);
    /* Leave observation and retry scheduling to the production timers. */
}
static void hide_pill_on_scroll(lv_event_t *event)
{
    lv_obj_t *pill = lv_event_get_user_data(event);
    if (pill && !lv_obj_has_flag(pill, LV_OBJ_FLAG_HIDDEN))
        lv_obj_add_flag(pill, LV_OBJ_FLAG_HIDDEN);
}
static void dirty(void)
{
    const lv_area_t area = {4, 45, 30, 60};
    lv_obj_invalidate_area(screen, &area);
}
static void setup(void)
{
    lv_init();
    lv_tick_inc(1000);
    display = lv_display_create(WIDTH, HEIGHT);
    lv_display_set_buffers(display, buffer_a, buffer_b, sizeof(buffer_a), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    lv_display_set_flush_wait_cb(display, wait_flush);
    screen = lv_display_get_screen_active(display);
    slider = lv_slider_create(screen);
    lv_obj_set_pos(slider, 5, 5);
    lv_obj_set_size(slider, 65, 15);
    pointer = lv_indev_create();
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer, read_pointer);
    lv_timer_pause(lv_indev_get_read_timer(pointer));
    epd_refresh_init();
    CHECK(lifecycle);
    lifecycle(screen, GUI_APP_MSG_ONRESUME);
    lv_display_add_event_cb(display, refresh_event, LV_EVENT_REFR_START, NULL);
    epd_refresh_process();
    for (unsigned i = 0; i < 201 && !frames; ++i) tick(1);
    CHECK(frames == 1 && chunks >= 2);
    complete();
    tick(1);
    CHECK(epd_refresh_idle());
    CHECK(last_mode == EPD_DRAW_MODE_AUTO);
    /* Start from a recent actual submission, not an already expired timer. */
    dirty();
    lv_refr_now(display);
    CHECK(frames == 2);
    complete();
    tick(1);
    ready_calls = refresh_starts = 0;
}
static void expect_prompt(unsigned previous)
{
    uint32_t start = lv_tick_get();
    tick(2);
    if (frames == previous) {
        while (frames == previous && lv_tick_elaps(start) < 250) tick(1);
        fprintf(stderr, "Pending frame waited %u ms after becoming eligible\n",
                (unsigned)lv_tick_elaps(start));
    }
    CHECK(frames == previous + 1);
    CHECK(lv_tick_elaps(start) <= 2);
    CHECK(last_mode == EPD_DRAW_MODE_AUTO);
}
static void begin_slider_frame(void)
{
    pointer_down = true;
    lv_indev_read(pointer);
    dirty();
    lv_refr_now(display);
    CHECK(frames == 3);
    complete();
    tick(1);
    ready_calls = 0;
}

static void check_rotation(lv_display_rotation_t rotation)
{
    bool landscape = rotation == LV_DISPLAY_ROTATION_270;
    CHECK(lv_display_get_rotation(display) == rotation);
    CHECK(lv_display_get_horizontal_resolution(display) == (landscape ? HEIGHT : WIDTH));
    CHECK(lv_display_get_vertical_resolution(display) == (landscape ? WIDTH : HEIGHT));
}

static void expect_orientation_frame(lv_display_rotation_t rotation, EpdDrawMode mode)
{
    bool landscape = rotation == LV_DISPLAY_ROTATION_270;
    unsigned before = frames, portrait = portrait_chunks, native = landscape_chunks, sdk = sdk_flushes;
    check_rotation(rotation);
    tick(2);
    CHECK(frames == before + 1 && panel_busy && last_mode == mode);
    CHECK((portrait_chunks > portrait) == (prepare_enabled && !landscape));
    CHECK((landscape_chunks > native) == landscape);
    CHECK((sdk_flushes > sdk) == !prepare_enabled);
    complete();
}

static void check_temporary_portrait(bool *visible)
{
    *visible = true;
    epd_refresh_update_orientation();
    expect_orientation_frame(LV_DISPLAY_ROTATION_0, EPD_DRAW_MODE_FULL);
    *visible = false;
    epd_refresh_update_orientation();
    expect_orientation_frame(LV_DISPLAY_ROTATION_270, EPD_DRAW_MODE_FULL);
}

static void check_reader_landscape(void)
{
    check_rotation(LV_DISPLAY_ROTATION_0);
    CHECK(epd_app_reader_landscape(screen, true));
    expect_orientation_frame(LV_DISPLAY_ROTATION_270, EPD_DRAW_MODE_FULL);
    check_temporary_portrait(&shell_modal);
    check_temporary_portrait(&card_prompt);

    lv_obj_t *lock_screen = lv_obj_create(NULL);
    epd_refresh_set_locked(true);
    check_rotation(LV_DISPLAY_ROTATION_0);
    lv_screen_load(lock_screen);
    lifecycle(lock_screen, GUI_APP_MSG_ONRESUME);
    epd_refresh_request_interaction();
    expect_orientation_frame(LV_DISPLAY_ROTATION_0, EPD_DRAW_MODE_AUTO);
    lv_screen_load(screen);
    lifecycle(screen, GUI_APP_MSG_ONRESUME);
    check_rotation(LV_DISPLAY_ROTATION_0);
    epd_refresh_set_locked(false);
    expect_orientation_frame(LV_DISPLAY_ROTATION_270, EPD_DRAW_MODE_FULL);

    lv_obj_t *other_screen = lv_obj_create(NULL);
    lv_screen_load(other_screen);
    lifecycle(other_screen, GUI_APP_MSG_ONSTART);
    lifecycle(other_screen, GUI_APP_MSG_ONRESUME);
    expect_orientation_frame(LV_DISPLAY_ROTATION_0, EPD_DRAW_MODE_FULL);
}

static void check_reader_landscape_fallback(void)
{
    unsigned before = frames;
    CHECK(!epd_app_reader_landscape(screen, true));
    epd_refresh_update_orientation();
    check_rotation(LV_DISPLAY_ROTATION_0);
    tick(2);
    CHECK(frames == before);
    dirty();
    expect_orientation_frame(LV_DISPLAY_ROTATION_0, EPD_DRAW_MODE_AUTO);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *name = argv[1];
    prepare_enabled = strstr(name, "prepared") != NULL;
    setup();
    if (!strcmp(name, "reader_landscape_prepared")) {
        check_reader_landscape();
    } else if (!strcmp(name, "reader_landscape_fallback")) {
        check_reader_landscape_fallback();
    } else if (!strcmp(name, "native_frame") || !strcmp(name, "chunk_frame")) {
        dirty(); lv_refr_now(display);
        CHECK(frames == 3);
        CHECK(last_mode == EPD_DRAW_MODE_AUTO); complete();
        epd_refresh_request_full();
        lv_refr_now(display);
        CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_FULL); complete();
    } else if (!strcmp(name, "app_switch") || !strcmp(name, "app_switch_prepared")) {
        lv_obj_t *weather = lv_obj_create(NULL);
        lv_obj_t *detail = lv_obj_create(NULL);
        strcpy(active_app.id, "weather");
        lv_screen_load(weather);
        lifecycle(weather, GUI_APP_MSG_ONRESUME);
        lv_refr_now(display);
        /* Cross-app switches render directly in one 16-gray AUTO (GL16_FAST) pass. */
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_AUTO);
        complete();
        /* Same-app subpage navigation stays crisp 16-gray AUTO and cancels prior settle. */
        lv_screen_load(detail);
        lifecycle(detail, GUI_APP_MSG_ONRESUME);
        lv_refr_now(display);
        CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_AUTO);
        /* A temporary return to Main while the previous frame is busy must
         * discard its transient prepared frame and switch cleanly to calendr. */
        strcpy(active_app.id, "Main");
        lv_screen_load(screen);
        lifecycle(screen, GUI_APP_MSG_ONRESUME);
        if (prepare_enabled) {
            lv_refr_now(display);
            CHECK(frames == 4 && pending_chunks);
        }
        strcpy(active_app.id, "calendr");
        lv_screen_load(weather);
        lifecycle(weather, GUI_APP_MSG_ONRESUME);
        if (prepare_enabled) {
            CHECK(discarded_frames == 1 && !pending_chunks);
            lv_refr_now(display);
            CHECK(frames == 4 && pending_chunks);
        }
        complete(); lv_refr_now(display);
        CHECK(frames == 5 && last_mode == EPD_DRAW_MODE_AUTO);
        complete();
        strcpy(active_app.id, "Main");
        lv_screen_load(screen);
        lifecycle(screen, GUI_APP_MSG_ONRESUME);
        lv_refr_now(display);
        /* Returning Home uses a single 16-gray AUTO pass with zero secondary settle flash. */
        CHECK(frames == 6 && last_mode == EPD_DRAW_MODE_AUTO);
#ifdef EPD_DISPLAY_CHUNKS
        CHECK(last_transition == EPD_FRAME_NORMAL);
#endif
        complete();
        tick(400);
        CHECK(frames == 6);
        /* Subsequent rapid cross-app switches stay single-pass AUTO without secondary settle. */
        const char *seq[] = {"weather", "Main", "calendr", "books"};
        for (unsigned i = 0; i < 4; ++i) {
            strcpy(active_app.id, seq[i]);
            lv_screen_load(i == 1 ? screen : weather);
            lifecycle(i == 1 ? screen : weather, GUI_APP_MSG_ONRESUME);
            lv_refr_now(display);
            CHECK(frames == 7 + i);
            CHECK(last_mode == EPD_DRAW_MODE_AUTO);
#ifdef EPD_DISPLAY_CHUNKS
            CHECK(last_transition == EPD_FRAME_NORMAL);
#endif
            complete();
        }
        tick(400);
        CHECK(frames == 10);
        lv_obj_invalidate(weather); lv_refr_now(display);
        CHECK(frames == 11 && last_mode == EPD_DRAW_MODE_AUTO);
    } else if (!strncmp(name, "retry_", 6)) {
        bool locked_case = strstr(name, "locked") != NULL;
        if (locked_case) { epd_refresh_set_locked(true); epd_refresh_request_interaction(); }
        dirty(); lv_refr_now(display);
        CHECK(frames == 3);
        if (!strcmp(name, "retry_newer_prepared") || !strcmp(name, "retry_newer_dirty")) {
            dirty();
            if (prepare_enabled) { lv_refr_now(display); CHECK(pending_chunks); }
            CHECK(frames == 3);
            fail_complete(); tick(2);
            CHECK(frames == 4 && !pending_chunks && !discarded_frames);
            fail_complete(); tick(2);
            CHECK(frames == 5 && last_mode == EPD_DRAW_MODE_FULL);
            fail_complete(); tick(1000);
            CHECK(frames == 5 && epd_refresh_idle());
        } else if (!strcmp(name, "retry_maintenance")) {
            epd_refresh_set_maintenance(true);
            fail_complete(); tick(1000);
            CHECK(frames == 3 && epd_refresh_idle() && !panel_succeeded);
            epd_refresh_set_maintenance(false);
            tick(1000); CHECK(frames == 3);
            dirty(); tick(2); CHECK(frames == 4);
        } else {
            fail_complete();
            CHECK(!display->inv_p);
            if (!strcmp(name, "retry_maintenance_queued")) {
                CHECK(!epd_refresh_idle());
                epd_refresh_set_maintenance(true);
                tick(1000); CHECK(frames == 3 && epd_refresh_idle());
                epd_refresh_set_maintenance(false);
            }
            tick(2);
            CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_FULL && panel_busy);
            if (strstr(name, "external_during_retry")) {
                dirty();
                if (prepare_enabled) { lv_refr_now(display); CHECK(pending_chunks); }
                fail_complete(); tick(2); CHECK(frames == 5);
                fail_complete(); tick(2);
                CHECK(frames == 6 && last_mode == EPD_DRAW_MODE_FULL);
                fail_complete(); tick(1000);
                CHECK(frames == 6 && epd_refresh_idle());
            } else if (strstr(name, "success")) {
                panel_succeeded = true; complete(); tick(1000);
                CHECK(frames == 4 && epd_refresh_idle());
            } else {
                fail_complete(); tick(1000);
                CHECK(frames == 4 && epd_refresh_idle());
                unsigned stopped_starts = refresh_starts;
                tick(EPD_REFRESH_LOCK_INTERVAL_MS + 10);
                CHECK(frames == 4 && refresh_starts == stopped_starts);
                /* An explicit interaction without dirty must not restart recovery. */
                epd_refresh_request_interaction(); tick(2); CHECK(frames == 4);
                dirty(); tick(2); CHECK(frames == 5);
                fail_complete(); tick(2);
                CHECK(frames == 6 && last_mode == EPD_DRAW_MODE_FULL);
                fail_complete(); tick(1000);
                CHECK(frames == 6 && epd_refresh_idle());
            }
        }
    } else if (!strcmp(name, "idle_dirty")) {
        dirty();
        expect_prompt(2);
    } else if (!strcmp(name, "busy_release") || !strcmp(name, "flushing_gate") ||
               !strcmp(name, "sdk_busy_gate")) {
        dirty();
        lv_refr_now(display);
        CHECK(frames == 3);
        ready_calls = 0;
        dirty();
        epd_refresh_request_interaction();
        if (!strcmp(name, "flushing_gate")) panel_busy = false;
        if (!strcmp(name, "sdk_busy_gate")) lv_display_flush_ready(display);
        tick(30);
        CHECK(frames == 3 && ready_calls == 0 && !epd_refresh_update_due());
        /* Hardware completion is observed by the normal handoff timer. */
        panel_busy = false;
        lv_display_flush_ready(display);
        expect_prompt(3);
    } else if (!strcmp(name, "maintenance") || !strcmp(name, "maintenance_rearm") ||
               !strcmp(name, "maintenance_paused")) {
        dirty();
        if (strcmp(name, "maintenance")) epd_refresh_process();
        epd_refresh_set_maintenance(true);
        if (!strcmp(name, "maintenance_paused")) lv_obj_invalidate(screen);
        epd_refresh_request_interaction();
        unsigned ready = ready_calls;
        tick(30);
        CHECK(frames == 2 && ready_calls == ready);
        epd_refresh_set_maintenance(false);
        expect_prompt(2);
    } else if (!strcmp(name, "lock_deadline")) {
        epd_refresh_set_locked(true);
        dirty();
        tick(EPD_REFRESH_LOCK_INTERVAL_MS - 2);
        CHECK(frames == 2 && ready_calls == 0);
        expect_prompt(2);
    } else if (!strcmp(name, "lock_interaction")) {
        epd_refresh_set_locked(true);
        dirty();
        tick(30);
        CHECK(frames == 2 && ready_calls == 0);
        epd_refresh_request_interaction();
        expect_prompt(2);
        complete();
        dirty();
        tick(30);
        CHECK(frames == 3);
    } else if (!strcmp(name, "lock_hold")) {
        const lv_area_t status = {0, 0, WIDTH - 1, 25};
        epd_refresh_status_area(screen, &status);
        epd_refresh_set_locked(true);
        lv_obj_invalidate_area(screen, &status);
        epd_refresh_request_interaction();
        epd_refresh_set_lock_hold(true);
        tick(1500);
        CHECK(frames == 2 && !epd_refresh_update_due());
        lv_refr_now(display);
        CHECK(frames == 2);
        epd_refresh_set_lock_hold(false);
        tick(2);
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_PARTIAL);
        complete();

        epd_refresh_set_lock_hold(true);
        lv_obj_invalidate_area(screen, &status);
        epd_refresh_request_interaction();
        tick(30);
        CHECK(frames == 3);
        lv_obj_t *previous = lv_obj_create(NULL);
        lv_screen_load(previous);
        lifecycle(previous, GUI_APP_MSG_ONRESUME);
        epd_refresh_set_locked(false);
        epd_refresh_request_interaction();
        epd_refresh_process();
        expect_prompt(3);
    } else if (!strcmp(name, "lock_background")) {
        epd_refresh_set_locked(true);
        lifecycle(screen, GUI_APP_MSG_ONSTOP);
        dirty();
        epd_refresh_request_interaction();
        tick(30);
        CHECK(frames == 2 && ready_calls == 0);
        lifecycle(screen, GUI_APP_MSG_ONRESUME);
        expect_prompt(2);
    } else if (!strcmp(name, "full_locked")) {
        epd_refresh_set_locked(true);
        epd_refresh_request_full();
        tick(30);
        CHECK(frames == 2 && ready_calls == 0);
        epd_refresh_request_interaction();
        tick(2);
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_FULL);
    } else if (!strcmp(name, "slider_deadline") || !strcmp(name, "slider_release")) {
        begin_slider_frame();
        dirty();
        tick(30);
        CHECK(frames == 3 && ready_calls == 0);
        if (!strcmp(name, "slider_release")) {
            pointer_down = false;
            lv_indev_read(pointer);
        } else {
            while (lv_tick_elaps(submitted_at) < 99) tick(1);
            CHECK(frames == 3);
        }
        expect_prompt(3);
    } else if (!strcmp(name, "slider_a2_settle")) {
        const lv_area_t knob = {10, 6, 40, 18};
        pointer_down = true;
        lv_indev_read(pointer);
        lv_obj_invalidate_area(screen, &knob);
        lv_refr_now(display);
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_A2);
        complete();
        tick(1);
        lv_obj_invalidate_area(screen, &knob);
        tick(30);
        CHECK(frames == 3);
        while (lv_tick_elaps(submitted_at) < 101) tick(1);
        CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_A2);
        complete();
        tick(1);
        pointer_down = false;
        lv_indev_read(pointer);
        expect_prompt(4);
        complete();
    } else if (!strcmp(name, "animation_a2_settle")) {
        epd_refresh_set_animation(true);
        dirty();
        lv_refr_now(display);
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_A2);
        complete();
        tick(1);
        epd_refresh_set_animation(false);
        expect_prompt(3);
        complete();
    } else if (!strcmp(name, "animation_pipe_prepared")) {
        pipe_allow = true;
        epd_refresh_set_animation(true);
        CHECK(pipe_on && !epd_refresh_idle() && !epd_display_can_prepare() &&
              lv_display_get_refr_timer(display)->period == 12);
        for (unsigned i = 0; i < 4; ++i) {
            dirty();
            lv_refr_now(display);
            CHECK(!panel_busy && pipe_commits == i + 1);
        }
        epd_refresh_set_animation(false);
        CHECK(!pipe_on && epd_refresh_idle() && pipe_ends == 1 &&
              lv_display_get_refr_timer(display)->period == 16);
        expect_prompt(2);
        complete();
        /* Regression (Bug 3): after a piped frame (lock slider), unlocking onto a
         * screen with a large L8 bypass image + non-bypass header must clear stale
         * frame.piped and submit via epd_display_submit_prepared(), never stalling! */
        pipe_allow = true;
        epd_refresh_set_animation(true);
        dirty();
        lv_refr_now(display);
        unsigned commits_before = pipe_commits;
        unsigned frames_before = frames;
        epd_refresh_set_animation(false);
        CHECK(!pipe_on);
        lv_display_set_resolution(display, 500, 440);
        lv_obj_t *reader_scr = lv_obj_create(NULL);
        static uint8_t l8_pixels[500 * 400];
        static const lv_image_dsc_t l8_dsc = {
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_L8,
                       .w = 500, .h = 400, .stride = 500},
            .data_size = sizeof(l8_pixels),
            .data = l8_pixels,
        };
        lv_obj_t *img = lv_image_create(reader_scr);
        lv_image_set_src(img, &l8_dsc);
        lv_obj_set_pos(img, 0, 40);
        lv_obj_set_size(img, 500, 400);
        lv_screen_load(reader_scr);
        lv_obj_update_layout(reader_scr);
        /* Invalidate both a small header slice (rendered via display_flush) and the L8 image. */
        display->inv_p = 0;
        const lv_area_t hdr = {0, 0, 9, 9};
        const lv_area_t body = {0, 40, 499, 439};
        lv_obj_invalidate_area(reader_scr, &hdr);
        lv_obj_invalidate_area(reader_scr, &body);
        lv_refr_now(display);
        CHECK(frames == frames_before + 1 && pipe_commits == commits_before &&
              pending_chunks == 0 && panel_busy);
        complete();
        lv_screen_load(screen);
        lv_obj_delete(reader_scr);
        lv_display_set_resolution(display, WIDTH, HEIGHT);
    } else if (!strcmp(name, "animation_pipe_abort_paths_prepared")) {
        pipe_allow = true;
        /* 1. set_locked(true) stops pipe & restores 16ms */
        epd_refresh_set_animation(true);
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        epd_refresh_set_locked(true);
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 16);
        epd_refresh_set_locked(false);
        /* 2. set_maintenance(true) stops pipe & restores 16ms */
        epd_refresh_set_animation(true);
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        epd_refresh_set_maintenance(true);
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 16);
        epd_refresh_set_maintenance(false);
        /* 3. request_full() on SAME screen stops pipe & runs FULL cleanly */
        epd_refresh_set_animation(true);
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        epd_refresh_request_full();
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 16);
        tick(2);
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_FULL);
        complete();
        /* 4. orientation change stops pipe & restores 16ms */
        epd_refresh_set_animation(true);
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        CHECK(epd_app_reader_landscape(screen, true));
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 16);
        expect_orientation_frame(LV_DISPLAY_ROTATION_270, EPD_DRAW_MODE_FULL);
        CHECK(epd_app_reader_landscape(screen, false));
        expect_orientation_frame(LV_DISPLAY_ROTATION_0, EPD_DRAW_MODE_FULL);
        /* 5. forget_screen() via ONSTOP stops pipe & restores 16ms */
        epd_refresh_set_animation(true);
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        lifecycle(screen, GUI_APP_MSG_ONSTOP);
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 16);
    } else if (!strcmp(name, "animation_pipe_idle_and_watchdog_prepared")) {
        pipe_allow = true;
        epd_refresh_set_animation(true);
        CHECK(pipe_on && !epd_refresh_idle() && !epd_display_can_prepare());
        /* Simulate watchdog dropping pipe_on mid-frame between chunk 1 and chunk 2
         * of a full-screen multi-chunk flush: must NOT spill into prepared_pixels! */
        pipe_drop_after_first_chunk = true;
        lv_obj_invalidate(screen);
        lv_refr_now(display);
        CHECK(!pipe_on && pending_chunks == 0 && frames == 2 && epd_refresh_idle());
        /* Next animation frame seamlessly re-opens the pipeline while still active. */
        dirty();
        lv_refr_now(display);
        CHECK(pipe_on && pipe_commits == 1 && !epd_refresh_idle());
        /* Simulate watchdog exiting cleanly BEFORE epd_refresh_set_animation(false):
         * ending animation must still schedule crisp settle (animation_pipe_used). */
        pipe_on = false;
        epd_refresh_set_animation(false);
        CHECK(lv_display_get_refr_timer(display)->period == 16);
        expect_prompt(2);
        complete();
    } else if (!strcmp(name, "animation_busy_status_mixed") ||
               !strcmp(name, "animation_busy_status_mixed_prepared")) {
        pipe_allow = prepare_enabled;
        /* Start an ordinary frame so the panel is busy when animation begins. */
        dirty();
        lv_refr_now(display);
        CHECK(frames == 3 && panel_busy);
        epd_refresh_set_animation(true);
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 12);
        /* Status update + content invalidation while previous frame finishes. */
        epd_refresh_status_begin();
        dirty();
        epd_refresh_status_end();
        dirty();
        if (prepare_enabled) {
            /* Once previous frame completes, pipeline auto-starts even with mixed status! */
            complete();
            CHECK(pipe_on);
            lv_refr_now(display);
            CHECK(pipe_commits == 1 && !panel_busy);
            epd_refresh_set_animation(false);
            CHECK(!pipe_on);
            expect_prompt(3);
            complete();
        } else {
            /* Non-pipe fallback: mixed status + animation stays EPD_DRAW_MODE_A2, not PARTIAL! */
            complete();
            tick(2);
            CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_A2);
            complete();
            epd_refresh_set_animation(false);
            expect_prompt(4);
            complete();
        }
    } else if (!strcmp(name, "animation_refcount_and_app_scope_prepared")) {
        pipe_allow = true;
        lv_obj_t *other = lv_obj_create(NULL);
        /* Non-active screen rejected. */
        CHECK(!epd_app_animation_begin(other));
        CHECK(!pipe_on);
        /* Overlapping app-scoped + system animation refcount. */
        CHECK(epd_app_animation_begin(screen));
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        epd_refresh_set_animation(true);
        epd_app_animation_end(screen);
        /* System hold still active -> pipe stays on at 12ms! */
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        dirty(); lv_refr_now(display);
        CHECK(pipe_commits == 1);
        epd_refresh_set_animation(false);
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 16);
        expect_prompt(2);
        complete();
        /* Deleting an active screen holding epd_app_animation_begin auto-releases pipe! */
        lv_screen_load(other);
        lifecycle(other, GUI_APP_MSG_ONRESUME);
        lv_refr_now(display);
        CHECK(frames == 4); complete();
        CHECK(epd_app_animation_begin(other));
        CHECK(pipe_on && lv_display_get_refr_timer(display)->period == 12);
        lv_screen_load(screen);
        lv_obj_delete(other);
        CHECK(!pipe_on && lv_display_get_refr_timer(display)->period == 16);
    } else if (!strcmp(name, "direct_pipe_prepared")) {
        pipe_allow = true;
        CHECK(epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO | EPD_PIPE_FLAG_DITHER | EPD_PIPE_FLAG_NO_POLISH));
        CHECK(epd_app_direct_pipe_active() && pipe_on && pipe_dither_on &&
              pipe_last_b == 26u && pipe_last_w == 26u && pipe_last_pre == 0u);
        /* LVGL flush must be suppressed while direct_pipe owns mixed[]. */
        CHECK(!epd_refresh_update_due() && !epd_refresh_can_prepare());
        unsigned prev_commits = pipe_commits;
        unsigned prev_frames = frames;
        unsigned prev_clear_polish = pipe_clear_polish_calls;
        dirty();
        lv_refr_now(display);
        CHECK(frames == prev_frames && pipe_commits == prev_commits);
        /* Direct blit + stroke + vscroll + commit go straight through to driver. */
        uint8_t band[16 * 8];
        memset(band, 180, sizeof(band));
        uint64_t ring[16 * 2];
        memset(ring, 0xff, sizeof(ring));
        epd_app_direct_pipe_blit_l8(band, 16, 0, 0, 15, 7);
        epd_app_direct_pipe_stroke(4, 4, 20, 12, 2, false, 0, 0, 79, 95);
        CHECK(epd_app_direct_pipe_vscroll(0, 0, 16, 16, ring, 16, 2, 0) == 1u);
        epd_app_direct_pipe_commit();
        CHECK(pipe_chunks == 1 && pipe_strokes == 1 && pipe_vscrolls == 1 && pipe_commits == prev_commits + 1);
        /* End with settle=true schedules a crisp 16-gray landing redraw and honors NO_POLISH. */
        epd_app_direct_pipe_end(screen, true);
        CHECK(!epd_app_direct_pipe_active() && !pipe_on &&
              pipe_clear_polish_calls == prev_clear_polish + 1u);
        expect_prompt(prev_frames);
        complete();
        /* Animation pipe with NO_POLISH (localized settle): uses 20B/20W/0pre
         * and settles ONLY the localized dirty region without full-screen redraw or polish blink. */
        prev_clear_polish = pipe_clear_polish_calls;
        CHECK(epd_app_animation_begin_ex(screen, EPD_PIPE_FLAG_NO_POLISH));
        CHECK(pipe_on && pipe_last_b == 20u && pipe_last_w == 20u && pipe_last_pre == 0u);
        const lv_area_t key_rect = {10, 40, 30, 60};
        lv_obj_invalidate_area(screen, &key_rect);
        tick(20);
        epd_app_animation_end(screen);
        CHECK(!pipe_on && pipe_clear_polish_calls == prev_clear_polish + 1u);
        CHECK(display->inv_p > 0 && display->inv_areas[0].x1 >= 10 && display->inv_areas[0].x2 <= 31 &&
              display->inv_areas[0].y1 >= 40 && display->inv_areas[0].y2 <= 61);
        expect_prompt(prev_frames + 1);
        complete();
        /* Animation pipe with NO_SETTLE | NO_POLISH (keyboard): zero post-stop settle flash,
         * AND automatic 100 ms background retirement keep-alive while idle between keystrokes. */
        prev_clear_polish = pipe_clear_polish_calls;
        CHECK(epd_app_animation_begin_ex(screen, EPD_PIPE_FLAG_NO_SETTLE | EPD_PIPE_FLAG_NO_POLISH));
        CHECK(pipe_on && pipe_last_b == 20u && pipe_last_w == 20u && pipe_last_pre == 0u);
        lv_obj_invalidate_area(screen, &key_rect);
        tick(20);
        unsigned kb_commits_before = pipe_commits;
        tick(250);
        CHECK(pipe_commits >= kb_commits_before + 2u && frames == prev_frames + 2);
        epd_app_animation_end(screen);
        CHECK(!pipe_on && pipe_clear_polish_calls == prev_clear_polish + 1u);
        kb_commits_before = pipe_commits;
        tick(250);
        CHECK(frames == prev_frames + 2 && pipe_commits == kb_commits_before);
        /* End with settle=false (e.g. Books page curl handing off to next page) does NOT force redraw. */
        CHECK(epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO));
        CHECK(epd_app_direct_pipe_active() && !pipe_dither_on && last_rail_keepalive == 1250u);
        /* Switching an active pipe to NO_KEEPALIVE immediately drops HV rail keepalive to 0 ms. */
        CHECK(epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO | EPD_PIPE_FLAG_NO_KEEPALIVE));
        CHECK(last_rail_keepalive == 0u);
        epd_app_direct_pipe_end(screen, false);
        CHECK(!epd_app_direct_pipe_active() && !pipe_on && last_rail_keepalive == 0u);
        tick(5);
        CHECK(frames == prev_frames + 2);
        /* Starting fresh with NO_KEEPALIVE (auto-page-turn) uses 0 ms rail keepalive end-to-end. */
        CHECK(epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO | EPD_PIPE_FLAG_DITHER |
                                                EPD_PIPE_FLAG_NO_POLISH | EPD_PIPE_FLAG_NO_KEEPALIVE));
        CHECK(epd_app_direct_pipe_active() && last_rail_keepalive == 0u);
        epd_app_direct_pipe_end(screen, false);
        CHECK(!epd_app_direct_pipe_active() && !pipe_on && last_rail_keepalive == 0u);
        /* End with SETTLE_GL16 forces zero-black-flash PARTIAL (GL16_FAST) even when content dirtied,
         * and quantizes the landing frame to the pipe's 1-bit ink (clamp-only, no re-render flash). */
        unsigned prev_bin_sets = prepare_binary_sets;
        CHECK(epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO | EPD_PIPE_FLAG_NO_POLISH | EPD_PIPE_FLAG_SETTLE_GL16));
        dirty();
        epd_app_direct_pipe_end(screen, true);
        CHECK(!epd_app_direct_pipe_active() && !pipe_on);
        tick(5);
        CHECK(frames == prev_frames + 3 && last_mode == EPD_DRAW_MODE_PARTIAL);
        CHECK(prepare_binary_sets == prev_bin_sets + 1u);
        complete();
        /* Locking aborts active direct_pipe safely. */
        CHECK(epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO));
        epd_refresh_set_locked(true);
        CHECK(!epd_app_direct_pipe_active() && !pipe_on);
        epd_refresh_set_locked(false);
    } else if (!strcmp(name, "slider_pipe_prepared")) {
        pipe_allow = true;
        const lv_area_t knob = {10, 6, 40, 18};
        pointer_down = true;
        lv_indev_read(pointer);
        CHECK(pipe_on && !epd_refresh_idle() &&
              lv_display_get_refr_timer(display)->period == 12);
        /* Back-to-back slider updates at 22 ms cadence (no 100 ms throttle!). */
        for (unsigned i = 0; i < 4; ++i) {
            lv_obj_invalidate_area(screen, &knob);
            tick(22);
            CHECK(!panel_busy && pipe_commits == i + 1);
        }
        pointer_down = false;
        lv_indev_read(pointer);
        CHECK(!pipe_on && epd_refresh_idle() &&
              lv_display_get_refr_timer(display)->period == 16);
        expect_prompt(2);
        complete();
    } else if (!strcmp(name, "scroll_pipe_frame0_prepared")) {
        /* Dragging any scrollable LVGL container must activate the 85.4 Hz scroll
         * pipe on Frame 0 (inside lv_obj_scroll_by_raw invalidation), with ZERO
         * ~350-450 ms GL16_FAST stall frame on the first scroll pixel! */
        pipe_allow = true;
        lv_obj_t *box = lv_obj_create(screen);
        lv_obj_set_pos(box, 0, 30);
        lv_obj_set_size(box, WIDTH, HEIGHT - 30);
        lv_obj_add_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(box, LV_DIR_VER);
        lv_obj_t *tall = lv_obj_create(box);
        lv_obj_set_size(tall, WIDTH - 4, 400);
        lv_obj_update_layout(screen);
        tick(5);
        complete();
        unsigned base_frames = frames;
        unsigned base_commits = pipe_commits;

        /* Press inside scrollable box, then drag 20 px up in ONE step (crossing
         * LVGL's 10 px scroll_limit immediately). */
        pointer_pt = (lv_point_t){40, 70};
        pointer_down = true;
        lv_indev_read(pointer);
        CHECK(!pipe_on);

        pointer_pt = (lv_point_t){40, 50};
        lv_indev_read(pointer);
        /* Pipe MUST already be open on Frame 0 with 11B/26W/0pre before any refresh timer fires! */
        CHECK(pipe_on && frames == base_frames &&
              pipe_last_b == 11u && pipe_last_w == 26u && pipe_last_pre == 0u);
        tick(20);
        /* Frame 0 must go straight through the pipe, ZERO GL16 frame submitted! */
        CHECK(pipe_on && frames == base_frames && pipe_commits > base_commits);

        pointer_down = false;
        lv_indev_read(pointer);
        /* After coasting & 260 ms warm settle window, scroll pipe closes cleanly
         * with ZERO post-stop GL16 settle flash. */
        tick(1000);
        CHECK(!pipe_on && frames == base_frames);
        lv_obj_delete(box);
    } else if (!strcmp(name, "scroll_vshift_prepared")) {
        /* OS-wide vertical scroll hardware blit-shift (Notes LIST style: transparent
         * scrollable over solid backdrop + bottom floating dock):
         * 1) Frame 0 shifts unobscured interior strictly above floating dock, cutting
         *    LVGL/EPIC pixel fill to only the exposed edge strip + dock area.
         * 2) Subsequent UP & DOWN drags shift cleanly in both directions.
         * 3) Mid-viewport modal overlay cleanly falls back to full LVGL draw.
         * 4) Deleting scroll_obj during the 260 ms warm settle window releases scroll_pipe
         *    immediately so the new view renders in full GL16 (AUTO). */
        pipe_allow = true;
        lv_display_set_resolution(display, 500, 600);
        lv_obj_t *scr = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
        lv_obj_t *bg = lv_obj_create(scr);
        lv_obj_set_pos(bg, 0, 0);
        lv_obj_set_size(bg, 500, 600);
        lv_obj_set_style_bg_color(bg, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bg, 0, 0);
        lv_obj_set_style_radius(bg, 0, 0);
        lv_obj_remove_flag(bg, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *list = lv_obj_create(scr);
        lv_obj_set_pos(list, 20, 100);
        lv_obj_set_size(list, 460, 490);
        lv_obj_set_style_bg_opa(list, 0, 0);
        lv_obj_set_style_border_width(list, 0, 0);
        lv_obj_set_style_pad_all(list, 0, 0);
        lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_scroll_dir(list, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
        lv_obj_t *content = lv_obj_create(list);
        lv_obj_set_pos(content, 0, 0);
        lv_obj_set_size(content, 460, 1400);
        lv_obj_remove_flag(content, LV_OBJ_FLAG_CLICKABLE);

        /* Bottom floating dock overlapping y=530..585 of list (y=100..589). */
        lv_obj_t *dock = lv_obj_create(scr);
        lv_obj_set_pos(dock, 220, 530);
        lv_obj_set_size(dock, 260, 56);
        lv_obj_set_style_bg_color(dock, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(dock, LV_OPA_COVER, 0);

        lv_screen_load(scr);
        lifecycle(scr, GUI_APP_MSG_ONRESUME);
        lv_obj_update_layout(scr);
        tick(5);
        complete();
        unsigned base_frames = frames;
        pipe_vshifts = 0;
        pipe_l8_pixels = 0;

        /* Press + drag UP 24 px -> vshift MUST trigger on Frame 0 strictly above dock! */
        pointer_pt = (lv_point_t){200, 300};
        pointer_down = true;
        lv_indev_read(pointer);
        pointer_pt = (lv_point_t){200, 276};
        lv_indev_read(pointer);
        tick(16);
        CHECK(pipe_on && frames == base_frames && pipe_vshifts == 1u);
        CHECK(vshift_last_vx == 20u && vshift_last_vy == 100u &&
              vshift_last_vw == 460u && vshift_last_vy + vshift_last_vh <= 530u &&
              vshift_last_dy < 0);
        /* Remaining LVGL pixel fill MUST be tiny compared to full 460x490 (225,400 px)! */
        CHECK(pipe_l8_pixels > 0u && pipe_l8_pixels < 60000u);

        /* Continue dragging UP 20 px, then DOWN 16 px. */
        pipe_l8_pixels = 0;
        pointer_pt = (lv_point_t){200, 256};
        lv_indev_read(pointer);
        tick(16);
        CHECK(pipe_vshifts == 2u && vshift_last_dy == -20 && pipe_l8_pixels < 60000u);

        pipe_l8_pixels = 0;
        pointer_pt = (lv_point_t){200, 272};
        lv_indev_read(pointer);
        tick(16);
        CHECK(pipe_vshifts == 3u && vshift_last_dy == +16 && pipe_l8_pixels < 60000u);

        /* Mid-viewport overlay cleanly declines vshift and falls back to full LVGL draw. */
        lv_obj_t *modal = lv_obj_create(scr);
        lv_obj_set_pos(modal, 100, 260);
        lv_obj_set_size(modal, 300, 120);
        lv_obj_set_style_bg_opa(modal, LV_OPA_COVER, 0);
        lv_obj_update_layout(scr);
        pointer_pt = (lv_point_t){200, 252};
        lv_indev_read(pointer);
        tick(16);
        CHECK(pipe_vshifts == 3u);
        lv_obj_delete(modal);

        /* Release finger, then delete list during 450 ms warm settle window:
         * scroll_pipe must release immediately so new screen content uses GL16 AUTO! */
        pointer_down = false;
        lv_indev_read(pointer);
        CHECK(pipe_on);
        lv_obj_delete(list);
        lv_obj_invalidate(scr);
        pipe_on = false; /* async stop completes */
        tick(20);
        CHECK(frames == base_frames + 1u && last_mode == EPD_DRAW_MODE_AUTO);
        complete();
        lv_screen_load(screen);
        lv_obj_delete(scr);
        lv_display_set_resolution(display, WIDTH, HEIGHT);
    } else if (!strcmp(name, "scroll_vshift_momentum_and_overlay_prepared")) {
        /* Verify OS-wide smooth scroll:
         * 1) Momentum coasting after finger lift keeps scroll_pipe + scroll_vshift
         *    hitting across coasting frames (no full-viewport fallback!).
         * 2) Hiding a bottom floating pill (e.g. AI "Jump to latest") mid-scroll
         *    clips the vshift rect to the prior unobscured region so the pill is
         *    never ghost-shifted into chat content.
         * 3) Re-touching within the 450 ms warm keep-alive pauses settle so the
         *    pipe stays hot across consecutive flicks.
         * 4) Non-scroll content invalidation inside the list without scroll offset
         *    movement still drops scroll_vshift_valid cleanly. */
        pipe_allow = true;
        lv_display_set_resolution(display, 500, 600);
        lv_obj_t *scr = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

        lv_obj_t *list = lv_obj_create(scr);
        lv_obj_set_pos(list, 20, 80);
        lv_obj_set_size(list, 460, 480);
        lv_obj_set_style_bg_color(list, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(list, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(list, 0, 0);
        lv_obj_set_style_pad_all(list, 0, 0);
        lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_MOMENTUM | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(list, LV_OBJ_FLAG_SCROLL_ELASTIC);
        lv_obj_set_scroll_dir(list, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
        lv_obj_t *content = lv_obj_create(list);
        lv_obj_set_pos(content, 0, 0);
        lv_obj_set_size(content, 460, 3000);
        lv_obj_remove_flag(content, LV_OBJ_FLAG_CLICKABLE);

        /* Floating bottom pill sitting 40 px above list bottom (y=464..519 vs y2=559). */
        lv_obj_t *pill = lv_obj_create(scr);
        lv_obj_set_pos(pill, 160, 464);
        lv_obj_set_size(pill, 180, 56);
        lv_obj_set_style_bg_color(pill, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(pill, 2, 0);

        lv_screen_load(scr);
        lifecycle(scr, GUI_APP_MSG_ONRESUME);
        lv_obj_update_layout(scr);
        tick(5);
        complete();
        unsigned base_frames = frames;
        pipe_vshifts = 0;

        /* Fast multi-sample flick UP to build momentum velocity. */
        pointer_pt = (lv_point_t){200, 420};
        pointer_down = true;
        lv_indev_read(pointer);
        for (int s = 1; s <= 4; ++s) {
            tick(12);
            pointer_pt = (lv_point_t){200, 420 - s * 32};
            lv_indev_read(pointer);
        }
        tick(12);
        CHECK(pipe_on && frames == base_frames && pipe_vshifts >= 1u);
        /* Pill at y=464..519 (40 px from list y2=559) MUST be trimmed cleanly! */
        CHECK(vshift_last_vy == 80u && vshift_last_vy + vshift_last_vh <= 464u);

        /* Lift finger -> LVGL momentum anim_timer MUST drive >= 3 vshift frames! */
        unsigned shifts_before_lift = pipe_vshifts;
        int32_t scroll_at_lift = lv_obj_get_scroll_y(list);
        pointer_down = false;
        lv_indev_read(pointer);
        for (int i = 0; i < 6; ++i) {
            pipe_l8_pixels = 0;
            tick(12);
        }
        CHECK(pipe_on && frames == base_frames);
        CHECK(lv_obj_get_scroll_y(list) > scroll_at_lift + 40);
        CHECK(pipe_vshifts >= shifts_before_lift + 3u);

        /* Hide floating pill INSIDE LV_EVENT_SCROLL mid-coast (exactly like AI Demo's
         * user_scroll() -> show(page->latest, false)): the very first vshift on that
         * frame MUST stay clipped above y=464 so the old pill pixels are NEVER shifted
         * into chat content, and the following frame expands to full list height (480). */
        lv_obj_add_event_cb(list, hide_pill_on_scroll, LV_EVENT_SCROLL, pill);
        unsigned shifts_before_hide = pipe_vshifts;
        for (int i = 0; i < 40 && pipe_vshifts == shifts_before_hide; ++i) tick(1);
        CHECK(lv_obj_has_flag(pill, LV_OBJ_FLAG_HIDDEN));
        CHECK(pipe_vshifts == shifts_before_hide + 1u);
        CHECK(vshift_last_vy == 80u && vshift_last_vy + vshift_last_vh <= 464u);

        unsigned shifts_after_hide = pipe_vshifts;
        for (int i = 0; i < 40 && pipe_vshifts == shifts_after_hide; ++i) tick(1);
        CHECK(pipe_vshifts == shifts_after_hide + 1u);
        CHECK(vshift_last_vy == 80u && vshift_last_vh == 480u);

        /* Wait until coast finishes, then re-touch during 450 ms warm keep-alive
         * and hold 500 ms: pipe MUST stay open (settle timer paused on re-touch)! */
        for (int i = 0; i < 80 && lv_obj_is_scrolling(list); ++i) tick(12);
        CHECK(!lv_obj_is_scrolling(list) && pipe_on);
        tick(200);
        CHECK(pipe_on);
        pointer_pt = (lv_point_t){200, 300};
        pointer_down = true;
        lv_indev_read(pointer);
        tick(500);
        CHECK(pipe_on && frames == base_frames);

        /* Non-scroll content invalidation while stationary MUST drop vshift on next
         * single frame (no stale-content shift) before resuming cleanly. */
        lv_obj_invalidate(content);
        unsigned shifts_before_mut = pipe_vshifts;
        pointer_pt = (lv_point_t){200, 270};
        lv_indev_read(pointer);
        tick(12);
        CHECK(pipe_vshifts == shifts_before_mut);
        pointer_pt = (lv_point_t){200, 240};
        lv_indev_read(pointer);
        tick(12);
        CHECK(pipe_vshifts == shifts_before_mut + 1u);

        /* Release and wait past 450 ms settle window -> pipe closes cleanly. */
        pointer_down = false;
        lv_indev_read(pointer);
        for (int i = 0; i < 120 && pipe_on; ++i) tick(16);
        CHECK(!pipe_on && frames == base_frames);

        lv_screen_load(screen);
        lv_obj_delete(scr);
        lv_display_set_resolution(display, WIDTH, HEIGHT);
    } else if (!strcmp(name, "one_shot")) {
        dirty();
        for (unsigned i = 0; i < 20; ++i) epd_refresh_process();
        CHECK(ready_calls == 1);
        expect_prompt(2);
        CHECK(ready_calls == 1);
        complete();
        unsigned starts = refresh_starts;
        for (unsigned i = 0; i < 50; ++i) { epd_refresh_process(); tick(1); }
        CHECK(frames == 3 && ready_calls == 1 && refresh_starts == starts);
        CHECK(lv_timer_handler() != 0);
    } else if (!strcmp(name, "synchronous_rearm")) {
        dirty();
        epd_refresh_process();
        CHECK(ready_calls == 1);
        lv_refr_now(display);
        CHECK(frames == 3);
        dirty();
        tick(10);
        CHECK(frames == 3 && ready_calls == 1);
        complete();
        expect_prompt(3);
        CHECK(ready_calls == 2);
    } else if (!strcmp(name, "empty_idle")) {
        epd_refresh_request_interaction();
        for (unsigned i = 0; i < 50; ++i) { epd_refresh_process(); tick(1); }
        CHECK(frames == 2 && ready_calls == 0 && refresh_starts == 0);
        CHECK(lv_timer_handler() != 0);
    } else if (!strcmp(name, "deferred")) {
        epd_refresh_set_maintenance(true);
        dirty();
        lv_refr_now(display);
        CHECK(frames == 2);
        epd_refresh_set_maintenance(false);
        expect_prompt(2);
    } else if (!strcmp(name, "input_regions")) {
        const lv_area_t key = {8, 8, 25, 12};
        epd_refresh_input_objects(slider, NULL, true);
        lv_obj_invalidate_area(screen, &key);
        tick(2);
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_INPUT);
        complete();
        lv_obj_invalidate_area(screen, &key);
        dirty();
        tick(2);
        CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_AUTO);
        complete();
        epd_refresh_status_begin();
        dirty();
        epd_refresh_status_end();
        lv_obj_invalidate_area(screen, &key);
        tick(2);
        CHECK(frames == 5 && last_mode == EPD_DRAW_MODE_PARTIAL);
        complete();
        lv_obj_invalidate_area(screen, &key);
        epd_refresh_status_begin();
        dirty();
        epd_refresh_status_end();
        tick(2);
        CHECK(frames == 6 && last_mode == EPD_DRAW_MODE_PARTIAL);
        complete();
        epd_refresh_input_objects(slider, NULL, false);
        lv_obj_invalidate_area(screen, &key);
        tick(2);
        CHECK(frames == 7 && last_mode == EPD_DRAW_MODE_AUTO);
    } else if (!strcmp(name, "input_status") || !strcmp(name, "input_status_prepared")) {
        const lv_area_t key = {8, 8, 25, 12};
        const char *changes[] = {"SI", "IS", "SIS", "ISI", "SIC", "CSI", "ICS", "I"};
        epd_refresh_input_objects(slider, NULL, true);
        for (unsigned i = 0; i < sizeof changes / sizeof changes[0]; ++i) {
            unsigned previous = frames;
            for (const char *change = changes[i]; *change; ++change) {
                if (*change == 'I') lv_obj_invalidate_area(screen, &key);
                else {
                    if (*change == 'S') epd_refresh_status_begin();
                    dirty();
                    if (*change == 'S') epd_refresh_status_end();
                }
            }
            tick(2);
            CHECK(frames == previous + 1);
            CHECK(last_mode == (strchr(changes[i], 'C') ? EPD_DRAW_MODE_AUTO :
                               strchr(changes[i], 'S') ? EPD_DRAW_MODE_PARTIAL :
                               EPD_DRAW_MODE_INPUT));
            complete();
        }
        /* Retain the mixed classification while a preceding frame is busy,
         * including a rendered prepared frame. */
        dirty(); lv_refr_now(display);
        unsigned previous = frames;
        CHECK(panel_busy && last_mode == EPD_DRAW_MODE_AUTO);
        epd_refresh_status_begin(); dirty(); epd_refresh_status_end();
        lv_obj_invalidate_area(screen, &key);
        if (prepare_enabled) lv_refr_now(display);
        else tick(2);
        CHECK(frames == previous);
        if (prepare_enabled) CHECK(pending_chunks);
        complete(); tick(2);
        CHECK(frames == previous + 1 && last_mode == EPD_DRAW_MODE_PARTIAL);
        complete();

        /* A synchronous render blocked by maintenance must restore both types. */
        epd_refresh_set_maintenance(true);
        epd_refresh_status_begin(); dirty(); epd_refresh_status_end();
        lv_obj_invalidate_area(screen, &key);
        previous = frames;
        lv_refr_now(display);
        CHECK(frames == previous);
        epd_refresh_set_maintenance(false);
        tick(2);
        CHECK(frames == previous + 1 && last_mode == EPD_DRAW_MODE_PARTIAL);
        complete();

        /* Holding background status updates must not hold keyboard input. */
        epd_refresh_set_locked(true);
        epd_refresh_set_lock_hold(true);
        epd_refresh_status_begin(); dirty(); epd_refresh_status_end();
        epd_refresh_request_interaction();
        previous = frames;
        tick(2); CHECK(frames == previous);
        lv_obj_invalidate_area(screen, &key);
        tick(2);
        CHECK(frames == previous + 1 && last_mode == EPD_DRAW_MODE_PARTIAL);
        complete();
        epd_refresh_set_locked(false);

        epd_refresh_status_begin(); dirty(); epd_refresh_status_end();
        lv_obj_invalidate_area(screen, &key);
        epd_refresh_request_full();
        tick(2);
        CHECK(frames == previous + 2 && last_mode == EPD_DRAW_MODE_FULL);
        complete();
        epd_refresh_input_objects(slider, NULL, false);
    } else if (!strcmp(name, "first_frame_deadline")) {
        epd_refresh_defer_first_frame(screen, true);
        dirty();
        uint32_t started = lv_tick_get();
        tick(98);
        CHECK(frames == 2);
        tick(3);
        CHECK(frames == 3 && lv_tick_elaps(started) <= 101);
    } else if (!strcmp(name, "first_frame_interaction")) {
        epd_refresh_defer_first_frame(screen, true);
        dirty();
        tick(10);
        CHECK(frames == 2);
        epd_refresh_request_interaction();
        expect_prompt(2);
    } else if (!strcmp(name, "modes")) {
        const lv_area_t status = {0, 0, WIDTH - 1, 25};
        epd_refresh_status_area(screen, &status);
        lv_obj_invalidate_area(screen, &status);
        tick(2);
        CHECK(frames == 3 && last_mode == EPD_DRAW_MODE_PARTIAL);
        complete();
        epd_refresh_request_full();
        tick(2);
        CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_FULL);
    } else if (!strcmp(name, "unlock_fast_settle_prepared")) {
        pipe_allow = true;
        pipe_abort_async = true;
        lv_obj_t *lock_scr = lv_obj_create(NULL);
        epd_refresh_set_locked(true);
        lv_screen_load(lock_scr);
        lifecycle(lock_scr, GUI_APP_MSG_ONRESUME);
        epd_refresh_request_interaction();
        tick(2);
        CHECK(frames == 3);
        complete();

        /* Simulate active lock slider pipe, then abort + fast unlock while pipe drains. */
        epd_refresh_set_lock_hold(true);
        epd_refresh_set_animation(true);
        CHECK(pipe_on && !pipe_aborting);
        epd_refresh_abort_animation();
        CHECK(pipe_on && pipe_aborting);

        lv_screen_load(screen);
        lifecycle(screen, GUI_APP_MSG_ONRESUME);
        epd_refresh_set_locked(false);
        epd_refresh_request_unlock_fast();
        epd_refresh_request_interaction();
        epd_refresh_process();
        /* Render overlaps with aborting pipe: prepared_pixels filled, not yet submitted. */
        tick(2);
        CHECK(pending_chunks > 0 && frames == 3 && pipe_on);

        /* Pipe finishes: prepared vendor Mode 1 DU (INPUT) submits immediately on hot rails. */
        pipe_on = false;
        pipe_aborting = false;
        tick(2);
        CHECK(frames == 4 && last_mode == EPD_DRAW_MODE_INPUT && last_rail_keepalive == 1250);
        complete();

        /* Silent 16-gray crisp settle fires after 350 ms idle with 0 ms keepalive
         * and clears fast_polish so zero black-flash occurs. */
        unsigned polish_before = pipe_clear_polish_calls;
        tick(300);
        CHECK(frames == 4);
        tick(60);
        CHECK(frames == 5 && last_mode == EPD_DRAW_MODE_AUTO && last_rail_keepalive == 0 &&
              pipe_clear_polish_calls == polish_before + 1u);
        complete();

        /* Navigating away before 350 ms cancels the pending settle cleanly. */
        epd_refresh_set_locked(true);
        lv_screen_load(lock_scr);
        lifecycle(lock_scr, GUI_APP_MSG_ONRESUME);
        epd_refresh_request_interaction();
        tick(2); CHECK(frames == 6); complete();
        lv_screen_load(screen);
        lifecycle(screen, GUI_APP_MSG_ONRESUME);
        epd_refresh_set_locked(false);
        epd_refresh_request_unlock_fast();
        epd_refresh_request_interaction();
        tick(2); CHECK(frames == 7 && last_mode == EPD_DRAW_MODE_INPUT); complete();
        lv_obj_t *other = lv_obj_create(NULL);
        lv_screen_load(other);
        lifecycle(other, GUI_APP_MSG_ONRESUME);
        tick(2); CHECK(frames == 8 && last_mode == EPD_DRAW_MODE_AUTO); complete();
        tick(400);
        CHECK(frames == 8);
        lv_obj_delete(other);
        lv_obj_delete(lock_scr);
    } else if (!strcmp(name, "l8_rapid_turn_stays_auto_prepared")) {
        lv_display_set_resolution(display, 500, 440);
        lv_obj_t *reader_scr = lv_obj_create(NULL);
        static uint8_t l8_pixels[500 * 400];
        static const lv_image_dsc_t l8_dsc = {
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_L8,
                       .w = 500, .h = 400, .stride = 500},
            .data_size = sizeof(l8_pixels),
            .data = l8_pixels,
        };
        lv_obj_t *img = lv_image_create(reader_scr);
        lv_image_set_src(img, &l8_dsc);
        lv_obj_set_pos(img, 0, 40);
        lv_obj_set_size(img, 500, 400);
        lv_screen_load(reader_scr);
        lifecycle(reader_scr, GUI_APP_MSG_ONRESUME);
        lv_obj_update_layout(reader_scr);
        tick(2);
        unsigned base_frames = frames;
        CHECK(base_frames >= 2 && last_mode == EPD_DRAW_MODE_AUTO);
#ifdef EPD_DISPLAY_CHUNKS
        CHECK(last_transition == EPD_FRAME_NORMAL);
#endif
        complete();

        /* Consecutive reader page turns (after the prior turn completed) must stay
         * on crisp 16-gray AUTO/GL16_FAST with EPD_FRAME_READER_TURN so normal text
         * flips never promote to 48-frame UI Mode 5 GL16. */
        const lv_area_t body = {0, 40, 499, 439};
        for (unsigned turn = 1; turn <= 3; ++turn) {
            tick(200);
            lv_obj_invalidate_area(reader_scr, &body);
            tick(2);
            CHECK(frames == base_frames + turn && last_mode == EPD_DRAW_MODE_AUTO);
#ifdef EPD_DISPLAY_CHUNKS
            CHECK(last_transition == EPD_FRAME_READER_TURN);
#endif
            complete();
        }
        /* Opening a reader menu overlay (non-L8 frame) and closing it resets the
         * consecutive-turn streak so the frame dismissing the menu gets UI clearing,
         * while the very next page turn resumes EPD_FRAME_READER_TURN. */
        lv_obj_t *overlay = lv_obj_create(reader_scr);
        lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
        lv_obj_set_pos(overlay, 0, 200);
        lv_obj_set_size(overlay, 500, 240);
        lv_obj_update_layout(reader_scr);
        tick(2);
        CHECK(frames == base_frames + 4);
#ifdef EPD_DISPLAY_CHUNKS
        CHECK(last_transition == EPD_FRAME_NORMAL);
#endif
        complete();
        lv_obj_delete(overlay);
        lv_obj_invalidate_area(reader_scr, &body);
        tick(2);
        CHECK(frames == base_frames + 5);
#ifdef EPD_DISPLAY_CHUNKS
        CHECK(last_transition == EPD_FRAME_NORMAL);
#endif
        complete();
        lv_obj_invalidate_area(reader_scr, &body);
        tick(2);
        CHECK(frames == base_frames + 6);
#ifdef EPD_DISPLAY_CHUNKS
        CHECK(last_transition == EPD_FRAME_READER_TURN);
#endif
        complete();
        /* No delayed second refresh may fire after 1.5 s of idle reading. */
        tick(1500);
        CHECK(frames == base_frames + 6);
        lv_screen_load(screen);
        lv_obj_delete(reader_scr);
        lv_display_set_resolution(display, WIDTH, HEIGHT);
    } else CHECK(false);
    printf("PASS %s\n", name);
    return 0;
}
