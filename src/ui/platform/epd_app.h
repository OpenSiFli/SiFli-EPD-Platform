#ifndef EPD_APP_H
#define EPD_APP_H

#include "gui_app_fwk.h"
#include "lvgl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "epd_ui_scale.h"

#ifdef __cplusplus
extern "C" {
#endif
#include "platform/epd_memory.h"
#include "services/app_background.h"
#include "platform/epd_operation.h"
#include "platform/epd_operation_runtime.h"
#include "platform/epd_resource.h"
#include "platform/epd_resource_runtime.h"
#include "platform/epd_cold_state.h"
#include "platform/epd_cold_budget.h"
#include "platform/epd_cold_runtime.h"
#include "platform/epd_gpu_l8.h"
#include "services/epd_usb_cdc.h"
#include "epd_widget.h"
#ifdef __cplusplus
}
#endif

/* UI thread only. The callback is attached to the screen and runs with its
 * registering owner while the screen is active. NULL removes the listener. */
bool epd_app_ui_listen(lv_obj_t *screen, uint32_t events, void (*notify)(uint32_t, void *), void *user);

/* Report a fatal page initialization error from GUI_APP_MSG_ONSTART before
 * returning. Navigation cleans up the failed launch. */
void epd_app_page_start_failed(int error);

/* E0470A03 V1.1 partial waveform resource. Call on the UI thread with the
 * app's active screen. The platform copies the resource. NULL/0 clears it.
 * Bytes 0..3 are EL57, byte 4 is version 1, byte 5 is phase count (1..64),
 * bytes 6..7 are zero. Each phase has 64 bytes, four two-bit drive codes per
 * byte, least significant first. Transition index = (old_gray << 4) | new_gray.
 * Use 0 for hold, 1 for dark drive and 2 for light drive. Unchanged transitions
 * and the final phase must hold. Use tables calibrated for this panel. */
rt_err_t epd_app_lut_load(lv_obj_t *screen, const void *data, size_t size);

#define EPD_APP_ABI 2u

#ifdef BUILD_DLMODULE
#define EPD_APP_DEFINE(app_id) \
    const epd_app_info_t epd_app_info = {EPD_APP_ABI, app_id}
#endif

/* A module exports this descriptor as epd_app_info and its SDK entry as app_main. */
typedef struct
{
    uint32_t abi;
    const char *id;
} epd_app_info_t;

typedef struct
{
    int battery_percent;
    char clock[16];
} epd_app_status_t;
/* UI-thread platform services; no application-private objects are returned. */
void epd_app_status(epd_app_status_t *status);
void epd_app_set_recent_reading(const char *title, int percent);
void epd_app_request_full_refresh(void);
void epd_app_request_clean_full_refresh(void);
bool epd_app_open_text_settings(void);
bool epd_app_open_font_install(void);
bool epd_app_open_reading_fonts(void);
const lv_font_t *epd_app_font(void);
const lv_font_t *epd_app_font_role(epd_font_role_t role);
#define EPD_FONT_STYLE_BOLD 1u
#define EPD_FONT_STYLE_ITALIC 2u
/* UI thread. Synthetic MiSans styles; Emoji remains unchanged. Combine flags
 * with |; zero returns the ordinary role font. Unknown flags or allocation
 * failure return the ordinary font. The platform owns the returned font for
 * the system-font lifetime, including across global scale changes. If glyph
 * pixels cannot be allocated, drawing skips that glyph without caching the
 * failure; its measured layout remains stable and later drawing can retry. */
const lv_font_t *epd_app_font_style(epd_font_role_t role, unsigned flags);
void epd_app_object_init(lv_obj_t *obj);
lv_obj_t *epd_app_label(lv_obj_t *parent, const char *text, int x, int y, int width, const lv_font_t *font);
lv_obj_t *epd_app_centered_label(lv_obj_t *parent, const char *text, int x, int y, int width, const lv_font_t *font);
lv_obj_t *epd_app_panel(lv_obj_t *parent, int x, int y, int width, int height);
lv_obj_t *epd_app_icon(lv_obj_t *parent, const lv_image_dsc_t *src, int x, int y);
/* UI thread only. Copies the original text for change detection; use this
 * function for all subsequent text updates to the same label. Returns false
 * if the text copy could not be allocated; retry instead of consuming a new revision. */
bool epd_app_text(lv_obj_t *label, const char *text);
/* An automatic status label update uses the partial-refresh budget. */
bool epd_app_status_text(lv_obj_t *label, const char *text);
/* Scope frequent status/progress widget updates (e.g. playback clock & bar)
 * to CHANGE_STATUS so they refresh cleanly without incrementing the global
 * periodic full-refresh counter. Always pair begin/end on the UI thread. */
