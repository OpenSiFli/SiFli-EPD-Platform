/* SPDX-License-Identifier: Apache-2.0 */
#include "epd_video_pipe.h"
#include "platform/epd_app.h"
#include "epd_image.h"
#include "epd_memory.h"
#include "epd_power.h"
#include <rtthread.h>
#include <rtm.h>
#include <string.h>
#include "bf0_hal.h"
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE) && defined(EPD_HW_BENCH)
#include <finsh.h>
#endif

typedef struct
{
    bool active;
    lv_obj_t *screen;

    /* Reusable 32-byte aligned PSRAM buffer for EPIC VL Y-plane scaling. */
    uint8_t *scale_raw;
    uint8_t *scale_buf;
    size_t scale_cap;

    /* Reusable 64-byte aligned PSRAM buffer for HW JPEGD AHB decode. */
    uint8_t *jpeg_raw;
    uint8_t *jpeg_buf;
    size_t jpeg_cap;

    /* Reusable 32-byte aligned PSRAM input staging buffer for unaligned JPEGs. */
    uint8_t *in_raw;
    uint8_t *in_buf;
    size_t in_cap;
} epd_video_pipe_ctx_t;

static epd_video_pipe_ctx_t g_vpipe;

static void vpipe_free_buffers(void)
{
    if (g_vpipe.scale_raw)
    {
        epd_app_free(g_vpipe.scale_raw);
        g_vpipe.scale_raw = NULL;
        g_vpipe.scale_buf = NULL;
        g_vpipe.scale_cap = 0;
    }
    if (g_vpipe.jpeg_raw)
    {
        epd_app_free(g_vpipe.jpeg_raw);
        g_vpipe.jpeg_raw = NULL;
        g_vpipe.jpeg_buf = NULL;
        g_vpipe.jpeg_cap = 0;
    }
    if (g_vpipe.in_raw)
    {
        epd_app_free(g_vpipe.in_raw);
        g_vpipe.in_raw = NULL;
        g_vpipe.in_buf = NULL;
        g_vpipe.in_cap = 0;
    }
}

static void vpipe_screen_deleted(lv_event_t *event)
{
    lv_obj_t *scr = lv_event_get_target_obj(event);
    if (g_vpipe.active && g_vpipe.screen == scr)
    {
        g_vpipe.active = false;
        g_vpipe.screen = NULL;
        vpipe_free_buffers();
        epd_app_direct_pipe_end(scr, false);
    }
}

static bool vpipe_ensure_scale_buf(size_t need)
{
    size_t aligned = RT_ALIGN(need, 32u);
    if (g_vpipe.scale_buf && g_vpipe.scale_cap >= aligned)
        return true;
    if (g_vpipe.scale_raw)
    {
        epd_app_free(g_vpipe.scale_raw);
        g_vpipe.scale_raw = NULL;
        g_vpipe.scale_buf = NULL;
        g_vpipe.scale_cap = 0;
    }
    uint8_t *raw = epd_app_alloc(aligned + 64u, EPD_APP_PSRAM);
    if (!raw) return false;
    g_vpipe.scale_raw = raw;
    g_vpipe.scale_buf = (uint8_t *)RT_ALIGN((uintptr_t)raw, 32u);
    g_vpipe.scale_cap = aligned;
    return true;
}

static bool vpipe_ensure_jpeg_buf(size_t need)
{
    size_t aligned = RT_ALIGN(need, 64u);
    if (g_vpipe.jpeg_buf && g_vpipe.jpeg_cap >= aligned)
        return true;
    if (g_vpipe.jpeg_raw)
    {
        epd_app_free(g_vpipe.jpeg_raw);
        g_vpipe.jpeg_raw = NULL;
        g_vpipe.jpeg_buf = NULL;
        g_vpipe.jpeg_cap = 0;
    }
    uint8_t *raw = epd_app_alloc(aligned + 128u, EPD_APP_PSRAM);
    if (!raw) return false;
    g_vpipe.jpeg_raw = raw;
    g_vpipe.jpeg_buf = (uint8_t *)RT_ALIGN((uintptr_t)raw, 64u);
    g_vpipe.jpeg_cap = aligned;
    return true;
}

