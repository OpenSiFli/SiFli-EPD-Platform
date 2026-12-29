/* SPDX-License-Identifier: Apache-2.0 */
#include "reader_curl.h"
#include <string.h>

#define CURL_FP_SHIFT    14
#define CURL_FP_ONE      (1 << CURL_FP_SHIFT) /* 16384 */

static inline uint8_t sample_page_clamped(const reader_curl_page_t *p,
                                          int32_t x, int32_t y, uint8_t paper)
{
    if (!p || !p->pixels) return paper;
    int32_t lx = x - p->off_x;
    int32_t ly = y - p->off_y;
    if ((uint32_t)lx < (uint32_t)p->width && (uint32_t)ly < (uint32_t)p->height)
        return p->pixels[(uint32_t)ly * (uint32_t)p->stride + (uint32_t)lx];
    return paper;
}

/* Threshold flat text pages to pure 0/255 so 8x8 Bayer dithering in the pipe
 * never adds salt-and-pepper dots to crisp reading text. */
static inline void copy_page_span_crisp(const reader_curl_page_t *p, uint8_t *dst,
                                        int32_t y, int32_t x0, int32_t len, uint8_t paper)
{
    if (len <= 0) return;
    if (!p || !p->pixels)
    {
        memset(dst, paper, (size_t)len);
        return;
    }
    int32_t ly = y - p->off_y;
    if ((uint32_t)ly >= (uint32_t)p->height)
    {
        memset(dst, paper, (size_t)len);
        return;
    }
    int32_t x1 = x0 + len;
    int32_t px0 = p->off_x;
    int32_t px1 = p->off_x + p->width;
    if (x1 <= px0 || x0 >= px1)
    {
        memset(dst, paper, (size_t)len);
        return;
    }
    int32_t lead = px0 > x0 ? (px0 - x0) : 0;
    if (lead > 0) memset(dst, paper, (size_t)lead);
    int32_t cx0 = x0 + lead;
    int32_t cx1 = x1 < px1 ? x1 : px1;
    int32_t mid = cx1 - cx0;
    if (mid > 0)
    {
        const uint8_t *src = p->pixels + (uint32_t)ly * (uint32_t)p->stride + (uint32_t)(cx0 - px0);
        uint8_t *d = dst + lead;
        int32_t i = 0;
        for (; i + 4 <= mid; i += 4)
        {
            uint32_t w;
            memcpy(&w, src + i, 4u);
            uint32_t out = ((w & 0x80808080u) >> 7) * 0xffu;
            memcpy(d + i, &out, 4u);
        }
        for (; i < mid; ++i)
            d[i] = (src[i] & 0x80u) ? 255u : 0u;
    }
    int32_t tail = x1 - cx1;
    if (tail > 0) memset(dst + lead + mid, paper, (size_t)tail);
}

void reader_curl_build_back_bits(const reader_curl_page_t *page,
                                 int32_t canvas_w, int32_t canvas_h, bool negative,
                                 uint8_t *dst_bits, int32_t dst_stride)
{
    if (!dst_bits || canvas_w <= 0 || canvas_h <= 0 || dst_stride <= 0) return;
    int32_t hh = (canvas_h + 1) >> 1;
    int32_t hw = (canvas_w + 1) >> 1;
    memset(dst_bits, 0, (size_t)hh * (size_t)dst_stride);
    if (!page || !page->pixels) return;

    for (int32_t hy = 0; hy < hh; ++hy)
    {
        int32_t y = hy << 1;
        int32_t ly = y - page->off_y;
        if ((uint32_t)ly >= (uint32_t)page->height) continue;
        const uint8_t *srow = page->pixels + (uint32_t)ly * (uint32_t)page->stride;
        uint8_t *drow = dst_bits + (uint32_t)hy * (uint32_t)dst_stride;
        for (int32_t hx = 0; hx < hw; ++hx)
        {
            int32_t lx = (hx << 1) - page->off_x;
            if ((uint32_t)lx >= (uint32_t)page->width) continue;
            uint8_t px = srow[lx];
            bool has_ink = negative ? (px >= 128u) : (px < 128u);
            if (has_ink)
                drow[hx >> 3] |= (uint8_t)(1u << (hx & 7));
        }
    }
}

/* True 2D 3-Zone Flat Book Page-Lift ("三区真实平折揭页"):
 * - ZERO cylindrical roll (radius=0), ZERO narrow gray bar, ZERO upside-down flip!
 * - Upper third (< 35% H): locks top-right corner C = (W-1, 0), ny < 0 (never inverts).
 * - Lower third (> 65% H): locks bottom-right corner C = (W-1, H-1), ny > 0 (never inverts).
 * - Middle third (35%..65% H): straight-edge flat fold from right edge C = (W-1, anchor_y)
 *   with exact vertical crease (ny == 0, O(1) word-level ~75-82 FPS fast path!) within
 *   a +/-48 px vertical deadzone, smoothly tilting only on intentional large vertical swings
 *   while keeping both left spine corners strictly bound (s <= 0) for every px >= 0.
 * - Pure crisp white paper back (255 light / 0 dark — ZERO murky gray dots!) with
 *   clean 2 px outer outline, 10 px outer drop shadow, 16 px soft crease inner tint,
 *   and 18 px crease cast shadow onto uncovered next page (bot_page). */
static uint32_t curl_isqrt32(uint32_t v)
{
    uint32_t res = 0u;
    uint32_t bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit != 0u)
    {
        if (v >= res + bit)
        {
            v -= res + bit;
            res = (res >> 1) + bit;
        }
        else
            res >>= 1;
        bit >>= 2;
    }
    return res;
}

