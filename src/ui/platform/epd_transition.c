/* SPDX-License-Identifier: Apache-2.0 */
#include "epd_transition.h"
#include "epd_display_chunks.h"
#include "epd_image.h"
#include "epd_memory.h"
#include "epd_power.h"
#include <rtthread.h>
#include <rtm.h>
#include <math.h>
#include <string.h>
#include "bf0_hal.h"
#if defined(EPIC_SUPPORT_TRANS_MATRIX)
#include "sifli_matrix.h"
#endif
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
#include <finsh.h>
#endif

#define TRANS_CAPTURE_TTL_MS   600u
#define TRANS_TICK_MS          16u
#define TRANS_DEFAULT_DUR_MS   200u
#define TRANS_FOV_DEG          46.0f
#define TRANS_BG_GRAY          255u

/* Public dynamic-app wrapper for hardware EPIC L0/VL L8 -> RGB565 conversion. */
bool epd_app_l8_to_rgb565(const uint8_t *src, uint16_t src_w, uint16_t src_h,
                          uint16_t src_stride,
                          uint16_t *dst, uint16_t dst_w, uint16_t dst_h,
                          uint16_t dst_stride_px, bool src_dcache_clean)
{
    return epd_image_l8_to_rgb565(src, src_w, src_h, src_stride,
                                  dst, dst_w, dst_h, dst_stride_px, src_dcache_clean);
}
RTM_EXPORT(epd_app_l8_to_rgb565);

/* Public dynamic-app wrapper for hardware EPIC L2 3x3 matrix L8 transform. */
bool epd_app_epic_matrix_l8(const epd_app_epic_matrix_l8_t *cfg,
                            uint8_t *dst, int16_t dst_x, int16_t dst_y,
                            uint16_t dst_w, uint16_t dst_h, uint16_t dst_stride)
{
    if (!cfg) return false;
    epd_epic_matrix_l8_t img_cfg = {
        .src = cfg->src,
        .src_w = cfg->src_w,
        .src_h = cfg->src_h,
        .src_stride = cfg->src_stride,
        .src_x = cfg->src_x,
        .src_y = cfg->src_y,
        .matrix_3x3 = cfg->matrix_3x3,
        .bg = cfg->bg,
        .bg_stride = cfg->bg_stride,
        .bg_gray = cfg->bg_gray,
        .alpha = cfg->alpha,
        .color_matrix = cfg->color_matrix,
        .src_dcache_clean = cfg->src_dcache_clean,
        .src_rgb565 = cfg->src_rgb565,
    };
    return epd_image_epic_matrix_l8(&img_cfg, dst, dst_x, dst_y, dst_w, dst_h, dst_stride);
}
RTM_EXPORT(epd_app_epic_matrix_l8);

typedef struct
{
    bool captured;
    bool playing;
    bool settle_on_end;
    epd_transition_mode_t mode;
    int dir;
    lv_obj_t *screen;
    lv_timer_t *timer;
    lv_timer_t *expire_timer;

    uint16_t w, h;
    uint16_t hw, hh;
    uint16_t old_stride;
    uint16_t new_stride;
    uint16_t half_rgb_stride;
    uint16_t half_l8_stride;
    uint16_t full_l8_stride;
    bool landscape;

    uint8_t *old_raw, *old_buf;
    uint8_t *new_raw, *new_buf;
    uint8_t *old565_raw;
    uint16_t *old565_buf;
    uint8_t *new565_raw;
    uint16_t *new565_buf;
    uint8_t *half_l8_raw, *half_l8_buf;
    uint8_t *full_l8_raw, *full_l8_buf;
    size_t full_l8_cap;

    uint32_t start_tick;
    uint32_t duration_ms;
    uint32_t frames_rendered;
    uint64_t gpu_us_accum;
    uint64_t l2_us_accum;
    uint64_t vl_us_accum;
    uint64_t blit_us_accum;
    uint32_t l2_fail_cnt;
} epd_transition_ctx_t;

static epd_transition_ctx_t g_trans;

static void trans_free_buf(uint8_t **raw, uint8_t **aligned)
{
    if (*raw)
    {
        epd_app_free(*raw);
        *raw = NULL;
        *aligned = NULL;
    }
}

static void trans_free_rgb565(uint8_t **raw, uint16_t **aligned)
{
    if (*raw)
    {
        epd_app_free(*raw);
        *raw = NULL;
        *aligned = NULL;
    }
}

static void trans_free_all(void)
{
    trans_free_buf(&g_trans.old_raw, &g_trans.old_buf);
    trans_free_buf(&g_trans.new_raw, &g_trans.new_buf);
    trans_free_rgb565(&g_trans.old565_raw, &g_trans.old565_buf);
    trans_free_rgb565(&g_trans.new565_raw, &g_trans.new565_buf);
    trans_free_buf(&g_trans.half_l8_raw, &g_trans.half_l8_buf);
    trans_free_buf(&g_trans.full_l8_raw, &g_trans.full_l8_buf);
    g_trans.full_l8_cap = 0u;
    g_trans.captured = false;
    g_trans.playing = false;
}