static bool vpipe_ensure_in_buf(size_t need)
{
    size_t aligned = RT_ALIGN(need, 32u);
    if (g_vpipe.in_buf && g_vpipe.in_cap >= aligned)
        return true;
    if (g_vpipe.in_raw)
    {
        epd_app_free(g_vpipe.in_raw);
        g_vpipe.in_raw = NULL;
        g_vpipe.in_buf = NULL;
        g_vpipe.in_cap = 0;
    }
    uint8_t *raw = epd_app_alloc(aligned + 64u, EPD_APP_PSRAM);
    if (!raw) return false;
    g_vpipe.in_raw = raw;
    g_vpipe.in_buf = (uint8_t *)RT_ALIGN((uintptr_t)raw, 32u);
    g_vpipe.in_cap = aligned;
    return true;
}

bool epd_app_video_pipe_begin(lv_obj_t *screen, uint32_t flags)
{
    if (!screen) return false;
    if (g_vpipe.active)
    {
        if (g_vpipe.screen == screen && epd_app_direct_pipe_active())
            return true;
        epd_app_video_pipe_end(g_vpipe.screen, false);
    }

    uint32_t eff_flags = flags ? flags : (EPD_PIPE_FLAG_TURBO | EPD_PIPE_FLAG_DITHER |
                                          EPD_PIPE_FLAG_NO_POLISH | EPD_PIPE_FLAG_NO_SETTLE);
    if (!epd_app_direct_pipe_begin(screen, eff_flags))
        return false;

    g_vpipe.active = true;
    g_vpipe.screen = screen;
    lv_obj_add_event_cb(screen, vpipe_screen_deleted, LV_EVENT_DELETE, NULL);
    return true;
}
RTM_EXPORT(epd_app_video_pipe_begin);

bool epd_app_video_pipe_frame_l8(const uint8_t *y_plane,
                                 uint16_t src_w, uint16_t src_h, uint16_t src_stride,
                                 uint16_t dst_x, uint16_t dst_y,
                                 uint16_t dst_w, uint16_t dst_h,
                                 bool src_clean)
{
    if (!g_vpipe.active || !epd_app_direct_pipe_active()) return false;
    if (!y_plane || !src_w || !src_h || src_stride < src_w || !dst_w || !dst_h)
        return false;

    lv_display_t *disp = lv_display_get_default();
    if (!disp) return false;
    int32_t scr_w = lv_display_get_horizontal_resolution(disp);
    int32_t scr_h = lv_display_get_vertical_resolution(disp);
    if ((int32_t)dst_x + (int32_t)dst_w > scr_w || (int32_t)dst_y + (int32_t)dst_h > scr_h)
        return false;

    /* Fast path 1: 1:1 native Y-plane -> true zero-copy straight into 85.4 Hz Ring-LUT pipe. */
    if (src_w == dst_w && src_h == dst_h)
    {
        epd_app_direct_pipe_blit_l8(y_plane, src_stride,
                                    dst_x, dst_y,
                                    (uint16_t)(dst_x + dst_w - 1u),
                                    (uint16_t)(dst_y + dst_h - 1u));
        epd_app_direct_pipe_commit();
        return true;
    }

    /* Fast path 2: Hardware EPIC VL Y-plane scale (EPIC_INPUT_L8 -> EPIC_OUTPUT_GRAY8,
     * auto-striped <= 448 px inside epd_image_epic_gray_transform), then 32-row aligned
     * blit into the 85.4 Hz Ring-LUT pipe with 8x8 Bayer dithering. */
    uint16_t dst_stride = (uint16_t)RT_ALIGN(dst_w, 32u);
    size_t out_bytes = (size_t)dst_stride * dst_h;
    if (!vpipe_ensure_scale_buf(out_bytes))
        return false;

    (void)src_clean; /* epd_image_epic_gray_transform cleans src cache safely under PSRAM_CACHE_WB */
    if (!epd_image_epic_gray_transform(y_plane, src_stride,
                                       0u, 0u, src_w, src_h,
                                       g_vpipe.scale_buf, dst_w, dst_h,
                                       dst_stride, g_vpipe.scale_cap,
                                       false, false, NULL, NULL))
        return false;

    epd_app_direct_pipe_blit_l8(g_vpipe.scale_buf, dst_stride,
                                dst_x, dst_y,
                                (uint16_t)(dst_x + dst_w - 1u),
                                (uint16_t)(dst_y + dst_h - 1u));
    epd_app_direct_pipe_commit();
    return true;
}
RTM_EXPORT(epd_app_video_pipe_frame_l8);