static void lift_finalize_pinned(reader_curl_geom_t *out,
                                 int32_t width, int32_t height,
                                 int32_t anchor_y, int32_t px, int32_t py_hint,
                                 bool negative)
{
    const int32_t shadow_back = 20;
    const int32_t shadow_flap = 10;

    if (anchor_y < 0) anchor_y = 0;
    if (anchor_y >= height) anchor_y = height - 1;

    /* 3-zone natural book grip:
     *   anchor_y <  35% H -> locked top-right corner (W-1, 0),   ny < 0
     *   anchor_y >  65% H -> locked bottom-right corner (W-1, H-1), ny > 0
     *   35%..65% H        -> straight-edge flat fold from right edge (ny == 0 by default,
     *                        smoothly tilting only when |py - anchor_y| > 48 px). */
    const int32_t mid_y0 = (height * 35) / 100;
    const int32_t mid_y1 = (height * 65) / 100;
    const bool is_mid_edge = (anchor_y >= mid_y0 && anchor_y <= mid_y1);
    const bool from_bottom = (anchor_y > mid_y1);

    int32_t nx_fp = CURL_FP_ONE;
    int32_t ny_fp = 0;
    int32_t d0_fp;

    if (px >= width - 1)
    {
        /* Resting / closed endpoint: cx >= W-1; at px = W + 28, cx = W + 14 -> 100% pure top_page. */
        int32_t cx2 = (width - 1) + px;
        d0_fp = cx2 << (CURL_FP_SHIFT - 1);
    }
    else if (px <= -width - 56)
    {
        /* Completed endpoint: d0 = -(shadow_back + 12) -> s > shadow_back everywhere -> 100% pure bot_page. */
        d0_fp = (-(shadow_back + 12)) << CURL_FP_SHIFT;
    }
    else if (is_mid_edge)
    {
        int32_t peel = (width - 1) - px; /* > 0 */
        int32_t peel_ref = px >= 0 ? peel : (width - 1);
        int32_t dy = anchor_y - py_hint; /* > 0 when pulling up, < 0 when pulling down */
        int32_t abs_dy = dy < 0 ? -dy : dy;
        const int32_t deadzone = 48;

        int32_t tilt = 0;
        if (abs_dy > deadzone)
        {
            tilt = ((abs_dy - deadzone) * 65) / 100;
            int32_t dist_y = (dy > 0) ? ((height - 1) - anchor_y) : anchor_y;
            int32_t max_ratio = (width * 45) / (dist_y + width / 4 + 1);
            if (max_ratio < 12) max_ratio = 12;
            if (max_ratio > 36) max_ratio = 36;
            int32_t max_tilt = (peel_ref * max_ratio) / 100;
            if (tilt > max_tilt) tilt = max_tilt;
            if (px < 0)
            {
                int32_t fade = (px + width > 0) ? (((px + width) * 256) / width) : 0;
                tilt = (tilt * fade) >> 8;
            }
        }

        if (tilt == 0)
        {
            /* Exact straight-edge vertical flat fold: right edge reflects 1:1 to x = px! */
            int32_t cx2 = (width - 1) + px;
            d0_fp = cx2 << (CURL_FP_SHIFT - 1);
        }
        else
        {
            int32_t vx = peel;
            int32_t vy = (dy > 0) ? tilt : -tilt;
            uint32_t len = curl_isqrt32((uint32_t)((int64_t)vx * vx + (int64_t)vy * vy));
            if (len > 0u)
            {
                nx_fp = (int32_t)(((int64_t)vx << CURL_FP_SHIFT) / (int32_t)len);
                ny_fp = (int32_t)(((int64_t)vy << CURL_FP_SHIFT) / (int32_t)len);
            }
            int32_t mx2 = (width - 1) + px;
            int32_t my2 = 2 * anchor_y - vy;
            d0_fp = (int32_t)(((int64_t)mx2 * nx_fp + (int64_t)my2 * ny_fp) >> 1);
        }
    }
    else
    {
        const int32_t cy = from_bottom ? (height - 1) : 0;
        int32_t peel = (width - 1) - px; /* > 0 */
        int32_t peel_ref = px >= 0 ? peel : (width - 1);

        /* Natural corner lift + 2D vertical finger pull, strictly positive so the corner
         * angle smoothly tracks in [8 deg .. 41 deg] and NEVER flips sign or snaps flat.
         * Note: lift <= 0.88 * peel_ref automatically guarantees px^2 + lift^2 <= (W-1)^2
         * for every px in [0..W-1], keeping both spine corners (0,0) and (0,H-1) bound! */
        int32_t nat_lift = (peel_ref * 40) / 100;
        int32_t user_lift = from_bottom ? (anchor_y - py_hint) : (py_hint - anchor_y);
        int32_t lift = nat_lift + user_lift;
        int32_t min_lift = (peel_ref * 14) / 100;
        int32_t max_lift = (peel_ref * 86) / 100;
        if (max_lift > height - 2) max_lift = height - 2;
        if (min_lift > max_lift) min_lift = max_lift;
        if (lift < min_lift) lift = min_lift;
        if (lift > max_lift) lift = max_lift;

        /* As P exits past the left spine (px < 0), smoothly relax vertical tilt to 0
         * by px = -W so the crease exits cleanly off the left edge with no lingering corner. */
        if (px < 0)
        {
            int32_t fade = (px + width > 0) ? (((px + width) * 256) / width) : 0;
            lift = (lift * fade) >> 8;
        }

        /* Exact perpendicular bisector of P = (px, cy +/- lift) and C = (W-1, cy):
         * V = C - P = (peel, from_bottom ? +lift : -lift),  M = (P + C) / 2. */
        int32_t vx = peel;
        int32_t vy = from_bottom ? lift : -lift;
        uint32_t len = curl_isqrt32((uint32_t)((int64_t)vx * vx + (int64_t)vy * vy));
        if (len > 0u)
        {
            nx_fp = (int32_t)(((int64_t)vx << CURL_FP_SHIFT) / (int32_t)len);
            ny_fp = (int32_t)(((int64_t)vy << CURL_FP_SHIFT) / (int32_t)len);
        }
        int32_t mx2 = (width - 1) + px;
        int32_t my2 = 2 * cy - vy;
        d0_fp = (int32_t)(((int64_t)mx2 * nx_fp + (int64_t)my2 * ny_fp) >> 1);
    }

    int32_t p00 = 0;
    int32_t p10 = (width - 1) * nx_fp;
    int32_t p01 = (height - 1) * ny_fp;
    int32_t p11 = p10 + p01;
    int32_t pmin = p00;
    if (p10 < pmin) pmin = p10;
    if (p01 < pmin) pmin = p01;
    if (p11 < pmin) pmin = p11;
    int32_t pmax = p00;
    if (p10 > pmax) pmax = p10;
    if (p01 > pmax) pmax = p01;
    if (p11 > pmax) pmax = p11;

    out->width = width;
    out->height = height;
    out->nx_fp = nx_fp;
    out->ny_fp = ny_fp;
    out->d0_fp = d0_fp;
    out->radius = 0;
    out->radius_fp = 0;
    out->pi_r_fp = 0;
    out->inv_r_q15 = 0;
    out->shadow_back = shadow_back;
    out->shadow_flap = shadow_flap;
    out->proj_min_fp = pmin;
    out->proj_max_fp = pmax;
    out->step_qx_fp = CURL_FP_ONE - (int32_t)(((int64_t)2 * nx_fp * nx_fp) >> CURL_FP_SHIFT);
    out->step_qy_fp = -(int32_t)(((int64_t)2 * nx_fp * ny_fp) >> CURL_FP_SHIFT);
    out->max_flap_fp = 0;
    out->s_flat_top_fp = 0;
    out->s_flat_bot_fp = shadow_back << CURL_FP_SHIFT;
    out->negative = negative;

    /* Wide persistent dithered cast shadow behind the crease onto the uncovered next page
     * (96 at the fold -> 255 at 36 px, linear+quadratic blend like the reference roll band):
     * hides the in-flight old->new E-Ink transition zone right behind the moving fold. */
    for (int32_t d = 0; d < 64; ++d)
    {
        if (d >= shadow_back)
            out->shadow_back_lut[d] = 255u;
        else
        {
            int32_t rem = shadow_back - d;
            int32_t t_q8 = (rem << 8) / shadow_back;
            int32_t quad_q8 = (t_q8 * t_q8) >> 8;
            int32_t atten = 256 - (((quad_q8 + t_q8) * 64) >> 8); /* 128..255 */
            out->shadow_back_lut[d] = (uint8_t)(atten > 255 ? 255 : atten);
        }
    }
    /* Crisp drop shadow cast by the hovering lifted outer sheet edge onto current page. */
    for (int32_t d = 0; d < 32; ++d)
    {
        if (d >= shadow_flap)
            out->shadow_flap_lut[d] = 255u;
        else
        {
            int32_t rem = shadow_flap - d;
            int32_t t_q8 = (rem << 8) / shadow_flap;
            int32_t quad_q8 = (t_q8 * t_q8) >> 8;
            int32_t atten = 256 - (((quad_q8 + t_q8) * 50) >> 8); /* 156..255 */
            out->shadow_flap_lut[d] = (uint8_t)(atten > 255 ? 255 : atten);
        }
    }
    out->valid = true;
}

void reader_curl_solve_geom_2d(reader_curl_geom_t *out,
                               int32_t width, int32_t height,
                               int32_t anchor_y, int32_t fx, int32_t fy,
                               bool negative)
{
    memset(out, 0, sizeof(*out));
    if (width <= 0 || height <= 0) return;
    lift_finalize_pinned(out, width, height, anchor_y, fx, fy, negative);
}

void reader_curl_solve_geom(reader_curl_geom_t *out,
                            int32_t width, int32_t height,
                            int32_t anchor_y, int32_t drag_y,
                            int32_t progress_q12, bool negative)
{
    memset(out, 0, sizeof(*out));
    if (width <= 0 || height <= 0) return;
    if (progress_q12 < 0) progress_q12 = 0;
    if (progress_q12 > 4096) progress_q12 = 4096;

    /* progress=0    -> px = W + 28  (100% pure top_page)
     * progress=4096 -> px = -W - 56 (100% pure bot_page) */
    int32_t px_start = width + 28;
    int32_t px_end = -width - 56;
    int32_t px = px_start + (int32_t)(((int64_t)(px_end - px_start) * progress_q12) >> 12);
    int32_t fy = anchor_y + (int32_t)(((int64_t)drag_y * progress_q12) >> 12);
    lift_finalize_pinned(out, width, height, anchor_y, px, fy, negative);
}