static void trans_stop_timers(void)
{
    if (g_trans.timer)
    {
        lv_timer_delete(g_trans.timer);
        g_trans.timer = NULL;
    }
    if (g_trans.expire_timer)
    {
        lv_timer_delete(g_trans.expire_timer);
        g_trans.expire_timer = NULL;
    }
}

static void trans_screen_deleted(lv_event_t *event)
{
    lv_obj_t *scr = lv_event_get_target_obj(event);
    if (g_trans.screen == scr)
    {
        g_trans.screen = NULL;
        epd_app_transition_cancel(false);
    }
}

static void trans_expire_cb(lv_timer_t *t)
{
    (void)t;
    if (!g_trans.playing)
    {
        trans_stop_timers();
        trans_free_all();
    }
}

#if defined(EPIC_SUPPORT_TRANS_MATRIX) && defined(EPD_DISPLAY_CHUNKS)
static bool trans_build_y_quad_matrix(uint16_t W, uint16_t H,
                                      float deg_y, float z_pivot_offset,
                                      float z_extra, float x_shift_norm,
                                      float out_m[9], float *out_normal_z)
{
    const float hw = (float)W / (float)H;
    const float hh = 1.0f;
    const float scale = sifli_get_perspective_scaling_factor(TRANS_FOV_DEG);

    sifli_quad_3d_t quad = {
        { -hw,  hh, 0.0f },
        { -hw, -hh, 0.0f },
        {  hw, -hh, 0.0f },
        {  hw,  hh, 0.0f },
    };

    sifli_matrix_4x4_t m;
    sifli_identity_4x4(&m);
    sifli_translate_4x4(x_shift_norm, 0.0f, -(scale + z_pivot_offset + z_extra), &m);
    sifli_rotate_y(deg_y, &m);
    if (z_pivot_offset != 0.0f)
        sifli_translate_4x4(0.0f, 0.0f, z_pivot_offset, &m);

    for (int i = 0; i < 4; ++i)
        sifli_mat_vertex_multiply_4x4(&m, &quad[i], &quad[i]);

    sifli_vec_3d_t norm;
    sifli_get_normal(&quad[0], &quad[1], &quad[2], &norm);
    if (out_normal_z) *out_normal_z = norm.z;
    if (norm.z <= 0.02f) return false;

    sifli_matrix_3x3_t mat3;
    if (sifli_get_texture_map_matrix(TRANS_FOV_DEG, (float)W, (float)H,
                                     (float)W, (float)H, quad, &mat3) != SIFLI_MATRIX_SUCCESS)
        return false;

    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            out_m[r * 3 + c] = mat3.m[r][c];
    return true;
}

static int32_t trans_project_cube_seam_x(uint16_t W, uint16_t H, float deg_y, int dir)
{
    const float hw = (float)W / (float)H;
    const float scale = sifli_get_perspective_scaling_factor(TRANS_FOV_DEG);
    const float z_extra = hw * 0.25f * sinf(fabsf(deg_y) * (3.14159265f / 180.0f));

    sifli_matrix_4x4_t m;
    sifli_identity_4x4(&m);
    sifli_translate_4x4(0.0f, 0.0f, -(scale + hw + z_extra), &m);
    sifli_rotate_y(deg_y, &m);
    sifli_translate_4x4(0.0f, 0.0f, hw, &m);

    sifli_vertex_3d_t edge = { dir > 0 ? hw : -hw, 0.0f, 0.0f };
    sifli_vertex_3d_t proj;
    sifli_mat_vertex_multiply_4x4(&m, &edge, &proj);
    if (proj.z >= -0.05f) return dir > 0 ? (int32_t)W : 0;
    float sx = ((float)H * scale * proj.x / (-proj.z) + (float)W) * 0.5f;
    int32_t ix = (int32_t)(sx + 0.5f);
    if (ix < 0) ix = 0;
    if (ix > (int32_t)W) ix = (int32_t)W;
    return ix;
}

