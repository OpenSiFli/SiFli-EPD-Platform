/* SPDX-License-Identifier: Apache-2.0 */
#include "reader_vscroll.h"
#include <string.h>

#define VSCROLL_HYST_PX        64
#define VSCROLL_MIN_PAGE_H     240
#define VSCROLL_FULL_PIC_GAP   12
#define VSCROLL_SEAM_PAD_FULL  28
#define VSCROLL_SEAM_PAD_SHORT 64
#define VSCROLL_SHORT_TAIL_PX  140
#define VSCROLL_INIT_PAD_PX    16
#define VSCROLL_PAD_PX         64
#define VSCROLL_MARGIN_PX      48

/* 8x8 Bayer ordered dithering thresholds (0..252) for full-picture/PDF/comic pages. */
static const uint8_t s_bayer8x8[8][8] = {
    {   0, 128,  32, 160,   8, 136,  40, 168 },
    { 192,  64, 224,  96, 200,  72, 232, 104 },
    {  48, 176,  16, 144,  56, 184,  24, 152 },
    { 240, 112, 208,  80, 248, 120, 216,  88 },
    {  12, 140,  44, 172,   4, 132,  36, 164 },
    { 204,  76, 236, 108, 196,  68, 228, 100 },
    {  60, 188,  28, 156,  52, 180,  20, 148 },
    { 252, 124, 220,  92, 244, 116, 212,  84 },
};

static inline int32_t vs_min(int32_t a, int32_t b) { return a < b ? a : b; }
static inline int32_t vs_max(int32_t a, int32_t b) { return a > b ? a : b; }
static inline int32_t vs_abs(int32_t a) { return a < 0 ? -a : a; }

static bool row_has_ink(const uint8_t *row, int32_t width, bool negative)
{
    int32_t x = 0;
    if (!negative)
    {
        for (; x + 8 <= width; x += 8)
        {
            uint64_t p8;
            memcpy(&p8, row + x, 8u);
            if (((~p8) & 0x8080808080808080ull) != 0ull) return true;
        }
        for (; x < width; ++x)
            if ((row[x] & 0x80u) == 0u) return true;
    }
    else
    {
        for (; x + 8 <= width; x += 8)
        {
            uint64_t p8;
            memcpy(&p8, row + x, 8u);
            if ((p8 & 0x8080808080808080ull) != 0ull) return true;
        }
        for (; x < width; ++x)
            if ((row[x] & 0x80u) != 0u) return true;
    }
    return false;
}

int32_t reader_vscroll_measure_height(const reader_vscroll_page_t *page,
                                      int32_t viewport_h,
                                      bool is_initial_cur)
{
    if (!page || page->height <= 0)
        return viewport_h > 0 ? viewport_h : 1;
    if (page->full_picture)
        return is_initial_cur ? page->height : (page->height + VSCROLL_FULL_PIC_GAP);
    if (is_initial_cur || !page->pixels || page->width <= 0 || page->stride < page->width)
        return page->height;

    int32_t ink_bot = -1;
    for (int32_t y = page->height - 1; y >= 0; --y)
    {
        const uint8_t *srow = page->pixels + (size_t)y * (size_t)page->stride;
        if (row_has_ink(srow, page->width, page->negative))
        {
            ink_bot = y;
            break;
        }
    }
    if (ink_bot < 0)
    {
        int32_t blank_h = viewport_h > 0 ? (viewport_h / 3) : VSCROLL_MIN_PAGE_H;
        if (blank_h < VSCROLL_MIN_PAGE_H) blank_h = VSCROLL_MIN_PAGE_H;
        return vs_min(page->height, blank_h);
    }

    int32_t tail = page->height - 1 - ink_bot;
    int32_t pad = tail > VSCROLL_SHORT_TAIL_PX ? VSCROLL_SEAM_PAD_SHORT : VSCROLL_SEAM_PAD_FULL;
    int32_t h = ink_bot + 1 + pad;
    if (h < VSCROLL_MIN_PAGE_H) h = VSCROLL_MIN_PAGE_H;
    if (h > page->height) h = page->height;
    return h;
}

/* Hacker's Delight 5-stage 32x32 bit-matrix transpose:
 * Input a[ly] bit lx -> Output a[lx] bit ly (~1 us per 1024 pixels in L1). */
static inline void vs_transpose_32x32(uint32_t a[32])
{
    uint32_t t;
    for (uint32_t i = 0u; i < 16u; ++i)
    {
        t = (a[i] ^ (a[i + 16u] << 16)) & 0xffff0000u;
        a[i] ^= t;
        a[i + 16u] ^= (t >> 16);
    }
    for (uint32_t j = 0u; j < 32u; j += 16u)
    {
        for (uint32_t i = j; i < j + 8u; ++i)
        {
            t = (a[i] ^ (a[i + 8u] << 8)) & 0xff00ff00u;
            a[i] ^= t;
            a[i + 8u] ^= (t >> 8);
        }
    }
    for (uint32_t j = 0u; j < 32u; j += 8u)
    {
        for (uint32_t i = j; i < j + 4u; ++i)
        {
            t = (a[i] ^ (a[i + 4u] << 4)) & 0xf0f0f0f0u;
            a[i] ^= t;
            a[i + 4u] ^= (t >> 4);
        }
    }
    for (uint32_t j = 0u; j < 32u; j += 4u)
    {
        for (uint32_t i = j; i < j + 2u; ++i)
        {
            t = (a[i] ^ (a[i + 2u] << 2)) & 0xccccccccu;
            a[i] ^= t;
            a[i + 2u] ^= (t >> 2);
        }
    }
    for (uint32_t i = 0u; i < 32u; i += 2u)
    {
        t = (a[i] ^ (a[i + 1u] << 1)) & 0xaaaaaaaau;
        a[i] ^= t;
        a[i + 1u] ^= (t >> 1);
    }
}

void reader_vscroll_pack_band(uint64_t *ring_bits,
                              uint32_t *col32_scratch,
                              uint16_t vw,
                              uint16_t ring_words,
                              bool negative,
                              const reader_vscroll_page_t *page,
                              int32_t page_y0,
                              int32_t page_y1,
                              int32_t wy_from,
                              int32_t wy_to)
{
    (void)col32_scratch;
    if (!ring_bits || vw == 0u || ring_words == 0u ||
        (ring_words & (ring_words - 1u)) != 0u || wy_from >= wy_to)
        return;

    const uint32_t word_mask = (uint32_t)ring_words - 1u;
    const uint32_t paper32 = negative ? 0u : 0xFFFFFFFFu;
    const uint64_t paper64 = negative ? 0ull : ~0ull;
    const bool has_src = page && page->pixels && page->width > 0 &&
                         page->height > 0 && page->stride >= page->width;
    int32_t src_x_lo = 0, src_x_hi = 0;
    int32_t src_y_lo = 0, src_y_hi = 0;
    if (has_src)
    {
        src_x_lo = vs_max(0, page->off_x);
        src_x_hi = vs_min((int32_t)vw, page->off_x + page->width);
        src_y_lo = page_y0;
        src_y_hi = vs_min(page_y1, page_y0 + page->height);
    }

    /* Outer loop over 32-column strips keeps 32 x 32 x 8 B = 8 KB of ring_bits
     * 100% L1 D-cache resident (eliminating strided PSRAM thrashing on cold start
     * and mid-scroll refills) while 32x32 bit-transpose packs 64-bit words in L1! */
    uint32_t rlo[32], rhi[32];
    for (int32_t bx = 0; bx < (int32_t)vw; bx += 32)
    {
        uint32_t tw = (uint32_t)((int32_t)vw - bx);
        if (tw > 32u) tw = 32u;
        bool strip_has_src = has_src && src_x_lo < bx + (int32_t)tw && src_x_hi > bx &&
                             src_y_lo < src_y_hi;
        int32_t lx0 = 0, lx1 = 0;
        uint32_t margin_bits = 0u;
        if (strip_has_src)
        {
            lx0 = src_x_lo > bx ? (src_x_lo - bx) : 0;
            lx1 = src_x_hi < bx + (int32_t)tw ? (src_x_hi - bx) : (int32_t)tw;
            if (lx0 > 0) margin_bits |= (1u << (uint32_t)lx0) - 1u;
            if (lx1 < (int32_t)tw)
            {
                uint32_t full_tw = (tw == 32u) ? 0xFFFFFFFFu : ((1u << tw) - 1u);
                uint32_t lo_m = (lx1 >= 32) ? 0xFFFFFFFFu : ((1u << (uint32_t)lx1) - 1u);
                margin_bits |= full_tw & ~lo_m;
            }
            margin_bits &= paper32;
        }
        bool full_x32 = strip_has_src && (lx0 == 0 && lx1 == 32);

        int32_t cy = wy_from;
        while (cy < wy_to)
        {
            uint32_t b0 = (uint32_t)cy & 63u;
            int32_t word_y0 = cy - (int32_t)b0;
            int32_t cy_end = vs_min(wy_to, word_y0 + 64);
            uint32_t n = (uint32_t)(cy_end - cy);
            bool full64 = (n == 64u);
            uint64_t mask64 = full64 ? ~0ull : (((1ull << n) - 1ull) << b0);
            uint64_t keep64 = ~mask64;
            uint32_t rw = ((uint32_t)cy >> 6) & word_mask;

            if (!strip_has_src || cy_end <= src_y_lo || cy >= src_y_hi)
            {
                uint64_t fill64 = paper64 & mask64;
                if (full64)
                {
                    for (uint32_t lx = 0u; lx < tw; ++lx)
                        ring_bits[(size_t)(bx + (int32_t)lx) * ring_words + rw] = paper64;
                }
                else
                {
                    for (uint32_t lx = 0u; lx < tw; ++lx)
                    {
                        uint64_t *dst = ring_bits + (size_t)(bx + (int32_t)lx) * ring_words + rw;
                        *dst = (*dst & keep64) | fill64;
                    }
                }
                cy = cy_end;
                continue;
            }

            bool do_lo = (b0 < 32u);
            bool do_hi = (b0 + n > 32u);
            for (uint32_t half = 0u; half < 2u; ++half)
            {
                if (half == 0u && !do_lo) continue;
                if (half == 1u && !do_hi) continue;
                uint32_t *rows = half ? rhi : rlo;
                int32_t hy0 = word_y0 + (int32_t)(half * 32u);
                uint32_t and_m = 0xFFFFFFFFu, or_m = 0u;
                for (uint32_t ly = 0u; ly < 32u; ++ly)
                {
                    int32_t wy = hy0 + (int32_t)ly;
                    uint32_t m = paper32;
                    if (wy >= cy && wy < cy_end && wy >= src_y_lo && wy < src_y_hi)
                    {
                        int32_t py = wy - page_y0;
                        const uint8_t *srow = page->pixels + (size_t)py * (size_t)page->stride +
                                              (size_t)(bx + lx0 - page->off_x);
                        if (page->full_picture)
                        {
                            const uint8_t *brow = s_bayer8x8[py & 7];
                            m = margin_bits;
                            for (int32_t lx = lx0; lx < lx1; ++lx)
                            {
                                if (srow[lx - lx0] > brow[(bx + lx) & 7])
                                    m |= (1u << (uint32_t)lx);
                            }
                        }
                        else if (full_x32)
                        {
                            uint32_t v0, v1, v2, v3, v4, v5, v6, v7;
                            memcpy(&v0, srow + 0u, 4u);  memcpy(&v1, srow + 4u, 4u);
                            memcpy(&v2, srow + 8u, 4u);  memcpy(&v3, srow + 12u, 4u);
                            memcpy(&v4, srow + 16u, 4u); memcpy(&v5, srow + 20u, 4u);
                            memcpy(&v6, srow + 24u, 4u); memcpy(&v7, srow + 28u, 4u);
                            uint32_t a8 = v0 & v1 & v2 & v3 & v4 & v5 & v6 & v7;
                            uint32_t o8 = v0 | v1 | v2 | v3 | v4 | v5 | v6 | v7;
                            if ((a8 & 0x80808080u) == 0x80808080u) m = 0xFFFFFFFFu;
                            else if ((o8 & 0x80808080u) == 0u)     m = 0u;
                            else
                            {
                                m = ((((v0 & 0x80808080u) * 0x00204081u) >> 28))
                                  | ((((v1 & 0x80808080u) * 0x00204081u) >> 28) << 4)
                                  | ((((v2 & 0x80808080u) * 0x00204081u) >> 28) << 8)
                                  | ((((v3 & 0x80808080u) * 0x00204081u) >> 28) << 12)
                                  | ((((v4 & 0x80808080u) * 0x00204081u) >> 28) << 16)
                                  | ((((v5 & 0x80808080u) * 0x00204081u) >> 28) << 20)
                                  | ((((v6 & 0x80808080u) * 0x00204081u) >> 28) << 24)
                                  | ((((v7 & 0x80808080u) * 0x00204081u) >> 28) << 28);
                            }
                        }
                        else
                        {
                            m = margin_bits;
                            int32_t lx = lx0;
                            for (; lx + 4 <= lx1; lx += 4)
                            {
                                uint32_t v;
                                memcpy(&v, srow + (lx - lx0), 4u);
                                m |= ((((v & 0x80808080u) * 0x00204081u) >> 28) << (uint32_t)lx);
                            }
                            for (; lx < lx1; ++lx)
                                m |= (((uint32_t)srow[lx - lx0] >> 7) & 1u) << (uint32_t)lx;
                        }
                    }
                    rows[ly] = m;
                    and_m &= m;
                    or_m |= m;
                }
                if (and_m != 0xFFFFFFFFu && or_m != 0u)
                    vs_transpose_32x32(rows);
            }

            if (full64)
            {
                for (uint32_t lx = 0u; lx < tw; ++lx)
                    ring_bits[(size_t)(bx + (int32_t)lx) * ring_words + rw] =
                        (uint64_t)rlo[lx] | ((uint64_t)rhi[lx] << 32);
            }
            else
            {
                for (uint32_t lx = 0u; lx < tw; ++lx)
                {
                    uint64_t val = (do_lo ? (uint64_t)rlo[lx] : 0ull) |
                                   (do_hi ? ((uint64_t)rhi[lx] << 32) : 0ull);
                    uint64_t *dst = ring_bits + (size_t)(bx + (int32_t)lx) * ring_words + rw;
                    *dst = (*dst & keep64) | (val & mask64);
                }
            }
            cy = cy_end;
        }
    }
}

