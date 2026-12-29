/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BOOKS_READER_CURL_H
#define BOOKS_READER_CURL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *pixels;    /* L8 source pixels (NULL -> solid paper color) */
    int32_t stride;
    int32_t width;
    int32_t height;
    int32_t off_x;            /* Position of pixels inside the curl canvas */
    int32_t off_y;
    const uint8_t *back_bits; /* Optional L1-friendly half-res 1-bit ink map (1=ink) */
    int32_t back_stride;      /* Bytes per half-res row in back_bits */
} reader_curl_page_t;

/* Pure 32-bit fixed-point (Q14) cylindrical page curl frame geometry. */
typedef struct {
    int32_t width;
    int32_t height;
    int32_t nx_fp;       /* Unit fold normal X in Q14 (always > 0) */
    int32_t ny_fp;       /* Unit fold normal Y in Q14 */
    int32_t d0_fp;       /* Fold tangent line offset (x*nx + y*ny = d0) in Q14 */
    int32_t radius;      /* Cylinder radius R in pixels */
    int32_t radius_fp;   /* R << 14 */
    int32_t pi_r_fp;     /* round(pi * R * 16384) */
    int32_t inv_r_q15;   /* (127 << 15) / R for division-free LUT lookup */
    int32_t shadow_back; /* Drop shadow width behind cylinder onto revealed page */
    int32_t shadow_flap; /* Drop shadow width cast by lifted flap onto front page */
    int32_t proj_min_fp; /* Min (x*nx + y*ny) across [0..W-1]x[0..H-1] */
    int32_t proj_max_fp; /* Max (x*nx + y*ny) across [0..W-1]x[0..H-1] */
    int32_t step_qx_fp;  /* Zone C per-pixel d(qx)/dx in Q14 (= ONE - 2*nx^2) */
    int32_t step_qy_fp;  /* Zone C per-pixel d(qy)/dx in Q14 (= -2*nx*ny) */
    int32_t s_flat_top_fp;
    int32_t s_flat_bot_fp;
    int32_t max_flap_fp;     /* Max Zone C negative-s flap reach in Q14 (sleek roll when horizontal, full corner when diagonal) */
    uint8_t shadow_back_lut[64]; /* Precomputed Q8 attenuation (76..255) */
    uint8_t shadow_flap_lut[32]; /* Precomputed Q8 attenuation (112..255) */
    bool negative;       /* true = Night/Dark mode (white ink on black paper) */
    bool valid;
} reader_curl_geom_t;

/* Build half-res 1-bit ink map (1 bit = dark/ink) of a page into dst_bits.
 * dst_bits must hold ((canvas_w + 15) / 16) * ((canvas_h + 1) / 2) bytes (~25 KiB max). */
void reader_curl_build_back_bits(const reader_curl_page_t *page,
                                 int32_t canvas_w, int32_t canvas_h, bool negative,
                                 uint8_t *dst_bits, int32_t dst_stride);

/* Compute 3D cylinder geometry directly from 2D finger target (fx, fy) pulling
 * right-edge anchor (W-1, anchor_y) so the lifted page edge/corner stays pinned
 * 1-to-1 under the user's finger. */
void reader_curl_solve_geom_2d(reader_curl_geom_t *out,
                               int32_t width, int32_t height,
                               int32_t anchor_y, int32_t fx, int32_t fy,
                               bool negative);

/* Legacy 1D progress wrapper (progress_q12 in [0..4096], 0 = top flat, 4096 = bot flat). */
void reader_curl_solve_geom(reader_curl_geom_t *out,
                            int32_t width, int32_t height,
                            int32_t anchor_y, int32_t drag_y,
                            int32_t progress_q12, bool negative);

/* Render one horizontal band [y0..y1] x [x0..x1] of the 3D cylindrical page curl
 * into an L8 output buffer (stride >= x1 - x0 + 1). Pure integer math, zero alloc. */
void reader_curl_render_band(const reader_curl_geom_t *g,
                             const reader_curl_page_t *top_page,
                             const reader_curl_page_t *bot_page,
                             uint8_t *dst, int32_t dst_stride,
                             int32_t x0, int32_t y0, int32_t x1, int32_t y1);

/* Render one horizontal band with an optional pre-reflected EPIC L2 full-res
 * back-page buffer covering [l2_x0 .. l2_x0 + l2_w - 1] x [y0..y1] in Zone C. */
void reader_curl_render_band_l2(const reader_curl_geom_t *g,
                                const reader_curl_page_t *top_page,
                                const reader_curl_page_t *bot_page,
                                uint8_t *dst, int32_t dst_stride,
                                int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                const uint8_t *l2_back, int32_t l2_x0,
                                int32_t l2_w, int32_t l2_stride);

/* Construct the exact self-inverse (M^2 = I) 3x3 canvas reflection matrix for
 * Zone C back-page rendering via SF32LB57X EPIC L2 hardware transform. */
void reader_curl_build_reflection_matrix(const reader_curl_geom_t *g, float mat_3x3[9]);

/* Compute horizontal interval [out_x0..W-1] where page differs from flat top page. */
bool reader_curl_band_xbounds(const reader_curl_geom_t *g,
                              int32_t y0, int32_t y1,
                              int32_t *out_x0, int32_t *out_x1);

/* Compute tight active curl+shadow ribbon [out_x0..out_x1] on band [y0..y1].
 * Outside [out_x0..out_x1], left is flat top page and right is flat bottom page. */
bool reader_curl_band_active_xbounds(const reader_curl_geom_t *g,
                                     int32_t y0, int32_t y1,
                                     int32_t *out_x0, int32_t *out_x1);

#ifndef READER_CURL_HOST_ONLY
#include "lvgl.h"

/* Callback invoked when a 3D curl commits to a page turn (dir = +1 or -1). */
typedef void (*reader_curl_commit_cb_t)(int dir, void *user);

/* Query whether a live finger drag or release spring animation is active. */
bool reader_curl_active(void);

/* Cancel any active curl drag/animation immediately (e.g. menu open, pause, stop, rotate). */
void reader_curl_cancel(bool settle);

/* Handle pointer down/move/up/cancel in BOOKS_TAP_CURL mode.
 * Returns true if the event was consumed by the 3D page curl engine. */
bool reader_curl_handle_touch(lv_obj_t *screen, lv_obj_t *reader_body,
                              int phase, int32_t x, int32_t y,
                              reader_curl_commit_cb_t on_commit, void *user);

/* Trigger an animated 3D page curl turn (e.g. on edge tap in Page Curl mode).
 * Returns true if started; false if caller should fall back to instant turn. */
bool reader_curl_animate_turn(lv_obj_t *screen, lv_obj_t *reader_body,
                              int dir, int32_t anchor_y,
                              reader_curl_commit_cb_t on_commit, void *user);

/* Same animated page-lift with immediate HV rail power-down on completion (for auto-turn). */
bool reader_curl_animate_turn_ex(lv_obj_t *screen, lv_obj_t *reader_body,
                                 int dir, int32_t anchor_y, bool low_power,
                                 reader_curl_commit_cb_t on_commit, void *user);
#endif

#ifdef __cplusplus
}
#endif

#endif