static bool trans_prepare_work_buffers(void)
{
    const uint16_t W = g_trans.w;
    const uint16_t H = g_trans.h;
    const uint16_t hw = (uint16_t)((W + 1u) >> 1);
    const uint16_t hh = (uint16_t)((H + 1u) >> 1);
    const uint16_t rgb_st = (uint16_t)RT_ALIGN(hw, 16u);
    const uint16_t hl8_st = (uint16_t)RT_ALIGN(hw, 32u);
    const uint16_t fl8_st = (uint16_t)RT_ALIGN(W, 32u);
    const size_t rgb_bytes = (size_t)rgb_st * hh * 2u;
    const size_t hl8_bytes = (size_t)hl8_st * hh;
    const size_t fl8_bytes = RT_ALIGN((size_t)fl8_st * H, 32u);

    uint8_t *o565_raw = epd_app_alloc(rgb_bytes + 64u, EPD_APP_PSRAM);
    uint8_t *n565_raw = epd_app_alloc(rgb_bytes + 64u, EPD_APP_PSRAM);
    uint8_t *hl8_raw  = epd_app_alloc(hl8_bytes + 64u, EPD_APP_PSRAM);
    uint8_t *fl8_raw  = epd_app_alloc(fl8_bytes + 64u, EPD_APP_PSRAM);
    if (!o565_raw || !n565_raw || !hl8_raw || !fl8_raw)
    {
        epd_app_free(o565_raw);
        epd_app_free(n565_raw);
        epd_app_free(hl8_raw);
        epd_app_free(fl8_raw);
        return false;
    }

    uint16_t *o565 = (uint16_t *)RT_ALIGN((uintptr_t)o565_raw, 32u);
    uint16_t *n565 = (uint16_t *)RT_ALIGN((uintptr_t)n565_raw, 32u);
    if (!epd_image_l8_to_rgb565(g_trans.old_buf, W, H, g_trans.old_stride,
                                o565, hw, hh, rgb_st, false) ||
        !epd_image_l8_to_rgb565(g_trans.new_buf, W, H, g_trans.new_stride,
                                n565, hw, hh, rgb_st, false))
    {
        epd_app_free(o565_raw);
        epd_app_free(n565_raw);
        epd_app_free(hl8_raw);
        epd_app_free(fl8_raw);
        return false;
    }

    g_trans.hw = hw;
    g_trans.hh = hh;
    g_trans.half_rgb_stride = rgb_st;
    g_trans.half_l8_stride = hl8_st;
    g_trans.full_l8_stride = fl8_st;
    g_trans.old565_raw = o565_raw;
    g_trans.old565_buf = o565;
    g_trans.new565_raw = n565_raw;
    g_trans.new565_buf = n565;
    g_trans.half_l8_raw = hl8_raw;
    g_trans.half_l8_buf = (uint8_t *)RT_ALIGN((uintptr_t)hl8_raw, 32u);
    memset(g_trans.half_l8_buf, TRANS_BG_GRAY, hl8_bytes);
#ifdef PSRAM_CACHE_WB
    mpu_dcache_clean(g_trans.half_l8_buf, hl8_bytes);
#endif
    g_trans.full_l8_raw = fl8_raw;
    g_trans.full_l8_buf = (uint8_t *)RT_ALIGN((uintptr_t)fl8_raw, 32u);
    g_trans.full_l8_cap = fl8_bytes;
    return true;
}

static void trans_blit_flat(const uint8_t *src, uint16_t stride, uint16_t W, uint16_t H)
{
    if (!src || !epd_app_direct_pipe_active()) return;
    epd_app_direct_pipe_blit_l8(src, stride, 0u, 0u, (uint16_t)(W - 1u), (uint16_t)(H - 1u));
    epd_app_direct_pipe_commit();
}

static void trans_fill_rect_l8(uint8_t *buf, uint16_t stride, uint16_t x0, uint16_t w, uint16_t h, uint8_t gray)
{
    for (uint16_t y = 0; y < h; ++y)
        memset(buf + (size_t)y * stride + x0, gray, w);
}

