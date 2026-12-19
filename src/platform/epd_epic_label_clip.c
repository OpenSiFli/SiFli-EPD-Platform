/*
 * SPDX-FileCopyrightText: 2026 SiFli Technologies(Nanjing) Co., Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <rtthread.h>
#if defined(LVGL_V9) && defined(DRV_EPIC_NEW_API)
#include <lvgl.h>
#if LV_USE_DRAW_EPIC
#include "drv_epic.h"
#include "lv_draw_epic.h"
#include "src/draw/lv_draw_private.h"
#include "src/draw/lv_draw_label.h"
#include "src/misc/lv_area_private.h"

/* SDK's sifli_renderlist/lv_draw_epic_label.c builds g_label_ctx.clip_area from
 * coords alone instead of intersecting with draw_task->clip_area (unlike
 * lv_draw_epic_letter and every other EPIC draw handler). In DIRECT render mode
 * that allows glyphs straddling a scrollable viewport edge to bleed outside the
 * container and leave stale pixels behind during scrolling. Fix the clip area
 * via linker --wrap without modifying SiFli-SDK. */
extern void lv_epic_get_coord_offset(const lv_draw_task_t *draw_task,
                                     int32_t *offset_x, int32_t *offset_y,
                                     bool *is_sub_layer);
extern void lv_epic_area_to_render_coords(const lv_area_t *src_area,
                                          int32_t offset_x, int32_t offset_y,
                                          lv_area_t *dst_area);
extern bool lv_epic_clip_area_by_render_buf(lv_area_t *area,
                                            const drv_epic_render_buf *render_buf);
extern void __real_lv_draw_epic_label(lv_draw_task_t *draw_task,
                                      const lv_draw_label_dsc_t *dsc,
                                      const lv_area_t *coords);
extern rt_err_t __real_drv_epic_commit_op(drv_epic_operation *op);

static bool epic_label_clip_active;
static lv_area_t epic_label_clip_local;

void __wrap_lv_draw_epic_label(lv_draw_task_t *draw_task,
                               const lv_draw_label_dsc_t *dsc,
                               const lv_area_t *coords)
{
    if (!draw_task || !dsc || !coords || dsc->opa <= LV_OPA_MIN)
        return;

    lv_area_t clip;
    if (!lv_area_intersect(&clip, &draw_task->clip_area, coords))
        return;
    if (draw_task->target_layer &&
        !lv_area_intersect(&clip, &clip, &draw_task->target_layer->buf_area))
        return;

    drv_epic_render_buf *render_buf = render_list_get_current_buf();
    if (!render_buf)
        return;

    int32_t offset_x = 0, offset_y = 0;
    lv_epic_get_coord_offset(draw_task, &offset_x, &offset_y, NULL);

    lv_area_t clip_local;
    lv_epic_area_to_render_coords(&clip, offset_x, offset_y, &clip_local);
    if (!lv_epic_clip_area_by_render_buf(&clip_local, render_buf))
        return;

    lv_area_t prev_clip = epic_label_clip_local;
    bool prev_active = epic_label_clip_active;
    epic_label_clip_local = clip_local;
    epic_label_clip_active = true;

    __real_lv_draw_epic_label(draw_task, dsc, coords);

    epic_label_clip_active = prev_active;
    epic_label_clip_local = prev_clip;
}

rt_err_t __wrap_drv_epic_commit_op(drv_epic_operation *op)
{
    if (epic_label_clip_active && op && op->op == DRV_EPIC_DRAW_LETTERS)
    {
        if (op->clip_area.x0 < epic_label_clip_local.x1)
            op->clip_area.x0 = (int16_t)epic_label_clip_local.x1;
        if (op->clip_area.y0 < epic_label_clip_local.y1)
            op->clip_area.y0 = (int16_t)epic_label_clip_local.y1;
        if (op->clip_area.x1 > epic_label_clip_local.x2)
            op->clip_area.x1 = (int16_t)epic_label_clip_local.x2;
        if (op->clip_area.y1 > epic_label_clip_local.y2)
            op->clip_area.y1 = (int16_t)epic_label_clip_local.y2;
    }
    return __real_drv_epic_commit_op(op);
}
#endif
#endif
