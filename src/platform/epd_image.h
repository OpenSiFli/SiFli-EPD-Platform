#ifndef EPD_IMAGE_H
#define EPD_IMAGE_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct
{
    unsigned width, height, stride;
    size_t work_size, y_size, u_size, v_size, buffer_size;
} epd_jpeg_layout_t;

/* Query the current HAL's AHB working/output sizes before allocating RAM1.
 * Planes start at buffer + work_size, followed by y_size and u_size bytes.
 * Only width x height pixels are valid; each Y row has stride bytes. */
bool epd_image_jpeg_layout(unsigned width, unsigned height, epd_jpeg_layout_t *layout);

/* Worker-thread, synchronous baseline YCbCr 4:2:0 decode under the shared GPU
 * lock. Input must be 32-byte aligned and padded; buffer must be 64-byte aligned
 * with layout->buffer_size bytes. Use an unmodified layout from the query above.
 * Returns false immediately if the GPU lock is busy. All hardware access has
 * stopped on return, including failure/cancellation. */
bool epd_image_jpeg_decode(const uint8_t *input, size_t length,
                           const epd_jpeg_layout_t *layout, void *buffer,
                           bool (*cancel)(void *context), void *context);

/* Hardware EPIC grayscale crop + scale + optional Floyd-Steinberg 4bpp dither.
 * src points to the top-left of the L8 source buffer (row stride = src_stride).
 * dst must be 32-byte aligned with dst_capacity >= RT_ALIGN(dst_h * dst_stride_bytes, 32).
 * When out_gray4 is true, dst_w must be even and dst_stride_bytes * 2 >= dst_w;
 * outputs packed 4bpp gray (even pixel in high nibble [7:4], odd pixel in low nibble [3:0]).
 * When out_gray4 is false, outputs L8 (8bpp) grayscale. */
bool epd_image_epic_gray_transform(const uint8_t *src, unsigned src_stride,
                                   unsigned crop_x, unsigned crop_y,
                                   unsigned crop_w, unsigned crop_h,
                                   uint8_t *dst, unsigned dst_w, unsigned dst_h,
                                   unsigned dst_stride_bytes, size_t dst_capacity,
                                   bool out_gray4, bool fsd_dither,
                                   bool (*cancel)(void *context), void *context);

/* Hardware EZIP LZ4 decompression (SF32LB57X 2KB sliding window).
 * input must be 4-byte aligned, pointing to [uint32_t lz4_len][raw LZ4 block]
 * with input_size == 4 + lz4_len (> 8 bytes).
 * output must be 32-byte aligned with output_capacity >= RT_ALIGN(output_size, 32). */
bool epd_image_ezip_lz4_decompress(const uint8_t *input, size_t input_size,
                                   uint8_t *output, size_t output_size,
                                   size_t output_capacity);

/* Hardware EPIC L0/VL L8 -> RGB565 conversion (with optional scale).
 * Required when feeding grayscale images into SF32LB57X EPIC L2 matrix engine
 * (L2 hardware does not have an L8 CLUT path; RGB565 preserves 64 gray levels
 * with zero alpha overhead). dst_stride_px is in pixels (>= dst_w). */
bool epd_image_l8_to_rgb565(const uint8_t *src, uint16_t src_w, uint16_t src_h,
                            uint16_t src_stride,
                            uint16_t *dst, uint16_t dst_w, uint16_t dst_h,
                            uint16_t dst_stride_px, bool src_dcache_clean);

/* Hardware EPIC L2 3x3 affine/homography matrix transform into an L8 output
 * rectangle [dst_x..dst_x+dst_w-1] x [dst_y..dst_y+dst_h-1].
 * Automatically stripes wide outputs into <= 448 px columns (SF32LB57X 512-px
 * line-buffer safety). Set src_rgb565=true when cfg->src is already RGB565
 * (zero per-frame conversion); when false, converts L8 -> RGB565 automatically.
 * color_matrix uses SF32LB57X hardware row order [R, G, B, A] (4x5 floats). */
typedef struct
{
    const void *src;           /* L8 bytes (src_rgb565=false) or RGB565 pixels (src_rgb565=true) */
    uint16_t src_w, src_h;
    uint16_t src_stride;       /* Row stride in pixels */
    int16_t src_x, src_y;
    const float *matrix_3x3;   /* Row-major 3x3 forward transform: src canvas -> dst canvas */
    const uint8_t *bg;         /* Optional L8 background covering dst rect (NULL -> solid bg_gray) */
    uint16_t bg_stride;
    uint8_t bg_gray;
    uint8_t alpha;             /* 0..255 (255 = opaque) */
    const float *color_matrix; /* Optional 4x5 CM_ENG [R,G,B,A] color matrix (20 floats) or NULL */
    bool src_dcache_clean;
    bool src_rgb565;
} epd_epic_matrix_l8_t;

bool epd_image_epic_matrix_l8(const epd_epic_matrix_l8_t *cfg,
                              uint8_t *dst, int16_t dst_x, int16_t dst_y,
                              uint16_t dst_w, uint16_t dst_h, uint16_t dst_stride);
#endif