static void trans_render_step(float e)
{
    if (!g_trans.playing || !epd_app_direct_pipe_active()) return;
    const uint16_t W = g_trans.w;
    const uint16_t H = g_trans.h;
    const uint16_t hw = g_trans.hw;
    const uint16_t hh = g_trans.hh;
    const uint16_t rst = g_trans.half_rgb_stride;
    const uint16_t hst = g_trans.half_l8_stride;
    const uint16_t fst = g_trans.full_l8_stride;
    const int dir = g_trans.dir >= 0 ? 1 : -1;
    uint8_t *half_l8 = g_trans.half_l8_buf;
    uint8_t *full_l8 = g_trans.full_l8_buf;

    uint32_t hclk_mhz = HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) / 1000000u;
    if (!hclk_mhz) hclk_mhz = 240u;
    uint32_t cyc0 = HAL_DBG_DWT_GetCycles();
    uint32_t cyc_l2 = 0, cyc_vl = 0, cyc_blit = 0;

    if (g_trans.mode == EPD_TRANS_3D_FLIP)
    {
        /* Single full-frame EPIC L2 pass at half-res (342x608 < 448 -> zero striping!)
         * followed by single EPIC VL 2x upscale into full_l8. Clamp tilt to +/-76 deg
         * to keep inverse perspective Jacobian cache-friendly on L2. */
        const bool first_half = (e < 0.5f);
        const float deg = first_half
            ? (-dir * 76.0f * (e * 2.0f))
            : (dir * 76.0f * ((1.0f - e) * 2.0f));
        const float z_extra = ((float)hw / (float)hh) * 0.42f * sinf(fabsf(deg) * (3.14159265f / 180.0f));
        const uint16_t *src = first_half ? g_trans.old565_buf : g_trans.new565_buf;
        float m3[9];
        bool vis = trans_build_y_quad_matrix(hw, hh, deg, 0.0f, z_extra, 0.0f, m3, NULL);

        epd_epic_matrix_l8_t cfg = {
            .src = src, .src_w = hw, .src_h = hh, .src_stride = rst,
            .src_x = 0, .src_y = 0, .matrix_3x3 = m3,
            .bg = NULL, .bg_stride = 0u, .bg_gray = TRANS_BG_GRAY,
            .alpha = 255u, .color_matrix = NULL, .src_dcache_clean = false,
            .src_rgb565 = true,
        };
        uint32_t t0 = HAL_DBG_DWT_GetCycles();
        if (!vis || !epd_image_epic_matrix_l8(&cfg, half_l8, 0, 0, hw, hh, hst))
        {
            if (vis) ++g_trans.l2_fail_cnt;
            trans_fill_rect_l8(half_l8, hst, 0u, hw, hh, TRANS_BG_GRAY);
        }
        cyc_l2 += HAL_DBG_DWT_GetCycles() - t0;

        t0 = HAL_DBG_DWT_GetCycles();
        bool vl_ok = epd_image_epic_gray_transform(half_l8, hst, 0u, 0u, hw, hh,
                                                   full_l8, W, H, fst, g_trans.full_l8_cap,
                                                   false, false, NULL, NULL);
        cyc_vl += HAL_DBG_DWT_GetCycles() - t0;
        if (vl_ok)
        {
            t0 = HAL_DBG_DWT_GetCycles();
            epd_app_direct_pipe_blit_l8(full_l8, fst, 0u, 0u, (uint16_t)(W - 1u), (uint16_t)(H - 1u));
            cyc_blit += HAL_DBG_DWT_GetCycles() - t0;
        }
    }
    else if (g_trans.mode == EPD_TRANS_3D_CUBE)
    {
        const float aspect = (float)hw / (float)hh;
        const float deg_old = -dir * 90.0f * e;
        const float deg_new = deg_old + dir * 90.0f;
        const float z_extra = aspect * 0.25f * sinf(fabsf(deg_old) * (3.14159265f / 180.0f));
        float m_old[9], m_new[9];
        bool vis_old = (fabsf(deg_old) <= 80.0f) &&
                       trans_build_y_quad_matrix(hw, hh, deg_old, aspect, z_extra, 0.0f, m_old, NULL);
        bool vis_new = (fabsf(deg_new) <= 80.0f) &&
                       trans_build_y_quad_matrix(hw, hh, deg_new, aspect, z_extra, 0.0f, m_new, NULL);
        int32_t seam = trans_project_cube_seam_x(hw, hh, deg_old, dir);

        const uint16_t *left_src  = (dir > 0) ? g_trans.old565_buf : g_trans.new565_buf;
        const float *left_m       = (dir > 0) ? m_old : m_new;
        const bool left_vis       = (dir > 0) ? vis_old : vis_new;

        const uint16_t *right_src = (dir > 0) ? g_trans.new565_buf : g_trans.old565_buf;
        const float *right_m      = (dir > 0) ? m_new : m_old;
        const bool right_vis      = (dir > 0) ? vis_new : vis_old;

        uint16_t lw = (uint16_t)seam;
        uint16_t rw = (uint16_t)(hw - lw);

        uint32_t t0 = HAL_DBG_DWT_GetCycles();
        if (lw > 0u)
        {
            epd_epic_matrix_l8_t lcfg = {
                .src = left_src, .src_w = hw, .src_h = hh, .src_stride = rst,
                .src_x = 0, .src_y = 0, .matrix_3x3 = left_m,
                .bg = NULL, .bg_stride = 0u, .bg_gray = TRANS_BG_GRAY,
                .alpha = 255u, .color_matrix = NULL, .src_dcache_clean = false,
                .src_rgb565 = true,
            };
            if (!left_vis || lw < 4u || !epd_image_epic_matrix_l8(&lcfg, half_l8, 0, 0, lw, hh, hst))
            {
                if (left_vis && lw >= 4u) ++g_trans.l2_fail_cnt;
                trans_fill_rect_l8(half_l8, hst, 0u, lw, hh, TRANS_BG_GRAY);
            }
        }
        if (rw > 0u)
        {
            epd_epic_matrix_l8_t rcfg = {
                .src = right_src, .src_w = hw, .src_h = hh, .src_stride = rst,
                .src_x = 0, .src_y = 0, .matrix_3x3 = right_m,
                .bg = NULL, .bg_stride = 0u, .bg_gray = TRANS_BG_GRAY,
                .alpha = 255u, .color_matrix = NULL, .src_dcache_clean = false,
                .src_rgb565 = true,
            };
            if (!right_vis || rw < 4u || !epd_image_epic_matrix_l8(&rcfg, half_l8 + lw, (int16_t)lw, 0, rw, hh, hst))
            {
                if (right_vis && rw >= 4u) ++g_trans.l2_fail_cnt;
                trans_fill_rect_l8(half_l8, hst, lw, rw, hh, TRANS_BG_GRAY);
            }
        }
        cyc_l2 += HAL_DBG_DWT_GetCycles() - t0;

        t0 = HAL_DBG_DWT_GetCycles();
        bool vl_ok = epd_image_epic_gray_transform(half_l8, hst, 0u, 0u, hw, hh,
                                                   full_l8, W, H, fst, g_trans.full_l8_cap,
                                                   false, false, NULL, NULL);
        cyc_vl += HAL_DBG_DWT_GetCycles() - t0;
        if (vl_ok)
        {
            t0 = HAL_DBG_DWT_GetCycles();
            epd_app_direct_pipe_blit_l8(full_l8, fst, 0u, 0u, (uint16_t)(W - 1u), (uint16_t)(H - 1u));
            cyc_blit += HAL_DBG_DWT_GetCycles() - t0;
        }
    }
    else /* EPD_TRANS_3D_SLIDE */
    {
        const float aspect = (float)hw / (float)hh;
        const float deg_old = -dir * 22.0f * e;
        const float z_extra = 0.42f * e;
        const float x_shift = -dir * aspect * 0.45f * e;
        float m_old[9];
        bool vis_old = trans_build_y_quad_matrix(hw, hh, deg_old, 0.0f, z_extra, x_shift, m_old, NULL);

        int32_t in_w = (int32_t)((float)W * e + 0.5f);
        if (in_w < 0) in_w = 0;
        if (in_w > (int32_t)W) in_w = (int32_t)W;
        uint16_t split = (dir > 0) ? (uint16_t)(W - in_w) : (uint16_t)in_w;

        /* Render receding old screen at half-res (single EPIC L2 call on visible side),
         * upscale to full_l8, then copy crisp full-resolution incoming screen on top. */
        uint16_t hsplit = (uint16_t)((split + 1u) >> 1);
        if (hsplit > hw) hsplit = hw;
        uint16_t hox = (dir > 0) ? 0u : hsplit;
        uint16_t how = (dir > 0) ? hsplit : (uint16_t)(hw - hsplit);
        if (how > 0u)
        {
            epd_epic_matrix_l8_t ocfg = {
                .src = g_trans.old565_buf, .src_w = hw, .src_h = hh, .src_stride = rst,
                .src_x = 0, .src_y = 0, .matrix_3x3 = m_old,
                .bg = NULL, .bg_stride = 0u, .bg_gray = TRANS_BG_GRAY,
                .alpha = 255u, .color_matrix = NULL, .src_dcache_clean = false,
                .src_rgb565 = true,
            };
            uint32_t t0 = HAL_DBG_DWT_GetCycles();
            if (!vis_old || how < 4u || !epd_image_epic_matrix_l8(&ocfg, half_l8 + hox, (int16_t)hox, 0, how, hh, hst))
            {
                if (vis_old && how >= 4u) ++g_trans.l2_fail_cnt;
                trans_fill_rect_l8(half_l8, hst, hox, how, hh, TRANS_BG_GRAY);
            }
            cyc_l2 += HAL_DBG_DWT_GetCycles() - t0;
            t0 = HAL_DBG_DWT_GetCycles();
            (void)epd_image_epic_gray_transform(half_l8, hst, 0u, 0u, hw, hh,
                                                full_l8, W, H, fst, g_trans.full_l8_cap,
                                                false, false, NULL, NULL);
            cyc_vl += HAL_DBG_DWT_GetCycles() - t0;
        }
        uint32_t t0 = HAL_DBG_DWT_GetCycles();
        if (in_w > 0)
        {
            uint16_t nx = (dir > 0) ? split : 0u;
            uint16_t src_off = (dir > 0) ? 0u : (uint16_t)(W - in_w);
            for (uint16_t y = 0; y < H; ++y)
            {
                memcpy(full_l8 + (size_t)y * fst + nx,
                       g_trans.new_buf + (size_t)y * g_trans.new_stride + src_off,
                       (size_t)in_w);
            }
        }
        epd_app_direct_pipe_blit_l8(full_l8, fst, 0u, 0u, (uint16_t)(W - 1u), (uint16_t)(H - 1u));
        cyc_blit += HAL_DBG_DWT_GetCycles() - t0;
    }

    uint32_t tc0 = HAL_DBG_DWT_GetCycles();
    epd_app_direct_pipe_commit();
    cyc_blit += HAL_DBG_DWT_GetCycles() - tc0;
    g_trans.l2_us_accum += (uint64_t)cyc_l2 / hclk_mhz;
    g_trans.vl_us_accum += (uint64_t)cyc_vl / hclk_mhz;
    g_trans.blit_us_accum += (uint64_t)cyc_blit / hclk_mhz;
    g_trans.gpu_us_accum += (uint64_t)(HAL_DBG_DWT_GetCycles() - cyc0) / hclk_mhz;
    ++g_trans.frames_rendered;
}

