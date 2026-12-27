#include "epd_image.h"
#include "epd_memory.h"
#include <rtthread.h>
#include <rtm.h>
#include <rthw.h>
#include <limits.h>
#include <math.h>
#include <string.h>
#include "drv_epic.h"
#if defined(EPIC_SUPPORT_TRANS_MATRIX)
#include "sifli_matrix.h"
#endif

bool epd_image_jpeg_layout(unsigned width, unsigned height, epd_jpeg_layout_t *layout)
{
#if defined(HAL_JPEGD_MODULE_ENABLED)
    if (!layout || !width || !height || width > INT16_MAX || height > INT16_MAX)
        return false;
    unsigned stride = RT_ALIGN(width, 16);
    if ((uint64_t)stride * RT_ALIGN(height, 16) > INT_MAX) return false;
    JPEGD_DecodeConfigTypeDef config = {0};
    config.output_mode = HAL_JPEGD_OUTPUT_AHB;
    config.width = width;
    config.height = height;
    /* These HAL queries only inspect config and do not touch hardware. */
    int work_size = HAL_JPEGD_GetBufferSize(NULL, &config);
    int y_size, u_size, v_size;
    if (work_size <= 0 || HAL_OK != HAL_JPEGD_GetOutputSize(NULL, &config, &y_size, &u_size, &v_size) ||
        y_size <= 0 || u_size <= 0 || v_size <= 0) return false;
    layout->width = width;
    layout->height = height;
    layout->stride = stride;
    layout->work_size = RT_ALIGN((size_t)work_size, 64);
    layout->y_size = RT_ALIGN((size_t)y_size, 64);
    layout->u_size = RT_ALIGN((size_t)u_size, 64);
    layout->v_size = RT_ALIGN((size_t)v_size, 64);
    uint64_t total = (uint64_t)layout->work_size + layout->y_size + layout->u_size + layout->v_size;
    if (total > UINT32_MAX - 63u) return false;
    layout->buffer_size = (size_t)total;
    return true;
#else
    (void)width; (void)height; (void)layout;
    return false;
#endif
}
RTM_EXPORT(epd_image_jpeg_layout);

#if defined(HAL_JPEGD_MODULE_ENABLED)
static void jpeg_complete(JPEGD_HandleTypeDef *jpegd, void *context)
{
    (void)jpegd;
    rt_sem_release(context);
}

/* The HAL has no abort API. Reset both shared decode blocks while still
 * owning the GPU lock, before the caller can release DMA buffers. */
static void jpeg_stop(JPEGD_HandleTypeDef *jpegd)
{
    HAL_RCC_EnableModule(RCC_MOD_JPEGD);
    HAL_RCC_EnableModule(RCC_MOD_EZIP);
    jpegd->Instance->INT_EN = 0;
    HAL_RCC_ResetModule(RCC_MOD_JPEGD);
    HAL_RCC_ResetModule(RCC_MOD_EZIP);
    HAL_NVIC_ClearPendingIRQ(JPEGD_IRQn);
    HAL_NVIC_ClearPendingIRQ(EZIP_IRQn);
    jpegd->State = HAL_JPEGD_STATE_READY;
    jpegd->ErrorCode = 0;
    HAL_RCC_DisableModule(RCC_MOD_JPEGD);
    HAL_RCC_DisableModule(RCC_MOD_EZIP);
}
#endif

bool epd_image_jpeg_decode(const uint8_t *input, size_t length,
                           const epd_jpeg_layout_t *layout, void *buffer,
                           bool (*cancel)(void *context), void *context)
{
#if defined(HAL_JPEGD_MODULE_ENABLED)
    if (!input || !layout || !buffer || !length || length > UINT32_MAX ||
        ((uintptr_t)input & 31) || ((uintptr_t)buffer & 63)) return false;
    int width, height;
    if (HAL_OK != HAL_JPEGD_GetDim((uint8_t *)input, length, &width, &height) ||
        width != (int)layout->width || height != (int)layout->height) return false;
    if (cancel && cancel(context)) return false;

    struct rt_semaphore done;
    if (rt_sem_init(&done, "imgjpg", 0, RT_IPC_FLAG_FIFO) != RT_EOK) return false;
    /* Wait briefly for an in-flight UI Render-List frame to finish instead of
     * immediately falling back to software decoding. */
    if (drv_gpu_take(500) != RT_EOK)
    {
        rt_sem_detach(&done);
        return false;
    }
    JPEGD_HandleTypeDef *jpegd = drv_get_jpegd_handle();
    if (!jpegd || HAL_JPEGD_CheckReady(jpegd) != HAL_OK ||
        jpegd->Instance != jpegd->HwInstance || (cancel && cancel(context)))
    {
        drv_gpu_release();
        rt_sem_detach(&done);
        return false;
    }

    JPEGD_DecodeConfigTypeDef config = {0};
    config.input = (uint8_t *)input;
    config.input_data_size = length;
    config.output_mode = HAL_JPEGD_OUTPUT_AHB;
    config.width = width;
    config.height = height;
    config.work_buffer = buffer;
    config.output_y = (uint8_t *)buffer + layout->work_size;
    config.output_u = config.output_y + layout->y_size;
    config.output_v = config.output_u + layout->u_size;
#ifdef PSRAM_CACHE_WB
    mpu_dcache_clean((void *)input, length);
    mpu_dcache_invalidate(buffer, layout->buffer_size);
#endif
#ifdef BSP_USING_PM
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    rt_pm_hw_device_start();
#endif
    JPEGD_CpltCallback previous_callback = jpegd->CpltCallback;
    void *previous_user = jpegd->UserData;
    jpegd->CpltCallback = jpeg_complete;
    jpegd->UserData = &done;
    jpegd->ErrorCode = 0;
    rt_tick_t start = rt_tick_get();
    bool ok = false;
    if (HAL_JPEGD_Decode_IT(jpegd, &config) == HAL_OK)
    {
        while (!(cancel && cancel(context)) && jpegd->State != HAL_JPEGD_STATE_ERROR &&
               rt_tick_get() - start < rt_tick_from_millisecond(500))
        {
            if (rt_sem_take(&done, rt_tick_from_millisecond(20)) == RT_EOK)
            {
                ok = jpegd->State == HAL_JPEGD_STATE_READY && jpegd->ErrorCode == 0;
                break;
            }
        }
    }
    uint32_t error = jpegd->ErrorCode;
    rt_base_t level = rt_hw_interrupt_disable();
    if (!ok) jpeg_stop(jpegd);
    jpegd->CpltCallback = previous_callback;
    jpegd->UserData = previous_user;
    rt_hw_interrupt_enable(level);
#ifdef BSP_USING_PM
    rt_pm_hw_device_stop();
    rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
    drv_gpu_release();
    rt_sem_detach(&done);
#ifdef PSRAM_CACHE_WB
    mpu_dcache_invalidate(config.output_y, layout->y_size);
#endif
    if (error)
        rt_kprintf("[image] JPEGD failed: error=0x%x\n", (unsigned)error);
    return ok;
#else
    (void)input; (void)length; (void)layout; (void)buffer; (void)cancel; (void)context;
    return false;
#endif
}
RTM_EXPORT(epd_image_jpeg_decode);

