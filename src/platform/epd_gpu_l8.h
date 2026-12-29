/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_GPU_L8_H
#define EPD_GPU_L8_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct epd_gpu_l8_batch *epd_gpu_l8_batch_t;

typedef struct
{
    const uint8_t *alpha_a8; /* Tightly packed A8 bitmap (stride == w), caller-owned until wait() */
    int16_t  x, y;
    uint16_t w, h;
} epd_gpu_l8_stamp_t;

typedef struct
{
    int16_t  x0, y0, x1, y1;
    uint16_t width;
    uint8_t  gray;
    uint8_t  opa;
    uint8_t  round_caps;
} epd_gpu_l8_line_t;

typedef struct
{
    int16_t  cx, cy;
    uint16_t radius;
    uint16_t width;
    uint16_t start_deg; /* 0..360 (0 = 3 o'clock, clockwise, matching LVGL/EPIC) */
    uint16_t end_deg;
    uint8_t  gray;
    uint8_t  opa;
    uint8_t  round_caps;
} epd_gpu_l8_arc_t;

typedef struct
{
    int16_t  x, y;
    uint16_t w, h;
    uint16_t radius;
    uint8_t  gray;
    uint8_t  opa;
} epd_gpu_l8_rect_t;

/* Generic hardware EPIC 2D GPU offscreen L8 batch rendering API.
 * Constraints: dst_l8 must be non-NULL, stride == w, w > 0, h > 0.
 * Call begin()..ops..submit_async() sequentially on the UI thread (do not
 * interleave with an open LVGL render list). Once submit_async() returns true,
 * hardware executes asynchronously; wait() returns true when dst_l8 is ready
 * and D-Cache invalidated for immediate CPU/pipe readback. */
epd_gpu_l8_batch_t epd_app_gpu_l8_begin(uint8_t *dst_l8, uint16_t w, uint16_t h, uint16_t stride);
bool epd_app_gpu_l8_fill(epd_gpu_l8_batch_t b, uint8_t gray);
bool epd_app_gpu_l8_stamps(epd_gpu_l8_batch_t b, uint8_t gray, uint8_t opa,
                           const epd_gpu_l8_stamp_t *stamps, uint16_t count);
bool epd_app_gpu_l8_lines(epd_gpu_l8_batch_t b, const epd_gpu_l8_line_t *lines, uint16_t count);
bool epd_app_gpu_l8_arcs(epd_gpu_l8_batch_t b, const epd_gpu_l8_arc_t *arcs, uint16_t count);
bool epd_app_gpu_l8_rects(epd_gpu_l8_batch_t b, const epd_gpu_l8_rect_t *rects, uint16_t count);
bool epd_app_gpu_l8_submit_async(epd_gpu_l8_batch_t b);
bool epd_app_gpu_l8_wait(epd_gpu_l8_batch_t b, uint32_t timeout_ms);
void epd_app_gpu_l8_discard(epd_gpu_l8_batch_t b);

#ifdef __cplusplus
}
#endif

#endif /* EPD_GPU_L8_H */