static void trans_finish(bool completed, bool settle)
{
    lv_obj_t *scr = g_trans.screen;
    bool was_playing = g_trans.playing;
    bool do_settle = settle && g_trans.settle_on_end;

    trans_stop_timers();
    if (scr && lv_obj_is_valid(scr))
        lv_obj_remove_event_cb(scr, trans_screen_deleted);
    g_trans.screen = NULL;

    if (was_playing && completed && g_trans.new_buf && epd_app_direct_pipe_active())
        trans_blit_flat(g_trans.new_buf, g_trans.new_stride, g_trans.w, g_trans.h);

    trans_free_all();

    if (was_playing)
    {
        epd_app_direct_pipe_end(scr, do_settle);
        if (do_settle && scr && lv_obj_is_valid(scr))
            lv_obj_invalidate(scr);
    }
}

static void trans_tick_cb(lv_timer_t *t)
{
    (void)t;
    if (!g_trans.playing || !g_trans.screen || !epd_app_direct_pipe_active() ||
        lv_screen_active() != g_trans.screen)
    {
        trans_finish(false, false);
        return;
    }

    uint32_t elapsed = lv_tick_elaps(g_trans.start_tick);
    if (elapsed >= g_trans.duration_ms)
    {
        trans_finish(true, true);
        return;
    }

    /* Smooth cubic ease-out: 1 - (1 - t)^3 */
    float u = (float)elapsed / (float)g_trans.duration_ms;
    float inv = 1.0f - u;
    float e = 1.0f - inv * inv * inv;
    trans_render_step(e);
}
#endif /* EPIC_SUPPORT_TRANS_MATRIX && EPD_DISPLAY_CHUNKS */

