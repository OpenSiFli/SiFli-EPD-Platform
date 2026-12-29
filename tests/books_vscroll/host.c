/* SPDX-License-Identifier: Apache-2.0 */
#include "reader_vscroll.h"
#include "reader_gesture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++g_failures; \
    } \
} while (0)

static bool ring_get_bit(const uint64_t *ring, uint16_t ring_words, int32_t x, int32_t wy)
{
    uint32_t ring_mask = ((uint32_t)ring_words << 6) - 1u;
    uint32_t ry = (uint32_t)wy & ring_mask;
    uint32_t rw = ry >> 6;
    uint32_t bit = ry & 63u;
    return ((ring[(size_t)x * ring_words + rw] >> bit) & 1ull) != 0ull;
}

static void make_striped_page(uint8_t *buf, int32_t w, int32_t h, bool negative,
                              int32_t ink_y0, int32_t ink_y1, uint8_t tag_x)
{
    memset(buf, negative ? 0u : 255u, (size_t)w * (size_t)h);
    uint8_t ink = negative ? 255u : 0u;
    for (int32_t y = ink_y0; y < ink_y1 && y < h; ++y)
    {
        if ((y & 3) == 0)
        {
            buf[(size_t)y * (size_t)w + tag_x] = ink;
            buf[(size_t)y * (size_t)w + (w - 1 - tag_x)] = ink;
        }
    }
}

static void test_measure_height(void)
{
    const int32_t W = 128, H = 1106;
    uint8_t *pix = (uint8_t *)malloc((size_t)W * (size_t)H);
    CHECK(pix != NULL);

    /* Normal full text page (ink down to row 1070) */
    make_striped_page(pix, W, H, false, 12, 1072, 10);
    reader_vscroll_page_t p = {
        .pixels = pix, .stride = W, .width = W, .height = H,
        .off_x = 16, .full_picture = false, .negative = false
    };
    /* Initial resting page keeps exact full height -> zero Frame-0 pop */
    CHECK(reader_vscroll_measure_height(&p, H, true) == H);
    /* Incoming full text page trims only excess tail down to ink_bot + 1 + 28 */
    int32_t h_full = reader_vscroll_measure_height(&p, H, false);
    CHECK(h_full >= 1096 && h_full <= H);

    /* Short chapter-end page (ink ends at row 360) trims 700+ px void */
    make_striped_page(pix, W, H, false, 12, 361, 10);
    CHECK(reader_vscroll_measure_height(&p, H, true) == H);
    int32_t h_short = reader_vscroll_measure_height(&p, H, false);
    CHECK(h_short == 361 + 64);

    /* Dark mode short page behaves identically */
    make_striped_page(pix, W, H, true, 12, 361, 10);
    p.negative = true;
    CHECK(reader_vscroll_measure_height(&p, H, false) == 361 + 64);

    /* Blank page gets bounded non-zero height */
    memset(pix, 255u, (size_t)W * (size_t)H);
    p.negative = false;
    int32_t h_blank = reader_vscroll_measure_height(&p, H, false);
    CHECK(h_blank >= 240 && h_blank < H);

    /* Full-picture / PDF / comic page keeps full height (+12 px gap when incoming) */
    p.full_picture = true;
    CHECK(reader_vscroll_measure_height(&p, H, true) == H);
    CHECK(reader_vscroll_measure_height(&p, H, false) == H + 12);

    free(pix);
}

