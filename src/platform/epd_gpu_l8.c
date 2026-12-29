/* SPDX-License-Identifier: Apache-2.0 */
#include "epd_gpu_l8.h"
#include <rtthread.h>
#include <rthw.h>
#include <rtm.h>
#include <string.h>

#if defined(DRV_EPIC_NEW_API) && defined(BSP_USING_EPIC)
#include "drv_epic.h"

#define EPD_GPU_L8_SLOTS     2u
#define EPD_GPU_L8_OPA_MIN   2u
#define EPD_GPU_L8_STAMP_MAX 768u

struct epd_gpu_l8_batch
{
    bool                   used;
    bool                   submitted;
    bool                   completed;
    uint16_t               w;
    uint16_t               h;
    uint16_t               stamp_used;
    drv_epic_render_buf    rbuf;
    drv_epic_render_list_t rl;
    struct rt_semaphore    done_sem;
};

static struct epd_gpu_l8_batch g_slots[EPD_GPU_L8_SLOTS];
static bool g_slots_inited;

static void gpu_l8_ensure_init(void)
{
    if (g_slots_inited) return;
    for (unsigned i = 0; i < EPD_GPU_L8_SLOTS; ++i)
    {
        memset(&g_slots[i], 0, sizeof(g_slots[i]));
        rt_sem_init(&g_slots[i].done_sem, i == 0 ? "gpu_l8_0" : "gpu_l8_1", 0, RT_IPC_FLAG_FIFO);
    }
    g_slots_inited = true;
}

static bool gpu_l8_valid_open(epd_gpu_l8_batch_t b)
{
    return b && b->used && !b->submitted && b->rl != NULL;
}

static void gpu_l8_done_cb(drv_epic_render_list_t rl, EPIC_LayerConfigTypeDef *p_dst,
                           void *usr_data, uint32_t last)
{
    (void)rl; (void)p_dst;
    struct epd_gpu_l8_batch *slot = (struct epd_gpu_l8_batch *)usr_data;
    if (slot && last)
    {
        slot->completed = true;
        rt_sem_release(&slot->done_sem);
    }
}

epd_gpu_l8_batch_t epd_app_gpu_l8_begin(uint8_t *dst_l8, uint16_t w, uint16_t h, uint16_t stride)
{
    if (!dst_l8 || w == 0u || h == 0u || stride != w) return NULL;
    gpu_l8_ensure_init();

    struct epd_gpu_l8_batch *slot = NULL;
    rt_base_t level = rt_hw_interrupt_disable();
    for (unsigned i = 0; i < EPD_GPU_L8_SLOTS; ++i)
    {
        if (!g_slots[i].used)
        {
            g_slots[i].used = true;
            slot = &g_slots[i];
            break;
        }
    }
    rt_hw_interrupt_enable(level);
    if (!slot) return NULL;

    slot->submitted = false;
    slot->completed = false;
    slot->w = w;
    slot->h = h;
    slot->stamp_used = 0u;
    while (rt_sem_trytake(&slot->done_sem) == RT_EOK) {}

    slot->rbuf.cf = EPIC_OUTPUT_GRAY8;
    slot->rbuf.data = dst_l8;
    slot->rbuf.area.x0 = 0;
    slot->rbuf.area.y0 = 0;
    slot->rbuf.area.x1 = (int16_t)(w - 1u);
    slot->rbuf.area.y1 = (int16_t)(h - 1u);

    slot->rl = drv_epic_alloc_render_list(&slot->rbuf, NULL);
    if (!slot->rl)
    {
        slot->used = false;
        return NULL;
    }
    return slot;
}

bool epd_app_gpu_l8_fill(epd_gpu_l8_batch_t b, uint8_t gray)
{
    if (!gpu_l8_valid_open(b)) return false;
    drv_epic_operation *op = drv_epic_alloc_op(&b->rbuf);
    if (!op) return false;
    op->op = DRV_EPIC_DRAW_FILL;
    op->clip_area = b->rbuf.area;
    op->desc.fill.type = DRV_EPIC_FILL_SOLID;
    op->desc.fill.r = gray;
    op->desc.fill.g = gray;
    op->desc.fill.b = gray;
    op->desc.fill.opa = 255u;
    return drv_epic_commit_op(op) == RT_EOK;
}