bool epd_app_transition_capture(void)
{
#if defined(EPIC_SUPPORT_TRANS_MATRIX) && defined(EPD_DISPLAY_CHUNKS)
    if (g_trans.playing)
        epd_app_transition_cancel(false);
    trans_stop_timers();
    trans_free_all();

    lv_display_t *disp = lv_display_get_default();
    if (!disp) return false;
    bool landscape = (lv_display_get_rotation(disp) == LV_DISPLAY_ROTATION_270);
    uint16_t w = (uint16_t)lv_display_get_horizontal_resolution(disp);
    uint16_t h = (uint16_t)lv_display_get_vertical_resolution(disp);
    if (!w || !h) return false;
    uint16_t stride = (uint16_t)RT_ALIGN(w, 32u);
    size_t bytes = (size_t)stride * h;

    uint8_t *raw = epd_app_alloc(bytes + 64u, EPD_APP_PSRAM);
    if (!raw) return false;
    uint8_t *aligned = (uint8_t *)RT_ALIGN((uintptr_t)raw, 32u);
    if (!epd_display_capture_shadow_l8(aligned, stride, landscape))
    {
        epd_app_free(raw);
        return false;
    }
#ifdef PSRAM_CACHE_WB
    mpu_dcache_clean(aligned, bytes);
#endif
    g_trans.old_raw = raw;
    g_trans.old_buf = aligned;
    g_trans.old_stride = stride;
    g_trans.w = w;
    g_trans.h = h;
    g_trans.landscape = landscape;
    g_trans.captured = true;
    g_trans.expire_timer = lv_timer_create(trans_expire_cb, TRANS_CAPTURE_TTL_MS, NULL);
    if (g_trans.expire_timer) lv_timer_set_repeat_count(g_trans.expire_timer, 1);
    return true;
#else
    return false;
#endif
}
RTM_EXPORT(epd_app_transition_capture);

static bool trans_start_with_buffers(lv_obj_t *screen, epd_transition_mode_t mode,
                                     int dir, uint32_t duration_ms, bool settle_on_end)
{
#if defined(EPIC_SUPPORT_TRANS_MATRIX) && defined(EPD_DISPLAY_CHUNKS)
    if (!screen || !g_trans.old_buf || !g_trans.new_buf || mode == EPD_TRANS_NONE)
        return false;

    if (!trans_prepare_work_buffers())
        return false;

    if (!epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO |
                                           EPD_PIPE_FLAG_NO_POLISH | EPD_PIPE_FLAG_NO_SETTLE))
    {
        return false;
    }

    trans_stop_timers();
    g_trans.screen = screen;
    g_trans.mode = mode;
    g_trans.dir = dir >= 0 ? 1 : -1;
    g_trans.duration_ms = duration_ms ? duration_ms : TRANS_DEFAULT_DUR_MS;
    if (g_trans.duration_ms < 80u) g_trans.duration_ms = 80u;
    if (g_trans.duration_ms > 1500u) g_trans.duration_ms = 1500u;
    g_trans.settle_on_end = settle_on_end;
    g_trans.playing = true;
    g_trans.captured = false;
    g_trans.frames_rendered = 0u;
    g_trans.gpu_us_accum = 0u;
    g_trans.start_tick = lv_tick_get();

    lv_obj_add_event_cb(screen, trans_screen_deleted, LV_EVENT_DELETE, NULL);
    trans_render_step(0.08f);
    g_trans.timer = lv_timer_create(trans_tick_cb, TRANS_TICK_MS, NULL);
    return true;