void reader_vscroll_stream_init(reader_vscroll_stream_t *s,
                                int32_t vw, int32_t vh, bool negative,
                                const reader_vscroll_page_t *cur,
                                int32_t initial_offset_y,
                                int32_t forced_cur_h)
{
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->vw = vw;
    s->vh = vh;
    s->negative = negative;
    if (!cur) return;

    int32_t cur_h = forced_cur_h > 0
                  ? forced_cur_h
                  : reader_vscroll_measure_height(cur, vh, initial_offset_y == 0);
    s->cur.valid = true;
    s->cur.has_pixels = (cur->pixels != NULL);
    s->cur.y0 = READER_VSCROLL_ORIGIN_Y;
    s->cur.y1 = READER_VSCROLL_ORIGIN_Y + cur_h;
    s->cur.page = *cur;
    s->scroll_y = s->cur.y0 + initial_offset_y;
    s->last_scroll_y = s->scroll_y;
    s->last_commit_y = s->scroll_y;
    s->scroll_dir = 0;
    s->last_commit_dir = 0;
}

void reader_vscroll_stream_set_prev(reader_vscroll_stream_t *s,
                                    const reader_vscroll_page_t *prev,
                                    bool at_edge,
                                    int32_t forced_h)
{
    if (!s || !s->cur.valid) return;
    s->prev_edge = at_edge;
    if (at_edge)
    {
        memset(&s->prev, 0, sizeof(s->prev));
        return;
    }
    if (!prev || !prev->pixels) return;
    if (!s->prev.valid)
    {
        int32_t h = forced_h > 0 ? forced_h : reader_vscroll_measure_height(prev, s->vh, false);
        s->prev.y1 = s->cur.y0;
        s->prev.y0 = s->cur.y0 - h;
        s->prev.valid = true;
    }
    s->prev.page = *prev;
    s->prev.has_pixels = true;
}

void reader_vscroll_stream_set_next(reader_vscroll_stream_t *s,
                                    const reader_vscroll_page_t *next,
                                    bool at_edge,
                                    int32_t forced_h)
{
    if (!s || !s->cur.valid) return;
    s->next_edge = at_edge;
    if (at_edge)
    {
        memset(&s->next, 0, sizeof(s->next));
        return;
    }
    if (!next || !next->pixels) return;
    if (!s->next.valid)
    {
        int32_t h = forced_h > 0 ? forced_h : reader_vscroll_measure_height(next, s->vh, false);
        s->next.y0 = s->cur.y1;
        s->next.y1 = s->cur.y1 + h;
        s->next.valid = true;
    }
    s->next.page = *next;
    s->next.has_pixels = true;
}

void reader_vscroll_stream_set_cur_pixels(reader_vscroll_stream_t *s,
                                          const reader_vscroll_page_t *cur)
{
    if (!s || !cur || !cur->pixels) return;
    if (!s->cur.valid)
    {
        int32_t h = reader_vscroll_measure_height(cur, s->vh, true);
        s->cur.y0 = READER_VSCROLL_ORIGIN_Y;
        s->cur.y1 = READER_VSCROLL_ORIGIN_Y + h;
        s->cur.valid = true;
    }
    s->cur.page = *cur;
    s->cur.has_pixels = true;
}

void reader_vscroll_stream_clear_pixels(reader_vscroll_stream_t *s)
{
    if (!s) return;
    s->prev.has_pixels = false;
    s->prev.page.pixels = NULL;
    s->cur.has_pixels = false;
    s->cur.page.pixels = NULL;
    s->next.has_pixels = false;
    s->next.page.pixels = NULL;
}

void reader_vscroll_stream_bounds(const reader_vscroll_stream_t *s,
                                  int32_t *out_min_y, int32_t *out_max_y)
{
    if (!s || !s->cur.valid)
    {
        if (out_min_y) *out_min_y = 0;
        if (out_max_y) *out_max_y = 0;
        return;
    }
    bool have = false;
    int32_t avail_top = s->cur.y0;
    int32_t avail_bot = s->cur.y1;

    if (s->win_bot > s->win_top)
    {
        avail_top = s->win_top;
        avail_bot = s->win_bot;
        have = true;
    }
    const reader_vscroll_slot_t *slots[3] = { &s->prev, &s->cur, &s->next };
    for (unsigned i = 0u; i < 3u; ++i)
    {
        if (!slots[i]->valid || !slots[i]->has_pixels) continue;
        if (!have)
        {
            avail_top = slots[i]->y0;
            avail_bot = slots[i]->y1;
            have = true;
        }
        else
        {
            if (slots[i]->y0 < avail_top) avail_top = slots[i]->y0;
            if (slots[i]->y1 > avail_bot) avail_bot = slots[i]->y1;
        }
    }
    if (!have)
    {
        avail_top = s->cur.y0;
        avail_bot = s->cur.y1;
    }
    if (s->prev_edge && avail_top < s->cur.y0) avail_top = s->cur.y0;
    if (s->next_edge && avail_bot > s->cur.y1) avail_bot = s->cur.y1;

    int32_t min_y = avail_top;
    int32_t max_y = avail_bot - s->vh;
    if (max_y < min_y) max_y = min_y;
    if (out_min_y) *out_min_y = min_y;
    if (out_max_y) *out_max_y = max_y;
}

bool reader_vscroll_stream_can_move(const reader_vscroll_stream_t *s,
                                    int dir,
                                    bool *out_blocked_on_neighbor)
{
    if (out_blocked_on_neighbor) *out_blocked_on_neighbor = false;
    if (!s || !s->cur.valid)
    {
        if (out_blocked_on_neighbor) *out_blocked_on_neighbor = true;
        return false;
    }
    int32_t min_y = 0, max_y = 0;
    reader_vscroll_stream_bounds(s, &min_y, &max_y);
    if (dir > 0)
    {
        if (s->scroll_y < max_y) return true;
        if (out_blocked_on_neighbor)
            *out_blocked_on_neighbor = !s->next.valid && !s->next_edge;
        return false;
    }
    if (dir < 0)
    {
        if (s->scroll_y > min_y) return true;
        if (out_blocked_on_neighbor)
            *out_blocked_on_neighbor = !s->prev.valid && !s->prev_edge;
        return false;
    }
    if (max_y > min_y) return true;
    if (out_blocked_on_neighbor)
        *out_blocked_on_neighbor = (!s->next.valid && !s->next_edge) ||
                                   (!s->prev.valid && !s->prev_edge);
    return false;
}