bool epd_app_video_pipe_frame_jpeg(const uint8_t *jpeg_data, size_t jpeg_len,
                                   uint16_t dst_x, uint16_t dst_y,
                                   uint16_t dst_w, uint16_t dst_h)
{
#if defined(HAL_JPEGD_MODULE_ENABLED)
    if (!g_vpipe.active || !epd_app_direct_pipe_active()) return false;
    if (!jpeg_data || jpeg_len < 16u || !dst_w || !dst_h) return false;

    int jw = 0, jh = 0;
    if (HAL_JPEGD_GetDim((uint8_t *)jpeg_data, (uint32_t)jpeg_len, &jw, &jh) != HAL_OK ||
        jw <= 0 || jh <= 0)
        return false;

    epd_jpeg_layout_t lay = {0};
    if (!epd_image_jpeg_layout((unsigned)jw, (unsigned)jh, &lay))
        return false;
    if (!vpipe_ensure_jpeg_buf(lay.buffer_size))
        return false;

    const uint8_t *in_ptr = jpeg_data;
    /* JPEGD DMA requires 32-byte aligned, 32-byte padded RAM/PSRAM input. */
    if ((((uintptr_t)jpeg_data & 31u) != 0u) || ((jpeg_len & 31u) != 0u) ||
        ((uintptr_t)jpeg_data < 0x20000000u))
    {
        size_t padded = RT_ALIGN(jpeg_len, 32u);
        if (!vpipe_ensure_in_buf(padded))
            return false;
        memcpy(g_vpipe.in_buf, jpeg_data, jpeg_len);
        if (padded > jpeg_len)
            memset(g_vpipe.in_buf + jpeg_len, 0, padded - jpeg_len);
        in_ptr = g_vpipe.in_buf;
    }

    if (!epd_image_jpeg_decode(in_ptr, jpeg_len, &lay, g_vpipe.jpeg_buf, NULL, NULL))
        return false;

    /* Feed the decoded Y-plane directly as L8 (zero RGB conversion, U/V skipped). */
    const uint8_t *y_plane = g_vpipe.jpeg_buf + lay.work_size;
    return epd_app_video_pipe_frame_l8(y_plane, (uint16_t)jw, (uint16_t)jh,
                                       (uint16_t)lay.stride,
                                       dst_x, dst_y, dst_w, dst_h, false);
#else
    (void)jpeg_data; (void)jpeg_len; (void)dst_x; (void)dst_y; (void)dst_w; (void)dst_h;
    return false;
#endif
}
RTM_EXPORT(epd_app_video_pipe_frame_jpeg);

void epd_app_video_pipe_end(lv_obj_t *screen, bool settle)
{
    if (!g_vpipe.active) return;
    if (screen && screen != g_vpipe.screen) return;
    lv_obj_t *scr = g_vpipe.screen;
    g_vpipe.active = false;
    g_vpipe.screen = NULL;
    if (scr && lv_obj_is_valid(scr))
        lv_obj_remove_event_cb(scr, vpipe_screen_deleted);
    vpipe_free_buffers();
    epd_app_direct_pipe_end(scr, settle);
}
RTM_EXPORT(epd_app_video_pipe_end);