static void test_pack_band_crisp_night_and_wrap(void)
{
    const uint16_t VW = 96;
    const uint16_t RW = READER_VSCROLL_RING_WORDS; /* 32 -> 2048 px */
    uint64_t *ring = (uint64_t *)calloc((size_t)VW * RW, sizeof(uint64_t));
    uint32_t *col32 = (uint32_t *)calloc(VW, sizeof(uint32_t));
    uint8_t *pix = (uint8_t *)malloc(64u * 200u);
    CHECK(ring && col32 && pix);

    /* Day mode: off_x = 16, width = 64 inside VW = 96; cross ring wraparound at 2048 */
    make_striped_page(pix, 64, 200, false, 0, 200, 5);
    reader_vscroll_page_t p = {
        .pixels = pix, .stride = 64, .width = 64, .height = 200,
        .off_x = 16, .full_picture = false, .negative = false
    };
    int32_t page_y0 = 1980; /* crosses 2048 wrap boundary! */
    int32_t page_y1 = page_y0 + 200;
    /* Pack in two unaligned bands to verify chunk_mask preserves neighbor bits */
    reader_vscroll_pack_band(ring, col32, VW, RW, false, &p, page_y0, page_y1, 1973, 2055);
    reader_vscroll_pack_band(ring, col32, VW, RW, false, &p, page_y0, page_y1, 2055, 2190);

    for (int32_t wy = 1973; wy < 2190; ++wy)
    {
        /* Left/right margins outside [16..79] must be pure white paper (1) */
        CHECK(ring_get_bit(ring, RW, 0, wy) == true);
        CHECK(ring_get_bit(ring, RW, 15, wy) == true);
        CHECK(ring_get_bit(ring, RW, 80, wy) == true);
        CHECK(ring_get_bit(ring, RW, 95, wy) == true);

        if (wy < page_y0 || wy >= page_y1)
        {
            CHECK(ring_get_bit(ring, RW, 16 + 5, wy) == true);
        }
        else
        {
            int32_t ly = wy - page_y0;
            bool expect_white = ((ly & 3) != 0);
            CHECK(ring_get_bit(ring, RW, 16 + 5, wy) == expect_white);
            CHECK(ring_get_bit(ring, RW, 16 + 63 - 5, wy) == expect_white);
            CHECK(ring_get_bit(ring, RW, 16 + 20, wy) == true);
        }
    }

    /* Dark/Negative mode: paper = black (0), ink = white (1) */
    make_striped_page(pix, 64, 200, true, 0, 200, 7);
    p.negative = true;
    reader_vscroll_pack_band(ring, col32, VW, RW, true, &p, -50, 150, -60, 160);
    for (int32_t wy = -60; wy < 160; ++wy)
    {
        CHECK(ring_get_bit(ring, RW, 0, wy) == false);
        if (wy < -50 || wy >= 150)
            CHECK(ring_get_bit(ring, RW, 16 + 7, wy) == false);
        else
        {
            int32_t ly = wy - (-50);
            bool expect_white = ((ly & 3) == 0);
            CHECK(ring_get_bit(ring, RW, 16 + 7, wy) == expect_white);
        }
    }

    /* Full-picture 8x8 Bayer dithering: mid-gray (128) produces ~50% white/black mix */
    memset(pix, 128u, 64u * 64u);
    reader_vscroll_page_t pic = {
        .pixels = pix, .stride = 64, .width = 64, .height = 64,
        .off_x = 0, .full_picture = true, .negative = false
    };
    reader_vscroll_pack_band(ring, col32, VW, RW, false, &pic, 100, 164, 100, 164);
    int white_cnt = 0;
    for (int32_t y = 100; y < 164; ++y)
        for (int32_t x = 0; x < 64; ++x)
            if (ring_get_bit(ring, RW, x, y)) ++white_cnt;
    CHECK(white_cnt > 1800 && white_cnt < 2300);

    free(pix);
    free(col32);
    free(ring);
}