int reader_vscroll_stream_check_commit(reader_vscroll_stream_t *s)
{
    if (!s || !s->cur.valid) return 0;
    if (s->scroll_y > s->last_scroll_y) s->scroll_dir = +1;
    else if (s->scroll_y < s->last_scroll_y) s->scroll_dir = -1;
    s->last_scroll_y = s->scroll_y;

    int32_t vis_top = s->scroll_y;
    int32_t vis_bot = s->scroll_y + s->vh;
    int32_t mid_y = s->scroll_y + (s->vh / 2);

    /* Forward commit (+1):
     * - Full pages: midpoint crosses cur.y1 + VSCROLL_HYST_PX.
     * - Short next pages (H_next < vh/2 + VSCROLL_HYST_PX, e.g. chapter end or
     *   pre-chapter TXT page): midpoint can never reach cur.y1 + 64 before max_y,
     *   so commit once viewport bottom enters next >= 64 px and nears next.y1.
     * - Require reversal hysteresis (>= 64 px) after a -1 commit, and strictly
     *   forward advance past last_commit_y after a +1 commit so a tiny reverse
     *   jitter back to last_commit_y never triggers a spurious cascade commit. */
    bool fwd_ok = (s->last_commit_dir == 0) ||
                  (s->last_commit_dir == +1 && s->scroll_y > s->last_commit_y) ||
                  (s->last_commit_dir == -1 && s->scroll_y >= s->last_commit_y + VSCROLL_HYST_PX);
    if (s->next.valid && s->scroll_dir >= 0 && fwd_ok)
    {
        bool mid_cross = (mid_y >= s->cur.y1 + VSCROLL_HYST_PX);
        bool short_approach = (vis_bot >= s->next.y1 - VSCROLL_HYST_PX) &&
                              (vis_bot >= s->cur.y1 + VSCROLL_HYST_PX);
        if (mid_cross || short_approach)
        {
            s->prev = s->cur;
            s->cur = s->next;
            memset(&s->next, 0, sizeof(s->next));
            s->prev_edge = false;
            s->next_edge = false;
            s->last_commit_y = s->scroll_y;
            s->last_commit_dir = +1;
            reader_vscroll_stream_clear_pixels(s);
            return +1;
        }
    }

    /* Backward commit (-1): symmetric midpoint + short-prev approach with
     * reversal hysteresis and strictly-backward advance past last_commit_y. */
    bool bwd_ok = (s->last_commit_dir == 0) ||
                  (s->last_commit_dir == -1 && s->scroll_y < s->last_commit_y) ||
                  (s->last_commit_dir == +1 && s->scroll_y <= s->last_commit_y - VSCROLL_HYST_PX);
    if (s->prev.valid && s->scroll_dir <= 0 && bwd_ok)
    {
        bool mid_cross = (mid_y < s->cur.y0 - VSCROLL_HYST_PX);
        bool short_approach = (vis_top <= s->prev.y0 + VSCROLL_HYST_PX) &&
                              (vis_top <= s->cur.y0 - VSCROLL_HYST_PX);
        if (mid_cross || short_approach)
        {
            s->next = s->cur;
            s->cur = s->prev;
            memset(&s->prev, 0, sizeof(s->prev));
            s->prev_edge = false;
            s->next_edge = false;
            s->last_commit_y = s->scroll_y;
            s->last_commit_dir = -1;
            reader_vscroll_stream_clear_pixels(s);
            return -1;
        }
    }
    return 0;
}

static void stream_pack_range(const reader_vscroll_stream_t *s,
                              uint64_t *ring_bits,
                              uint32_t *col32_scratch,
                              uint16_t ring_words,
                              int32_t wy_from, int32_t wy_to)
{
    if (wy_from >= wy_to) return;
    const reader_vscroll_slot_t *slots[3] = { &s->prev, &s->cur, &s->next };
    int32_t y = wy_from;
    for (unsigned i = 0u; i < 3u && y < wy_to; ++i)
    {
        const reader_vscroll_slot_t *sl = slots[i];
        if (!sl->valid || sl->y1 <= y) continue;
        if (sl->y0 > y)
        {
            int32_t gap_end = vs_min(wy_to, sl->y0);
            reader_vscroll_pack_band(ring_bits, col32_scratch, (uint16_t)s->vw,
                                     ring_words, s->negative, NULL, 0, 0, y, gap_end);
            y = gap_end;
            if (y >= wy_to) break;
        }
        int32_t seg_end = vs_min(wy_to, sl->y1);
        if (seg_end > y)
        {
            reader_vscroll_pack_band(ring_bits, col32_scratch, (uint16_t)s->vw,
                                     ring_words, s->negative,
                                     sl->has_pixels ? &sl->page : NULL,
                                     sl->y0, sl->y1, y, seg_end);
            y = seg_end;
        }
    }
    if (y < wy_to)
    {
        reader_vscroll_pack_band(ring_bits, col32_scratch, (uint16_t)s->vw,
                                 ring_words, s->negative, NULL, 0, 0, y, wy_to);
    }
}

void reader_vscroll_stream_ensure_window(reader_vscroll_stream_t *s,
                                         uint64_t *ring_bits,
                                         uint32_t *col32_scratch,
                                         uint16_t ring_words)
{
    if (!s || !ring_bits || !col32_scratch || !s->cur.valid || s->vw <= 0 || s->vh <= 0)
        return;

    /* Only pack rows covered by currently pinned slots so we never bake blank
     * white into [win_top, win_bot) for an unloaded neighbor page. */
    bool have_packable = false;
    int32_t pack_top = 0, pack_bot = 0;
    const reader_vscroll_slot_t *slots[3] = { &s->prev, &s->cur, &s->next };
    for (unsigned i = 0u; i < 3u; ++i)
    {
        if (slots[i]->valid && slots[i]->has_pixels)
        {
            if (!have_packable)
            {
                pack_top = slots[i]->y0;
                pack_bot = slots[i]->y1;
                have_packable = true;
            }
            else
            {
                if (slots[i]->y0 < pack_top) pack_top = slots[i]->y0;
                if (slots[i]->y1 > pack_bot) pack_bot = slots[i]->y1;
            }
        }
    }
    if (!have_packable) return;
    /* Allow pure-paper fill past EOF only when cur is shorter than viewport. */
    if (s->next_edge && pack_bot < s->cur.y0 + s->vh)
        pack_bot = s->cur.y0 + s->vh;

    int32_t ring_px = (int32_t)ring_words * 64;
    int32_t max_win = ring_px - 128;
    int32_t pad = vs_min(VSCROLL_PAD_PX, vs_max(64, (max_win - s->vh) / 2));
    int32_t vis_top = s->scroll_y;
    int32_t vis_bot = s->scroll_y + s->vh;

    /* Only perform a full window repack when completely empty or disjoint from
     * the visible viewport; overlapping jumps delta-pack ONLY the new edge! */
    if (s->win_bot <= s->win_top || vis_bot <= s->win_top || vis_top >= s->win_bot)
    {
        int32_t init_pad = (s->win_bot <= s->win_top) ? vs_min(VSCROLL_INIT_PAD_PX, pad) : pad;
        int32_t wt = vs_max(pack_top, vis_top - init_pad);
        int32_t wb = vs_min(pack_bot, vis_bot + init_pad);
        if (wb - wt > max_win)
        {
            wt = vs_max(pack_top, vis_top);
            wb = vs_min(pack_bot, wt + max_win);
        }
        if (wb > wt)
        {
            stream_pack_range(s, ring_bits, col32_scratch, ring_words, wt, wb);
            s->win_top = wt;
            s->win_bot = wb;
        }
        return;
    }

    if (vis_bot > s->win_bot - VSCROLL_MARGIN_PX && s->win_bot >= pack_top && s->win_bot < pack_bot)
    {
        int32_t eff_pad = (vis_bot - s->win_bot > pad) ? 16 : pad;
        int32_t nb = vs_min(pack_bot, vis_bot + eff_pad);
        if (nb > s->win_bot)
        {
            if (nb - s->win_top > max_win) s->win_top = nb - max_win;
            stream_pack_range(s, ring_bits, col32_scratch, ring_words, s->win_bot, nb);
            s->win_bot = nb;
        }
    }
    if (vis_top < s->win_top + VSCROLL_MARGIN_PX && s->win_top <= pack_bot && s->win_top > pack_top)
    {
        int32_t eff_pad = (s->win_top - vis_top > pad) ? 16 : pad;
        int32_t nt = vs_max(pack_top, vis_top - eff_pad);
        if (nt < s->win_top)
        {
            if (s->win_bot - nt > max_win) s->win_bot = nt + max_win;
            stream_pack_range(s, ring_bits, col32_scratch, ring_words, nt, s->win_top);
            s->win_top = nt;
        }
    }
}

#ifndef READER_VSCROLL_HOST_ONLY

#include "../common/reader/reader.h"
#include "../common/reader/reader_view_touch.h"
#include "books_ui.h"
#include "platform/epd_app.h"
#include "ui_settings.h"
#include <rtthread.h>

#define VSCROLL_TICK_MS         12u   /* 83.3 Hz matching 85.4 Hz Ring-LUT subframe */
#define VSCROLL_DRAG_TICK_MS    11u   /* 1 frame per 11.7 ms subframe (no redundant same-sf work) */
#define VSCROLL_DRAG_POLL_MS    4u    /* Low-jitter drag timer wakeup when deferred past drain */
#define VSCROLL_BG_YIELD_MS     2u    /* Real sleep breather for rdview/reader_font when busy */
#define VSCROLL_MIN_GAP_MS      0u    /* Zero artificial delay when neighbors are ready */
#define VSCROLL_PENDING_POLL_MS 12u   /* Lightweight poll while waiting on neighbor/book open */
#define VSCROLL_RETIRE_MS       48u   /* 4-subframe retirement pump while warm */
#define VSCROLL_KEEPALIVE_MS    1050u /* Warm pipe window (< 1264 ms driver idle watchdog) */
#define VSCROLL_WAIT_MAX_MS     1400u /* Hard cap while waiting for pending page bind */
#define VSCROLL_DRAG_THRESH     4     /* Instant 4 px vertical drag takeover */
#define VSCROLL_TOP_SAFE_PX     48    /* Below OS top pull-down bar */
#define VSCROLL_BOT_SAFE_PX     48    /* Above OS bottom Home-swipe strip (y >= 1180) */
#define VSCROLL_SIDE_SAFE_PX    20    /* Comfortable thumb grab inside side Back edge */
#define VSCROLL_STEP_ANIM_MS    240u  /* Smooth 85.4 Hz tap-to-scroll duration */
#define VSCROLL_VEL_MAX_FP      (110 << 8) /* Cap at 110 px/tick (~9100 px/s) */
#define VSCROLL_FLING_MIN_FP    384   /* 1.5 px/tick (~125 px/s) triggers inertia */
#define VSCROLL_COAST_STOP_FP   96    /* Stop coasting cleanly below ~30 px/s */
#define VSCROLL_STOP_PAUSE_MS   75u   /* Pause > 75 ms before lift cancels fling */