#else
    (void)screen; (void)mode; (void)dir; (void)duration_ms; (void)settle_on_end;
    return false;
#endif
}

bool epd_app_transition_play(lv_obj_t *screen, epd_transition_mode_t mode,
                             int dir, uint32_t duration_ms)
{
#if defined(EPIC_SUPPORT_TRANS_MATRIX) && defined(EPD_DISPLAY_CHUNKS) && LV_USE_SNAPSHOT
    if (!g_trans.captured || !g_trans.old_buf || !screen ||
        screen != lv_screen_active() || mode == EPD_TRANS_NONE)
    {
        epd_app_transition_cancel(false);
        return false;
    }

    lv_display_t *disp = lv_display_get_default();
    if (!disp ||
        (uint16_t)lv_display_get_horizontal_resolution(disp) != g_trans.w ||
        (uint16_t)lv_display_get_vertical_resolution(disp) != g_trans.h)
    {
        epd_app_transition_cancel(false);
        return false;
    }

    uint16_t stride = (uint16_t)RT_ALIGN(g_trans.w, 32u);
    size_t bytes = (size_t)stride * g_trans.h;
    uint8_t *nraw = epd_app_alloc(bytes + 64u, EPD_APP_PSRAM);
    if (!nraw)
    {
        epd_app_transition_cancel(false);
        return false;
    }
    uint8_t *nbuf = (uint8_t *)RT_ALIGN((uintptr_t)nraw, 32u);

    lv_draw_buf_t db;
    lv_draw_buf_init(&db, g_trans.w, g_trans.h, LV_COLOR_FORMAT_L8, stride, nbuf, (uint32_t)bytes);
    if (lv_snapshot_take_to_draw_buf(screen, LV_COLOR_FORMAT_L8, &db) != LV_RESULT_OK)
    {
        epd_app_free(nraw);
        epd_app_transition_cancel(false);
        return false;
    }
    epd_app_clean_draw_buffer(&db);

    g_trans.new_raw = nraw;
    g_trans.new_buf = nbuf;
    g_trans.new_stride = (uint16_t)db.header.stride;

    if (!trans_start_with_buffers(screen, mode, dir, duration_ms, true))
    {
        epd_app_transition_cancel(false);
        return false;
    }
    return true;
#else
    (void)screen; (void)mode; (void)dir; (void)duration_ms;
    epd_app_transition_cancel(false);
    return false;
#endif
}
RTM_EXPORT(epd_app_transition_play);

void epd_app_transition_cancel(bool settle)
{
#if defined(EPIC_SUPPORT_TRANS_MATRIX) && defined(EPD_DISPLAY_CHUNKS)
    if (g_trans.playing)
    {
        trans_finish(false, settle);
        return;
    }
#else
    (void)settle;
#endif
    trans_stop_timers();
    if (g_trans.screen && lv_obj_is_valid(g_trans.screen))
        lv_obj_remove_event_cb(g_trans.screen, trans_screen_deleted);
    g_trans.screen = NULL;
    trans_free_all();
}
RTM_EXPORT(epd_app_transition_cancel);

bool epd_app_transition_active(void)
{
    return g_trans.playing;
}
RTM_EXPORT(epd_app_transition_active);

#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE) && defined(EPD_HW_BENCH) && \
    defined(EPIC_SUPPORT_TRANS_MATRIX) && defined(EPD_DISPLAY_CHUNKS)
static void demo_fill_page(uint8_t *buf, uint16_t w, uint16_t h, uint16_t stride, bool dark_card)
{
    for (uint16_t y = 0; y < h; ++y)
    {
        uint8_t *row = buf + (size_t)y * stride;
        bool border = (y < 16u || y + 16u >= h);
        for (uint16_t x = 0; x < w; ++x)
        {
            if (border || x < 16u || x + 16u >= w)
            {
                row[x] = 0u;
            }
            else if (dark_card && (((x >> 7) + (y >> 7)) & 1u))
            {
                row[x] = 0u;
            }
            else if (!dark_card && (y >= 160u && y < 220u && x >= 60u && x + 60u < w))
            {
                row[x] = 0u;
            }
            else
            {
                row[x] = 255u;
            }
        }
    }
}