static void test_pack_band_bit_exact_transpose(void)
{
    /* Exhaustively verify 32x32 transpose packer against bit-by-bit scalar reference
     * on real portrait width (684, non-multiple of 32), odd off_x=13, unaligned wy! */
    const uint16_t VW = 684;
    const uint16_t RW = READER_VSCROLL_RING_WORDS;
    const int32_t PW = 651, PH = 197, OFF_X = 13;
    const int32_t PY0 = 1048569; /* unaligned mod 64 */
    const int32_t PY1 = PY0 + PH;
    uint64_t *ring = (uint64_t *)malloc((size_t)VW * RW * sizeof(uint64_t));
    uint32_t *col32 = (uint32_t *)calloc(VW, sizeof(uint32_t));
    uint8_t *pix = (uint8_t *)malloc((size_t)PW * (size_t)PH);
    CHECK(ring && col32 && pix);

    uint32_t seed = 0x12345678u;
    for (int32_t i = 0; i < PW * PH; ++i)
    {
        seed = seed * 1664525u + 1013904223u;
        pix[i] = (uint8_t)(seed >> 24);
    }

    for (int neg = 0; neg <= 1; ++neg)
    {
        /* Pre-fill sentinel pattern to ensure un-written rows remain untouched! */
        memset(ring, 0xA5, (size_t)VW * RW * sizeof(uint64_t));
        reader_vscroll_page_t p = {
            .pixels = pix, .stride = PW, .width = PW, .height = PH,
            .off_x = OFF_X, .full_picture = false, .negative = (neg != 0)
        };
        /* Pack in 3 unaligned slices covering margins above, inside, and below page */
        reader_vscroll_pack_band(ring, col32, VW, RW, neg != 0, &p, PY0, PY1, PY0 - 11, PY0 + 23);
        reader_vscroll_pack_band(ring, col32, VW, RW, neg != 0, &p, PY0, PY1, PY0 + 23, PY0 + 157);
        reader_vscroll_pack_band(ring, col32, VW, RW, neg != 0, &p, PY0, PY1, PY0 + 157, PY1 + 17);

        for (int32_t wy = PY0 - 11; wy < PY1 + 17; ++wy)
        {
            for (int32_t x = 0; x < VW; ++x)
            {
                bool expected;
                if (wy < PY0 || wy >= PY1 || x < OFF_X || x >= OFF_X + PW)
                    expected = (neg == 0);
                else
                    expected = (pix[(size_t)(wy - PY0) * (size_t)PW + (size_t)(x - OFF_X)] & 0x80u) != 0u;
                bool got = ring_get_bit(ring, RW, x, wy);
                if (got != expected)
                {
                    CHECK(got == expected);
                    goto done_exact;
                }
            }
        }
    }

done_exact:
    free(pix);
    free(col32);
    free(ring);
}