typedef struct {
    bool pipe_active;
    bool dragging;
    bool pending_drag;
    int8_t pending_dir;
    bool coasting;
    bool animating;
    bool commit_pending;
    bool touch_down;
    bool suppress_tap;
    bool dirty_scroll;
    bool body_inv_suppress;

    lv_obj_t *screen;
    lv_obj_t *body;
    reader_vscroll_commit_cb_t on_commit;
    void *user;
    lv_timer_t *timer;

    int32_t vx, vy, vw, vh;
    uint64_t *ring_bits;
    uint32_t *col32_scratch;
    bool ring_in_lv;
    bool scratch_in_lv;
    reader_vscroll_stream_t stream;

    /* Touch tracking */
    int32_t start_x, start_y;
    int32_t start_scroll_y;
    int32_t last_py;
    int32_t cur_px, cur_py;
    uint32_t last_move_tick;
    uint32_t last_vel_tick;
    int32_t scroll_fp;  /* Q8 fixed-point scroll_y for inertial coast */
    int32_t vel_fp;     /* Q8 px per 12 ms tick */

    /* Tap-to-scroll ease-out animation */
    int32_t anim_start_y;
    int32_t anim_target_y;
    uint32_t anim_start_tick;
    uint32_t anim_dur_ms;

    uint32_t commit_tick;
    uint32_t next_present_tick;
    uint32_t last_coast_tick;
    uint32_t retire_tick;
    uint32_t idle_since;
    uint32_t pages_since_gc;

    /* Resting mid-page state preserved across idle pipe sleep */
    bool rest_valid;
    lv_obj_t *rest_body;
    uint32_t rest_rev;
    int32_t rest_offset_y;
    int32_t rest_cur_h;
    int32_t rest_prev_h;
    int32_t rest_next_h;
    int32_t rest_vy;
    int32_t rest_vh;

#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    uint32_t perf_begin_ms;
    uint32_t perf_frames;
    uint32_t perf_sum_ms;
    uint32_t perf_max_ms;
    uint32_t perf_pipe_max_ms;
    uint32_t perf_pack_max_ms;
    uint32_t perf_prev_tick;
    uint32_t perf_max_gap_ms;
    uint32_t perf_jank50;
    uint32_t perf_jank80;
    uint32_t perf_clamp_stalls;
    uint32_t perf_commits;
    uint32_t perf_moved_px;
    int32_t perf_prev_scroll_y;
    bool perf_in_motion;
    uint32_t perf_pending_start;
#endif
} reader_vscroll_ctx_t;

static reader_vscroll_ctx_t g_vs;
static bool vscroll_begin(lv_obj_t *screen, lv_obj_t *reader_body,
                          reader_vscroll_commit_cb_t on_commit, void *user,
                          int dir_hint, bool *out_at_edge);
static void vscroll_present(void);

static void vscroll_async_invalidate_cb(void *ptr)
{
    lv_obj_t *obj = (lv_obj_t *)ptr;
    if (obj && lv_obj_is_valid(obj))
        lv_obj_invalidate(obj);
}

static void vscroll_surface_to_page(const epd_reader_page_surface_t *surf,
                                    reader_vscroll_page_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!surf || !surf->image || !surf->image->data) return;
    out->pixels = surf->image->data;
    out->stride = (int32_t)surf->image->header.stride;
    out->width = (int32_t)surf->image->header.w;
    out->height = (int32_t)surf->image->header.h;
    out->off_x = surf->x;
    out->full_picture = surf->full_picture;
    out->negative = surf->negative;
}

static void vscroll_free_buffers(void)
{
    if (g_vs.ring_bits)
    {
        if (g_vs.ring_in_lv) lv_free(g_vs.ring_bits);
        else epd_app_free(g_vs.ring_bits);
        g_vs.ring_bits = NULL;
        g_vs.ring_in_lv = false;
    }
    if (g_vs.col32_scratch)
    {
        if (g_vs.scratch_in_lv) lv_free(g_vs.col32_scratch);
        else epd_app_free(g_vs.col32_scratch);
        g_vs.col32_scratch = NULL;
        g_vs.scratch_in_lv = false;
    }
}

static bool vscroll_alloc_buffers(int32_t vw)
{
    if (g_vs.ring_bits && g_vs.col32_scratch && g_vs.vw == vw)
        return true;
    vscroll_free_buffers();
    size_t ring_bytes = (size_t)vw * READER_VSCROLL_RING_WORDS * sizeof(uint64_t);
    size_t col_bytes = (size_t)vw * sizeof(uint32_t);
    /* Prefer lv_psram (separate 2 MB LVGL PSRAM pool) so the 350 KB scroll ring
     * never eats app_image_psram headroom or fragments 831 KB reader page slots. */
    g_vs.ring_bits = lv_malloc(ring_bytes);
    if (g_vs.ring_bits)
    {
        g_vs.ring_in_lv = true;
    }
    else
    {
        g_vs.ring_bits = epd_app_alloc(ring_bytes, EPD_APP_PSRAM);
        g_vs.ring_in_lv = false;
    }
    if (!g_vs.ring_bits) return false;
    g_vs.col32_scratch = lv_malloc(col_bytes);
    if (g_vs.col32_scratch)
    {
        g_vs.scratch_in_lv = true;
    }
    else
    {
        g_vs.col32_scratch = epd_app_alloc(col_bytes, EPD_APP_PSRAM);
        g_vs.scratch_in_lv = false;
    }
    if (!g_vs.col32_scratch)
    {
        vscroll_free_buffers();
        return false;
    }
    return true;
}

static void vscroll_poll_surfaces(int32_t forced_prev_h, int32_t forced_next_h)
{
    if (!g_vs.body) return;
    if (epd_reader_waiting()) return;

    reader_vscroll_stream_t *s = &g_vs.stream;
    if (g_vs.commit_pending || !s->cur.has_pixels)
    {
        epd_reader_page_surface_t cur_surf;
        if (epd_reader_current_surface(g_vs.body, &cur_surf) && cur_surf.image && cur_surf.image->data)
        {
            reader_vscroll_page_t cur_pg;
            vscroll_surface_to_page(&cur_surf, &cur_pg);
            reader_vscroll_stream_set_cur_pixels(s, &cur_pg);
            g_vs.commit_pending = false;
        }
        else
            return;
    }

    /* Release prev's 831 KB L8 pin immediately when scrolled well past it or
     * already fully packed in the 4096 px 1-bit ring, preventing PSRAM pressure. */
    bool need_prev = !s->prev_edge &&
                     (s->scroll_y < s->cur.y0 + 384) &&
                     (!s->prev.valid || s->win_top > s->prev.y0);
    if (!need_prev && s->prev.has_pixels)
    {
        s->prev.has_pixels = false;
        s->prev.page.pixels = NULL;
        epd_reader_neighbor_release_dir(-1);
    }
    else if (need_prev && !s->prev.has_pixels)
    {
        bool at_edge = false;
        epd_reader_page_surface_t prev_surf;
        bool ok = epd_reader_neighbor_acquire(-1, &prev_surf, &at_edge);
        if (at_edge)
            reader_vscroll_stream_set_prev(s, NULL, true, 0);
        else if (ok && prev_surf.image && prev_surf.image->data)
        {
            reader_vscroll_page_t prev_pg;
            vscroll_surface_to_page(&prev_surf, &prev_pg);
            reader_vscroll_stream_set_prev(s, &prev_pg, false, forced_prev_h);
        }
    }

    bool need_next = !s->next_edge && (!s->next.valid || s->win_bot < s->next.y1);
    if (!need_next && s->next.has_pixels)
    {
        s->next.has_pixels = false;
        s->next.page.pixels = NULL;
        epd_reader_neighbor_release_dir(+1);
    }
    else if (need_next && !s->next.has_pixels)
    {
        bool at_edge = false;
        epd_reader_page_surface_t next_surf;
        bool ok = epd_reader_neighbor_acquire(+1, &next_surf, &at_edge);
        if (at_edge)
            reader_vscroll_stream_set_next(s, NULL, true, 0);
        else if (ok && next_surf.image && next_surf.image->data)
        {
            reader_vscroll_page_t next_pg;
            vscroll_surface_to_page(&next_surf, &next_pg);
            reader_vscroll_stream_set_next(s, &next_pg, false, forced_next_h);
        }
    }
}

/* Incrementally pack pinned neighbor rows into the 4096 px 1-bit ring in tiny
 * ~3 ms slices, then immediately release the 831 KB L8 neighbor pin so rdview
 * has +1.66 MB extra free PSRAM and NEVER hits reserve_expand_failed stalls! */
static void vscroll_pump_pack_ahead(int32_t budget_rows)
{
    if (!g_vs.ring_bits || !g_vs.col32_scratch || budget_rows <= 0) return;
    reader_vscroll_stream_t *s = &g_vs.stream;
    if (s->win_bot <= s->win_top) return;
    const int32_t max_win = (int32_t)READER_VSCROLL_RING_PX - 128;

    int32_t target_bot = s->win_bot;
    if (s->cur.valid && s->cur.has_pixels && s->cur.y1 > target_bot)
        target_bot = s->cur.y1;
    if (s->next.valid && s->next.has_pixels &&
        (s->win_bot >= s->next.y0 || s->cur.has_pixels) &&
        s->next.y1 > target_bot)
        target_bot = s->next.y1;

    int32_t rem_budget = budget_rows;
    if (target_bot > s->win_bot)
    {
        int32_t nb = vs_min(target_bot, s->win_bot + rem_budget);
        int32_t min_top = nb - max_win;
        if (min_top <= s->scroll_y)
        {
            if (min_top > s->win_top) s->win_top = min_top;
            stream_pack_range(s, g_vs.ring_bits, g_vs.col32_scratch,
                              READER_VSCROLL_RING_WORDS, s->win_bot, nb);
            rem_budget -= (nb - s->win_bot);
            s->win_bot = nb;
        }
    }
    if (s->next.valid && s->next.has_pixels && s->win_bot >= s->next.y1)
    {
        s->next.has_pixels = false;
        s->next.page.pixels = NULL;
        epd_reader_neighbor_release_dir(+1);
    }

    if (s->prev.valid && s->prev.has_pixels &&
        (s->win_top <= s->prev.y0 || s->scroll_y >= s->cur.y0 + 512))
    {
        s->prev.has_pixels = false;
        s->prev.page.pixels = NULL;
        epd_reader_neighbor_release_dir(-1);
    }
    else if (rem_budget > 0)
    {
        int32_t target_top = s->win_top;
        if (s->cur.valid && s->cur.has_pixels && s->cur.y0 < target_top)
            target_top = s->cur.y0;
        if (s->prev.valid && s->prev.has_pixels &&
            (s->win_top <= s->prev.y1 || s->cur.has_pixels) &&
            s->prev.y0 < target_top)
            target_top = s->prev.y0;

        if (target_top < s->win_top)
        {
            int32_t nt = vs_max(target_top, s->win_top - rem_budget);
            int32_t max_bot = nt + max_win;
            if (max_bot >= s->scroll_y + s->vh)
            {
                if (max_bot < s->win_bot) s->win_bot = max_bot;
                stream_pack_range(s, g_vs.ring_bits, g_vs.col32_scratch,
                                  READER_VSCROLL_RING_WORDS, nt, s->win_top);
                s->win_top = nt;
            }
        }
        if (s->prev.valid && s->prev.has_pixels && s->win_top <= s->prev.y0)
        {
            s->prev.has_pixels = false;
            s->prev.page.pixels = NULL;
            epd_reader_neighbor_release_dir(-1);
        }
    }
}