static inline void lift_row_xbounds(const reader_curl_geom_t *g, int32_t y,
                                    int32_t *out_x0, int32_t *out_x1)
{
    /* Compute exact conservative horizontal span [out_x0 .. out_x1] on scanline y
     * where pixels are NOT pure flat top_page (for x < out_x0) and NOT pure flat
     * bot_page (for x > out_x1). */
    const int32_t W = g->width;
    const int32_t nx = g->nx_fp;
    const int32_t ny = g->ny_fp;
    const int32_t d0 = g->d0_fp;
    const int32_t sh_b = g->shadow_back;
    const int32_t sh_f = g->shadow_flap;

    /* Crease crossing on scanline y: x*nx + y*ny = d0 -> x_cr = (d0 - y*ny) / nx */
    int32_t rhs = d0 - y * ny;
    int32_t x_cr = (rhs >= 0) ? (rhs / nx) : ((rhs - nx + 1) / nx);
    /* Rightmost active pixel (end of crease shadow on bot_page): */
    int32_t sb_dx = ((sh_b << CURL_FP_SHIFT) + nx - 1) / nx;
    int32_t rx1 = x_cr + sb_dx;

    /* Leftmost pixel where reflected (qx, qy) is within [-sh_f .. W-1+sh_f] x [-sh_f .. H-1+sh_f]:
     * Reflected x decreases left of crease with s < 0: qx = x - 2*s*nx = x*(1-2*nx^2) - 2*nx*(y*ny - d0).
     * Even simpler & exact: solve qx <= W - 1 + sh_f (since nx^2 >= 0.70, 1 - 2*nx^2 <= -0.40 < 0,
     * so qx strictly INCREASES as x moves LEFT!). */
    int32_t k_qx = -g->step_qx_fp; /* = 2*nx^2 - 1 > 0 */
    int32_t qx_at_0 = (int32_t)(((int64_t)2 * nx * (d0 - y * ny)) >> CURL_FP_SHIFT);
    int32_t max_qx = (W - 1 + sh_f) << CURL_FP_SHIFT;
    int32_t rx0 = 0;
    if (qx_at_0 > max_qx && k_qx > 0)
        rx0 = (qx_at_0 - max_qx) / k_qx - 1;
    /* Also bound by crease itself when crease is far off right edge */
    if (rx0 > x_cr - sh_f) rx0 = x_cr - sh_f;

    *out_x0 = rx0;
    *out_x1 = rx1;
}

bool reader_curl_band_xbounds(const reader_curl_geom_t *g,
                              int32_t y0, int32_t y1,
                              int32_t *out_x0, int32_t *out_x1)
{
    if (!g || !g->valid || y0 > y1) return false;
    int32_t a0, a1, b0, b1;
    lift_row_xbounds(g, y0, &a0, &a1);
    lift_row_xbounds(g, y1, &b0, &b1);
    int32_t x0 = a0 < b0 ? a0 : b0;
    if (x0 < 0) x0 = 0;
    if (x0 >= g->width) return false;
    *out_x0 = x0;
    *out_x1 = g->width - 1;
    return true;
}

bool reader_curl_band_active_xbounds(const reader_curl_geom_t *g,
                                     int32_t y0, int32_t y1,
                                     int32_t *out_x0, int32_t *out_x1)
{
    if (!g || !g->valid || y0 > y1) return false;
    int32_t a0, a1, b0, b1;
    lift_row_xbounds(g, y0, &a0, &a1);
    lift_row_xbounds(g, y1, &b0, &b1);
    int32_t x0 = a0 < b0 ? a0 : b0;
    int32_t x1 = a1 > b1 ? a1 : b1;
    if (x0 < 0) x0 = 0;
    if (x1 >= g->width) x1 = g->width - 1;
    if (x0 > x1 || x0 >= g->width || x1 < 0) return false;
    *out_x0 = x0;
    *out_x1 = x1;
    return true;
}

void reader_curl_build_reflection_matrix(const reader_curl_geom_t *g, float mat_3x3[9])
{
    if (!g || !g->valid || !mat_3x3) return;
    const float nx = (float)g->nx_fp / (float)CURL_FP_ONE;
    const float ny = (float)g->ny_fp / (float)CURL_FP_ONE;
    const float d0 = (float)g->d0_fp / (float)CURL_FP_ONE;
    mat_3x3[0] = 1.0f - 2.0f * nx * nx;
    mat_3x3[1] = -2.0f * nx * ny;
    mat_3x3[2] = 2.0f * nx * d0;
    mat_3x3[3] = -2.0f * nx * ny;
    mat_3x3[4] = 1.0f - 2.0f * ny * ny;
    mat_3x3[5] = 2.0f * ny * d0;
    mat_3x3[6] = 0.0f; mat_3x3[7] = 0.0f; mat_3x3[8] = 1.0f;
}

void reader_curl_render_band_l2(const reader_curl_geom_t *g,
                                const reader_curl_page_t *top_page,
                                const reader_curl_page_t *bot_page,
                                uint8_t *dst, int32_t dst_stride,
                                int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                const uint8_t *l2_back, int32_t l2_x0,
                                int32_t l2_w, int32_t l2_stride)
{
    (void)l2_back; (void)l2_x0; (void)l2_w; (void)l2_stride;
    if (!g || !g->valid || !dst || x0 > x1 || y0 > y1) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= g->width) x1 = g->width - 1;
    if (y1 >= g->height) y1 = g->height - 1;
    if (x0 > x1 || y0 > y1) return;

    const int32_t W = g->width;
    const int32_t H = g->height;
    const int32_t nx = g->nx_fp;
    const int32_t ny = g->ny_fp;
    const int32_t d0 = g->d0_fp;
    const int32_t sh_back = g->shadow_back;
    const int32_t sh_flap = g->shadow_flap;
    const int32_t step_qx = g->step_qx_fp;
    const int32_t step_qy = g->step_qy_fp;
    const bool neg = g->negative;
    const uint8_t paper = neg ? 0u : 255u;
    const uint8_t edge_outer = neg ? 192u : 24u;
    const uint8_t edge_crease = neg ? 112u : 72u;

    /* Taper crease & outer-edge shadows smoothly right when lifting starts from the right bezel. */
    int32_t max_peel_px = (g->proj_max_fp - d0) >> CURL_FP_SHIFT;
    if (max_peel_px <= 0)
    {
        for (int32_t y = y0; y <= y1; ++y)
            copy_page_span_crisp(top_page, dst + (uint32_t)(y - y0) * (uint32_t)dst_stride,
                                 y, x0, x1 - x0 + 1, paper);
        return;
    }

    for (int32_t y = y0; y <= y1; ++y)
    {
        uint8_t *out_row = dst + (uint32_t)(y - y0) * (uint32_t)dst_stride;
        int32_t span_x0 = 0, span_x1 = -1;
        lift_row_xbounds(g, y, &span_x0, &span_x1);

        int32_t ax0 = x0;
        if (span_x0 > x0)
        {
            int32_t top_end = (span_x0 - 1) < x1 ? (span_x0 - 1) : x1;
            copy_page_span_crisp(top_page, out_row, y, x0, top_end - x0 + 1, paper);
            ax0 = top_end + 1;
        }
        int32_t ax1 = x1;
        if (span_x1 + 1 <= x1)
        {
            int32_t bot_start = (span_x1 + 1) > ax0 ? (span_x1 + 1) : ax0;
            if (bot_start <= x1)
            {
                copy_page_span_crisp(bot_page, out_row + (bot_start - x0), y,
                                     bot_start, x1 - bot_start + 1, paper);
                ax1 = bot_start - 1;
            }
        }
        if (ax0 > ax1) continue;

        int32_t s_fp = ax0 * nx + y * ny - d0;
        int32_t qx_fp = (ax0 << CURL_FP_SHIFT) - (int32_t)(((int64_t)2 * s_fp * nx) >> CURL_FP_SHIFT);
        int32_t qy_fp = (y << CURL_FP_SHIFT) - (int32_t)(((int64_t)2 * s_fp * ny) >> CURL_FP_SHIFT);

        for (int32_t x = ax0; x <= ax1; ++x, s_fp += nx, qx_fp += step_qx, qy_fp += step_qy)
        {
            uint8_t out_px;
            if (s_fp < 0)
            {
                int32_t qx = qx_fp >> CURL_FP_SHIFT;
                int32_t qy = qy_fp >> CURL_FP_SHIFT;
                if ((uint32_t)qx < (uint32_t)W && (uint32_t)qy < (uint32_t)H)
                {
                    /* Inside FULL lifted flat paper sheet ("纸背素净", zero mirrored clutter) */
                    int32_t s_neg = (-s_fp) >> CURL_FP_SHIFT;
                    bool outer_edge = (qx >= W - 2) || (qy <= 1) || (qy >= H - 2);
                    if (outer_edge)
                        out_px = edge_outer;
                    else if (s_neg <= 1)
                        out_px = edge_crease;
                    else
                    {
                        /* Pure clean white paper back (255 light / 0 dark) with a 16 px
                         * roll shading band (128 -> 255) right next to the fold. */
                        int32_t g_px = s_neg < 16 ? s_neg : 16;
                        if (neg)
                            out_px = (uint8_t)(32 - (32 * g_px) / 16); /* 32 -> 0 */
                        else
                            out_px = (uint8_t)(128 + (127 * g_px) / 16); /* 128 -> 255 */
                    }
                }
                else
                {
                    /* Current page underneath the hovering lifted page corner */
                    uint8_t raw = sample_page_clamped(top_page, x, y, paper);
                    out_px = (raw & 0x80u) ? 255u : 0u;
                    int32_t ox = (qx >= W) ? (qx - (W - 1)) : (qx < 0 ? -qx : 0);
                    int32_t oy = (qy >= H) ? (qy - (H - 1)) : (qy < 0 ? -qy : 0);
                    int32_t od = ox > oy ? ox : oy;
                    if (od > 0 && od <= sh_flap)
                    {
                        int32_t atten = g->shadow_flap_lut[od - 1];
                        if (max_peel_px < 12)
                            atten = 255 - (((255 - atten) * max_peel_px) / 12);
                        out_px = (uint8_t)(((int32_t)out_px * atten) >> 8);
                    }
                }
            }
            else
            {
                /* Uncovered next page with soft cast shadow right next to the crease */
                int32_t d = s_fp >> CURL_FP_SHIFT;
                uint8_t raw = sample_page_clamped(bot_page, x, y, paper);
                out_px = (raw & 0x80u) ? 255u : 0u;
                if (d < sh_back)
                {
                    int32_t atten = g->shadow_back_lut[d];
                    if (max_peel_px < 12)
                    {
                        int32_t p = max_peel_px < 0 ? 0 : max_peel_px;
                        atten = 255 - (((255 - atten) * p) / 12);
                    }
                    out_px = (uint8_t)(((int32_t)out_px * atten) >> 8);
                }
            }
            out_row[x - x0] = out_px;
        }
    }
}