#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE) && defined(EPD_HW_BENCH)
/* 32x32 baseline YCbCr 4:2:0 gradient JPEG for MJPEG -> EPIC VL -> Pipe benchmark */
static const uint8_t s_vbench_jpeg[734] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x05, 0x03, 0x04, 0x04, 0x04, 0x03, 0x05,
    0x04, 0x04, 0x04, 0x05, 0x05, 0x05, 0x06, 0x07, 0x0c, 0x08, 0x07, 0x07, 0x07, 0x07, 0x0f, 0x0b,
    0x0b, 0x09, 0x0c, 0x11, 0x0f, 0x12, 0x12, 0x11, 0x0f, 0x11, 0x11, 0x13, 0x16, 0x1c, 0x17, 0x13,
    0x14, 0x1a, 0x15, 0x11, 0x11, 0x18, 0x21, 0x18, 0x1a, 0x1d, 0x1d, 0x1f, 0x1f, 0x1f, 0x13, 0x17,
    0x22, 0x24, 0x22, 0x1e, 0x24, 0x1c, 0x1e, 0x1f, 0x1e, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x05, 0x05,
    0x05, 0x07, 0x06, 0x07, 0x0e, 0x08, 0x08, 0x0e, 0x1e, 0x14, 0x11, 0x14, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0xff, 0xc0,
    0x00, 0x11, 0x08, 0x00, 0x20, 0x00, 0x20, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
    0x01, 0xff, 0xc4, 0x00, 0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
    0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05,
    0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23,
    0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a,
    0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
    0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5,
    0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
    0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00,
    0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13,
    0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15,
    0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27,
    0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
    0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
    0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0xf9,
    0x7f, 0x47, 0xd3, 0x7e, 0xef, 0xcb, 0x5d, 0x9e, 0x8f, 0xa6, 0xfd, 0xdf, 0x96, 0x8d, 0x1f, 0x4d,
    0xfb, 0xbf, 0x2d, 0x76, 0x7a, 0x3e, 0x9b, 0xf7, 0x7e, 0x5a, 0x00, 0x34, 0x7d, 0x37, 0xee, 0xfc,
    0xb5, 0xda, 0x68, 0xfa, 0x6f, 0xdd, 0xf9, 0x68, 0xd1, 0xf4, 0xdf, 0xbb, 0xf2, 0xd7, 0x67, 0xa3,
    0xe9, 0xbf, 0x77, 0xe5, 0xa0, 0x0f, 0x18, 0xd1, 0xf4, 0xdf, 0xbb, 0xf2, 0xd7, 0x69, 0xa3, 0xe9,
    0xbf, 0x77, 0xe5, 0xa3, 0x47, 0xd3, 0x7e, 0xef, 0xcb, 0x5d, 0x9e, 0x8f, 0xa6, 0xfd, 0xdf, 0x96,
    0x80, 0x0d, 0x1f, 0x4d, 0xfb, 0xbf, 0x2d, 0x76, 0x7a, 0x3e, 0x9b, 0xf7, 0x7e, 0x5a, 0x34, 0x7d,
    0x37, 0xee, 0xfc, 0xb5, 0xd9, 0xe8, 0xfa, 0x6f, 0xdd, 0xf9, 0x68, 0x03, 0xff, 0xd9
};