#if defined(HAL_EPIC_MODULE_ENABLED) && defined(EPIC_SUPPORT_L8) && defined(EPIC_SUPPORT_GREYSCALE)
#ifndef EPD_EPIC_GRAY4_OUT_MODE
/* Even pixel in high nibble [7:4], odd pixel in low nibble [3:0] (verified on 57x silicon). */
#define EPD_EPIC_GRAY4_OUT_MODE EPIC_OUTPUT_GRAY4_SWAP
#endif

static void epic_gray_complete(EPIC_HandleTypeDef *epic)
{
    if (epic && epic->user_data)
        rt_sem_release((rt_sem_t)epic->user_data);
}

static void epic_gray_abort(EPIC_HandleTypeDef *epic)
{
    HAL_RCC_EnableModule(RCC_MOD_EPIC);
    epic->HwInstance->SETTING &= ~EPIC_SETTING_EOF_IRQ_MASK;
    HAL_RCC_ResetModule(RCC_MOD_EPIC);
    HAL_NVIC_ClearPendingIRQ(EPIC_IRQn);
    epic->IntXferCpltCallback = NULL;
    epic->Instance = epic->HwInstance;
    HAL_EPIC_Init(epic);
}
#endif

bool epd_image_epic_gray_transform(const uint8_t *src, unsigned src_stride,
                                   unsigned crop_x, unsigned crop_y,
                                   unsigned crop_w, unsigned crop_h,
                                   uint8_t *dst, unsigned dst_w, unsigned dst_h,
                                   unsigned dst_stride_bytes, size_t dst_capacity,
                                   bool out_gray4, bool fsd_dither,
                                   bool (*cancel)(void *context), void *context)
{
#if defined(HAL_EPIC_MODULE_ENABLED) && defined(EPIC_SUPPORT_L8) && defined(EPIC_SUPPORT_GREYSCALE)
    if (!src || !dst || !crop_w || !crop_h || !dst_w || !dst_h) return false;
    if (crop_x + crop_w > src_stride || src_stride > 8191u) return false;
    if (crop_w > 4096u || crop_h > 4096u || dst_w > 4096u || dst_h > 4096u) return false;
    if (out_gray4)
    {
        if ((dst_w & 1u) != 0 || dst_stride_bytes > 4095u || dst_stride_bytes * 2u < dst_w)
            return false;
    }
    else
    {
        if (dst_stride_bytes < dst_w || dst_stride_bytes > 8191u)
            return false;
    }

    size_t dst_bytes = (size_t)dst_h * dst_stride_bytes;
    size_t dst_aligned = RT_ALIGN(dst_bytes, 32);
    if (((uintptr_t)dst & 31u) != 0 || dst_capacity < dst_aligned)
        return false;

    uint32_t scale_x = EPIC_INPUT_SCALE_NONE;
    uint32_t scale_y = EPIC_INPUT_SCALE_NONE;
    if (crop_w != dst_w)
    {
        if (crop_w < 2u || dst_w < 2u) return false;
        uint64_t sx = ((uint64_t)(crop_w - 1u) * EPIC_INPUT_SCALE_NONE) / (dst_w - 1u);
        if (sx == 0 || sx > 65536u) return false;
        scale_x = (uint32_t)sx;
    }
    if (crop_h != dst_h)
    {
        if (crop_h < 2u || dst_h < 2u) return false;
        uint64_t sy = ((uint64_t)(crop_h - 1u) * EPIC_INPUT_SCALE_NONE) / (dst_h - 1u);
        if (sy == 0 || sy > 65536u) return false;
        scale_y = (uint32_t)sy;
    }

    if (cancel && cancel(context)) return false;

    struct rt_semaphore done;
    if (rt_sem_init(&done, "imgepic", 0, RT_IPC_FLAG_FIFO) != RT_EOK) return false;
    if (drv_gpu_take(500) != RT_EOK)
    {
        rt_sem_detach(&done);
        return false;
    }

    EPIC_HandleTypeDef *epic = drv_get_epic_handle();
    if (!epic || epic->State != HAL_EPIC_STATE_READY ||
        epic->Instance != epic->HwInstance || epic->IntXferCpltCallback != NULL ||
        (cancel && cancel(context)))
    {
        drv_gpu_release();
        rt_sem_detach(&done);
        return false;
    }

    EPIC_LayerConfigTypeDef input_layer;
    EPIC_LayerConfigTypeDef output_layer;
    HAL_EPIC_LayerConfigInit(&input_layer);
    HAL_EPIC_LayerConfigInit(&output_layer);

    input_layer.data = (uint8_t *)(src + (size_t)crop_y * src_stride + crop_x);
    input_layer.color_mode = EPIC_INPUT_L8;
    input_layer.lookup_table = (uint8_t *)HAL_EPIC_GetLinearGrayCLUT();
    input_layer.lookup_table_size = EPIC_MAX_LOOKUP_TABLE_CNT;
    input_layer.width = (uint16_t)crop_w;
    input_layer.height = (uint16_t)crop_h;
    input_layer.total_width = (uint16_t)src_stride;
    input_layer.x_offset = 0;
    input_layer.y_offset = 0;
    input_layer.alpha = EPIC_LAYER_OPAQUE;
    input_layer.dither_level = (out_gray4 && fsd_dither) ? EPIC_DITHER_LEVEL_MAX : EPIC_DITHER_LEVEL_DISABLE;
    input_layer.transform_cfg.pivot_x = 0;
    input_layer.transform_cfg.pivot_y = 0;
    input_layer.transform_cfg.scale_x = scale_x;
    input_layer.transform_cfg.scale_y = scale_y;

    output_layer.data = dst;
    output_layer.color_mode = out_gray4 ? EPD_EPIC_GRAY4_OUT_MODE : EPIC_OUTPUT_GRAY8;
    output_layer.width = (uint16_t)dst_w;
    output_layer.height = (uint16_t)dst_h;
    output_layer.total_width = out_gray4 ? (uint16_t)(dst_stride_bytes * 2u) : (uint16_t)dst_stride_bytes;
    output_layer.x_offset = 0;
    output_layer.y_offset = 0;
    output_layer.color_en = true;
    output_layer.color_r = 0xFF;
    output_layer.color_g = 0xFF;
    output_layer.color_b = 0xFF;

#ifdef PSRAM_CACHE_WB
    mpu_dcache_clean((void *)(src + (size_t)crop_y * src_stride), (size_t)crop_h * src_stride);
    mpu_dcache_invalidate(dst, dst_aligned);
#endif
#ifdef BSP_USING_PM
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    rt_pm_hw_device_start();
#endif

    EPIC_CpltCallback prev_cb = epic->XferCpltCallback;
    void *prev_user = epic->user_data;

    rt_tick_t start = rt_tick_get();
    /* SF32LB57x EPIC VL vertical scaler (and FSD) uses an internal 512-pixel
     * line buffer that wraps output columns >= 512 modulo 512. Stripe wide
     * outputs into <= 448 px columns (even, 32B-aligned for both GRAY4/GRAY8,
     * well below 512 even after HAL_EPIC_BlendStartEx_IT's ext_x=1 clip pad). */
    const unsigned strip_max = 448u;
    bool ok = true;
    for (unsigned strip_x = 0; strip_x < dst_w; strip_x += strip_max)
    {
        unsigned strip_w = dst_w - strip_x;
        if (strip_w > strip_max) strip_w = strip_max;

        output_layer.data = dst + (out_gray4 ? (strip_x >> 1) : strip_x);
        output_layer.width = (uint16_t)strip_w;
        output_layer.x_offset = (int16_t)strip_x;

        bool strip_ok = false;
        /* EPIC_CommonCbk clears XferCpltCallback after every transfer; re-arm per strip. */
        epic->XferCpltCallback = epic_gray_complete;
        epic->user_data = &done;
        epic->ErrorCode = 0;
        if (HAL_EPIC_BlendStartEx_IT(epic, &input_layer, 1, &output_layer) == HAL_OK)
        {
            while (!(cancel && cancel(context)) && epic->State != HAL_EPIC_STATE_ERROR &&
                   rt_tick_get() - start < rt_tick_from_millisecond(500))
            {
                if (rt_sem_take(&done, rt_tick_from_millisecond(20)) == RT_EOK)
                {
                    strip_ok = (epic->State == HAL_EPIC_STATE_READY && epic->ErrorCode == 0);
                    break;
                }
            }
            if (!strip_ok && rt_sem_take(&done, 0) == RT_EOK)
                strip_ok = (epic->State == HAL_EPIC_STATE_READY && epic->ErrorCode == 0);
        }
        if (!strip_ok)
        {
            ok = false;
            break;
        }
    }

    rt_base_t level = rt_hw_interrupt_disable();
    if (!ok) epic_gray_abort(epic);
    epic->XferCpltCallback = prev_cb;
    epic->user_data = prev_user;
    rt_hw_interrupt_enable(level);

#ifdef BSP_USING_PM
    rt_pm_hw_device_stop();
    rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
    drv_gpu_release();
    rt_sem_detach(&done);

#ifdef PSRAM_CACHE_WB
    if (ok) mpu_dcache_invalidate(dst, dst_aligned);
#endif
    return ok;
#else
    (void)src; (void)src_stride; (void)crop_x; (void)crop_y; (void)crop_w; (void)crop_h;
    (void)dst; (void)dst_w; (void)dst_h; (void)dst_stride_bytes; (void)dst_capacity;
    (void)out_gray4; (void)fsd_dither; (void)cancel; (void)context;
    return false;
#endif
}
RTM_EXPORT(epd_image_epic_gray_transform);