void reader_curl_render_band(const reader_curl_geom_t *g,
                             const reader_curl_page_t *top_page,
                             const reader_curl_page_t *bot_page,
                             uint8_t *dst, int32_t dst_stride,
                             int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    reader_curl_render_band_l2(g, top_page, bot_page, dst, dst_stride,
                               x0, y0, x1, y1, NULL, 0, 0, 0);
}

#ifndef READER_CURL_HOST_ONLY

#include "../common/reader/reader.h"
#include "../common/reader/reader_view_touch.h"
#include "platform/epd_app.h"
#include "ui_settings.h"
#include <rtthread.h>

#define CURL_MAX_WIDTH         1216
#define CURL_TICK_PERIOD_MS    8u     /* 125 Hz coalesced tick matching 120 Hz touch & 85.4 Hz Ring-LUT */
#define CURL_PIPE_KA_PERIOD_MS 48u    /* 4-subframe retirement pump while pipe is warm */
#define CURL_PIPE_IDLE_MS      380u   /* > 26W+3stag (339 ms) and < PIPE_IDLE_SUBFRAMES (632 ms) */
#define CURL_PIPE_IDLE_LP_MS   340u   /* Exact 26W+3stag completion for isolated auto-turns (0 extra pad) */
#define CURL_PIPE_WAIT_MAX_MS  1400u  /* Hard cap if reader turn is still binding when idle expires */
#define CURL_WAIT_PIPE_MAX_MS  650u   /* Hard safety cap if panel is busy on cold start */
#define CURL_DRAG_TRIGGER_PX   14     /* Prevents accidental prev-page triggers on thumb lift jitter */
#define CURL_FLING_VEL_PX_S    260    /* Horizontal fling velocity commits turn */

#if defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE
#define CURL_DBG(...) rt_kprintf(__VA_ARGS__)
#else
#define CURL_DBG(...) ((void)0)
#endif

typedef struct {
    bool active;
    bool low_power;
    lv_obj_t *screen;
    lv_timer_t *idle_timer;
    uint32_t armed_tick;
    uint32_t turns_since_gc;
} curl_pipe_ka_t;

static curl_pipe_ka_t g_curl_pipe;

typedef struct {
    bool active;
    bool dragging;
    bool animating;
    bool anim_pending_start;
    bool pipe_started;
    bool commit_target;
    bool low_power;
    bool negative;
    bool has_nbr;
    bool dirty;
    int dir; /* +1 forward (next), -1 backward (prev) */
    lv_obj_t *screen;
    lv_obj_t *body;
    reader_curl_commit_cb_t on_commit;
    void *user;
    lv_timer_t *timer;

    int32_t canvas_x;
    int32_t canvas_y;
    int32_t canvas_w;
    int32_t canvas_h;

    reader_curl_page_t top_page;
    reader_curl_page_t bot_page;

    bool touch_down;
    int32_t start_x, start_y;
    int32_t finger_x, finger_y;
    int32_t last_x, last_y;
    uint32_t last_tick;
    int32_t vel_x_px_s;

    int32_t anchor_y;
    int32_t curl_fx, curl_fy;
    int32_t anim_start_fx, anim_start_fy;
    int32_t anim_target_fx, anim_target_fy;
    uint32_t anim_start_tick;
    uint32_t anim_dur_ms;
    uint32_t wait_pipe_start;
    uint32_t last_render_tick;
    uint32_t last_tiles;
    uint32_t frames_rendered;

    bool has_prev_geom;
    reader_curl_geom_t prev_geom;
} reader_curl_ctx_t;

static reader_curl_ctx_t g_curl;

/* Why the last curl_begin_session() failed: 0 ok, 1 reader busy binding, 2 neighbor page
 * still rendering, 3 book edge, 4 other. 1/2 are transient: the turn is deferred (never
 * dropped) until the neighbor is ready, falling back to a plain page turn on timeout. */
enum { CURL_FAIL_NONE = 0, CURL_FAIL_WAITING, CURL_FAIL_NBR, CURL_FAIL_EDGE, CURL_FAIL_OTHER };
static int g_begin_fail;
static int g_nbr_wait_dir;

typedef struct {
    lv_timer_t *timer;
    int dir;
    int32_t anchor_y;
    lv_obj_t *screen;
    lv_obj_t *body;
    reader_curl_commit_cb_t cb;
    void *user;
    uint32_t start_tick;
} curl_defer_t;

static curl_defer_t g_defer;
#define CURL_DEFER_POLL_MS 16u
#define CURL_DEFER_MAX_MS  900u

static void curl_pipe_ka_end(bool settle)
{
    CURL_DBG("curl_dbg ka_end settle=%u active=%u pipe=%u\n", (unsigned)settle,
             (unsigned)g_curl_pipe.active, (unsigned)epd_app_direct_pipe_active());
    if (g_curl_pipe.idle_timer)
    {
        lv_timer_delete(g_curl_pipe.idle_timer);
        g_curl_pipe.idle_timer = NULL;
    }
    if (!g_curl_pipe.active) return;
    lv_obj_t *scr = g_curl_pipe.screen;
    g_curl_pipe.active = false;
    g_curl_pipe.low_power = false;
    g_curl_pipe.screen = NULL;
    /* Always release direct_pipe ownership in epd_refresh even if the driver
     * idle watchdog already closed pipe_active (prevents direct_pipe_active leak). */
    epd_app_direct_pipe_end(scr && lv_obj_is_valid(scr) ? scr : NULL, settle);
}

static void curl_pipe_ka_idle_cb(lv_timer_t *timer)
{
    (void)timer;
    if (g_curl.active)
    {
        if (g_curl_pipe.idle_timer) lv_timer_pause(g_curl_pipe.idle_timer);
        return;
    }
    if (!epd_app_direct_pipe_active())
    {
        curl_pipe_ka_end(true);
        return;
    }
    uint32_t idle_ms = lv_tick_elaps(g_curl_pipe.armed_tick);
    uint32_t idle_limit = g_curl_pipe.low_power ? CURL_PIPE_IDLE_LP_MS : CURL_PIPE_IDLE_MS;
    if (idle_ms >= idle_limit)
    {
        if (!epd_reader_waiting())
        {
            static const unsigned refresh_counts[] = {UI_FULL_REFRESH_COUNTS};
            unsigned idx = ui_settings_index(UI_SETTING_FULL_REFRESH);
            unsigned cadence = idx < (sizeof(refresh_counts) / sizeof(refresh_counts[0]))
                             ? refresh_counts[idx] : 20u;
            if (cadence > 0u && g_curl_pipe.turns_since_gc >= cadence)
            {
                g_curl_pipe.turns_since_gc = 0u;
                curl_pipe_ka_end(false);
                epd_app_request_full_refresh();
                return;
            }
            /* User paused to read: 26B/26W already drove the page body to full white/black
             * rails in real time. Close the pipe without forcing a redundant body redraw so
             * only a changed footer digit (if any) updates silently (0 ms if unchanged!). */
            curl_pipe_ka_end(false);
            return;
        }
        if (idle_ms >= CURL_PIPE_WAIT_MAX_MS)
        {
            curl_pipe_ka_end(false);
            return;
        }
    }
    epd_app_direct_pipe_commit();
}