static void vscroll_close_pipe(bool preserve_rest, bool invalidate_body)
{
    if (g_vs.timer)
    {
        if (!preserve_rest)
        {
            lv_timer_delete(g_vs.timer);
            g_vs.timer = NULL;
        }
        else
            lv_timer_pause(g_vs.timer);
    }

    lv_obj_t *scr = g_vs.screen;
    lv_obj_t *body = g_vs.body;
    bool was_pipe = g_vs.pipe_active;

    if (preserve_rest && was_pipe && g_vs.stream.cur.valid && body && lv_obj_is_valid(body))
    {
        const reader_view_t *v = epd_reader_get();
        g_vs.rest_valid = true;
        g_vs.rest_body = body;
        g_vs.rest_rev = v ? v->revision : 0u;
        g_vs.rest_offset_y = g_vs.stream.scroll_y - g_vs.stream.cur.y0;
        g_vs.rest_cur_h = g_vs.stream.cur.y1 - g_vs.stream.cur.y0;
        g_vs.rest_prev_h = g_vs.stream.prev.valid ? (g_vs.stream.prev.y1 - g_vs.stream.prev.y0) : 0;
        g_vs.rest_next_h = g_vs.stream.next.valid ? (g_vs.stream.next.y1 - g_vs.stream.next.y0) : 0;
        g_vs.rest_vy = g_vs.vy;
        g_vs.rest_vh = g_vs.vh;
    }
    else if (!preserve_rest)
    {
        bool had_offset = g_vs.rest_valid && g_vs.rest_offset_y != 0;
        lv_obj_t *old_body = g_vs.rest_body ? g_vs.rest_body : body;
        g_vs.rest_valid = false;
        g_vs.rest_offset_y = 0;
        g_vs.rest_body = NULL;
        if (invalidate_body && (had_offset || (was_pipe && g_vs.stream.scroll_y != g_vs.stream.cur.y0)))
        {
            if (old_body && lv_obj_is_valid(old_body))
                lv_obj_invalidate(old_body);
        }
    }

    if (preserve_rest && g_vs.touch_down)
    {
        /* Re-anchor stationary finger if hardware idle watchdog closed pipe mid-hold. */
        g_vs.start_x = g_vs.cur_px;
        g_vs.start_y = g_vs.cur_py;
        g_vs.last_py = g_vs.cur_py;
    }

#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    if (was_pipe && g_vs.perf_frames > 0u)
    {
        uint32_t avg10 = (g_vs.perf_sum_ms * 10u) / g_vs.perf_frames;
        rt_kprintf("vscroll_perf begin_ms=%lu frames=%lu avg_ms=%lu.%lu max_ms=%lu max_gap_ms=%lu jank50=%lu jank80=%lu clamp=%lu moved_px=%lu commits=%lu pipe_max=%lu pack_max=%lu\n",
                   (unsigned long)g_vs.perf_begin_ms, (unsigned long)g_vs.perf_frames,
                   (unsigned long)(avg10 / 10u), (unsigned long)(avg10 % 10u),
                   (unsigned long)g_vs.perf_max_ms, (unsigned long)g_vs.perf_max_gap_ms,
                   (unsigned long)g_vs.perf_jank50, (unsigned long)g_vs.perf_jank80,
                   (unsigned long)g_vs.perf_clamp_stalls, (unsigned long)g_vs.perf_moved_px,
                   (unsigned long)g_vs.perf_commits,
                   (unsigned long)g_vs.perf_pipe_max_ms, (unsigned long)g_vs.perf_pack_max_ms);
        g_vs.perf_frames = 0u;
        g_vs.perf_sum_ms = 0u;
        g_vs.perf_max_ms = 0u;
        g_vs.perf_pipe_max_ms = 0u;
        g_vs.perf_pack_max_ms = 0u;
        g_vs.perf_max_gap_ms = 0u;
        g_vs.perf_jank50 = 0u;
        g_vs.perf_jank80 = 0u;
        g_vs.perf_clamp_stalls = 0u;
        g_vs.perf_commits = 0u;
        g_vs.perf_moved_px = 0u;
        g_vs.perf_in_motion = false;
    }
#endif

    g_vs.pipe_active = false;
    g_vs.dragging = false;
    g_vs.pending_drag = false;
    g_vs.pending_dir = 0;
    g_vs.coasting = false;
    g_vs.animating = false;
    g_vs.commit_pending = false;
    g_vs.dirty_scroll = false;
    g_vs.vel_fp = 0;
    g_vs.screen = NULL;
    g_vs.body = NULL;

    reader_vscroll_stream_clear_pixels(&g_vs.stream);
    epd_reader_neighbor_release();
    /* Keep ring_bits hot across idle reading pauses for 0 ms resume (freed on cancel). */
    if (!preserve_rest)
        vscroll_free_buffers();

    if (was_pipe)
    {
        if (scr && lv_obj_is_valid(scr) && epd_app_direct_pipe_active())
            epd_app_direct_pipe_end(scr, false);
        else if (epd_app_direct_pipe_active())
            epd_app_direct_pipe_end(NULL, false);
        if (scr && lv_obj_is_valid(scr))
            reader_vscroll_flush_chrome();
    }
}

static bool vscroll_try_commit_boundary(void)
{
    if (!g_vs.pipe_active || g_vs.commit_pending || epd_reader_waiting()) return false;
    int dir = reader_vscroll_stream_check_commit(&g_vs.stream);
    if (!dir) return false;

    ++g_vs.pages_since_gc;
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    ++g_vs.perf_commits;
#endif
    g_vs.commit_pending = true;
    /* Release old pinned neighbors before reader_bind_body() replaces ui.bound. */
    epd_reader_neighbor_release();
    if (g_vs.on_commit)
    {
        g_vs.body_inv_suppress = true;
        g_vs.on_commit(dir, g_vs.user);
        g_vs.body_inv_suppress = false;
    }
    /* Immediately re-pin the newly bound page & its +/-1 neighbors if ready! */
    vscroll_poll_surfaces(0, 0);
    return true;
}

static void vscroll_sample_velocity(void)
{
    uint32_t now = lv_tick_get();
    uint32_t dt = now - g_vs.last_vel_tick;
    if (dt >= 4u)
    {
        int32_t step_dy = g_vs.last_py - g_vs.cur_py;
        int32_t inst_fp = (int32_t)(((int64_t)step_dy * (int64_t)(VSCROLL_TICK_MS << 8)) / (int32_t)dt);
        if (inst_fp > VSCROLL_VEL_MAX_FP) inst_fp = VSCROLL_VEL_MAX_FP;
        if (inst_fp < -VSCROLL_VEL_MAX_FP) inst_fp = -VSCROLL_VEL_MAX_FP;
        g_vs.vel_fp = (g_vs.vel_fp * 3 + inst_fp * 5) / 8;
        g_vs.last_py = g_vs.cur_py;
        g_vs.last_vel_tick = now;
    }
}

static void vscroll_present(void)
{
    if (!g_vs.pipe_active || !g_vs.ring_bits || !g_vs.col32_scratch) return;
    if (!epd_app_direct_pipe_active())
    {
        vscroll_close_pipe(true, false);
        return;
    }
    /* Timestamp BEFORE present so frame duration never phase-beats against
     * the 11.7 ms Ring-LUT subframe cadence. */
    uint32_t t0 = lv_tick_get();

    vscroll_poll_surfaces(0, 0);
    int32_t min_y = 0, max_y = 0;
    reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
    if (g_vs.stream.scroll_y < min_y) g_vs.stream.scroll_y = min_y;
    if (g_vs.stream.scroll_y > max_y) g_vs.stream.scroll_y = max_y;

    int32_t prev_wtop = g_vs.stream.win_top;
    int32_t prev_wbot = g_vs.stream.win_bot;
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    uint32_t pack_t0 = lv_tick_get();
#endif
    /* Pack visible rows BEFORE presenting so ring_bits is always 100% valid. */
    reader_vscroll_stream_ensure_window(&g_vs.stream, g_vs.ring_bits, g_vs.col32_scratch,
                                        READER_VSCROLL_RING_WORDS);
    bool did_pack = (g_vs.stream.win_top != prev_wtop || g_vs.stream.win_bot != prev_wbot);
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    uint32_t pack_ms = lv_tick_elaps(pack_t0);
    uint32_t pipe_t0 = lv_tick_get();
#endif

    (void)epd_app_direct_pipe_vscroll((uint16_t)g_vs.vx, (uint16_t)g_vs.vy,
                                      (uint16_t)g_vs.vw, (uint16_t)g_vs.vh,
                                      g_vs.ring_bits, (uint16_t)g_vs.vw,
                                      READER_VSCROLL_RING_WORDS, g_vs.stream.scroll_y);
    epd_app_direct_pipe_commit();
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    uint32_t pipe_ms = lv_tick_elaps(pipe_t0);
#endif

    /* Spread boundary commit & lookahead packing across frames so no single
     * frame piles ensure_window + pump_pack + on_commit on top of pipe_vscroll. */
    bool committed = vscroll_try_commit_boundary();
    if (!committed && !did_pack)
    {
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
        uint32_t pump_t0 = lv_tick_get();
#endif
        vscroll_pump_pack_ahead(32);
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
        pack_ms += lv_tick_elaps(pump_t0);
#endif
    }

    uint32_t t_end = lv_tick_get();
    g_vs.commit_tick = t0;
    g_vs.retire_tick = t_end;
    g_vs.dirty_scroll = false;

    /* Give lower-priority rdview/reader_font a real 2 ms sleep breather ONLY
     * when a boundary commit or immediate neighbor is still pending:
     * epd_app_direct_pipe_commit() sets WAKE_EVENT_WORK which causes
     * epd_power_wait() to return immediately for up to 8 frames (~250 ms).
     * Never reset the LVGL timer to 12 ms after a ~30 ms frame (that would
     * add +12 ms of dead idle time to every coast/anim frame!). */
    bool need_bg = epd_reader_waiting() || g_vs.commit_pending ||
                   (!g_vs.stream.next.valid && !g_vs.stream.next_edge) ||
                   (!g_vs.stream.prev.valid && !g_vs.stream.prev_edge &&
                    g_vs.stream.scroll_y < g_vs.stream.cur.y0 + 384);
    uint32_t rest_ms = need_bg ? VSCROLL_BG_YIELD_MS : VSCROLL_MIN_GAP_MS;
    if (g_vs.dragging || g_vs.coasting || g_vs.animating)
    {
        if (rest_ms > 0u) rt_thread_mdelay(rest_ms);
        g_vs.next_present_tick = lv_tick_get();
        if (g_vs.timer)
            lv_timer_set_period(g_vs.timer, VSCROLL_DRAG_POLL_MS);
    }
    else
    {
        g_vs.next_present_tick = t_end;
    }

#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    uint32_t dur = t_end - t0;
    if (pipe_ms > g_vs.perf_pipe_max_ms) g_vs.perf_pipe_max_ms = pipe_ms;
    if (pack_ms > g_vs.perf_pack_max_ms) g_vs.perf_pack_max_ms = pack_ms;
    if (g_vs.perf_in_motion)
    {
        uint32_t gap = t0 - g_vs.perf_prev_tick;
        if (gap > g_vs.perf_max_gap_ms) g_vs.perf_max_gap_ms = gap;
        if (gap > 50u) ++g_vs.perf_jank50;
        if (gap > 80u) ++g_vs.perf_jank80;
        g_vs.perf_moved_px += (uint32_t)vs_abs(g_vs.stream.scroll_y - g_vs.perf_prev_scroll_y);
    }
    g_vs.perf_prev_tick = t0;
    g_vs.perf_prev_scroll_y = g_vs.stream.scroll_y;
    g_vs.perf_in_motion = (g_vs.dragging || g_vs.coasting || g_vs.animating);
    ++g_vs.perf_frames;
    g_vs.perf_sum_ms += dur;
    if (dur > g_vs.perf_max_ms) g_vs.perf_max_ms = dur;
#endif
}