static void test_stream_sliding_commits_and_bounds(void)
{
    const int32_t VW = 128, VH = 1106;
    const uint16_t RW = READER_VSCROLL_RING_WORDS;
    uint64_t *ring = (uint64_t *)calloc((size_t)VW * RW, sizeof(uint64_t));
    uint32_t *col32 = (uint32_t *)calloc(VW, sizeof(uint32_t));

    uint8_t *p[4];
    reader_vscroll_page_t pg[4];
    for (int i = 0; i < 4; ++i)
    {
        p[i] = (uint8_t *)malloc((size_t)VW * (size_t)VH);
        make_striped_page(p[i], VW, VH, false, 0, VH, (uint8_t)(4 + i * 10));
        pg[i] = (reader_vscroll_page_t){
            .pixels = p[i], .stride = VW, .width = VW, .height = VH,
            .off_x = 0, .full_picture = false, .negative = false
        };
    }

    /* Start on Page 1 (BOF = prev_edge true, next = Page 2) */
    reader_vscroll_stream_t s;
    reader_vscroll_stream_init(&s, VW, VH, false, &pg[0], 0, 0);
    reader_vscroll_stream_set_prev(&s, NULL, true, 0);
    reader_vscroll_stream_set_next(&s, &pg[1], false, 0);

    int32_t min_y = 0, max_y = 0;
    reader_vscroll_stream_bounds(&s, &min_y, &max_y);
    CHECK(min_y == s.cur.y0);
    CHECK(max_y == s.next.y1 - VH);

    reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
    CHECK(s.win_top == s.cur.y0);
    CHECK(s.win_bot >= s.cur.y0 + VH);

    /* Scroll down just BEFORE midpoint + 64 hysteresis -> must NOT commit yet */
    int32_t cur_y0 = s.cur.y0;
    int32_t cur_y1 = s.cur.y1;
    s.scroll_y = cur_y1 - (VH / 2) + 63;
    CHECK(reader_vscroll_stream_check_commit(&s) == 0);

    /* 1 px further -> commits +1 cleanly with continuous world_y! */
    s.scroll_y = cur_y1 - (VH / 2) + 64;
    reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
    CHECK(reader_vscroll_stream_check_commit(&s) == +1);
    CHECK(s.prev.valid && s.prev.y0 == cur_y0 && s.prev.y1 == cur_y1);
    CHECK(s.cur.valid && s.cur.y0 == cur_y1);
    CHECK(!s.cur.has_pixels && !s.prev.has_pixels);

    /* Immediately after +1 commit, wiggling back 10 px must NOT thrash back to -1 */
    s.scroll_y -= 10;
    CHECK(reader_vscroll_stream_check_commit(&s) == 0);

    /* While commit is pending (all has_pixels == false), bounds stay inside packed win! */
    reader_vscroll_stream_bounds(&s, &min_y, &max_y);
    CHECK(min_y == s.win_top);
    CHECK(max_y == s.win_bot - VH);
    CHECK(s.scroll_y >= min_y && s.scroll_y <= max_y);

    /* Re-pin Page 2 as cur, Page 1 as prev, Page 3 as next */
    reader_vscroll_stream_set_cur_pixels(&s, &pg[1]);
    reader_vscroll_stream_set_prev(&s, &pg[0], false, 0);
    reader_vscroll_stream_set_next(&s, &pg[2], false, 0);
    CHECK(s.prev.y0 == cur_y0 && s.prev.y1 == cur_y1);
    CHECK(s.next.y0 == s.cur.y1);

    /* Scroll forward into Page 3, verify ring pixels at boundary match Page 2 & Page 3 */
    s.scroll_y = s.cur.y1 - 200;
    reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
    /* Row 4 px above seam belongs to Page 2 (tag_x = 14); row 4 px below belongs to Page 3 (tag_x = 24) */
    CHECK(ring_get_bit(ring, RW, 14, s.cur.y1 - 6) == false ||
          ring_get_bit(ring, RW, 14, s.cur.y1 - 5) == false ||
          ring_get_bit(ring, RW, 14, s.cur.y1 - 4) == false ||
          ring_get_bit(ring, RW, 14, s.cur.y1 - 3) == false);
    CHECK(ring_get_bit(ring, RW, 24, s.cur.y1) == false);
    CHECK(ring_get_bit(ring, RW, 14, s.cur.y1) == true);

    /* Scroll BACK UP across Page 1 boundary -> commits -1 cleanly! */
    s.scroll_y = s.cur.y0 - (VH / 2) - 65;
    CHECK(reader_vscroll_stream_check_commit(&s) == -1);
    CHECK(s.cur.y0 == cur_y0 && s.cur.y1 == cur_y1);
    CHECK(s.next.valid && s.next.y0 == cur_y1);

    /* EOF short page clamp: must not scroll blank void past EOF */
    reader_vscroll_stream_init(&s, VW, VH, false, &pg[2], 0, 0);
    reader_vscroll_stream_set_prev(&s, &pg[1], false, 0);
    reader_vscroll_stream_set_next(&s, NULL, true, 0);
    reader_vscroll_stream_bounds(&s, &min_y, &max_y);
    CHECK(min_y == s.prev.y0);
    CHECK(max_y == s.cur.y1 - VH);

    /* Mid-page rest resume (negative & positive offset_y) preserves exact geometry */
    reader_vscroll_stream_init(&s, VW, VH, false, &pg[1], -220, VH);
    reader_vscroll_stream_set_prev(&s, &pg[0], false, VH);
    reader_vscroll_stream_set_next(&s, &pg[2], false, VH);
    CHECK(s.scroll_y == s.cur.y0 - 220);
    reader_vscroll_stream_bounds(&s, &min_y, &max_y);
    CHECK(s.scroll_y >= min_y && s.scroll_y <= max_y);

    for (int i = 0; i < 4; ++i) free(p[i]);
    free(col32);
    free(ring);
}