static void curl_pipe_ka_arm(lv_obj_t *scr, bool low_power)
{
    if (!scr || !epd_app_direct_pipe_active())
    {
        curl_pipe_ka_end(false);
        return;
    }
    g_curl_pipe.active = true;
    g_curl_pipe.low_power = low_power;
    g_curl_pipe.screen = scr;
    g_curl_pipe.armed_tick = lv_tick_get();
    if (!g_curl_pipe.idle_timer)
        g_curl_pipe.idle_timer = lv_timer_create(curl_pipe_ka_idle_cb, CURL_PIPE_KA_PERIOD_MS, NULL);
    if (g_curl_pipe.idle_timer)
    {
        lv_timer_set_period(g_curl_pipe.idle_timer, CURL_PIPE_KA_PERIOD_MS);
        lv_timer_reset(g_curl_pipe.idle_timer);
        lv_timer_resume(g_curl_pipe.idle_timer);
    }
    else
        curl_pipe_ka_end(false);
}

static bool curl_pipe_ensure(lv_obj_t *scr, bool low_power)
{
    if (!scr) return false;
    uint32_t flags = EPD_PIPE_FLAG_TURBO | EPD_PIPE_FLAG_DITHER |
                     EPD_PIPE_FLAG_NO_POLISH | EPD_PIPE_FLAG_SETTLE_GL16;
    if (low_power) flags |= EPD_PIPE_FLAG_NO_KEEPALIVE;
    if (g_curl_pipe.active && g_curl_pipe.screen != scr)
        curl_pipe_ka_end(false);
    if (g_curl_pipe.active && epd_app_direct_pipe_active())
    {
        if (g_curl_pipe.low_power != low_power)
        {
            g_curl_pipe.low_power = low_power;
            (void)epd_app_direct_pipe_begin(scr, flags);
        }
        if (g_curl_pipe.idle_timer) lv_timer_pause(g_curl_pipe.idle_timer);
        return true;
    }
    g_curl_pipe.active = false;
    g_curl_pipe.low_power = false;
    g_curl_pipe.screen = NULL;
    /* Keep NO_POLISH (zero useless 18B/18W blink) + SETTLE_GL16 (guaranteed zero-black-flash
     * GL16_FAST settle when curl_pipe_ka_end(true) runs after the user pauses to read). */
    if (!epd_app_direct_pipe_begin(scr, flags))
    {
        CURL_DBG("curl_dbg pipe_begin_fail\n");
        return false;
    }
    g_curl_pipe.active = true;
    g_curl_pipe.low_power = low_power;
    g_curl_pipe.screen = scr;
    if (g_curl_pipe.idle_timer) lv_timer_pause(g_curl_pipe.idle_timer);
    return true;
}

static void curl_try_fill_neighbor(void)
{
    if (g_curl.has_nbr || !g_curl.active) return;
    bool at_edge = false;
    epd_reader_page_surface_t nbr_surf;
    if (!epd_reader_neighbor_acquire(g_curl.dir, &nbr_surf, &at_edge)) return;
    if (!nbr_surf.image || !nbr_surf.image->data) return;

    reader_curl_page_t nbr_pg = {
        .pixels = nbr_surf.image->data,
        .stride = (int32_t)nbr_surf.image->header.stride,
        .width  = (int32_t)nbr_surf.image->header.w,
        .height = (int32_t)nbr_surf.image->header.h,
        .off_x  = nbr_surf.x,
        .off_y  = nbr_surf.y - g_curl.canvas_y,
    };
    if (g_curl.dir > 0) g_curl.bot_page = nbr_pg;
    else                g_curl.top_page = nbr_pg;
    g_curl.has_nbr = true;
    g_curl.has_prev_geom = false;
}

static void curl_update_finger_2d(void)
{
    /* True 1:1 pinned-corner finger tracking:
     * - curl_fx is the lifted corner TIP P.x (NOT crease M.x!), so the corner tip
     *   moves 1:1 directly beneath the user's finger without 2x overshoot!
     * - For dir > 0 (next): maps start_x -> 0 smoothly onto px = (W-1) -> 0
     *   (exact 1:1 when starting near right bezel, smooth zero-jump catchup from mid-screen).
     * - For dir < 0 (prev): unfolds smoothly from left spine px = -(W-1) -> (W-1).
     * - curl_fy tracks exact 1:1 vertical delta so pulling up/down smoothly tilts the corner. */
    int32_t W = g_curl.canvas_w;
    int32_t H = g_curl.canvas_h;
    int32_t px;
    if (g_curl.dir > 0)
    {
        int32_t peel_dx = g_curl.start_x - g_curl.finger_x;
        if (peel_dx <= 0)
            px = W + 28;
        else
        {
            int32_t denom = g_curl.start_x >= (W - 72) ? (W - 1)
                          : (g_curl.start_x > (W / 2) ? g_curl.start_x : (W / 2));
            int32_t mapped = (int32_t)(((int64_t)peel_dx * (W - 1)) / denom);
            px = (W - 1) - mapped;
            if (px < -(W / 3)) px = -(W / 3);
        }
    }
    else
    {
        int32_t unpeel_dx = g_curl.finger_x - g_curl.start_x;
        if (unpeel_dx <= 0)
            px = -W - 56;
        else
        {
            int32_t avail = (W - 1) - g_curl.start_x;
            if (avail < W / 2) avail = W / 2;
            px = -(W - 1) + (int32_t)(((int64_t)unpeel_dx * (2 * (W - 1))) / avail);
            if (px > W + 28) px = W + 28;
        }
    }
    int32_t py = g_curl.anchor_y + (g_curl.finger_y - g_curl.start_y);
    if (py < -H / 2) py = -H / 2;
    if (py > H + H / 2) py = H + H / 2;
    g_curl.curl_fx = px;
    g_curl.curl_fy = py;
}

static void curl_pack_geom(epd_app_curl_geom_t *dst, const reader_curl_geom_t *src)
{
    dst->width = src->width;
    dst->height = src->height;
    dst->nx_fp = src->nx_fp;
    dst->ny_fp = src->ny_fp;
    dst->d0_fp = src->d0_fp;
    dst->radius = src->radius;
    dst->radius_fp = src->radius_fp;
    dst->pi_r_fp = src->pi_r_fp;
    dst->inv_r_q15 = src->inv_r_q15;
    dst->step_qx_fp = src->step_qx_fp;
    dst->step_qy_fp = src->step_qy_fp;
    dst->s_flat_top_fp = src->s_flat_top_fp;
    dst->s_flat_bot_fp = src->s_flat_bot_fp;
    dst->max_flap_fp = src->max_flap_fp;
    dst->shadow_back = src->shadow_back;
    dst->shadow_flap = src->shadow_flap;
    memcpy(dst->shadow_back_lut, src->shadow_back_lut, sizeof(dst->shadow_back_lut));
    memcpy(dst->shadow_flap_lut, src->shadow_flap_lut, sizeof(dst->shadow_flap_lut));
    dst->negative = src->negative;
}