static void vscroll_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (g_vs.pending_drag && !g_vs.pipe_active)
    {
        if (!g_vs.screen || !lv_obj_is_valid(g_vs.screen) ||
            !g_vs.body || !lv_obj_is_valid(g_vs.body))
        {
            g_vs.pending_drag = false;
            if (g_vs.timer) lv_timer_pause(g_vs.timer);
            return;
        }
        bool at_edge = false;
        int dir_hint = g_vs.pending_dir;
        if (!dir_hint && g_vs.cur_py != g_vs.start_y)
            dir_hint = (g_vs.cur_py < g_vs.start_y) ? +1 : -1;
        if (vscroll_begin(g_vs.screen, g_vs.body, g_vs.on_commit, g_vs.user,
                          dir_hint, &at_edge))
        {
            g_vs.pending_drag = false;
            g_vs.pending_dir = 0;
            g_vs.dragging = true;
            g_vs.suppress_tap = true;
            g_vs.start_scroll_y = g_vs.stream.scroll_y;
            g_vs.last_py = g_vs.cur_py;
            g_vs.last_vel_tick = lv_tick_get();
            g_vs.vel_fp = 0;
            int32_t min_y = 0, max_y = 0;
            reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
            int32_t target = g_vs.start_scroll_y + (g_vs.start_y - g_vs.cur_py);
            if (target < min_y) target = min_y;
            if (target > max_y) target = max_y;
            g_vs.stream.scroll_y = target;
            g_vs.scroll_fp = target << 8;
            vscroll_present();
        }
        else if (at_edge)
        {
            g_vs.pending_drag = false;
            g_vs.pending_dir = 0;
            if (g_vs.timer) lv_timer_pause(g_vs.timer);
        }
        return;
    }
    if (!g_vs.pipe_active)
    {
        if (g_vs.timer) lv_timer_pause(g_vs.timer);
        return;
    }
    if (!epd_app_direct_pipe_active() || !g_vs.screen || !lv_obj_is_valid(g_vs.screen) ||
        !g_vs.body || !lv_obj_is_valid(g_vs.body))
    {
        vscroll_close_pipe(true, false);
        return;
    }

    uint32_t now = lv_tick_get();
    vscroll_poll_surfaces(0, 0);

    if (g_vs.dragging)
    {
        if (g_vs.dirty_scroll && (int32_t)(now - g_vs.next_present_tick) >= 0)
        {
            vscroll_sample_velocity();
            vscroll_present();
        }
        else if (!g_vs.dirty_scroll && lv_tick_elaps(g_vs.retire_tick) >= VSCROLL_RETIRE_MS)
        {
            epd_app_direct_pipe_commit();
            g_vs.retire_tick = now;
        }
        return;
    }

    if (g_vs.animating)
    {
        if ((int32_t)(now - g_vs.next_present_tick) < 0)
            return;
        uint32_t elapsed = lv_tick_elaps(g_vs.anim_start_tick);
        int32_t min_y = 0, max_y = 0;
        reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
        int32_t target = g_vs.anim_target_y;
        if (target < min_y) target = min_y;
        if (target > max_y) target = max_y;

        int32_t next_y;
        if (elapsed >= g_vs.anim_dur_ms)
        {
            next_y = target;
            g_vs.animating = false;
            g_vs.idle_since = now;
            if (g_vs.timer) lv_timer_set_period(g_vs.timer, VSCROLL_TICK_MS);
        }
        else
        {
            int32_t t_q12 = (int32_t)((elapsed * 4096u) / g_vs.anim_dur_ms);
            int32_t inv = 4096 - t_q12;
            int32_t ease_q12 = 4096 - ((inv * inv) >> 12); /* Smooth ease-out quad */
            next_y = g_vs.anim_start_y +
                     (int32_t)(((int64_t)(target - g_vs.anim_start_y) * ease_q12) >> 12);
        }
        if (next_y != g_vs.stream.scroll_y)
        {
            g_vs.stream.scroll_y = next_y;
            g_vs.scroll_fp = next_y << 8;
            vscroll_present();
        }
        else if (lv_tick_elaps(g_vs.retire_tick) >= VSCROLL_RETIRE_MS)
        {
            epd_app_direct_pipe_commit();
            g_vs.retire_tick = now;
        }
        return;
    }

    if (g_vs.coasting)
    {
        if ((int32_t)(now - g_vs.next_present_tick) < 0)
            return;
        uint32_t dt = now - g_vs.last_coast_tick;
        if (dt < VSCROLL_TICK_MS) dt = VSCROLL_TICK_MS;
        if (dt > 48u) dt = 48u;
        g_vs.last_coast_tick = now;

        int32_t min_y = 0, max_y = 0;
        reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
        g_vs.scroll_fp += (int32_t)(((int64_t)g_vs.vel_fp * (int64_t)dt) / (int32_t)VSCROLL_TICK_MS);
        int32_t next_y = (g_vs.scroll_fp + 128) >> 8;
        bool hit_edge = false;
        if (next_y <= min_y)
        {
            next_y = min_y;
            g_vs.scroll_fp = min_y << 8;
            hit_edge = true;
        }
        else if (next_y >= max_y)
        {
            next_y = max_y;
            g_vs.scroll_fp = max_y << 8;
            hit_edge = true;
        }
        for (uint32_t d = dt; d >= 6u; d = (d > VSCROLL_TICK_MS) ? (d - VSCROLL_TICK_MS) : 0u)
            g_vs.vel_fp = (g_vs.vel_fp * 93) / 100;
        if (hit_edge || vs_abs(g_vs.vel_fp) < VSCROLL_COAST_STOP_FP)
        {
            g_vs.coasting = false;
            g_vs.vel_fp = 0;
            g_vs.idle_since = now;
            if (g_vs.timer) lv_timer_set_period(g_vs.timer, VSCROLL_TICK_MS);
        }
        if (next_y != g_vs.stream.scroll_y)
        {
            g_vs.stream.scroll_y = next_y;
            vscroll_present();
        }
        else if (lv_tick_elaps(g_vs.retire_tick) >= VSCROLL_RETIRE_MS)
        {
            epd_app_direct_pipe_commit();
            g_vs.retire_tick = now;
        }
        return;
    }

    /* Warm keep-alive window: keep 11B/26W pipe hot for consecutive flicks,
     * and wait for any in-flight page bind to finish while body inv is suppressed. */
    uint32_t idle_ms = lv_tick_elaps(g_vs.idle_since);
    if (idle_ms >= VSCROLL_KEEPALIVE_MS)
    {
        bool wait_bind = (epd_reader_waiting() || g_vs.commit_pending) &&
                         idle_ms < VSCROLL_WAIT_MAX_MS;
        if (!wait_bind)
        {
            int32_t off = g_vs.stream.cur.valid ? (g_vs.stream.scroll_y - g_vs.stream.cur.y0) : 0;
            static const unsigned refresh_counts[] = {UI_FULL_REFRESH_COUNTS};
            unsigned idx = ui_settings_index(UI_SETTING_FULL_REFRESH);
            unsigned cadence = idx < (sizeof(refresh_counts) / sizeof(refresh_counts[0]))
                             ? refresh_counts[idx] : 20u;
            /* Never teleport a user stopped mid-page for periodic GC; only GC when
             * cadence >= 5 and already aligned near a natural page boundary. */
            if (cadence >= 5u && g_vs.pages_since_gc >= cadence && vs_abs(off) < 48)
            {
                g_vs.pages_since_gc = 0u;
                vscroll_close_pipe(false, true);
                epd_app_request_full_refresh();
                return;
            }
            vscroll_close_pipe(true, false);
            return;
        }
    }
    if (lv_tick_elaps(g_vs.retire_tick) >= VSCROLL_RETIRE_MS)
    {
        vscroll_pump_pack_ahead(256);
        epd_app_direct_pipe_commit();
        g_vs.retire_tick = now;
    }
}