bool epd_app_gpu_l8_stamps(epd_gpu_l8_batch_t b, uint8_t gray, uint8_t opa,
                           const epd_gpu_l8_stamp_t *stamps, uint16_t count)
{
    if (!gpu_l8_valid_open(b) || !stamps) return false;
    if (count == 0u || opa <= EPD_GPU_L8_OPA_MIN) return true;

    const int16_t cw = (int16_t)b->w;
    const int16_t ch = (int16_t)b->h;
    drv_epic_operation *op = NULL;

    for (uint16_t i = 0; i < count; ++i)
    {
        const epd_gpu_l8_stamp_t *s = &stamps[i];
        if (!s->alpha_a8 || s->w == 0u || s->h == 0u) continue;
        int32_t x1 = (int32_t)s->x + (int32_t)s->w - 1;
        int32_t y1 = (int32_t)s->y + (int32_t)s->h - 1;
        if (x1 < 0 || y1 < 0 || s->x >= cw || s->y >= ch) continue;
        if (b->stamp_used >= EPD_GPU_L8_STAMP_MAX) break;

        if (!op)
        {
            op = drv_epic_alloc_op(&b->rbuf);
            if (!op) return false;
            op->op = DRV_EPIC_DRAW_LETTERS;
            op->clip_area = b->rbuf.area;
            op->desc.label.color_mode = EPIC_INPUT_A8;
            op->desc.label.r = gray;
            op->desc.label.g = gray;
            op->desc.label.b = gray;
            op->desc.label.opa = opa;
            op->desc.label.letter_num = 0u;
            op->desc.label.p_letters = NULL;
        }
        drv_epic_letter_type_t *ltr = drv_epic_op_alloc_letter(op);
        if (!ltr) break;
        ltr->data = s->alpha_a8;
        ltr->area.x0 = s->x;
        ltr->area.y0 = s->y;
        ltr->area.x1 = (int16_t)x1;
        ltr->area.y1 = (int16_t)y1;
        b->stamp_used++;
    }

    if (!op) return true;
    return drv_epic_commit_op(op) == RT_EOK;
}

bool epd_app_gpu_l8_lines(epd_gpu_l8_batch_t b, const epd_gpu_l8_line_t *lines, uint16_t count)
{
    if (!gpu_l8_valid_open(b) || !lines) return false;
    const int32_t max_x = (int32_t)b->w - 1;
    const int32_t max_y = (int32_t)b->h - 1;

    for (uint16_t i = 0; i < count; ++i)
    {
        const epd_gpu_l8_line_t *ln = &lines[i];
        if (ln->width == 0u || ln->opa <= EPD_GPU_L8_OPA_MIN) continue;
        if (ln->x0 == ln->x1 && ln->y0 == ln->y1) continue;

        int32_t pad = (int32_t)(ln->width / 2u) + 2;
        int32_t bx0 = (ln->x0 < ln->x1 ? ln->x0 : ln->x1) - pad;
        int32_t by0 = (ln->y0 < ln->y1 ? ln->y0 : ln->y1) - pad;
        int32_t bx1 = (ln->x0 > ln->x1 ? ln->x0 : ln->x1) + pad;
        int32_t by1 = (ln->y0 > ln->y1 ? ln->y0 : ln->y1) + pad;
        if (bx0 < 0) bx0 = 0;
        if (by0 < 0) by0 = 0;
        if (bx1 > max_x) bx1 = max_x;
        if (by1 > max_y) by1 = max_y;
        if (bx0 > bx1 || by0 > by1) continue;

        drv_epic_operation *op = drv_epic_alloc_op(&b->rbuf);
        if (!op) return false;
        op->op = DRV_EPIC_DRAW_LINE;
        op->clip_area.x0 = (int16_t)bx0;
        op->clip_area.y0 = (int16_t)by0;
        op->clip_area.x1 = (int16_t)bx1;
        op->clip_area.y1 = (int16_t)by1;
        op->desc.line.p1.x = ln->x0;
        op->desc.line.p1.y = ln->y0;
        op->desc.line.p2.x = ln->x1;
        op->desc.line.p2.y = ln->y1;
        op->desc.line.width = ln->width;
        op->desc.line.dash_width = 0;
        op->desc.line.dash_gap = 0;
        op->desc.line.round_start = ln->round_caps ? 1u : 0u;
        op->desc.line.round_end = ln->round_caps ? 1u : 0u;
        op->desc.line.raw_end = 0u;
        op->desc.line.argb8888 = ((uint32_t)ln->opa << 24) |
                                 ((uint32_t)ln->gray << 16) |
                                 ((uint32_t)ln->gray << 8) |
                                 (uint32_t)ln->gray;
        if (drv_epic_commit_op(op) != RT_EOK) return false;
    }
    return true;
}