static void vbench_async_run(void *arg)
{
    (void)arg;
    lv_obj_t *scr = lv_screen_active();
    lv_display_t *disp = lv_display_get_default();
    if (!scr || !disp)
    {
        rt_kprintf("[VIDEO_PIPE] FAIL no active screen\n");
        return;
    }

    const uint16_t src_w = 320u, src_h = 240u;
    const uint16_t dst_w = 640u, dst_h = 480u;
    const uint16_t dst_x = 0u, dst_y = 256u;
    const unsigned frames = 24u;

    uint8_t *yraw = epd_app_alloc((size_t)src_w * src_h + 64u, EPD_APP_PSRAM);
    if (!yraw)
    {
        rt_kprintf("[VIDEO_PIPE] FAIL oom\n");
        return;
    }
    uint8_t *ybuf = (uint8_t *)RT_ALIGN((uintptr_t)yraw, 32u);

    if (!epd_app_video_pipe_begin(scr, EPD_PIPE_FLAG_TURBO | EPD_PIPE_FLAG_DITHER |
                                       EPD_PIPE_FLAG_NO_POLISH | EPD_PIPE_FLAG_NO_SETTLE))
    {
        epd_app_free(yraw);
        rt_kprintf("[VIDEO_PIPE] FAIL begin\n");
        return;
    }

    /* 1. Native 1:1 zero-copy Y-plane (640x480 -> 640x480) straight to 85.4 Hz pipe */
    uint8_t *zraw = epd_app_alloc((size_t)dst_w * dst_h + 64u, EPD_APP_PSRAM);
    unsigned ok_z = 0;
    uint32_t ms_z = 0;
    if (zraw)
    {
        uint8_t *zbuf = (uint8_t *)RT_ALIGN((uintptr_t)zraw, 32u);
        for (uint16_t y = 0; y < dst_h; ++y)
            for (uint16_t x = 0; x < dst_w; ++x)
                zbuf[(size_t)y * dst_w + x] = (uint8_t)((x + y) & 0xFFu);
        uint32_t tz0 = rt_tick_get();
        for (unsigned f = 0; f < frames; ++f)
        {
            if (epd_app_video_pipe_frame_l8(zbuf, dst_w, dst_h, dst_w,
                                            dst_x, dst_y, dst_w, dst_h, false))
                ++ok_z;
        }
        ms_z = rt_tick_get() - tz0;
        epd_app_free(zraw);
    }

    /* 2. Y-plane 320x240 -> EPIC VL scale -> 640x480 85.4 Hz Bayer pipe (pre-filled, no CPU gen overhead) */
    for (uint16_t y = 0; y < src_h; ++y)
    {
        uint8_t *row = ybuf + (size_t)y * src_w;
        for (uint16_t x = 0; x < src_w; ++x)
            row[x] = (uint8_t)((x + y) & 0xFFu);
    }
    uint32_t t0 = rt_tick_get();
    unsigned ok_l8 = 0;
    for (unsigned f = 0; f < frames; ++f)
    {
        if (epd_app_video_pipe_frame_l8(ybuf, src_w, src_h, src_w,
                                        dst_x, dst_y, dst_w, dst_h, f == 0u))
            ++ok_l8;
    }
    uint32_t ms_l8 = rt_tick_get() - t0;

    /* 3. HW JPEGD MJPEG (32x32) -> Y-plane -> EPIC VL 8x scale -> 256x256 pipe */
    t0 = rt_tick_get();
    unsigned ok_jpg = 0;
    for (unsigned f = 0; f < frames; ++f)
    {
        if (epd_app_video_pipe_frame_jpeg(s_vbench_jpeg, sizeof(s_vbench_jpeg),
                                          dst_x, dst_y, 256u, 256u))
            ++ok_jpg;
    }
    uint32_t ms_jpg = rt_tick_get() - t0;

    epd_app_video_pipe_end(scr, true);
    epd_app_free(yraw);
    lv_obj_invalidate(scr);

    uint32_t fps_z = ms_z ? (ok_z * 1000u) / ms_z : 0u;
    uint32_t fps_l8 = ms_l8 ? (ok_l8 * 1000u) / ms_l8 : 0u;
    uint32_t fps_jpg = ms_jpg ? (ok_jpg * 1000u) / ms_jpg : 0u;
    rt_kprintf("[VIDEO_PIPE] %s 1:1(640x480): %u/%u %lu ms (~%lu FPS); "
               "VL(320x240->640x480): %u/%u %lu ms (~%lu FPS); "
               "JPEGD->VL(32->256): %u/%u %lu ms (~%lu FPS)\n",
               (ok_z == frames && ok_l8 == frames && ok_jpg == frames) ? "PASS" : "FAIL",
               ok_z, frames, (unsigned long)ms_z, (unsigned long)fps_z,
               ok_l8, frames, (unsigned long)ms_l8, (unsigned long)fps_l8,
               ok_jpg, frames, (unsigned long)ms_jpg, (unsigned long)fps_jpg);
}

static volatile uint8_t s_vbench_pending;

void epd_video_pipe_debug_poll(void)
{
    if (!s_vbench_pending) return;
    s_vbench_pending = 0u;
    vbench_async_run(NULL);
}

static int cmd_epd_video_bench(int argc, char **argv)
{
    (void)argc; (void)argv;
    s_vbench_pending = 1u;
    epd_power_notify();
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_epd_video_bench, epd_video_bench, Benchmark zero-copy Y-plane and HW JPEGD MJPEG direct video pipe);
#endif