#if defined(HAL_EZIP_MODULE_ENABLED)
static void ezip_lz4_complete(EZIP_HandleTypeDef *ezip)
{
    if (ezip && ezip->user_data)
        rt_sem_release((rt_sem_t)ezip->user_data);
}

static void ezip_lz4_abort(EZIP_HandleTypeDef *ezip)
{
    HAL_RCC_EnableModule(RCC_MOD_EZIP);
    ezip->Instance->INT_EN = 0;
    HAL_RCC_ResetModule(RCC_MOD_EZIP);
    HAL_NVIC_ClearPendingIRQ(EZIP_IRQn);
    ezip->State = HAL_EZIP_STATE_READY;
    ezip->ErrorCode = 0;
    HAL_RCC_DisableModule(RCC_MOD_EZIP);
}
#endif

bool epd_image_ezip_lz4_decompress(const uint8_t *input, size_t input_size,
                                   uint8_t *output, size_t output_size,
                                   size_t output_capacity)
{
#if defined(HAL_EZIP_MODULE_ENABLED)
    if (!input || !output || input_size <= 8 || input_size > UINT32_MAX || output_size == 0)
        return false;
    if (((uintptr_t)input & 3u) != 0 || ((uintptr_t)output & 31u) != 0)
        return false;
    size_t out_aligned = RT_ALIGN(output_size, 32);
    if (output_capacity < out_aligned)
        return false;
    uint32_t lz4_len = 0;
    memcpy(&lz4_len, input, sizeof(lz4_len));
    if ((size_t)lz4_len + 4u != input_size)
        return false;

    struct rt_semaphore done;
    if (rt_sem_init(&done, "imgezip", 0, RT_IPC_FLAG_FIFO) != RT_EOK)
        return false;
    if (drv_gpu_take(500) != RT_EOK)
    {
        rt_sem_detach(&done);
        return false;
    }

    EZIP_HandleTypeDef *ezip = drv_get_ezip_handle();
    if (!ezip || HAL_EZIP_CheckReady(ezip) != HAL_OK || ezip->Instance != ezip->HwInstance)
    {
        drv_gpu_release();
        rt_sem_detach(&done);
        return false;
    }

    EZIP_DecodeConfigTypeDef config = {0};
    config.input = (uint8_t *)input;
    config.output = output;
    config.work_mode = HAL_EZIP_MODE_LZ4;
    config.output_mode = HAL_EZIP_OUTPUT_AHB;
    config.input_data_size = (uint32_t)input_size;
#ifdef HAL_EZIP_MULTI_BLOCK_DECODING_SUPPORTED
    config.is_last_block = true;
#endif

#ifdef PSRAM_CACHE_WB
    mpu_dcache_clean((void *)input, input_size);
    mpu_dcache_invalidate(output, out_aligned);
#endif
#ifdef BSP_USING_PM
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    rt_pm_hw_device_start();
#endif

    void (*prev_cb)(EZIP_HandleTypeDef *) = ezip->CpltCallback;
    void *prev_user = ezip->user_data;
    ezip->CpltCallback = ezip_lz4_complete;
    ezip->user_data = &done;
    ezip->ErrorCode = 0;

    rt_tick_t start = rt_tick_get();
    bool ok = false;
    if (HAL_EZIP_Decode_IT(ezip, &config) == HAL_OK)
    {
        while (ezip->State != HAL_EZIP_STATE_ERROR &&
               rt_tick_get() - start < rt_tick_from_millisecond(500))
        {
            if (rt_sem_take(&done, rt_tick_from_millisecond(20)) == RT_EOK)
            {
                ok = (ezip->State == HAL_EZIP_STATE_READY && ezip->ErrorCode == 0);
                break;
            }
        }
    }

    rt_base_t level = rt_hw_interrupt_disable();
    if (!ok) ezip_lz4_abort(ezip);
    ezip->CpltCallback = prev_cb;
    ezip->user_data = prev_user;
    rt_hw_interrupt_enable(level);

#ifdef BSP_USING_PM
    rt_pm_hw_device_stop();
    rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
    drv_gpu_release();
    rt_sem_detach(&done);

#ifdef PSRAM_CACHE_WB
    if (ok) mpu_dcache_invalidate(output, out_aligned);
#endif
    return ok;
#else
    (void)input; (void)input_size; (void)output; (void)output_size; (void)output_capacity;
    return false;
#endif
}
RTM_EXPORT(epd_image_ezip_lz4_decompress);