bool epd_app_gpu_l8_arcs(epd_gpu_l8_batch_t b, const epd_gpu_l8_arc_t *arcs, uint16_t count)
{
    if (!gpu_l8_valid_open(b) || !arcs) return false;
    const int32_t max_x = (int32_t)b->w - 1;
    const int32_t max_y = (int32_t)b->h - 1;

    for (uint16_t i = 0; i < count; ++i)
    {
        const epd_gpu_l8_arc_t *a = &arcs[i];
        if (a->radius == 0u || a->width == 0u || a->opa <= EPD_GPU_L8_OPA_MIN) continue;
        if (a->start_deg == a->end_deg) continue;
        uint16_t w = a->width > a->radius ? a->radius : a->width;

        int32_t bx0 = (int32_t)a->cx - (int32_t)a->radius - 2;
        int32_t by0 = (int32_t)a->cy - (int32_t)a->radius - 2;
        int32_t bx1 = (int32_t)a->cx + (int32_t)a->radius + 2;
        int32_t by1 = (int32_t)a->cy + (int32_t)a->radius + 2;
        if (bx0 < 0) bx0 = 0;
        if (by0 < 0) by0 = 0;
        if (bx1 > max_x) bx1 = max_x;
        if (by1 > max_y) by1 = max_y;
        if (bx0 > bx1 || by0 > by1) continue;

        drv_epic_operation *op = drv_epic_alloc_op(&b->rbuf);
        if (!op) return false;
        op->op = DRV_EPIC_DRAW_ARC;
        op->clip_area.x0 = (int16_t)bx0;
        op->clip_area.y0 = (int16_t)by0;
        op->clip_area.x1 = (int16_t)bx1;
        op->clip_area.y1 = (int16_t)by1;
        op->desc.arc.center_x = a->cx;
        op->desc.arc.center_y = a->cy;
        op->desc.arc.start_angle = a->start_deg;
        op->desc.arc.end_angle = a->end_deg;
        op->desc.arc.width = w;
        op->desc.arc.radius = a->radius;
        op->desc.arc.round_start = a->round_caps ? 1u : 0u;
        op->desc.arc.round_end = a->round_caps ? 1u : 0u;
        op->desc.arc.image = NULL;
        op->desc.arc.argb8888 = ((uint32_t)a->opa << 24) |
                                ((uint32_t)a->gray << 16) |
                                ((uint32_t)a->gray << 8) |
                                (uint32_t)a->gray;
        if (drv_epic_commit_op(op) != RT_EOK) return false;
    }
    return true;
}

bool epd_app_gpu_l8_rects(epd_gpu_l8_batch_t b, const epd_gpu_l8_rect_t *rects, uint16_t count)
{
    if (!gpu_l8_valid_open(b) || !rects) return false;
    const int32_t max_x = (int32_t)b->w - 1;
    const int32_t max_y = (int32_t)b->h - 1;

    for (uint16_t i = 0; i < count; ++i)
    {
        const epd_gpu_l8_rect_t *r = &rects[i];
        if (r->w == 0u || r->h == 0u || r->opa <= EPD_GPU_L8_OPA_MIN) continue;

        int32_t x1 = (int32_t)r->x + (int32_t)r->w - 1;
        int32_t y1 = (int32_t)r->y + (int32_t)r->h - 1;
        int32_t cx0 = r->x < 0 ? 0 : r->x;
        int32_t cy0 = r->y < 0 ? 0 : r->y;
        int32_t cx1 = x1 > max_x ? max_x : x1;
        int32_t cy1 = y1 > max_y ? max_y : y1;
        if (cx0 > cx1 || cy0 > cy1) continue;

        drv_epic_operation *op = drv_epic_alloc_op(&b->rbuf);
        if (!op) return false;
        op->clip_area.x0 = (int16_t)cx0;
        op->clip_area.y0 = (int16_t)cy0;
        op->clip_area.x1 = (int16_t)cx1;
        op->clip_area.y1 = (int16_t)cy1;

        if (r->radius == 0u && r->opa >= 254u)
        {
            op->op = DRV_EPIC_DRAW_FILL;
            op->desc.fill.type = DRV_EPIC_FILL_SOLID;
            op->desc.fill.r = r->gray;
            op->desc.fill.g = r->gray;
            op->desc.fill.b = r->gray;
            op->desc.fill.opa = 255u;
        }
        else
        {
            op->op = DRV_EPIC_DRAW_RECT;
            op->desc.rectangle.area.x0 = r->x;
            op->desc.rectangle.area.y0 = r->y;
            op->desc.rectangle.area.x1 = (int16_t)x1;
            op->desc.rectangle.area.y1 = (int16_t)y1;
            op->desc.rectangle.radius = r->radius;
            op->desc.rectangle.top_fillet = r->radius ? 1u : 0u;
            op->desc.rectangle.bot_fillet = r->radius ? 1u : 0u;
            op->desc.rectangle.grad_color_en = 0u;
            op->desc.rectangle.grad_area_en = 0u;
            op->desc.rectangle.argb8888 = ((uint32_t)r->opa << 24) |
                                          ((uint32_t)r->gray << 16) |
                                          ((uint32_t)r->gray << 8) |
                                          (uint32_t)r->gray;
        }
        if (drv_epic_commit_op(op) != RT_EOK) return false;
    }
    return true;
}

