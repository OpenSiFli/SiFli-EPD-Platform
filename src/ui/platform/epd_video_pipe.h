/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_VIDEO_PIPE_H
#define EPD_VIDEO_PIPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

/* Zero-copy hardware video / MJPEG / Y-plane direct-to-85.4 Hz-pipe engine.
 * Public ABI wrappers are declared in platform/epd_app.h and exported via RTM_EXPORT. */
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

#endif /* EPD_VIDEO_PIPE_H */