void epd_app_status_begin(void);
void epd_app_status_end(void);
/* UI thread only. Create once for a screen or modal root. Deletion or closing
 * the creating context releases the group; callers must not delete it themselves.
 * Physical key listeners select the topmost visible scope, with global
 * overlays preceding the active screen. Groups alone do not map keys. */
lv_group_t *epd_app_input_group(lv_obj_t *owner);
/* Physical application keys. KEY1 belongs exclusively to the system.
 * Callbacks run on the UI thread, only for the topmost visible input scope.
 * Deleting owner or closing the registering context unregisters its callback.
 * A hold emits LONG_PRESSED once at
 * three seconds; release emits RELEASED, then CLICKED only for a short press. */
typedef enum { EPD_APP_KEY2 = 2, EPD_APP_KEY3 = 3 } epd_app_key_t;
typedef enum
{
    EPD_APP_KEY_PRESSED,
    EPD_APP_KEY_RELEASED,
    EPD_APP_KEY_CLICKED,
    EPD_APP_KEY_LONG_PRESSED
} epd_app_key_event_t;
typedef void (*epd_app_key_callback_t)(epd_app_key_t key, epd_app_key_event_t event, void *data);
bool epd_app_input_listen(lv_obj_t *owner, epd_app_key_callback_t callback, void *data);
void epd_app_input_unlisten(lv_obj_t *owner);
/* Back activates this button; a hidden/disabled button blocks back. */
void epd_app_input_back(lv_obj_t *owner, lv_obj_t *button);
/* Standard buttons join the nearest managed input group automatically. */
lv_obj_t *epd_app_button(lv_obj_t *parent, int x, int y, int width, int height,
                         const char *text, lv_event_cb_t callback, void *data);
/* UI thread only. Declare a normal page using the scaled system header.
 * Its page declaration is released by the screen's DELETE event. */
void epd_app_header(lv_obj_t *screen);
void epd_app_header_refresh(lv_obj_t *screen);
/* UI thread. Normal pages declare a header; immersive pages draw beneath it.
 * A top-edge pull opens notifications on the left or controls on the right. */
void epd_app_set_immersive(lv_obj_t *screen, bool immersive);
/* UI thread. Landscape belongs to the active screen; system overlays
 * temporarily stay portrait. False reports an unsupported request. */
bool epd_app_reader_landscape(lv_obj_t *screen, bool enabled);
bool epd_app_screen_landscape(lv_obj_t *screen, bool enabled);
/* Generic on-demand USB CDC-ACM stream transport for dynamic apps. */
epd_usb_cdc_t epd_app_usb_cdc_open(epd_usb_cdc_cb_t cb, void *user);
void          epd_app_usb_cdc_close(epd_usb_cdc_t handle);
bool          epd_app_usb_cdc_connected(epd_usb_cdc_t handle);
int           epd_app_usb_cdc_read(epd_usb_cdc_t handle, void *buf, size_t cap);
int           epd_app_usb_cdc_write(epd_usb_cdc_t handle, const void *data, size_t len, uint32_t timeout_ms);
/* Pipe mode flags for epd_app_animation_begin_ex() and epd_app_direct_pipe_begin(). */
#ifndef EPD_PIPE_FLAG_TURBO
#define EPD_PIPE_FLAG_TURBO     (1u << 0) /* Fast zero-DC pipe (6B/10W+4pre) for 3D curl & scroll */
#define EPD_PIPE_FLAG_DITHER    (1u << 1) /* Screen-locked 8x8 Bayer ordered dithering */
#define EPD_PIPE_FLAG_NO_SETTLE   (1u << 2) /* Skip automatic 16-gray settle redraw on end */
#define EPD_PIPE_FLAG_NO_POLISH    (1u << 3) /* Suppress delayed 18B/18W black-trail polish on end */
#define EPD_PIPE_FLAG_SETTLE_GL16  (1u << 4) /* Force zero-black-flash GL16_FAST (PARTIAL) on end settle */
#define EPD_PIPE_FLAG_NO_KEEPALIVE (1u << 5) /* Power down HV rails immediately on pipe end (0 ms keepalive) */
#define EPD_PIPE_FLAG_DOTMATRIX    (1u << 6) /* Symmetric zero-DC dot-matrix profile (14B/14W, 0 pre) */
#define EPD_PIPE_FLAG_CONTINUOUS   (1u << 7) /* Unbounded continuous pipe (retains 1.26 s liveness watchdog) */
#endif