static void matrix_l8_fill_bg(uint8_t *dst, uint16_t dst_w, uint16_t dst_h, uint16_t dst_stride,
                              const uint8_t *bg, uint16_t bg_stride, uint8_t bg_gray)
{
    for (uint16_t y = 0; y < dst_h; ++y)
    {
        if (bg)
            memcpy(dst + (size_t)y * dst_stride, bg + (size_t)y * bg_stride, dst_w);
        else
            memset(dst + (size_t)y * dst_stride, bg_gray, dst_w);
    }
}

bool epd_image_l8_to_rgb565(const uint8_t *src, uint16_t src_w, uint16_t src_h,
                            uint16_t src_stride,
                            uint16_t *dst, uint16_t dst_w, uint16_t dst_h,
                            uint16_t dst_stride_px, bool src_dcache_clean)
{
#if defined(HAL_EPIC_MODULE_ENABLED) && defined(EPIC_SUPPORT_L8)
    if (!src || !dst || !src_w || !src_h || !dst_w || !dst_h) return false;
    if (src_stride < src_w || src_stride > 8191u || src_w > 4096u || src_h > 4096u)
        return false;
    if (dst_stride_px < dst_w || dst_stride_px > 8191u || dst_w > 4096u || dst_h > 4096u)
        return false;
    if (((uintptr_t)dst & 1u) != 0u) return false;

    uint32_t scale_x = EPIC_INPUT_SCALE_NONE;
    uint32_t scale_y = EPIC_INPUT_SCALE_NONE;
    if (src_w != dst_w)
    {
        if (src_w < 2u || dst_w < 2u) return false;
        uint64_t sx = ((uint64_t)(src_w - 1u) * EPIC_INPUT_SCALE_NONE) / (dst_w - 1u);
        if (sx == 0 || sx > 65536u) return false;
        scale_x = (uint32_t)sx;
    }
    if (src_h != dst_h)
    {
        if (src_h < 2u || dst_h < 2u) return false;
        uint64_t sy = ((uint64_t)(src_h - 1u) * EPIC_INPUT_SCALE_NONE) / (dst_h - 1u);
        if (sy == 0 || sy > 65536u) return false;
        scale_y = (uint32_t)sy;
    }

    struct rt_semaphore done;
    if (rt_sem_init(&done, "l8rgb565", 0, RT_IPC_FLAG_FIFO) != RT_EOK) return false;
    if (drv_gpu_take(100) != RT_EOK)
    {
        rt_sem_detach(&done);
        return false;
    }

    EPIC_HandleTypeDef *epic = drv_get_epic_handle();
    if (!epic || epic->State != HAL_EPIC_STATE_READY ||
        epic->Instance != epic->HwInstance || epic->IntXferCpltCallback != NULL)
    {
        drv_gpu_release();
        rt_sem_detach(&done);
        return false;
    }

    const size_t dst_span = ((size_t)(dst_h - 1u) * dst_stride_px + dst_w) * 2u;
#ifdef PSRAM_CACHE_WB
    if (src_dcache_clean)
        mpu_dcache_clean((void *)src, (size_t)src_h * src_stride);
    if (((uintptr_t)dst & 31u) == 0u && (((size_t)dst_h * dst_stride_px * 2u) & 31u) == 0u)
        mpu_dcache_invalidate(dst, (size_t)dst_h * dst_stride_px * 2u);
    else
        mpu_dcache_clean(dst, dst_span);
#endif
#ifdef BSP_USING_PM
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    rt_pm_hw_device_start();
#endif

    EPIC_LayerConfigTypeDef input_layer;
    EPIC_LayerConfigTypeDef output_layer;
    HAL_EPIC_LayerConfigInit(&input_layer);
    HAL_EPIC_LayerConfigInit(&output_layer);

    input_layer.data = (uint8_t *)src;
    input_layer.color_mode = EPIC_INPUT_L8;
    input_layer.lookup_table = (uint8_t *)HAL_EPIC_GetLinearGrayCLUT();
    input_layer.lookup_table_size = EPIC_MAX_LOOKUP_TABLE_CNT;
    input_layer.width = src_w;
    input_layer.height = src_h;
    input_layer.total_width = src_stride;
    input_layer.x_offset = 0;
    input_layer.y_offset = 0;
    input_layer.alpha = EPIC_LAYER_OPAQUE;
    input_layer.transform_cfg.pivot_x = 0;
    input_layer.transform_cfg.pivot_y = 0;
    input_layer.transform_cfg.scale_x = scale_x;
    input_layer.transform_cfg.scale_y = scale_y;

    output_layer.color_mode = EPIC_OUTPUT_RGB565;
    output_layer.height = dst_h;
    output_layer.total_width = dst_stride_px;
    output_layer.y_offset = 0;
    output_layer.color_en = true;
    output_layer.color_r = 0xFF;
    output_layer.color_g = 0xFF;
    output_layer.color_b = 0xFF;

    EPIC_CpltCallback prev_cb = epic->XferCpltCallback;
    void *prev_user = epic->user_data;

    rt_tick_t start = rt_tick_get();
    const unsigned strip_max = 448u;
    bool ok = true;
    for (unsigned strip_x = 0; strip_x < dst_w; strip_x += strip_max)
    {
        unsigned strip_w = dst_w - strip_x;
        if (strip_w > strip_max) strip_w = strip_max;

        output_layer.data = (uint8_t *)(dst + strip_x);
        output_layer.width = (uint16_t)strip_w;
        output_layer.x_offset = (int16_t)strip_x;

        bool strip_ok = false;
        epic->XferCpltCallback = epic_gray_complete;
        epic->user_data = &done;
        epic->ErrorCode = 0;
        if (HAL_EPIC_BlendStartEx_IT(epic, &input_layer, 1, &output_layer) == HAL_OK)
        {
            while (epic->State != HAL_EPIC_STATE_ERROR &&
                   rt_tick_get() - start < rt_tick_from_millisecond(500))
            {
                if (rt_sem_take(&done, rt_tick_from_millisecond(20)) == RT_EOK)
                {
                    strip_ok = (epic->State == HAL_EPIC_STATE_READY && epic->ErrorCode == 0);
                    break;
                }
            }
            if (!strip_ok && rt_sem_take(&done, 0) == RT_EOK)
                strip_ok = (epic->State == HAL_EPIC_STATE_READY && epic->ErrorCode == 0);
        }
        if (!strip_ok)
        {
            ok = false;
            break;
        }
    }

    rt_base_t level = rt_hw_interrupt_disable();
    if (!ok) epic_gray_abort(epic);
    epic->XferCpltCallback = prev_cb;
    epic->user_data = prev_user;
    rt_hw_interrupt_enable(level);

#ifdef BSP_USING_PM
    rt_pm_hw_device_stop();
    rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
    drv_gpu_release();
    rt_sem_detach(&done);

#ifdef PSRAM_CACHE_WB
    if (ok) mpu_dcache_invalidate(dst, dst_span);
#endif
    return ok;
#else
    (void)src; (void)src_w; (void)src_h; (void)src_stride;
    (void)dst; (void)dst_w; (void)dst_h; (void)dst_stride_px; (void)src_dcache_clean;
    return false;
#endif
}
RTM_EXPORT(epd_image_l8_to_rgb565);

