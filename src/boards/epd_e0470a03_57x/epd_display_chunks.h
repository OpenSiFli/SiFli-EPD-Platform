/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_DISPLAY_CHUNKS_H
#define EPD_DISPLAY_CHUNKS_H

#include <stdbool.h>
#include <stdint.h>
#include "epd_waveform.h"

#if defined(LCD_FB_USING_NONE) && defined(LCD_USING_EPD_E0470A03_V10_57)
#define EPD_DISPLAY_CHUNKS 1

#define EPD_LUT_PHASES_MAX 64u
#define EPD_LUT_PHASE_BYTES 64u
typedef enum
{
    EPD_FRAME_NORMAL, EPD_FRAME_APP_SWITCH, EPD_FRAME_CLEAR_FIRST,
    EPD_FRAME_READER_TURN
} epd_frame_transition_t;
/* Options for the next submitted frame. The UI validates and retains any LUT. */
void epd_display_stage_frame(const uint8_t *phases, uint8_t count, epd_frame_transition_t transition);

/* LVGL waits for the preceding SDK transfer before publishing the next chunk.
 * The LCD worker consumes this descriptor before returning that draw buffer. */
void epd_display_queue_chunk(const void *pixels, uint32_t stride,
                             bool first, bool last);

/* A queued UI update keeps the panel from being reported idle. */
void epd_display_set_pending(bool pending);

/* One preparation buffer. L8 chunks are copied before LVGL releases them.
 * A submitted buffer is writable again as soon as the LCD worker consumes it. */
bool epd_display_prepare_init(void);
bool epd_display_can_prepare(void);
bool epd_display_can_direct(void);
bool epd_display_prepared_in_flight(void);
void epd_display_set_rail_keepalive_ms(uint32_t ms);
void epd_display_set_vcom_keepalive_ms(uint32_t ms);
void epd_display_prepare_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                     uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_display_prepare_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                      uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_display_direct_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                    uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_display_direct_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                     uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_display_discard_prepared(void);
void epd_display_submit_prepared(EpdDrawMode mode);
/* One-shot: quantize the next prepared/direct frame to 1-bit (L8 >= 128 -> white).
 * Auto-cleared on submit/discard. Used for the silent page-lift landing frame. */
void epd_display_set_prepare_binary(bool enable);

/* Pixel-level 85.4 Hz Ring-LUT pipeline engine for 30-42+ Hz UI animations.
 * Preserves untouched 16-gray pixels via non-diagonal ring states and records
 * erased dark pixels for automatic zero-flash GL16_FAST settle polish. */
bool epd_display_pipe_begin(uint8_t drive_b, uint8_t drive_w, uint8_t pre_b);
bool epd_display_pipe_active(void);
void epd_display_pipe_set_dither(bool enable);
void epd_display_pipe_set_continuous(bool enable);
void epd_display_pipe_set_dc_balanced(bool enable);
uint32_t epd_display_pipe_subframe(void);
bool epd_display_pipe_wait_vsync(uint32_t stride_sf, uint32_t timeout_ms);
void epd_display_pipe_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                  uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_display_pipe_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                   uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
void epd_display_pipe_stroke_portrait(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                      uint16_t radius, bool want_white,
                                      int32_t clip_x0, int32_t clip_y0,
                                      int32_t clip_x1, int32_t clip_y1);
void epd_display_pipe_stroke_landscape(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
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
} epd_display_curl_geom_t;

typedef struct
{
    const uint8_t *pixels;
    int32_t stride, width, height, off_x, off_y;
    const uint8_t *back_bits;
    int32_t back_stride;
} epd_display_curl_page_t;

uint32_t epd_display_pipe_curl_frame(bool landscape, uint16_t canvas_x, uint16_t canvas_y,
                                     const epd_display_curl_geom_t *cur,
                                     const epd_display_curl_geom_t *prev,
                                     int dir,
                                     const epd_display_curl_page_t *top_page,
                                     const epd_display_curl_page_t *bot_page);
uint32_t epd_display_pipe_vscroll_portrait(uint16_t vx, uint16_t vy,
                                           uint16_t vw, uint16_t vh,
                                           const uint64_t *strip_bits,
                                           uint16_t strip_w,
                                           uint16_t ring_words,
                                           int32_t scroll_y);
/* Shift portrait rectangle [vx, vx+vw) x [vy, vy+vh) vertically by delta_y px
 * directly in the 1-bit glass mirror + Ring-LUT mixed[] (~2.5-3.5 ms):
 *   delta_y < 0: content moves UP by |delta_y| (scrolling down)
 *   delta_y > 0: content moves DOWN by delta_y (scrolling up)
 * Returns true when the shift was applied; leaves the newly exposed |delta_y|-px
 * edge strip untouched for LVGL/EPIC to paint in the same subframe batch. */
bool epd_display_pipe_vshift_portrait(uint16_t vx, uint16_t vy,
                                      uint16_t vw, uint16_t vh,
                                      int32_t delta_y);
void epd_display_pipe_commit(void);
void epd_display_pipe_request_stop(bool polish_after);
void epd_display_pipe_abort(void);
void epd_display_pipe_end(bool polish_after);
void epd_display_clear_fast_polish(void);
/* Read current panel shadow into an L8 portrait (684x1216) or landscape
 * (1216x684) buffer in ~2 ms with zero LVGL re-render overhead. */
bool epd_display_capture_shadow_l8(uint8_t *dst, uint32_t dst_stride, bool landscape);
#endif

#endif