static void demo_3d_async_run(void *arg)
{
    epd_transition_mode_t mode = (epd_transition_mode_t)(uintptr_t)arg;
    lv_obj_t *scr = lv_screen_active();
    lv_display_t *disp = lv_display_get_default();
    if (!scr || !disp)
    {
        rt_kprintf("[3D_TRANS] FAIL no screen\n");
        return;
    }

    epd_app_transition_cancel(false);
    for (unsigned wait = 0; wait < 120u && !epd_app_refresh_done(); ++wait)
        rt_thread_mdelay(25);

    uint16_t w = (uint16_t)lv_display_get_horizontal_resolution(disp);
    uint16_t h = (uint16_t)lv_display_get_vertical_resolution(disp);
    uint16_t stride = (uint16_t)RT_ALIGN(w, 32u);
    size_t bytes = (size_t)stride * h;

    /* Capture live screen as page A, synthesize high-contrast geometric page B */
    if (!epd_app_transition_capture())
    {
        rt_kprintf("[3D_TRANS] FAIL capture\n");
        return;
    }
    uint8_t *nraw = epd_app_alloc(bytes + 64u, EPD_APP_PSRAM);
    if (!nraw)
    {
        epd_app_transition_cancel(false);
        rt_kprintf("[3D_TRANS] FAIL oom\n");
        return;
    }
    uint8_t *nbuf = (uint8_t *)RT_ALIGN((uintptr_t)nraw, 32u);
    demo_fill_page(nbuf, w, h, stride, mode == EPD_TRANS_3D_CUBE);
#ifdef PSRAM_CACHE_WB
    mpu_dcache_clean(nbuf, bytes);
#endif
    g_trans.new_raw = nraw;
    g_trans.new_buf = nbuf;
    g_trans.new_stride = stride;

    /* Run 12 synchronous frames so MSH prints deterministic FPS & GPU latency. */
    if (!trans_prepare_work_buffers() ||
        !epd_app_direct_pipe_begin(scr, EPD_PIPE_FLAG_TURBO |
                                        EPD_PIPE_FLAG_NO_POLISH | EPD_PIPE_FLAG_NO_SETTLE))
    {
        epd_app_transition_cancel(false);
        rt_kprintf("[3D_TRANS] FAIL prep/pipe\n");
        return;
    }
    g_trans.screen = scr;
    g_trans.mode = mode;
    g_trans.dir = 1;
    g_trans.playing = true;
    g_trans.frames_rendered = 0u;
    g_trans.gpu_us_accum = 0u;
    g_trans.l2_us_accum = 0u;
    g_trans.vl_us_accum = 0u;
    g_trans.blit_us_accum = 0u;
    g_trans.l2_fail_cnt = 0u;

    const unsigned total_frames = 12u;
    uint32_t t0 = rt_tick_get();
    for (unsigned i = 1u; i <= total_frames; ++i)
    {
        float u = (float)i / (float)(total_frames + 1u);
        float inv = 1.0f - u;
        float e = 1.0f - inv * inv * inv;
        trans_render_step(e);
    }
    uint32_t ms = rt_tick_get() - t0;
    uint32_t n = g_trans.frames_rendered ? g_trans.frames_rendered : 1u;
    uint32_t avg_us = (uint32_t)(g_trans.gpu_us_accum / n);
    uint32_t l2_us = (uint32_t)(g_trans.l2_us_accum / n);
    uint32_t vl_us = (uint32_t)(g_trans.vl_us_accum / n);
    uint32_t bl_us = (uint32_t)(g_trans.blit_us_accum / n);
    uint32_t l2_fails = g_trans.l2_fail_cnt;
    uint32_t fps = ms ? (g_trans.frames_rendered * 1000u) / ms : 0u;

    /* Restore original screen cleanly */
    trans_blit_flat(g_trans.old_buf, g_trans.old_stride, w, h);
    g_trans.settle_on_end = true;
    trans_finish(false, true);

    const char *mname = mode == EPD_TRANS_3D_FLIP ? "flip" :
                        mode == EPD_TRANS_3D_CUBE ? "cube" : "slide";
    rt_kprintf("[3D_TRANS] %s mode=%s %ux%u frames=%lu total=%lu ms (~%lu FPS) avg=%lu us (l2=%lu vl=%lu blit=%lu l2_fail=%lu)\n",
               l2_fails == 0u ? "PASS" : "FAIL",
               mname, (unsigned)w, (unsigned)h,
               (unsigned long)total_frames, (unsigned long)ms,
               (unsigned long)fps, (unsigned long)avg_us,
               (unsigned long)l2_us, (unsigned long)vl_us,
               (unsigned long)bl_us, (unsigned long)l2_fails);
}

static volatile uint8_t s_demo_3d_pending;

void epd_transition_debug_poll(void)
{
    uint8_t req = s_demo_3d_pending;
    if (!req) return;
    s_demo_3d_pending = 0u;
    demo_3d_async_run((void *)(uintptr_t)req);
}

static int cmd_epd_3d_demo(int argc, char **argv)
{
    epd_transition_mode_t mode = EPD_TRANS_3D_CUBE;
    if (argc >= 2)
    {
        if (!strcmp(argv[1], "flip")) mode = EPD_TRANS_3D_FLIP;
        else if (!strcmp(argv[1], "slide")) mode = EPD_TRANS_3D_SLIDE;
        else mode = EPD_TRANS_3D_CUBE;
    }
    s_demo_3d_pending = (uint8_t)mode;
    epd_power_notify();
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_epd_3d_demo, epd_3d_demo, Run EPIC L2 3D screen transition demo [flip|cube|slide]);
#endif