static void test_vscroll_gestures(void)
{
    reader_view_touch_t t;
    reader_view_touch_reset(&t);

    /* Unlocked VSCROLL (tap_zone = 4): swipe UP must NOT open menu */
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 340, 800, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_MOVE, 340, 650, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 340, 600, 684, 1216, 4u, true) == READER_TOUCH_NONE);

    /* Unlocked VSCROLL: swipe DOWN must NOT open AI companion */
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 340, 400, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 340, 600, 684, 1216, 4u, true) == READER_TOUCH_NONE);

    /* Unlocked VSCROLL: center tap opens settings menu */
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 342, 608, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 344, 610, 684, 1216, 4u, true) == READER_TOUCH_SETTINGS);

    /* Unlocked VSCROLL: top/left tap -> PREVIOUS, bottom/right tap -> NEXT */
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 342, 160, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 342, 160, 684, 1216, 4u, true) == READER_TOUCH_PREVIOUS);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 342, 1020, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 342, 1020, 684, 1216, 4u, true) == READER_TOUCH_NEXT);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 80, 600, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 80, 600, 684, 1216, 4u, true) == READER_TOUCH_PREVIOUS);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 600, 600, 684, 1216, 4u, true) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 600, 600, 684, 1216, 4u, true) == READER_TOUCH_NEXT);

    /* Touch-LOCKED VSCROLL: swipe UP STILL opens menu so user is never trapped! */
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_DOWN, 340, 800, 684, 1216, 4u, false) == READER_TOUCH_NONE);
    CHECK(books_gesture_update_ex(&t, READER_TOUCH_UP, 340, 600, 684, 1216, 4u, false) == READER_TOUCH_SETTINGS);
}

static void test_stream_delta_pack_and_pin_release(void)
{
    /* Verify 4096 px (64-word) ring delta-packing & neighbor pin-release invariants:
     * 1) Packing cur + next into ring and releasing next.has_pixels keeps bounds()
     *    full through next.y1 (never shrinks max_y backward).
     * 2) Overlapping scroll inside ensure_window() delta-packs ONLY the newly
     *    exposed edge without discarding/blanking already-packed ring rows.
     * 3) Crossing page boundary (check_commit() == +1) keeps max_y >= cur.y1 - vh
     *    even while cur.has_pixels == false waiting for background rebind. */
    const int32_t VW = 128, VH = 1106;
    const uint16_t RW = READER_VSCROLL_RING_WORDS;
    CHECK(RW == 64u);
    uint64_t *ring = (uint64_t *)calloc((size_t)VW * RW, sizeof(uint64_t));
    uint32_t *col32 = (uint32_t *)calloc(VW, sizeof(uint32_t));
    CHECK(ring && col32);

    uint8_t *p[3];
    reader_vscroll_page_t pg[3];
    for (int i = 0; i < 3; ++i)
    {
        p[i] = (uint8_t *)malloc((size_t)VW * (size_t)VH);
        make_striped_page(p[i], VW, VH, false, 0, VH, (uint8_t)(8 + i * 16));
        pg[i] = (reader_vscroll_page_t){
            .pixels = p[i], .stride = VW, .width = VW, .height = VH,
            .off_x = 0, .full_picture = false, .negative = false
        };
    }

    reader_vscroll_stream_t s;
    reader_vscroll_stream_init(&s, VW, VH, false, &pg[0], 0, 0);
    reader_vscroll_stream_set_prev(&s, NULL, true, 0);
    reader_vscroll_stream_set_next(&s, &pg[1], false, 0);
    reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
    CHECK(s.win_top == s.cur.y0 && s.win_bot > s.cur.y1);

    /* Pack entire next page via overlapping jumps without losing Page 0 top rows */
    s.scroll_y = s.next.y1 - VH;
    reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
    CHECK(s.win_top == s.cur.y0 && s.win_bot == s.next.y1);
    /* Page 0 row 0 (tag_x=8) AND Page 1 last stripe (tag_x=24) both live in ring */
    CHECK(ring_get_bit(ring, RW, 8, s.cur.y0) == false);
    CHECK(ring_get_bit(ring, RW, 24, s.next.y0) == false);

    /* Simulate releasing next's 831 KB L8 pin after packing into 1-bit ring */
    s.next.has_pixels = false;
    s.next.page.pixels = NULL;
    int32_t min_y = 0, max_y = 0;
    reader_vscroll_stream_bounds(&s, &min_y, &max_y);
    CHECK(min_y == s.cur.y0);
    CHECK(max_y == s.next.y1 - VH);

    /* Commit +1 into Page 1 while all L8 pins are cleared: bounds MUST NOT shrink! */
    int32_t p1_y1 = s.next.y1;
    CHECK(reader_vscroll_stream_check_commit(&s) == +1);
    CHECK(!s.cur.has_pixels && !s.prev.has_pixels && !s.next.has_pixels);
    reader_vscroll_stream_bounds(&s, &min_y, &max_y);
    CHECK(max_y == p1_y1 - VH);

    /* Attach Page 2 as next while prev/cur still have no L8 pins: overlapping
     * ensure_window() must delta-pack ONLY [p1_y1, nb) and keep Page 0/1 intact! */
    reader_vscroll_stream_set_next(&s, &pg[2], false, 0);
    s.scroll_y = p1_y1 - VH + 200;
    reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
    CHECK(s.win_bot > p1_y1);
    CHECK(ring_get_bit(ring, RW, 24, s.cur.y0) == false);
    CHECK(ring_get_bit(ring, RW, 40, s.next.y0) == false);

    for (int i = 0; i < 3; ++i) free(p[i]);
    free(col32);
    free(ring);
}