static bool vscroll_begin(lv_obj_t *screen, lv_obj_t *reader_body,
                          reader_vscroll_commit_cb_t on_commit, void *user,
                          int dir_hint, bool *out_at_edge)
{
    if (out_at_edge) *out_at_edge = false;
    if (!screen || !reader_body) return false;
    int32_t scr_w = lv_obj_get_width(screen);
    int32_t scr_h = lv_obj_get_height(screen);
    /* Portrait 85.4 Hz Ring-LUT vscroll only (684x1216); landscape falls back cleanly. */
    if (scr_w <= 0 || scr_h <= 0 || scr_w > (int32_t)READER_VSCROLL_MAX_WIDTH || scr_w > scr_h)
        return false;

    if (g_vs.pipe_active)
    {
        if (g_vs.screen == screen && g_vs.body == reader_body && epd_app_direct_pipe_active())
        {
            g_vs.on_commit = on_commit;
            g_vs.user = user;
            vscroll_poll_surfaces(0, 0);
            bool blocked_on_nbr = false;
            if (!reader_vscroll_stream_can_move(&g_vs.stream, dir_hint, &blocked_on_nbr))
            {
                if (!blocked_on_nbr)
                {
                    if (out_at_edge) *out_at_edge = true;
                    return false;
                }
                /* Already clamped at min_y/max_y while neighbor is still rendering:
                 * close the hot pipe immediately so 71 MB/s LCDC DMA stops competing
                 * with rdview, and let lightweight pending_drag take over cleanly! */
                vscroll_close_pipe(true, false);
                return false;
            }
            if (g_vs.timer) lv_timer_set_period(g_vs.timer, VSCROLL_DRAG_POLL_MS);
            return true;
        }
        vscroll_close_pipe(true, false);
    }

#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    uint32_t begin_t0 = lv_tick_get();
#endif
    if (epd_reader_waiting()) return false;
    epd_reader_page_surface_t cur_surf;
    if (!epd_reader_current_surface(reader_body, &cur_surf) || !cur_surf.image || !cur_surf.image->data)
        return false;

    const reader_view_t *v = epd_reader_get();
    uint32_t cur_rev = v ? v->revision : 0u;
    bool reuse_rest = g_vs.rest_valid && g_vs.rest_body == reader_body &&
                      g_vs.rest_rev == cur_rev;
    bool reuse_ring = reuse_rest && g_vs.ring_bits != NULL && g_vs.col32_scratch != NULL &&
                      g_vs.vw == scr_w && g_vs.stream.cur.valid &&
                      g_vs.stream.negative == cur_surf.negative &&
                      g_vs.stream.win_bot > g_vs.stream.win_top;

    int32_t vy = reuse_rest ? g_vs.rest_vy : (cur_surf.full_picture ? 0 : cur_surf.y);
    int32_t vh = reuse_rest ? g_vs.rest_vh : (cur_surf.full_picture ? scr_h : (int32_t)cur_surf.image->header.h);
    if (vy < 0) vy = 0;
    if (vy + vh > scr_h) vh = scr_h - vy;
    if (vh <= 0) return false;
    if (reuse_ring && (g_vs.vy != vy || g_vs.vh != vh))
        reuse_ring = false;

    reader_vscroll_page_t cur_pg;
    vscroll_surface_to_page(&cur_surf, &cur_pg);

    int32_t init_off = reuse_rest ? g_vs.rest_offset_y : 0;
    int32_t forced_cur_h = reuse_rest ? g_vs.rest_cur_h : 0;
    int32_t forced_prev_h = reuse_rest ? g_vs.rest_prev_h : 0;
    int32_t forced_next_h = reuse_rest ? g_vs.rest_next_h : 0;

    /* Prepare stream & poll neighbors BEFORE allocating 350 KB ring_bits or
     * starting 71 MB/s LCDC DMA: if the requested neighbor is still rendering
     * (0 scrollable px), opening direct_pipe would show 0 movement while
     * starving PSRAM bandwidth from rdview! */
    g_vs.body = reader_body;
    g_vs.vx = 0;
    g_vs.vy = vy;
    g_vs.vw = scr_w;
    g_vs.vh = vh;
    if (reuse_ring)
    {
        reader_vscroll_stream_set_cur_pixels(&g_vs.stream, &cur_pg);
    }
    else
    {
        reader_vscroll_stream_init(&g_vs.stream, scr_w, vh, cur_surf.negative,
                                   &cur_pg, init_off, forced_cur_h);
    }
    vscroll_poll_surfaces(forced_prev_h, forced_next_h);

    bool blocked_on_nbr = false;
    if (!reader_vscroll_stream_can_move(&g_vs.stream, dir_hint, &blocked_on_nbr))
    {
        if (out_at_edge) *out_at_edge = !blocked_on_nbr;
        g_vs.body = NULL;
        reader_vscroll_stream_clear_pixels(&g_vs.stream);
        epd_reader_neighbor_release();
        return false;
    }

    if (!vscroll_alloc_buffers(scr_w))
    {
        g_vs.body = NULL;
        reader_vscroll_stream_clear_pixels(&g_vs.stream);
        epd_reader_neighbor_release();
        return false;
    }
    if (!reuse_ring)
    {
        reader_vscroll_stream_ensure_window(&g_vs.stream, g_vs.ring_bits, g_vs.col32_scratch,
                                            READER_VSCROLL_RING_WORDS);
    }

    /* 11B/26W/0pre shallow-well scroll profile: 129 ms crisp ink onset,
     * zero pre-black flash, zero ghosting, zero extra settle blink on stop. */
    if (!epd_app_direct_pipe_begin(screen, EPD_PIPE_FLAG_TURBO |
                                           EPD_PIPE_FLAG_NO_SETTLE |
                                           EPD_PIPE_FLAG_NO_POLISH))
    {
        g_vs.body = NULL;
        reader_vscroll_stream_clear_pixels(&g_vs.stream);
        epd_reader_neighbor_release();
        return false;
    }

    g_vs.pipe_active = true;
    g_vs.commit_pending = false;
    g_vs.screen = screen;
    g_vs.on_commit = on_commit;
    g_vs.user = user;
    g_vs.dirty_scroll = false;
    uint32_t now_tick = lv_tick_get();
    g_vs.commit_tick = now_tick - VSCROLL_DRAG_TICK_MS;
    g_vs.next_present_tick = now_tick;
    g_vs.last_coast_tick = now_tick;
    g_vs.retire_tick = now_tick;
    g_vs.idle_since = now_tick;
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
    g_vs.perf_begin_ms = lv_tick_elaps(begin_t0);
    g_vs.perf_frames = 0u;
    g_vs.perf_sum_ms = 0u;
    g_vs.perf_max_ms = 0u;
    g_vs.perf_pipe_max_ms = 0u;
    g_vs.perf_pack_max_ms = 0u;
    g_vs.perf_max_gap_ms = 0u;
    g_vs.perf_jank50 = 0u;
    g_vs.perf_jank80 = 0u;
    g_vs.perf_clamp_stalls = 0u;
    g_vs.perf_commits = 0u;
    g_vs.perf_moved_px = 0u;
    g_vs.perf_in_motion = false;
#endif

    /* Ensure initial scroll_y is within currently available bounds (e.g. if a
     * neighbor wasn't cached yet when resuming from rest_offset_y). */
    int32_t min_y = 0, max_y = 0;
    reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
    if (g_vs.stream.scroll_y < min_y) g_vs.stream.scroll_y = min_y;
    if (g_vs.stream.scroll_y > max_y) g_vs.stream.scroll_y = max_y;
    g_vs.scroll_fp = g_vs.stream.scroll_y << 8;

    if (!g_vs.timer)
        g_vs.timer = lv_timer_create(vscroll_timer_cb, VSCROLL_DRAG_POLL_MS, NULL);
    else
    {
        lv_timer_set_period(g_vs.timer, VSCROLL_DRAG_POLL_MS);
        lv_timer_reset(g_vs.timer);
        lv_timer_resume(g_vs.timer);
    }
    return true;
}

bool reader_vscroll_active(void)
{
    return g_vs.pipe_active && (g_vs.dragging || g_vs.coasting || g_vs.animating);
}

bool reader_vscroll_suppress_body_inv(void)
{
    return g_vs.pipe_active || g_vs.body_inv_suppress;
}

void reader_vscroll_on_page_bound(void)
{
    if (g_vs.pipe_active)
    {
        /* Old ui.bound pixels were just freed/replaced by reader_bind_body();
         * clear cached cur pointer so vscroll_poll_surfaces() re-queries safely. */
        g_vs.stream.cur.has_pixels = false;
        g_vs.stream.cur.page.pixels = NULL;
    }
}

void reader_vscroll_on_body_draw(lv_event_t *event)
{
    if (g_vs.pipe_active || !g_vs.rest_valid) return;
    if (g_vs.rest_offset_y == 0)
    {
        g_vs.rest_valid = false;
        return;
    }
    lv_obj_t *obj = lv_event_get_current_target_obj(event);
    lv_layer_t *layer = lv_event_get_layer(event);
    g_vs.rest_valid = false;
    g_vs.rest_offset_y = 0;
    g_vs.rest_body = NULL;
    if (!obj || !layer) return;

    lv_area_t obj_a;
    lv_obj_get_coords(obj, &obj_a);
    const lv_area_t *clip = &layer->_clip_area;
    bool full_cover = clip->x1 <= obj_a.x1 && clip->y1 <= obj_a.y1 &&
                      clip->x2 >= obj_a.x2 && clip->y2 >= obj_a.y2;
    if (!full_cover)
        lv_async_call(vscroll_async_invalidate_cb, obj);
}

void reader_vscroll_cancel(bool invalidate_if_offset)
{
    g_vs.touch_down = false;
    g_vs.pending_drag = false;
    g_vs.pending_dir = 0;
    g_vs.suppress_tap = false;
    g_vs.pages_since_gc = 0u;
    if (g_vs.pipe_active || g_vs.rest_valid || g_vs.ring_bits || g_vs.timer)
        vscroll_close_pipe(false, invalidate_if_offset);
}

bool reader_vscroll_animate_step(lv_obj_t *screen, lv_obj_t *reader_body,
                                 int dir,
                                 reader_vscroll_commit_cb_t on_commit, void *user)
{
    if (!dir) return false;
    bool at_edge = false;
    if (!vscroll_begin(screen, reader_body, on_commit, user, dir, &at_edge))
        return at_edge;

    int32_t min_y = 0, max_y = 0;
    reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
    /* Advance ~86% of viewport height so 2 lines remain visible for reading continuity. */
    int32_t step = (g_vs.vh * 86) / 100;
    if (step < 64) step = g_vs.vh;
    int32_t target = g_vs.stream.scroll_y + (dir > 0 ? step : -step);
    if (target < min_y) target = min_y;
    if (target > max_y) target = max_y;
    if (target == g_vs.stream.scroll_y)
    {
        bool blocked = false;
        (void)reader_vscroll_stream_can_move(&g_vs.stream, dir, &blocked);
        if (blocked)
        {
            /* Neighbor not ready yet while pipe was warm: close cleanly so caller
             * falls back to an immediate page turn instead of stalling. */
            vscroll_close_pipe(false, true);
            return false;
        }
        g_vs.idle_since = lv_tick_get();
        return true;
    }

    g_vs.dragging = false;
    g_vs.coasting = false;
    g_vs.animating = true;
    g_vs.anim_start_y = g_vs.stream.scroll_y;
    g_vs.anim_target_y = target;
    g_vs.anim_start_tick = lv_tick_get();
    g_vs.anim_dur_ms = VSCROLL_STEP_ANIM_MS;
    if (g_vs.timer)
    {
        lv_timer_set_period(g_vs.timer, VSCROLL_DRAG_POLL_MS);
        lv_timer_ready(g_vs.timer);
    }
    vscroll_present();
    return true;
}