bool epd_app_gpu_l8_submit_async(epd_gpu_l8_batch_t b)
{
    if (!gpu_l8_valid_open(b)) return false;

    EPIC_MsgTypeDef msg;
    memset(&msg, 0, sizeof(msg));
    msg.id = EPIC_MSG_RENDER_TO_BUF;
    msg.render_list = b->rl;
    msg.content.r2b.dst_area = b->rbuf.area;
    msg.content.r2b.done_cb = gpu_l8_done_cb;
    msg.content.r2b.usr_data = b;

    b->submitted = true;
    b->completed = false;
    if (drv_epic_render_msg_commit(&msg) != RT_EOK)
    {
        b->submitted = false;
        return false;
    }
    return true;
}

bool epd_app_gpu_l8_wait(epd_gpu_l8_batch_t b, uint32_t timeout_ms)
{
    if (!b || !b->used || !b->submitted) return false;
    rt_tick_t ticks = timeout_ms ? rt_tick_from_millisecond(timeout_ms)
                                 : rt_tick_from_millisecond(DRV_EPIC_TIMEOUT_MS);
    rt_err_t err = rt_sem_take(&b->done_sem, ticks);
    if (err != RT_EOK) return false;

    b->rl = NULL;
    b->submitted = false;
    b->used = false;
    return true;
}

void epd_app_gpu_l8_discard(epd_gpu_l8_batch_t b)
{
    if (!b || !b->used) return;
    if (b->submitted)
    {
        (void)epd_app_gpu_l8_wait(b, DRV_EPIC_TIMEOUT_MS);
        return;
    }
    if (b->rl)
    {
        drv_epic_discard_render_list(b->rl);
        b->rl = NULL;
    }
    b->used = false;
}
#else
epd_gpu_l8_batch_t epd_app_gpu_l8_begin(uint8_t *dst_l8, uint16_t w, uint16_t h, uint16_t stride)
{ (void)dst_l8; (void)w; (void)h; (void)stride; return NULL; }
bool epd_app_gpu_l8_fill(epd_gpu_l8_batch_t b, uint8_t gray) { (void)b; (void)gray; return false; }
bool epd_app_gpu_l8_stamps(epd_gpu_l8_batch_t b, uint8_t gray, uint8_t opa,
                           const epd_gpu_l8_stamp_t *stamps, uint16_t count)
{ (void)b; (void)gray; (void)opa; (void)stamps; (void)count; return false; }
bool epd_app_gpu_l8_lines(epd_gpu_l8_batch_t b, const epd_gpu_l8_line_t *lines, uint16_t count)
{ (void)b; (void)lines; (void)count; return false; }
bool epd_app_gpu_l8_arcs(epd_gpu_l8_batch_t b, const epd_gpu_l8_arc_t *arcs, uint16_t count)
{ (void)b; (void)arcs; (void)count; return false; }
bool epd_app_gpu_l8_rects(epd_gpu_l8_batch_t b, const epd_gpu_l8_rect_t *rects, uint16_t count)
{ (void)b; (void)rects; (void)count; return false; }
bool epd_app_gpu_l8_submit_async(epd_gpu_l8_batch_t b) { (void)b; return false; }
bool epd_app_gpu_l8_wait(epd_gpu_l8_batch_t b, uint32_t timeout_ms) { (void)b; (void)timeout_ms; return false; }
void epd_app_gpu_l8_discard(epd_gpu_l8_batch_t b) { (void)b; }
#endif

RTM_EXPORT(epd_app_gpu_l8_begin);
RTM_EXPORT(epd_app_gpu_l8_fill);
RTM_EXPORT(epd_app_gpu_l8_stamps);
RTM_EXPORT(epd_app_gpu_l8_lines);
RTM_EXPORT(epd_app_gpu_l8_arcs);
RTM_EXPORT(epd_app_gpu_l8_rects);
RTM_EXPORT(epd_app_gpu_l8_submit_async);
RTM_EXPORT(epd_app_gpu_l8_wait);
RTM_EXPORT(epd_app_gpu_l8_discard);