static bool curl_render_frame(bool force_full)
{
    if (!g_curl.active || !g_curl.screen) return false;
    if (!g_curl.has_nbr) curl_try_fill_neighbor();

    if (g_curl.pipe_started && !epd_app_direct_pipe_active())
    {
        g_curl.pipe_started = false;
        g_curl_pipe.active = false;
        g_curl_pipe.screen = NULL;
    }
    if (!g_curl.pipe_started)
    {
        if (!curl_pipe_ensure(g_curl.screen, g_curl.low_power))
            return false;
        g_curl.pipe_started = true;
    }

    reader_curl_geom_t geom;
    reader_curl_solve_geom_2d(&geom, g_curl.canvas_w, g_curl.canvas_h,
                              g_curl.anchor_y, g_curl.curl_fx, g_curl.curl_fy,
                              g_curl.negative);
    if (!geom.valid) return false;

    bool full = force_full || !g_curl.has_prev_geom;
    if (!full && g_curl.dragging &&
        geom.d0_fp == g_curl.prev_geom.d0_fp &&
        geom.nx_fp == g_curl.prev_geom.nx_fp &&
        geom.ny_fp == g_curl.prev_geom.ny_fp)
    {
        g_curl.dirty = false;
        return true;
    }
    epd_app_curl_geom_t cur_g, prev_g;
    curl_pack_geom(&cur_g, &geom);
    const epd_app_curl_geom_t *prev_ptr = NULL;
    if (!full)
    {
        curl_pack_geom(&prev_g, &g_curl.prev_geom);
        prev_ptr = &prev_g;
    }
    epd_app_curl_page_t top_pg = {
        .pixels = g_curl.top_page.pixels,
        .stride = g_curl.top_page.stride,
        .width  = g_curl.top_page.width,
        .height = g_curl.top_page.height,
        .off_x  = g_curl.top_page.off_x,
        .off_y  = g_curl.top_page.off_y,
        .back_bits = NULL,
        .back_stride = 0,
    };
    epd_app_curl_page_t bot_pg = {
        .pixels = g_curl.bot_page.pixels,
        .stride = g_curl.bot_page.stride,
        .width  = g_curl.bot_page.width,
        .height = g_curl.bot_page.height,
        .off_x  = g_curl.bot_page.off_x,
        .off_y  = g_curl.bot_page.off_y,
        .back_bits = NULL,
        .back_stride = 0,
    };

#if defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE
    static uint32_t dbg_last_frame_ms;
    uint32_t dbg_t0 = lv_tick_get();
#endif
    uint32_t cols = epd_app_direct_pipe_curl_frame(
        (uint16_t)g_curl.canvas_x, (uint16_t)g_curl.canvas_y,
        &cur_g, prev_ptr, (force_full || (full && g_curl.frames_rendered > 0u)) ? 0 : g_curl.dir,
        &top_pg, &bot_pg);
#if defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE
    uint32_t dbg_c0 = lv_tick_get();
#endif
    if (cols > 0u)
        epd_app_direct_pipe_commit();
#if defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE
    uint32_t dbg_c1 = lv_tick_get();
    uint32_t dbg_gap = dbg_last_frame_ms ? (dbg_t0 - dbg_last_frame_ms) : 0u;
    dbg_last_frame_ms = dbg_c1;
    rt_kprintf("curl_prof f=%lu drag=%u full=%u nbr=%u gap=%lu fused=%lu com=%lu tot=%lu cols=%lu fx=%ld\n",
               (unsigned long)g_curl.frames_rendered, (unsigned)g_curl.dragging,
               (unsigned)full, (unsigned)g_curl.has_nbr,
               (unsigned long)dbg_gap, (unsigned long)(dbg_c0 - dbg_t0),
               (unsigned long)(dbg_c1 - dbg_c0), (unsigned long)(dbg_c1 - dbg_t0),
               (unsigned long)cols, (long)g_curl.curl_fx);
#endif
    g_curl.prev_geom = geom;
    g_curl.has_prev_geom = true;
    g_curl.dirty = false;
    g_curl.last_tiles = cols;
    g_curl.last_render_tick = lv_tick_get();
    ++g_curl.frames_rendered;
    return true;
}

static void curl_finish_internal(bool commit, bool settle, bool force_close_pipe)
{
    if (g_curl.timer)
    {
        lv_timer_delete(g_curl.timer);
        g_curl.timer = NULL;
    }
    lv_obj_t *scr = g_curl.screen;
    bool was_piped = g_curl.pipe_started;
    bool had_nbr = g_curl.has_nbr;
    bool low_power = g_curl.low_power;
    int dir = g_curl.dir;
    reader_curl_commit_cb_t cb = g_curl.on_commit;
    void *user = g_curl.user;

    memset(&g_curl, 0, sizeof(g_curl));
    epd_reader_neighbor_release();

    if (commit && dir)
        ++g_curl_pipe.turns_since_gc;
    CURL_DBG("curl_dbg finish commit=%u settle=%u force=%u piped=%u nbr=%u dir=%d\n",
             (unsigned)commit, (unsigned)settle, (unsigned)force_close_pipe,
             (unsigned)was_piped, (unsigned)had_nbr, dir);

    if (was_piped)
    {
        bool keep_hot = !force_close_pipe && !settle && (!commit || had_nbr);
        if (keep_hot) curl_pipe_ka_arm(scr, low_power);
        else          curl_pipe_ka_end(!commit && settle);
    }
    else if (force_close_pipe)
        curl_pipe_ka_end(settle);

    if (commit && cb && dir)
        cb(dir, user);
}

static void curl_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!g_curl.active)
    {
        curl_finish_internal(false, false, false);
        return;
    }
    if (g_curl.dragging)
    {
        if (g_curl.dirty || !g_curl.pipe_started)
        {
            curl_update_finger_2d();
            curl_render_frame(false);
        }
        return;
    }
    if (!g_curl.animating)
    {
        curl_finish_internal(false, false, false);
        return;
    }

    if (g_curl.anim_pending_start)
    {
        if (!curl_pipe_ensure(g_curl.screen, g_curl.low_power))
        {
            if (lv_tick_elaps(g_curl.wait_pipe_start) >= CURL_WAIT_PIPE_MAX_MS)
                curl_finish_internal(g_curl.commit_target, false, true);
            return;
        }
        g_curl.pipe_started = true;
        g_curl.anim_pending_start = false;
        g_curl.anim_start_tick = lv_tick_get();
    }

    uint32_t elapsed = lv_tick_elaps(g_curl.anim_start_tick);
    if (elapsed >= g_curl.anim_dur_ms)
    {
        if (g_curl.frames_rendered == 0u)
        {
            g_curl.curl_fx = (g_curl.anim_start_fx + g_curl.anim_target_fx) / 2;
            if (curl_render_frame(false))
                return;
        }
        g_curl.curl_fx = g_curl.anim_target_fx;
        curl_render_frame(false);
        curl_finish_internal(g_curl.commit_target, false, false);
        return;
    }
    int32_t t_q12 = (int32_t)((elapsed * 4096u) / g_curl.anim_dur_ms);
    int32_t inv = 4096 - t_q12;
    int32_t quad_q12 = 4096 - ((inv * inv) >> 12);
    int32_t ease_q12 = (t_q12 + quad_q12) >> 1;

    g_curl.curl_fx = g_curl.anim_start_fx +
        (((g_curl.anim_target_fx - g_curl.anim_start_fx) * ease_q12) >> 12);
    g_curl.curl_fy = g_curl.anim_start_fy +
        (((g_curl.anim_target_fy - g_curl.anim_start_fy) * ease_q12) >> 12);
    if (curl_render_frame(false) && g_curl.frames_rendered > 1u && g_curl.curl_fx == g_curl.anim_target_fx)
        curl_finish_internal(g_curl.commit_target, false, false);
}

static void curl_arm_timer(void)
{
    if (!g_curl.timer)
        g_curl.timer = lv_timer_create(curl_tick_cb, CURL_TICK_PERIOD_MS, NULL);
    else
    {
        lv_timer_set_period(g_curl.timer, CURL_TICK_PERIOD_MS);
        lv_timer_reset(g_curl.timer);
        lv_timer_resume(g_curl.timer);
    }
}