static void test_stream_short_page_no_deadlock(void)
{
    /* Regression for the real-hardware 30-min stress deadlock where ANY short
     * page (< vh/2 + 64 = 620 px, e.g. EPUB chapter-end 1-line page or TXT
     * pre-chapter page) could never satisfy mid_y >= cur.y1 + 64 before max_y!
     * Test:
     * 1) Full P0 -> Short P1 (240 px) -> Short P2 (240 px) -> Full P3 (1112 px).
     * 2) Forward scroll must commit P0->P1->P2->P3 without deadlocking.
     * 3) Immediate 10 px reverse wiggle after each commit must NOT ping-pong.
     * 4) Full backward scroll P3->P2->P1->P0 must retreat cleanly without deadlock. */
    const int32_t VW = 128, VH = 1112;
    const uint16_t RW = READER_VSCROLL_RING_WORDS;
    uint64_t *ring = (uint64_t *)calloc((size_t)VW * RW, sizeof(uint64_t));
    uint32_t *col32 = (uint32_t *)calloc(VW, sizeof(uint32_t));
    CHECK(ring && col32);

    uint8_t *p[4];
    reader_vscroll_page_t pg[4];
    const int32_t ink_end[4] = { VH, 120, 90, VH }; /* P1 & P2 measure as 240 px (VSCROLL_MIN_PAGE_H) */
    for (int i = 0; i < 4; ++i)
    {
        p[i] = (uint8_t *)malloc((size_t)VW * (size_t)VH);
        make_striped_page(p[i], VW, VH, false, 0, ink_end[i], (uint8_t)(8 + i * 16));
        pg[i] = (reader_vscroll_page_t){
            .pixels = p[i], .stride = VW, .width = VW, .height = VH,
            .off_x = 0, .full_picture = false, .negative = false
        };
    }

    reader_vscroll_stream_t s;
    reader_vscroll_stream_init(&s, VW, VH, false, &pg[0], 0, 0);
    reader_vscroll_stream_set_prev(&s, NULL, true, 0);
    reader_vscroll_stream_set_next(&s, &pg[1], false, 0);
    CHECK(s.cur.y1 - s.cur.y0 == VH);
    CHECK(s.next.y1 - s.next.y0 == 240);

    int cur_idx = 0;
    int32_t min_y = 0, max_y = 0;
    for (int step = 0; step < 80 && cur_idx < 3; ++step)
    {
        reader_vscroll_stream_bounds(&s, &min_y, &max_y);
        int32_t next_y = s.scroll_y + 40;
        if (next_y > max_y) next_y = max_y;
        s.scroll_y = next_y;
        reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
        int dir = reader_vscroll_stream_check_commit(&s);
        CHECK(dir != -1);
        if (dir == +1)
        {
            ++cur_idx;
            /* Re-pin cur + neighbors immediately */
            reader_vscroll_stream_set_cur_pixels(&s, &pg[cur_idx]);
            reader_vscroll_stream_set_prev(&s, &pg[cur_idx - 1], false, 0);
            if (cur_idx + 1 < 4)
                reader_vscroll_stream_set_next(&s, &pg[cur_idx + 1], false, 0);
            else
                reader_vscroll_stream_set_next(&s, NULL, true, 0);
            /* Immediate 10 px reverse wiggle must NOT ping-pong back to -1! */
            int32_t saved_y = s.scroll_y;
            s.scroll_y -= 10;
            CHECK(reader_vscroll_stream_check_commit(&s) == 0);
            s.scroll_y = saved_y;
            CHECK(reader_vscroll_stream_check_commit(&s) == 0);
        }
    }
    CHECK(cur_idx == 3);

    /* Now scroll all the way BACK UP from P3 through short P2 & short P1 to P0! */
    for (int step = 0; step < 120 && cur_idx > 0; ++step)
    {
        reader_vscroll_stream_bounds(&s, &min_y, &max_y);
        int32_t next_y = s.scroll_y - 40;
        if (next_y < min_y) next_y = min_y;
        s.scroll_y = next_y;
        reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
        int dir = reader_vscroll_stream_check_commit(&s);
        CHECK(dir != +1);
        if (dir == -1)
        {
            --cur_idx;
            reader_vscroll_stream_set_cur_pixels(&s, &pg[cur_idx]);
            reader_vscroll_stream_set_next(&s, &pg[cur_idx + 1], false, 0);
            if (cur_idx > 0)
                reader_vscroll_stream_set_prev(&s, &pg[cur_idx - 1], false, 0);
            else
                reader_vscroll_stream_set_prev(&s, NULL, true, 0);
            /* Immediate 10 px forward wiggle must NOT ping-pong back to +1! */
            int32_t saved_y = s.scroll_y;
            s.scroll_y += 10;
            CHECK(reader_vscroll_stream_check_commit(&s) == 0);
            s.scroll_y = saved_y;
            CHECK(reader_vscroll_stream_check_commit(&s) == 0);
        }
    }
    CHECK(cur_idx == 0);

    /* Cold-start directly on P3 (no prior ring window above P2) and scroll UP
     * through consecutive short pages P2 & P1 all the way to P0! */
    memset(ring, 0, (size_t)VW * RW * sizeof(uint64_t));
    reader_vscroll_stream_init(&s, VW, VH, false, &pg[3], 0, 0);
    reader_vscroll_stream_set_prev(&s, &pg[2], false, 0);
    reader_vscroll_stream_set_next(&s, NULL, true, 0);
    cur_idx = 3;
    for (int step = 0; step < 120 && cur_idx > 0; ++step)
    {
        reader_vscroll_stream_bounds(&s, &min_y, &max_y);
        int32_t next_y = s.scroll_y - 40;
        if (next_y < min_y) next_y = min_y;
        s.scroll_y = next_y;
        reader_vscroll_stream_ensure_window(&s, ring, col32, RW);
        int dir = reader_vscroll_stream_check_commit(&s);
        CHECK(dir != +1);
        if (dir == -1)
        {
            --cur_idx;
            reader_vscroll_stream_set_cur_pixels(&s, &pg[cur_idx]);
            reader_vscroll_stream_set_next(&s, &pg[cur_idx + 1], false, 0);
            if (cur_idx > 0)
                reader_vscroll_stream_set_prev(&s, &pg[cur_idx - 1], false, 0);
            else
                reader_vscroll_stream_set_prev(&s, NULL, true, 0);
        }
    }
    CHECK(cur_idx == 0);

    for (int i = 0; i < 4; ++i) free(p[i]);
    free(col32);
    free(ring);
}