bool epd_image_epic_matrix_l8(const epd_epic_matrix_l8_t *cfg,
                              uint8_t *dst, int16_t dst_x, int16_t dst_y,
                              uint16_t dst_w, uint16_t dst_h, uint16_t dst_stride)
{
#if defined(HAL_EPIC_MODULE_ENABLED) && defined(EPIC_SUPPORT_L8) && \
    defined(EPIC_SUPPORT_GREYSCALE) && defined(EPIC_SUPPORT_TRANS_MATRIX)
    if (!cfg || !cfg->src || !cfg->matrix_3x3 || !dst) return false;
    if (!cfg->src_w || !cfg->src_h || cfg->src_stride < cfg->src_w || cfg->src_stride > 8191u)
        return false;
    if (!dst_w || !dst_h || dst_stride < dst_w || dst_stride > 8191u)
        return false;
    if (cfg->bg && cfg->bg_stride < dst_w)
        return false;
    if (cfg->alpha == 0u)
    {
        matrix_l8_fill_bg(dst, dst_w, dst_h, dst_stride, cfg->bg, cfg->bg_stride, cfg->bg_gray);
        return true;
    }

    /* Compose local source -> canvas transform: M_local = M * T(src_x, src_y). */
    sifli_matrix_3x3_t mat_local;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            mat_local.m[r][c] = cfg->matrix_3x3[r * 3 + c];
    if (cfg->src_x != 0 || cfg->src_y != 0)
        sifli_mat_translate_3x3((float)cfg->src_x, (float)cfg->src_y, &mat_local);

    sifli_matrix_3x3_t inv_chk;
    if (sifli_mat_inverse_3x3(&mat_local, &inv_chk) != 0)
    {
        /* Degenerate/edge-on quad has zero screen area; emit clean background. */
        matrix_l8_fill_bg(dst, dst_w, dst_h, dst_stride, cfg->bg, cfg->bg_stride, cfg->bg_gray);
        return true;
    }

    const float cx[4] = {0.0f, (float)cfg->src_w, 0.0f, (float)cfg->src_w};
    const float cy[4] = {0.0f, 0.0f, (float)cfg->src_h, (float)cfg->src_h};
    float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f;
    for (int i = 0; i < 4; ++i)
    {
        float w = mat_local.m[2][0] * cx[i] + mat_local.m[2][1] * cy[i] + mat_local.m[2][2];
        if (!isfinite(w) || fabsf(w) < 1e-3f) return false;
        float px = (mat_local.m[0][0] * cx[i] + mat_local.m[0][1] * cy[i] + mat_local.m[0][2]) / w;
        float py = (mat_local.m[1][0] * cx[i] + mat_local.m[1][1] * cy[i] + mat_local.m[1][2]) / w;
        if (!isfinite(px) || !isfinite(py)) return false;
        if (px < min_x) min_x = px;
        if (px > max_x) max_x = px;
        if (py < min_y) min_y = py;
        if (py > max_y) max_y = py;
    }

    /* SF32LB57X EPIC L2 with CACHE_EN=1 deadlocks if the L2 active bounding box
     * is strictly smaller than the output CANVAS on any edge (L2_TL > C_TL or
     * L2_BR < C_BR). Compute the exact interior [cov_x0..cov_x1] x [cov_y0..cov_y1]
     * guaranteed to be covered by HAL's L2 bbox, pre-fill any uncovered margins
     * on CPU, and run EPIC L2 strictly inside the covered intersection. */
    int32_t cov_x0 = (int32_t)floorf(min_x);
    int32_t cov_y0 = (int32_t)floorf(min_y);
    int32_t cov_x1 = (int32_t)floorf(max_x - 1e-3f);
    int32_t cov_y1 = (int32_t)floorf(max_y - 1e-3f);
    int32_t dx1 = (int32_t)dst_x + (int32_t)dst_w - 1;
    int32_t dy1 = (int32_t)dst_y + (int32_t)dst_h - 1;
    if (cov_x1 < cov_x0 || cov_y1 < cov_y0 ||
        cov_x1 < dst_x || cov_x0 > dx1 || cov_y1 < dst_y || cov_y0 > dy1)
    {
        matrix_l8_fill_bg(dst, dst_w, dst_h, dst_stride, cfg->bg, cfg->bg_stride, cfg->bg_gray);
        return true;
    }

    int32_t ix0 = cov_x0 > dst_x ? cov_x0 : dst_x;
    int32_t iy0 = cov_y0 > dst_y ? cov_y0 : dst_y;
    int32_t ix1 = cov_x1 < dx1 ? cov_x1 : dx1;
    int32_t iy1 = cov_y1 < dy1 ? cov_y1 : dy1;
    int32_t bx0 = cov_x0 - 2;
    int32_t by0 = cov_y0 - 2;
    int32_t bx1 = cov_x1 + 2;
    int32_t by1 = cov_y1 + 2;

    int32_t span_x0 = bx0 < dst_x ? bx0 : dst_x;
    int32_t span_x1 = bx1 > dx1 ? bx1 : dx1;
    int32_t span_y0 = by0 < dst_y ? by0 : dst_y;
    int32_t span_y1 = by1 > dy1 ? by1 : dy1;
    if (span_x1 - span_x0 > 7600 || span_y1 - span_y0 > 7600)
        return false;

    /* Pre-fill any uncovered margins outside [ix0..ix1] x [iy0..iy1]. */
    const uint16_t rx0 = (uint16_t)(ix0 - dst_x);
    const uint16_t ry0 = (uint16_t)(iy0 - dst_y);
    const uint16_t rw  = (uint16_t)(ix1 - ix0 + 1);
    const uint16_t rh  = (uint16_t)(iy1 - iy0 + 1);
    if (ry0 > 0u)
        matrix_l8_fill_bg(dst, dst_w, ry0, dst_stride, cfg->bg, cfg->bg_stride, cfg->bg_gray);
    if ((uint16_t)(ry0 + rh) < dst_h)
    {
        uint16_t bot_y = (uint16_t)(ry0 + rh);
        matrix_l8_fill_bg(dst + (size_t)bot_y * dst_stride, dst_w, (uint16_t)(dst_h - bot_y),
                          dst_stride, cfg->bg ? (cfg->bg + (size_t)bot_y * cfg->bg_stride) : NULL,
                          cfg->bg_stride, cfg->bg_gray);
    }
    if (rx0 > 0u)
    {
        matrix_l8_fill_bg(dst + (size_t)ry0 * dst_stride, rx0, rh, dst_stride,
                          cfg->bg ? (cfg->bg + (size_t)ry0 * cfg->bg_stride) : NULL,
                          cfg->bg_stride, cfg->bg_gray);
    }
    if ((uint16_t)(rx0 + rw) < dst_w)
    {
        uint16_t r_off = (uint16_t)(rx0 + rw);
        matrix_l8_fill_bg(dst + (size_t)ry0 * dst_stride + r_off, (uint16_t)(dst_w - r_off), rh,
                          dst_stride, cfg->bg ? (cfg->bg + (size_t)ry0 * cfg->bg_stride + r_off) : NULL,
                          cfg->bg_stride, cfg->bg_gray);
    }

    /* SF32LB57X EPIC L2 has no L8 CLUT path; convert L8 -> RGB565 on the fly
     * if caller has not already pre-converted to RGB565. */
    uint8_t *tmp_rgb_raw = NULL;
    const void *src_ptr = cfg->src;
    uint16_t src_stride_px = cfg->src_stride;
    bool src_needs_clean = cfg->src_dcache_clean;
    if (!cfg->src_rgb565)
    {
        uint16_t tst = (uint16_t)RT_ALIGN(cfg->src_w, 16u);
        size_t tbytes = (size_t)tst * cfg->src_h * 2u;
        tmp_rgb_raw = epd_app_alloc(tbytes + 64u, EPD_APP_PSRAM);
        if (!tmp_rgb_raw) return false;
        uint16_t *tmp_rgb = (uint16_t *)RT_ALIGN((uintptr_t)tmp_rgb_raw, 32u);
        if (!epd_image_l8_to_rgb565((const uint8_t *)cfg->src, cfg->src_w, cfg->src_h,
                                    cfg->src_stride, tmp_rgb, cfg->src_w, cfg->src_h,
                                    tst, cfg->src_dcache_clean))
        {
            epd_app_free(tmp_rgb_raw);
            return false;
        }
        src_ptr = tmp_rgb;
        src_stride_px = tst;
        src_needs_clean = false;
    }

    struct rt_semaphore done;
    if (rt_sem_init(&done, "epicl2", 0, RT_IPC_FLAG_FIFO) != RT_EOK)
    {
        epd_app_free(tmp_rgb_raw);
        return false;
    }
    if (drv_gpu_take(50) != RT_EOK)
    {
        rt_sem_detach(&done);
        epd_app_free(tmp_rgb_raw);
        return false;
    }

    EPIC_HandleTypeDef *epic = drv_get_epic_handle();
    if (!epic || epic->State != HAL_EPIC_STATE_READY ||
        epic->Instance != epic->HwInstance || epic->IntXferCpltCallback != NULL)
    {
        drv_gpu_release();
        rt_sem_detach(&done);
        epd_app_free(tmp_rgb_raw);
        return false;
    }

    uint8_t *dst_roi = dst + (size_t)ry0 * dst_stride + rx0;
    const uint8_t *bg_roi = cfg->bg ? (cfg->bg + (size_t)ry0 * cfg->bg_stride + rx0) : NULL;
    const size_t dst_span = (size_t)(rh - 1u) * dst_stride + rw;
#ifdef PSRAM_CACHE_WB
    if (src_needs_clean)
        mpu_dcache_clean((void *)src_ptr, (size_t)cfg->src_h * src_stride_px * 2u);
    if (bg_roi)
        mpu_dcache_clean((void *)bg_roi, (size_t)(rh - 1u) * cfg->bg_stride + rw);
    /* Clean full dst before DMA so pre-filled margins and any neighbor bytes
     * sharing unaligned boundary cache lines are flushed to PSRAM before EPIC writes. */
    mpu_dcache_clean(dst, (size_t)(dst_h - 1u) * dst_stride + dst_w);
#endif
#ifdef BSP_USING_PM
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    rt_pm_hw_device_start();
#endif

    EPIC_LayerConfigTypeDef input_layers[2];
    EPIC_LayerConfigTypeDef output_layer;
    HAL_EPIC_LayerConfigInit(&input_layers[0]);
    HAL_EPIC_LayerConfigInit(&input_layers[1]);
    HAL_EPIC_LayerConfigInit(&output_layer);

    const uint8_t fg_idx = bg_roi ? 1u : 0u;
    const uint8_t layer_cnt = bg_roi ? 2u : 1u;

    if (bg_roi)
    {
        input_layers[0].color_mode = EPIC_INPUT_L8;
        input_layers[0].lookup_table = (uint8_t *)HAL_EPIC_GetLinearGrayCLUT();
        input_layers[0].lookup_table_size = EPIC_MAX_LOOKUP_TABLE_CNT;
        input_layers[0].height = rh;
        input_layers[0].total_width = cfg->bg_stride;
        input_layers[0].x_offset = 0;
        input_layers[0].y_offset = 0;
        input_layers[0].alpha = EPIC_LAYER_OPAQUE;
    }

    input_layers[fg_idx].data = (uint8_t *)src_ptr;
    input_layers[fg_idx].color_mode = EPIC_INPUT_RGB565;
    input_layers[fg_idx].lookup_table = NULL;
    input_layers[fg_idx].lookup_table_size = 0;
    input_layers[fg_idx].width = cfg->src_w;
    input_layers[fg_idx].height = cfg->src_h;
    input_layers[fg_idx].total_width = src_stride_px;
    input_layers[fg_idx].x_offset = 0;
    input_layers[fg_idx].y_offset = 0;
    input_layers[fg_idx].alpha = cfg->alpha;
    input_layers[fg_idx].color_matrix = (float *)cfg->color_matrix;

    output_layer.color_mode = EPIC_OUTPUT_GRAY8;
    output_layer.height = rh;
    output_layer.total_width = dst_stride;
    output_layer.x_offset = 0;
    output_layer.y_offset = 0;
    if (!bg_roi)
    {
        output_layer.color_en = true;
        output_layer.color_r = cfg->bg_gray;
        output_layer.color_g = cfg->bg_gray;
        output_layer.color_b = cfg->bg_gray;
    }

    EPIC_CpltCallback prev_cb = epic->XferCpltCallback;
    void *prev_user = epic->user_data;

    rt_tick_t start = rt_tick_get();
    const unsigned strip_max = 448u;
    bool ok = true;
    for (unsigned strip_x = 0; strip_x < rw; strip_x += strip_max)
    {
        unsigned strip_w = rw - strip_x;
        if (strip_w > strip_max) strip_w = strip_max;

        int32_t sx0 = ix0 + (int32_t)strip_x;
        sifli_matrix_3x3_t t_shift;
        sifli_matrix_3x3_t mat_strip;
        sifli_identity_3x3(&t_shift);
        sifli_mat_translate_3x3(-(float)sx0, -(float)iy0, &t_shift);
        sifli_mat_multiply_3x3(&t_shift, &mat_local, &mat_strip);

        if (bg_roi)
        {
            input_layers[0].data = (uint8_t *)(bg_roi + strip_x);
            input_layers[0].width = (uint16_t)strip_w;
        }
        input_layers[fg_idx].transform_cfg.trans_matrix = &mat_strip;
        output_layer.data = dst_roi + strip_x;
        output_layer.width = (uint16_t)strip_w;

        bool strip_ok = false;
        epic->XferCpltCallback = epic_gray_complete;
        epic->user_data = &done;
        epic->ErrorCode = 0;
        if (HAL_EPIC_BlendStartEx_IT(epic, input_layers, layer_cnt, &output_layer) == HAL_OK)
        {
            while (epic->State != HAL_EPIC_STATE_ERROR &&
                   rt_tick_get() - start < rt_tick_from_millisecond(500))
            {
                if (rt_sem_take(&done, rt_tick_from_millisecond(20)) == RT_EOK)
                {
                    strip_ok = (epic->State == HAL_EPIC_STATE_READY && epic->ErrorCode == 0);
                    break;
                }
            }
            if (!strip_ok && rt_sem_take(&done, 0) == RT_EOK)
                strip_ok = (epic->State == HAL_EPIC_STATE_READY && epic->ErrorCode == 0);
        }
        if (!strip_ok)
        {
            ok = false;
            break;
        }
    }

    rt_base_t level = rt_hw_interrupt_disable();
    if (!ok) epic_gray_abort(epic);
    epic->XferCpltCallback = prev_cb;
    epic->user_data = prev_user;
    rt_hw_interrupt_enable(level);

#ifdef BSP_USING_PM
    rt_pm_hw_device_stop();
    rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
    drv_gpu_release();
    rt_sem_detach(&done);
    epd_app_free(tmp_rgb_raw);

#ifdef PSRAM_CACHE_WB
    if (ok) mpu_dcache_invalidate(dst_roi, dst_span);
#endif
    return ok;
#else
    (void)cfg; (void)dst; (void)dst_x; (void)dst_y;
    (void)dst_w; (void)dst_h; (void)dst_stride;
    return false;
#endif
}
RTM_EXPORT(epd_image_epic_matrix_l8);