static bool curl_begin_session(lv_obj_t *screen, lv_obj_t *reader_body, int dir,
                               int32_t anchor_y, reader_curl_commit_cb_t on_commit, void *user,
                               bool wait_nbr)
{
    g_begin_fail = CURL_FAIL_OTHER;
    if (!screen || !reader_body || !dir) return false;
    if (epd_reader_waiting())
    {
        g_begin_fail = CURL_FAIL_WAITING;
        CURL_DBG("curl_dbg begin_fail waiting\n");
        return false;
    }
    epd_reader_page_surface_t cur_surf;
    if (!epd_reader_current_surface(reader_body, &cur_surf) || !cur_surf.image)
    {
        CURL_DBG("curl_dbg begin_fail no_cur\n");
        return false;
    }

    bool at_edge = false;
    epd_reader_page_surface_t nbr_surf;
    bool has_nbr = epd_reader_neighbor_acquire(dir, &nbr_surf, &at_edge);
    for (unsigned tries = 0u; wait_nbr && !has_nbr && !at_edge && tries < 4u; ++tries)
    {
        rt_thread_mdelay(2);
        has_nbr = epd_reader_neighbor_acquire(dir, &nbr_surf, &at_edge);
    }
    /* Strictly require real neighbor page pixels before starting any page-lift:
     * NEVER sweep away the current page onto a blank white NULL neighbor! */
    if (at_edge || !has_nbr || !nbr_surf.image || !nbr_surf.image->data)
    {
        g_begin_fail = at_edge ? CURL_FAIL_EDGE : CURL_FAIL_NBR;
        CURL_DBG("curl_dbg begin_fail nbr edge=%u has=%u dir=%d\n", (unsigned)at_edge, (unsigned)has_nbr, dir);
        epd_reader_neighbor_release();
        return false;
    }

    int32_t scr_w = lv_obj_get_width(screen);
    int32_t scr_h = lv_obj_get_height(screen);
    if (scr_w <= 0 || scr_w > CURL_MAX_WIDTH || scr_h <= 0)
    {
        epd_reader_neighbor_release();
        return false;
    }

    int32_t cy = cur_surf.full_picture ? 0 : cur_surf.y;
    int32_t ch = cur_surf.full_picture ? scr_h : (int32_t)cur_surf.image->header.h;
    if (cy < 0) cy = 0;
    if (cy + ch > scr_h) ch = scr_h - cy;
    if (ch <= 0)
    {
        epd_reader_neighbor_release();
        return false;
    }

    reader_curl_page_t cur_pg = {
        .pixels = cur_surf.image->data,
        .stride = (int32_t)cur_surf.image->header.stride,
        .width  = (int32_t)cur_surf.image->header.w,
        .height = (int32_t)cur_surf.image->header.h,
        .off_x  = cur_surf.x,
        .off_y  = cur_surf.y - cy,
    };
    reader_curl_page_t nbr_pg = {
        .pixels = nbr_surf.image->data,
        .stride = (int32_t)nbr_surf.image->header.stride,
        .width  = (int32_t)nbr_surf.image->header.w,
        .height = (int32_t)nbr_surf.image->header.h,
        .off_x  = nbr_surf.x,
        .off_y  = nbr_surf.y - cy,
    };

    g_curl.active = true;
    g_curl.dragging = false;
    g_curl.animating = false;
    g_curl.anim_pending_start = false;
    g_curl.pipe_started = false;
    g_curl.commit_target = false;
    g_curl.low_power = false;
    g_curl.negative = cur_surf.negative;
    g_curl.has_nbr = true;
    g_curl.dirty = false;
    g_curl.dir = dir;
    g_curl.screen = screen;
    g_curl.body = reader_body;
    g_curl.on_commit = on_commit;
    g_curl.user = user;
    g_curl.canvas_x = 0;
    g_curl.canvas_y = cy;
    g_curl.canvas_w = scr_w;
    g_curl.canvas_h = ch;
    g_curl.has_prev_geom = false;
    g_curl.frames_rendered = 0u;

    int32_t local_ay = anchor_y - cy;
    if (local_ay < 0) local_ay = 0;
    if (local_ay >= ch) local_ay = ch - 1;
    g_curl.anchor_y = local_ay;

    if (dir > 0)
    {
        g_curl.top_page = cur_pg;
        g_curl.bot_page = nbr_pg;
        g_curl.curl_fx = scr_w - 1;
        g_curl.curl_fy = local_ay;
    }
    else
    {
        g_curl.top_page = nbr_pg;
        g_curl.bot_page = cur_pg;
        g_curl.curl_fx = -scr_w - 56;
        g_curl.curl_fy = local_ay;
    }
    g_begin_fail = CURL_FAIL_NONE;
    return true;
}

static void curl_start_spring(bool commit, uint32_t fixed_dur_ms)
{
    int32_t W = g_curl.canvas_w;
    g_curl.dragging = false;
    g_curl.animating = true;
    g_curl.commit_target = commit;

    bool to_bot = (g_curl.dir > 0) ? commit : !commit;
    g_curl.anim_target_fx = to_bot ? (-W - 56) : (W + 28);
    g_curl.anim_target_fy = g_curl.anchor_y;

    if (!g_curl.pipe_started)
    {
        g_curl.anim_pending_start = true;
        g_curl.wait_pipe_start = lv_tick_get();
        if (commit)
            g_curl.curl_fx = (g_curl.dir > 0) ? (W - 1 - W / 6) : (-W + W / 6);
    }
    else
        g_curl.anim_pending_start = false;

    g_curl.anim_start_fx = g_curl.curl_fx;
    g_curl.anim_start_fy = g_curl.curl_fy;

    uint32_t dur = fixed_dur_ms;
    if (!dur)
    {
        int32_t dist = g_curl.anim_target_fx - g_curl.anim_start_fx;
        if (dist < 0) dist = -dist;
        dur = (uint32_t)((dist * 280) / (2 * W));
        if (dur < 110u) dur = 110u;
        if (dur > 280u) dur = 280u;
    }
    g_curl.anim_dur_ms = dur;
    g_curl.anim_start_tick = lv_tick_get();
    curl_arm_timer();
}

bool reader_curl_active(void) { return g_curl.active; }

static void curl_defer_cancel(void)
{
    if (g_defer.timer) lv_timer_delete(g_defer.timer);
    memset(&g_defer, 0, sizeof(g_defer));
}

/* Neighbor never became ready in time: perform a plain (non-animated) page turn so a
 * swipe is NEVER silently dropped. Closes any hot keep-alive pipe first so the normal
 * reader refresh can paint immediately. */
static void curl_defer_fallback(void)
{
    curl_defer_t d = g_defer;
    curl_defer_cancel();
    CURL_DBG("curl_dbg defer_fallback dir=%d\n", d.dir);
    epd_reader_neighbor_release();
    if (g_curl_pipe.active) curl_pipe_ka_end(false);
    if (d.cb && d.dir) d.cb(d.dir, d.user);
}

static void curl_defer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!g_defer.cb || !g_defer.screen || !lv_obj_is_valid(g_defer.screen) ||
        !g_defer.body || !lv_obj_is_valid(g_defer.body))
    {
        curl_defer_cancel();
        return;
    }
    if (g_curl.active) return;
    if (!epd_reader_waiting())
    {
        bool at_edge = false;
        epd_reader_page_surface_t probe;
        bool ready = epd_reader_neighbor_acquire(g_defer.dir, &probe, &at_edge);
        if (at_edge)
        {
            epd_reader_neighbor_release();
            curl_defer_cancel();
            return;
        }
        if (ready)
        {
            curl_defer_t d = g_defer;
            curl_defer_cancel();
            CURL_DBG("curl_dbg defer_animate dir=%d waited=%lu\n", d.dir,
                     (unsigned long)lv_tick_elaps(d.start_tick));
            if (!reader_curl_animate_turn(d.screen, d.body, d.dir, d.anchor_y, d.cb, d.user))
            {
                g_defer = d;
                g_defer.timer = NULL;
                curl_defer_fallback();
            }
            return;
        }
    }
    if (lv_tick_elaps(g_defer.start_tick) >= CURL_DEFER_MAX_MS)
        curl_defer_fallback();
}

static bool curl_defer_turn(lv_obj_t *screen, lv_obj_t *reader_body, int dir, int32_t anchor_y,
                            reader_curl_commit_cb_t on_commit, void *user)
{
    if (!screen || !reader_body || !dir || !on_commit) return false;
    curl_defer_cancel();
    g_defer.dir = dir;
    g_defer.anchor_y = anchor_y;
    g_defer.screen = screen;
    g_defer.body = reader_body;
    g_defer.cb = on_commit;
    g_defer.user = user;
    g_defer.start_tick = lv_tick_get();
    g_defer.timer = lv_timer_create(curl_defer_cb, CURL_DEFER_POLL_MS, NULL);
    if (!g_defer.timer)
    {
        curl_defer_fallback();
        return true;
    }
    CURL_DBG("curl_dbg defer_start dir=%d\n", dir);
    return true;
}

void reader_curl_cancel(bool settle)
{
    g_curl_pipe.turns_since_gc = 0u;
    g_nbr_wait_dir = 0;
    curl_defer_cancel();
    if (g_curl.active)
    {
        curl_finish_internal(false, settle, true);
        return;
    }
    g_curl.touch_down = false;
    if (g_curl_pipe.active)
        curl_pipe_ka_end(settle);
}