static void test_stream_can_move_missing_neighbor_vs_edge(void)
{
    enum { VW = 684, VH = 1080 };
    uint8_t *cur_buf = (uint8_t *)malloc((size_t)VW * VH);
    uint8_t *nbr_buf = (uint8_t *)malloc((size_t)VW * VH);
    CHECK(cur_buf && nbr_buf);
    memset(cur_buf, 0xFF, (size_t)VW * VH);
    memset(nbr_buf, 0xFF, (size_t)VW * VH);
    /* Paint text lines so measure_height keeps full VH. */
    memset(cur_buf + (size_t)(VH - 20) * VW + 40, 0x00, 120);
    memset(nbr_buf + (size_t)(VH - 20) * VW + 40, 0x00, 120);

    reader_vscroll_page_t cur = { .pixels = cur_buf, .stride = VW, .width = VW, .height = VH };
    reader_vscroll_page_t nbr = { .pixels = nbr_buf, .stride = VW, .width = VW, .height = VH };
    reader_vscroll_stream_t s;
    bool blocked = false;

    /* 1. Fresh book open / post-sleep evicted neighbors: neither prev nor next ready.
     *    Must report can_move == false AND blocked_on_neighbor == true in BOTH
     *    directions so vscroll_begin does NOT open 71 MB/s LCDC DMA for 0 px! */
    reader_vscroll_stream_init(&s, VW, VH, false, &cur, 0, 0);
    CHECK(!reader_vscroll_stream_can_move(&s, +1, &blocked));
    CHECK(blocked);
    CHECK(!reader_vscroll_stream_can_move(&s, -1, &blocked));
    CHECK(blocked);
    CHECK(!reader_vscroll_stream_can_move(&s, 0, &blocked));
    CHECK(blocked);

    /* 2. Real BOF / EOF edges: can_move == false AND blocked_on_neighbor == false. */
    reader_vscroll_stream_set_prev(&s, NULL, true, 0);
    CHECK(!reader_vscroll_stream_can_move(&s, -1, &blocked));
    CHECK(!blocked);
    CHECK(!reader_vscroll_stream_can_move(&s, +1, &blocked));
    CHECK(blocked);

    reader_vscroll_stream_set_next(&s, NULL, true, 0);
    CHECK(!reader_vscroll_stream_can_move(&s, +1, &blocked));
    CHECK(!blocked);
    CHECK(!reader_vscroll_stream_can_move(&s, 0, &blocked));
    CHECK(!blocked);

    /* 3. Once next neighbor renders, forward scroll immediately unlocks! */
    reader_vscroll_stream_init(&s, VW, VH, false, &cur, 0, 0);
    reader_vscroll_stream_set_next(&s, &nbr, false, 0);
    CHECK(reader_vscroll_stream_can_move(&s, +1, &blocked));
    CHECK(!blocked);
    CHECK(!reader_vscroll_stream_can_move(&s, -1, &blocked));
    CHECK(blocked);

    /* 4. Resting mid-page (scroll_y = cur.y0 + 300) with prev unpinned:
     *    scrolling backward back into cur is immediately possible! */
    reader_vscroll_stream_init(&s, VW, VH, false, &cur, 300, 0);
    reader_vscroll_stream_set_next(&s, &nbr, false, 0);
    CHECK(reader_vscroll_stream_can_move(&s, -1, &blocked));
    CHECK(!blocked);
    CHECK(reader_vscroll_stream_can_move(&s, +1, &blocked));
    CHECK(!blocked);

    free(cur_buf);
    free(nbr_buf);
}

int main(void)
{
    test_measure_height();
    test_pack_band_crisp_night_and_wrap();
    test_pack_band_bit_exact_transpose();
    test_stream_sliding_commits_and_bounds();
    test_stream_delta_pack_and_pin_release();
    test_stream_short_page_no_deadlock();
    test_stream_can_move_missing_neighbor_vs_edge();
    test_vscroll_gestures();
    if (g_failures)
    {
        fprintf(stderr, "books_vscroll host test FAILED (%d failures)\n", g_failures);
        return 1;
    }
    printf("books_vscroll host test: ALL PASS\n");
    return 0;
}