/* UI thread. Scope short interactive animations on the active screen to the
 * 85.4 Hz zero-DC pipeline with automatic crisp landing settle when the last
 * holder ends. Reference-counted per screen and automatically released on
 * screen switch, deletion, lock, maintenance, rotation or full refresh. */
bool epd_app_animation_begin(lv_obj_t *screen);
bool epd_app_animation_begin_ex(lv_obj_t *screen, uint32_t flags);
void epd_app_animation_end(lv_obj_t *screen);
bool epd_app_animation_ready(void);

/* UI thread. Direct-to-Pipe LVGL-bypassing surface API for ultra-low-latency
 * 3D page curl bands and capsule strokes directly on the 85.4 Hz Ring-LUT
 * pipeline. Automatically released on screen switch, deletion, rotation, lock,
 * maintenance or full refresh. */
bool epd_app_direct_pipe_begin(lv_obj_t *screen, uint32_t flags);
bool epd_app_direct_pipe_active(void);
void epd_app_direct_pipe_blit_l8(const uint8_t *pixels, uint32_t stride,
                                 uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_app_direct_pipe_stroke(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                uint16_t radius, bool want_white,
                                int32_t clip_x0, int32_t clip_y0,
                                int32_t clip_x1, int32_t clip_y1);
typedef struct
{
    int32_t width, height;
    int32_t nx_fp, ny_fp, d0_fp;
    int32_t radius, radius_fp, pi_r_fp, inv_r_q15;
    int32_t step_qx_fp, step_qy_fp;
    int32_t s_flat_top_fp, s_flat_bot_fp, max_flap_fp;
    int32_t shadow_back, shadow_flap;
    uint8_t shadow_back_lut[64];
    uint8_t shadow_flap_lut[32];
    bool negative;
} epd_app_curl_geom_t;

typedef struct
{
    const uint8_t *pixels;
    int32_t stride, width, height, off_x, off_y;
    const uint8_t *back_bits;
    int32_t back_stride;
} epd_app_curl_page_t;

/* Fused -O3 zero-copy 3D cylindrical page-curl renderer directly into the
 * 85.4 Hz Ring-LUT pipeline mixed[] framebuffer. Returns rendered tile count. */
uint32_t epd_app_direct_pipe_curl_frame(uint16_t canvas_x, uint16_t canvas_y,
                                        const epd_app_curl_geom_t *cur,
                                        const epd_app_curl_geom_t *prev,
                                        int dir,
                                        const epd_app_curl_page_t *top_page,
                                        const epd_app_curl_page_t *bot_page);
/* High-speed 1-bit ring-buffer vertical scroll directly into the 85.4 Hz
 * Ring-LUT pipeline (portrait). Returns changed 64-px word count. */
uint32_t epd_app_direct_pipe_vscroll(uint16_t vx, uint16_t vy,
                                     uint16_t vw, uint16_t vh,
                                     const uint64_t *strip_bits,
                                     uint16_t strip_w,
                                     uint16_t ring_words,
                                     int32_t scroll_y);
void epd_app_direct_pipe_commit(void);
uint32_t epd_app_direct_pipe_subframe(void);
bool epd_app_direct_pipe_wait_vsync(uint32_t stride_sf, uint32_t timeout_ms);
void epd_app_direct_pipe_end(lv_obj_t *screen, bool settle);

/* Hardware EPIC L0/VL L8 -> RGB565 converter for preparing EPIC L2 textures. */
bool epd_app_l8_to_rgb565(const uint8_t *src, uint16_t src_w, uint16_t src_h,
                          uint16_t src_stride,
                          uint16_t *dst, uint16_t dst_w, uint16_t dst_h,
                          uint16_t dst_stride_px, bool src_dcache_clean);

/* Hardware EPIC L2 3x3 matrix L8 transform/reflection/perspective blit for
 * dynamic apps (e.g. full-res mirrored page curl, 3D card flips). */
typedef struct
{
    const void *src;
    uint16_t src_w, src_h;
    uint16_t src_stride;
    int16_t src_x, src_y;
    const float *matrix_3x3;
    const uint8_t *bg;
    uint16_t bg_stride;
    uint8_t bg_gray;
    uint8_t alpha;
    const float *color_matrix;
    bool src_dcache_clean;
    bool src_rgb565;
} epd_app_epic_matrix_l8_t;

bool epd_app_epic_matrix_l8(const epd_app_epic_matrix_l8_t *cfg,
                            uint8_t *dst, int16_t dst_x, int16_t dst_y,
                            uint16_t dst_w, uint16_t dst_h, uint16_t dst_stride);

/* Zero-copy hardware video / MJPEG / Y-plane direct-to-85.4 Hz-pipe API.
 * YUV420/NV12 decoders pass their Y plane straight as EPIC_INPUT_L8 (zero RGB
 * buffer, skipping U/V for 33% bandwidth savings); MJPEG decodes via HW JPEGD
 * -> Y plane -> EPIC VL scale -> 85.4 Hz Ring-LUT pipe with Bayer dither. */
bool epd_app_video_pipe_begin(lv_obj_t *screen, uint32_t flags);
bool epd_app_video_pipe_frame_l8(const uint8_t *y_plane,
                                 uint16_t src_w, uint16_t src_h, uint16_t src_stride,
                                 uint16_t dst_x, uint16_t dst_y,
                                 uint16_t dst_w, uint16_t dst_h,
                                 bool src_clean);
bool epd_app_video_pipe_frame_jpeg(const uint8_t *jpeg_data, size_t jpeg_len,
                                   uint16_t dst_x, uint16_t dst_y,
                                   uint16_t dst_w, uint16_t dst_h);
void epd_app_video_pipe_end(lv_obj_t *screen, bool settle);

/* Hardware EPIC L2 3D perspective screen transition engine on the 85.4 Hz pipe. */
typedef enum
{
    EPD_TRANS_NONE = 0,
    EPD_TRANS_3D_FLIP,   /* 3D Y-axis perspective card/page turn */
    EPD_TRANS_3D_CUBE,   /* 3D perspective cube rotation between screens */
    EPD_TRANS_3D_SLIDE   /* Depth-perspective slide & recede */
} epd_transition_mode_t;

bool epd_app_transition_capture(void);
bool epd_app_transition_play(lv_obj_t *screen, epd_transition_mode_t mode,
                             int dir, uint32_t duration_ms);
void epd_app_transition_cancel(bool settle);
bool epd_app_transition_active(void);
/* UI thread. Scope interactive high-contrast menus/sheets on the active screen
 * to zero-DC DU_FAST refreshes with warm rail keepalive (without advancing the
 * periodic full-refresh cadence). Automatically released on screen switch,
 * deletion, lock, or maintenance. */
bool epd_app_fast_ui_begin(lv_obj_t *screen);
void epd_app_fast_ui_end(lv_obj_t *screen);
/* UI thread. Show a brief non-blocking floating pill toast near the bottom of
 * the display on the top layer. Replaces any active toast; duration_ms == 0
 * defaults to 2000 ms. */
void epd_app_toast(const char *text, uint32_t duration_ms);

/* Open .sap sleep-cover publication protocol. Any app declaring
 * "sleep_cover": true in app.json can publish an image file, pre-rendered L8
 * grayscale buffer, or a Bloom editorial typography poster without loading .so. */
bool epd_app_publish_cover_file(const char *app_id, const char *path);
bool epd_app_publish_cover_l8(const char *app_id, const uint8_t *pixels,
                              uint16_t width, uint16_t height);
bool epd_app_publish_cover_poster(const char *app_id, const char *eyebrow,
                                  const char *headline, const char *body,
                                  const char *footer);
bool epd_app_clear_cover(const char *app_id);
bool epd_app_set_lock_wallpaper(const char *path);

bool epd_app_refresh_done(void);
bool epd_app_refresh_can_prepare(void);
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
void epd_reader_timing_wait_page(lv_obj_t *screen);
#endif
/* UI thread. Hold the active screen's first frame for at most 100 ms without
 * blocking input or UI timers. Repeated requests do not extend the deadline.
 * Release after preparing content/error feedback, or when leaving the page. */
void epd_app_defer_first_frame(lv_obj_t *screen, bool defer);
/* UI thread. Available bytes in the LVGL private heap; zero if unavailable.
 * This is a snapshot, not a reservation or a largest-free-block guarantee. */
size_t epd_app_ui_available(void);
/* UI thread. Submission sequence; compare for change, then wait for completion. */
uint32_t epd_app_refresh_submission(void);
void epd_app_clean_draw_buffer(lv_draw_buf_t *buffer);
lv_obj_t *epd_app_back_button(lv_obj_t *screen);
lv_obj_t *epd_app_back_button_cb(lv_obj_t *parent, lv_event_cb_t callback, void *data);
/* UI thread. Align the standard back button with a page heading's center. */
void epd_app_back_button_layout(lv_obj_t *button, int32_t x, int32_t center_y);

#endif