bool reader_curl_animate_turn_ex(lv_obj_t *screen, lv_obj_t *reader_body,
                                 int dir, int32_t anchor_y, bool low_power,
                                 reader_curl_commit_cb_t on_commit, void *user)
{
    if (g_curl.active)
    {
        if (g_curl.animating && g_curl.pipe_started)
        {
            g_curl.curl_fx = g_curl.anim_target_fx;
            curl_render_frame(false);
        }
        curl_finish_internal(g_curl.animating && g_curl.commit_target, false, false);
    }
    int32_t scr_h = screen ? lv_obj_get_height(screen) : 1216;
    /* Scheme A: map tap height naturally across all 3 vertical zones:
     *   upper 35%  -> top-right corner lift
     *   middle 30% -> straight-edge horizontal flat fold (ny == 0)
     *   lower 35%  -> bottom-right corner lift (also default when anchor_y < 0). */
    int32_t tap_anchor = (anchor_y >= 0 && anchor_y < scr_h)
                         ? anchor_y : ((scr_h * 82) / 100);
    if (!curl_begin_session(screen, reader_body, dir, tap_anchor, on_commit, user, true))
        return false;
    g_curl.low_power = low_power;
    int32_t W = g_curl.canvas_w;
    int32_t H = g_curl.canvas_h;
    int32_t mid_y0 = (H * 35) / 100;
    int32_t mid_y1 = (H * 65) / 100;
    int32_t lift_dy = 0;
    if (g_curl.anchor_y > mid_y1)      lift_dy = -(H / 9);
    else if (g_curl.anchor_y < mid_y0) lift_dy = +(H / 9);
    g_curl.curl_fx = (dir > 0) ? (W - 1 - W / 6) : (-W + W / 6);
    g_curl.curl_fy = g_curl.anchor_y + lift_dy;
    /* If panel is busy finishing a tiny footer update, keep anim_pending_start
     * armed inside curl_start_spring() instead of dropping the turn! */
    (void)curl_render_frame(false);
    curl_start_spring(true, 280u);
    return true;
}

bool reader_curl_animate_turn(lv_obj_t *screen, lv_obj_t *reader_body,
                              int dir, int32_t anchor_y,
                              reader_curl_commit_cb_t on_commit, void *user)
{
    return reader_curl_animate_turn_ex(screen, reader_body, dir, anchor_y, false, on_commit, user);
}

bool reader_curl_handle_touch(lv_obj_t *screen, lv_obj_t *reader_body,
                              int phase, int32_t x, int32_t y,
                              reader_curl_commit_cb_t on_commit, void *user)
{
    if (phase == READER_TOUCH_CANCEL)
    {
        if (g_curl.active && g_curl.dragging)
            curl_start_spring(false, 0u);
        g_curl.touch_down = false;
        return g_curl.active;
    }

    if (g_curl.animating)
    {
        if (phase == READER_TOUCH_DOWN)
        {
            if (g_curl.pipe_started)
            {
                g_curl.curl_fx = g_curl.anim_target_fx;
                curl_render_frame(false);
            }
            curl_finish_internal(g_curl.commit_target, false, false);
        }
        else
            return true;
    }

    if (phase == READER_TOUCH_DOWN)
    {
        /* A pending deferred turn must land before a new gesture starts. */
        if (g_defer.timer) curl_defer_fallback();
        g_nbr_wait_dir = 0;
        int32_t scr_w = lv_obj_get_width(screen);
        int32_t scr_h = lv_obj_get_height(screen);
        bool safe = y >= 32 && y <= scr_h - 28 && x >= 0 && x < scr_w;
        g_curl.touch_down = safe;
        g_curl.start_x = g_curl.finger_x = g_curl.last_x = x;
        g_curl.start_y = g_curl.finger_y = g_curl.last_y = y;
        g_curl.last_tick = lv_tick_get();
        g_curl.vel_x_px_s = 0;
        return false;
    }

    if (phase == READER_TOUCH_MOVE)
    {
        if (!g_curl.touch_down && !g_curl.dragging) return false;
        uint32_t now = lv_tick_get();
        uint32_t dt = now - g_curl.last_tick;
        if (dt >= 4u)
        {
            int32_t inst_v = (int32_t)(((int64_t)(x - g_curl.last_x) * 1000) / (int32_t)dt);
            g_curl.vel_x_px_s = (g_curl.vel_x_px_s * 3 + inst_v * 5) / 8;
            g_curl.last_x = x;
            g_curl.last_y = y;
            g_curl.last_tick = now;
        }
        g_curl.finger_x = x;
        g_curl.finger_y = y;

        int32_t dx = x - g_curl.start_x;
        int32_t dy = y - g_curl.start_y;
        int32_t ax = dx < 0 ? -dx : dx;
        int32_t ay = dy < 0 ? -dy : dy;

        if (!g_curl.dragging)
        {
            int32_t scr_w = lv_obj_get_width(screen);
            int32_t min_dx = (dx > 0 && g_curl.start_x >= scr_w / 2) ? 24 : CURL_DRAG_TRIGGER_PX;
            if (ax < min_dx || ax * 3 < ay * 2)
                return false;
            int dir = dx < 0 ? 1 : -1;
            if (epd_reader_waiting())
            {
                CURL_DBG("curl_dbg move_blocked waiting\n");
                g_nbr_wait_dir = dir;
                return true;
            }
            if (!curl_begin_session(screen, reader_body, dir, g_curl.start_y, on_commit, user,
                                    g_nbr_wait_dir == 0))
            {
                if (g_begin_fail == CURL_FAIL_WAITING || g_begin_fail == CURL_FAIL_NBR)
                {
                    /* Neighbor still rendering: keep tracking this swipe and retry on the
                     * next move (cheap, no blocking wait); never drop the gesture. */
                    g_nbr_wait_dir = dir;
                    return true;
                }
                g_nbr_wait_dir = 0;
                g_curl.touch_down = false;
                return false;
            }
            g_nbr_wait_dir = 0;
            g_curl.dragging = true;
            g_curl.dirty = true;
            curl_update_finger_2d();
            /* Never abort and drop the drag if the panel is momentarily busy finishing a
             * footer update: keep dragging=true so curl_tick_cb (8 ms) or curl_start_spring
             * starts the pipe as soon as the panel goes idle! */
            (void)curl_render_frame(false);
            curl_arm_timer();
            return true;
        }

        g_curl.dirty = true;
        if (lv_tick_elaps(g_curl.last_render_tick) >= CURL_TICK_PERIOD_MS)
        {
            curl_update_finger_2d();
            curl_render_frame(false);
            if (g_curl.timer) lv_timer_reset(g_curl.timer);
        }
        return true;
    }

    if (phase == READER_TOUCH_UP)
    {
        bool was_down = g_curl.touch_down;
        g_curl.touch_down = false;
        if (!g_curl.dragging)
        {
            int32_t dx = x - g_curl.start_x;
            int32_t dy = y - g_curl.start_y;
            int32_t ax = dx < 0 ? -dx : dx;
            int32_t ay = dy < 0 ? -dy : dy;
            if (was_down && ax >= 24 && ax * 4 >= ay * 3)
            {
                int dir = dx < 0 ? 1 : -1;
                if (reader_curl_animate_turn(screen, reader_body, dir, g_curl.start_y, on_commit, user))
                {
                    g_nbr_wait_dir = 0;
                    return true;
                }
                if (g_begin_fail == CURL_FAIL_WAITING || g_begin_fail == CURL_FAIL_NBR)
                {
                    g_nbr_wait_dir = 0;
                    return curl_defer_turn(screen, reader_body, dir, g_curl.start_y, on_commit, user);
                }
            }
            else if (was_down && g_nbr_wait_dir)
            {
                int dir = g_nbr_wait_dir;
                g_nbr_wait_dir = 0;
                return curl_defer_turn(screen, reader_body, dir, g_curl.start_y, on_commit, user);
            }
            g_nbr_wait_dir = 0;
            return false;
        }
        g_curl.finger_x = x;
        g_curl.finger_y = y;
        curl_update_finger_2d();
        int32_t W = g_curl.canvas_w;
        int32_t dx = x - g_curl.start_x;
        bool commit;
        if (g_curl.dir > 0)
            commit = (-dx >= (W * 15) / 100) ||
                     (g_curl.vel_x_px_s <= -CURL_FLING_VEL_PX_S && -dx >= 20);
        else
            commit = (dx >= (W * 15) / 100) ||
                     (g_curl.vel_x_px_s >= CURL_FLING_VEL_PX_S && dx >= 20);
        curl_start_spring(commit, 0u);
        return true;
    }

    return false;
}

#endif /* !READER_CURL_HOST_ONLY */