bool reader_vscroll_handle_touch(lv_obj_t *screen, lv_obj_t *reader_body,
                                 int phase, int32_t x, int32_t y,
                                 reader_vscroll_commit_cb_t on_commit, void *user)
{
    if (!screen || !reader_body) return false;
    int32_t scr_w = lv_obj_get_width(screen);
    int32_t scr_h = lv_obj_get_height(screen);
    bool portrait = scr_w > 0 && scr_h > 0 &&
                    scr_w <= (int32_t)READER_VSCROLL_MAX_WIDTH && scr_w <= scr_h;

    if (phase == READER_TOUCH_CANCEL)
    {
        g_vs.touch_down = false;
        g_vs.pending_drag = false;
        g_vs.pending_dir = 0;
        g_vs.suppress_tap = false;
        if (g_vs.dragging)
        {
            g_vs.dragging = false;
            g_vs.vel_fp = 0;
            g_vs.idle_since = lv_tick_get();
        }
        return false;
    }

    if (phase == READER_TOUCH_DOWN)
    {
        bool safe = y >= VSCROLL_TOP_SAFE_PX && y <= scr_h - VSCROLL_BOT_SAFE_PX &&
                    x >= VSCROLL_SIDE_SAFE_PX && x <= scr_w - VSCROLL_SIDE_SAFE_PX;
        uint32_t now = lv_tick_get();
        g_vs.touch_down = safe;
        g_vs.pending_drag = false;
        g_vs.pending_dir = 0;
        g_vs.start_x = x;
        g_vs.start_y = y;
        g_vs.last_py = y;
        g_vs.cur_px = x;
        g_vs.cur_py = y;
        g_vs.last_move_tick = now;
        g_vs.last_vel_tick = now;
        g_vs.vel_fp = 0;
        g_vs.dragging = false;

        /* Touch-down while coasting or step-animating immediately halts motion
         * (just like iOS/WeRead) and suppresses accidental menu tap on lift. */
        g_vs.suppress_tap = g_vs.pipe_active && (g_vs.coasting || g_vs.animating);
        if (g_vs.coasting || g_vs.animating)
        {
            g_vs.coasting = false;
            g_vs.animating = false;
            g_vs.idle_since = now;
        }
        if (g_vs.pipe_active)
        {
            g_vs.start_scroll_y = g_vs.stream.scroll_y;
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
            g_vs.perf_in_motion = false;
#endif
        }
        return false;
    }

    if (phase == READER_TOUCH_MOVE)
    {
        if (!g_vs.touch_down && !g_vs.dragging) return false;
        if (y != g_vs.cur_py)
            g_vs.last_move_tick = lv_tick_get();
        g_vs.cur_px = x;
        g_vs.cur_py = y;
        int32_t dx = x - g_vs.start_x;
        int32_t dy = y - g_vs.start_y;
        int32_t ax = vs_abs(dx);
        int32_t ay = vs_abs(dy);

        if (!portrait)
        {
            /* Landscape fallback: let UP handler trigger vertical page turn. */
            return false;
        }

        if (g_vs.pipe_active && !epd_app_direct_pipe_active())
            vscroll_close_pipe(true, false);

        if (!g_vs.dragging)
        {
            if (ay < VSCROLL_DRAG_THRESH || ay < ax)
                return false;
            int dir_hint = dy < 0 ? +1 : -1;
            bool at_edge = false;
            if (!vscroll_begin(screen, reader_body, on_commit, user, dir_hint, &at_edge))
            {
                if (at_edge)
                {
                    /* At BOF/EOF in this direction: re-anchor so reversing finger
                     * engages immediately without spinning pending_drag. */
                    g_vs.pending_drag = false;
                    g_vs.pending_dir = 0;
                    g_vs.start_y = y;
                    g_vs.suppress_tap = true;
                    return true;
                }
                /* Waiting on a brief status refresh, cold open, or neighbor render:
                 * poll lightly with ZERO LCDC DMA so rdview runs at full speed and
                 * jump directly to start_y - cur_py the instant it becomes ready! */
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
                if (!g_vs.pending_drag)
                    g_vs.perf_pending_start = lv_tick_get();
#endif
                g_vs.pending_drag = true;
                g_vs.pending_dir = (int8_t)dir_hint;
                g_vs.suppress_tap = true;
                g_vs.screen = screen;
                g_vs.body = reader_body;
                g_vs.on_commit = on_commit;
                g_vs.user = user;
                if (!g_vs.timer)
                    g_vs.timer = lv_timer_create(vscroll_timer_cb, VSCROLL_PENDING_POLL_MS, NULL);
                else
                {
                    lv_timer_set_period(g_vs.timer, VSCROLL_PENDING_POLL_MS);
                    lv_timer_resume(g_vs.timer);
                }
                return true;
            }
            g_vs.pending_drag = false;
            g_vs.pending_dir = 0;
            g_vs.dragging = true;
            g_vs.suppress_tap = true;
            g_vs.start_scroll_y = g_vs.stream.scroll_y;
            /* Preserve touch-down start_y so Frame 0 moves immediately by full dy! */
            g_vs.last_py = y;
            g_vs.last_vel_tick = lv_tick_get();
            g_vs.last_move_tick = g_vs.last_vel_tick;
            g_vs.vel_fp = 0;
        }

        int32_t min_y = 0, max_y = 0;
        reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
        int32_t raw_target = g_vs.start_scroll_y + (g_vs.start_y - y);
        int32_t target = raw_target;
        if (target < min_y) target = min_y;
        if (target > max_y) target = max_y;
        if (target != raw_target)
        {
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
            if ((raw_target > max_y && !g_vs.stream.next_edge) ||
                (raw_target < min_y && !g_vs.stream.prev_edge))
                ++g_vs.perf_clamp_stalls;
#endif
            /* Re-anchor at boundary so reversing finger responds immediately. */
            g_vs.start_scroll_y = target;
            g_vs.start_y = y;
        }

        if (target != g_vs.stream.scroll_y || g_vs.stream.win_bot <= g_vs.stream.win_top)
        {
            g_vs.stream.scroll_y = target;
            g_vs.scroll_fp = target << 8;
            g_vs.dirty_scroll = true;
            /* Defer present out of lv_indev_read()'s continue_reading drain loop!
             * epd_input_read() drains all queued touch samples in <50 us to the
             * exact live finger Y, then lv_timer_handler() runs immediately in
             * the SAME main-loop turn (0 ms FIFO backlog, zero stale frames!). */
            if (g_vs.timer && (int32_t)(lv_tick_get() - g_vs.next_present_tick) >= 0)
                lv_timer_ready(g_vs.timer);
        }
        return true;
    }

    if (phase == READER_TOUCH_UP)
    {
        bool was_down = g_vs.touch_down;
        bool was_dragging = g_vs.dragging;
        bool was_pending = g_vs.pending_drag;
        bool suppress = g_vs.suppress_tap;
        g_vs.touch_down = false;
        g_vs.dragging = false;
        g_vs.pending_drag = false;
        g_vs.suppress_tap = false;

        if (was_dragging)
        {
            if (y != g_vs.cur_py)
            {
                g_vs.cur_py = y;
                g_vs.last_move_tick = lv_tick_get();
                int32_t min_y = 0, max_y = 0;
                reader_vscroll_stream_bounds(&g_vs.stream, &min_y, &max_y);
                int32_t target = g_vs.start_scroll_y + (g_vs.start_y - y);
                if (target < min_y) target = min_y;
                if (target > max_y) target = max_y;
                if (target != g_vs.stream.scroll_y)
                {
                    g_vs.stream.scroll_y = target;
                    g_vs.scroll_fp = target << 8;
                    g_vs.dirty_scroll = true;
                }
            }
            vscroll_sample_velocity();
            uint32_t now = lv_tick_get();
            if (lv_tick_elaps(g_vs.last_move_tick) > VSCROLL_STOP_PAUSE_MS)
                g_vs.vel_fp = 0;

            if (g_vs.dirty_scroll)
                vscroll_present();

            if (g_vs.timer) lv_timer_set_period(g_vs.timer, VSCROLL_TICK_MS);
            if (vs_abs(g_vs.vel_fp) >= VSCROLL_FLING_MIN_FP)
            {
                g_vs.coasting = true;
                g_vs.last_coast_tick = now;
                g_vs.scroll_fp = g_vs.stream.scroll_y << 8;
                if (g_vs.timer)
                {
                    lv_timer_set_period(g_vs.timer, VSCROLL_DRAG_POLL_MS);
                    lv_timer_ready(g_vs.timer);
                }
            }
            else
            {
                g_vs.vel_fp = 0;
                g_vs.idle_since = now;
                if (g_vs.timer) lv_timer_set_period(g_vs.timer, VSCROLL_TICK_MS);
            }
            return true;
        }

        if (was_pending)
        {
            int8_t pdir = g_vs.pending_dir;
            g_vs.pending_dir = 0;
            if (g_vs.timer && !g_vs.pipe_active) lv_timer_pause(g_vs.timer);
            /* If the current page is already settled and only the neighbor page
             * is still rendering, a decisive flick turns 1 page at INTERACTIVE
             * priority instead of dropping the swipe. Never fire while an open
             * or turn is already in flight (would drop the initial page!). */
            int32_t dx = x - g_vs.start_x;
            int32_t dy = y - g_vs.start_y;
            epd_reader_page_surface_t cur_chk;
            if (on_commit && !epd_reader_waiting() &&
                epd_reader_current_surface(reader_body, &cur_chk) &&
                cur_chk.image && cur_chk.image->data &&
                vs_abs(dy) >= 48 && vs_abs(dy) > vs_abs(dx))
            {
                int dir = dy < 0 ? +1 : -1;
                if (!pdir || dir == pdir)
                {
                    g_vs.rest_valid = false;
                    g_vs.rest_offset_y = 0;
#if (defined(EPD_DEBUG_CONSOLE) && EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED)
                    rt_kprintf("vscroll_pending_fb dir=%d wait_ms=%lu\n",
                               dir, (unsigned long)lv_tick_elaps(g_vs.perf_pending_start));
#endif
                    on_commit(dir, user);
                }
            }
            return true;
        }

        if (suppress) return true;

        /* Landscape fallback: vertical swipe turns page cleanly. */
        if (!portrait && was_down)
        {
            int32_t dx = x - g_vs.start_x;
            int32_t dy = y - g_vs.start_y;
            if (vs_abs(dy) >= 48 && vs_abs(dy) > vs_abs(dx))
            {
                if (on_commit) on_commit(dy < 0 ? +1 : -1, user);
                return true;
            }
        }
        return false;
    }

    return false;
}

#endif /* !READER_VSCROLL_HOST_ONLY */
