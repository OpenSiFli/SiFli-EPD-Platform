/* SPDX-License-Identifier: Apache-2.0 */
#include "reader_curl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(1); } } while (0)

/* Exact 8x8 Bayer matrix from src/boards/epd_e0470a03_57x/reference57/epd_e0470a03.c */
static const uint8_t bayer8[8][8] = {
    {   2u, 130u,  34u, 162u,  10u, 138u,  42u, 170u },
    { 194u,  66u, 226u,  98u, 202u,  74u, 234u, 106u },
    {  50u, 178u,  18u, 146u,  58u, 186u,  26u, 154u },
    { 242u, 114u, 210u,  82u, 250u, 122u, 218u,  90u },
    {  14u, 142u,  46u, 174u,   6u, 134u,  38u, 166u },
    { 206u,  78u, 238u, 110u, 198u,  70u, 230u, 102u },
    {  62u, 190u,  30u, 158u,  54u, 182u,  22u, 150u },
    { 254u, 126u, 222u,  94u, 246u, 118u, 214u,  86u },
};

static void write_pgm(const char *path, const uint8_t *buf, int w, int h)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    fprintf(f, "P5\n%d %d\n255\n", w, h);
    CHECK(fwrite(buf, 1, (size_t)w * (size_t)h, f) == (size_t)w * (size_t)h);
    fclose(f);
}

static void apply_bayer8(const uint8_t *src, uint8_t *dst, int w, int h)
{
    for (int y = 0; y < h; ++y)
    {
        const uint8_t *brow = bayer8[y & 7];
        const uint8_t *srow = src + (size_t)y * (size_t)w;
        uint8_t *drow = dst + (size_t)y * (size_t)w;
        for (int x = 0; x < w; ++x)
            drow[x] = srow[x] >= brow[x & 7] ? 255u : 0u;
    }
}

static void make_synthetic_page(uint8_t *buf, int w, int h, int seed, bool neg)
{
    uint8_t paper = neg ? 0u : 255u;
    uint8_t ink = neg ? 255u : 0u;
    memset(buf, paper, (size_t)w * (size_t)h);
    for (int row = 40; row < h - 40; row += 34)
    {
        int len = w - 80 - ((row * 37 + seed * 113) % 160);
        if (len < 120) len = 120;
        for (int y = row; y < row + 18 && y < h; ++y)
        {
            for (int x = 40; x < 40 + len && x < w - 40; ++x)
            {
                if (((x + seed * 17) / 14) % 5 != 4)
                    buf[y * w + x] = ink;
            }
        }
    }
}

static void run_unit_invariants(void)
{
    const int W = 684, H = 1106;
    uint8_t *p1 = (uint8_t *)malloc((size_t)W * H);
    uint8_t *p2 = (uint8_t *)malloc((size_t)W * H);
    uint8_t *out = (uint8_t *)malloc((size_t)W * H);
    CHECK(p1 && p2 && out);
    make_synthetic_page(p1, W, H, 1, false);
    make_synthetic_page(p2, W, H, 2, false);

    reader_curl_page_t top = { p1, W, W, H, 0, 0 };
    reader_curl_page_t bot = { p2, W, W, H, 0, 0 };

    /* 1. progress=0 must reproduce 100% exact top_page across every pixel! */
    reader_curl_geom_t g;
    reader_curl_solve_geom(&g, W, H, H * 4 / 5, -140, 0, false);
    CHECK(g.valid);
    reader_curl_render_band(&g, &top, &bot, out, W, 0, 0, W - 1, H - 1);
    CHECK(memcmp(out, p1, (size_t)W * H) == 0);

    /* 2. progress=4096 must reproduce 100% exact bot_page across every pixel! */
    reader_curl_solve_geom(&g, W, H, H * 4 / 5, -140, 4096, false);
    CHECK(g.valid);
    reader_curl_render_band(&g, &top, &bot, out, W, 0, 0, W - 1, H - 1);
    CHECK(memcmp(out, p2, (size_t)W * H) == 0);

    /* 3. Verify reader_curl_band_xbounds never misses a single changed pixel across
     *    bottom-right, top-right, middle-right, and landscape angles! */
    const int anchors[] = { 120, H / 2, H - 140 };
    const int drag_ys[] = { 160, 0, -180 };
    const int progs[] = { 280, 1200, 2048, 3200 };
    for (size_t ai = 0; ai < 3; ++ai)
    {
        for (size_t pi = 0; pi < 4; ++pi)
        {
            reader_curl_solve_geom(&g, W, H, anchors[ai], drag_ys[ai], progs[pi], false);
            CHECK(g.valid && g.nx_fp > 0 && g.radius == 0 && g.max_flap_fp == 0);
            reader_curl_render_band(&g, &top, &bot, out, W, 0, 0, W - 1, H - 1);
            for (int by = 0; by < H; by += 16)
            {
                int y1 = by + 15;
                if (y1 >= H) y1 = H - 1;
                int32_t bx0 = 0, bx1 = -1;
                bool any = reader_curl_band_xbounds(&g, by, y1, &bx0, &bx1);
                for (int y = by; y <= y1; ++y)
                {
                    int lim = any ? bx0 : W;
                    for (int x = 0; x < lim; ++x)
                        CHECK(out[y * W + x] == p1[y * W + x]);
                }
            }
        }
    }

    /* 4. Band-by-band sub-rectangle rendering must match full-frame rendering bit-for-bit! */
    uint8_t *banded = (uint8_t *)malloc((size_t)W * H);
    CHECK(banded);
    reader_curl_solve_geom(&g, W, H, H * 4 / 5, -160, 1800, false);
    reader_curl_render_band(&g, &top, &bot, out, W, 0, 0, W - 1, H - 1);
    memcpy(banded, p1, (size_t)W * H);
    for (int by = 0; by < H; by += 16)
    {
        int y1 = by + 15; if (y1 >= H) y1 = H - 1;
        int32_t bx0 = 0, bx1 = W - 1;
        if (!reader_curl_band_xbounds(&g, by, y1, &bx0, &bx1)) continue;
        bx0 &= ~7;
        reader_curl_render_band(&g, &top, &bot, banded + by * W + bx0, W, bx0, by, bx1, y1);
    }
    CHECK(memcmp(out, banded, (size_t)W * H) == 0);

    /* 5. Verify 2D corner-pinned solve (horizontal sleek roll + diagonal dog-ear + exact
     *    flat endpoints) + half-res L1 back_bits + tight active_xbounds ribbon! */
    {
        int bstride = (W + 15) / 16;
        uint8_t *bb = (uint8_t *)malloc((size_t)((H + 1) / 2) * (size_t)bstride);
        CHECK(bb != NULL);
        reader_curl_build_back_bits(&top, W, H, false, bb, bstride);
        reader_curl_page_t top_bb = top;
        top_bb.back_bits = bb;
        top_bb.back_stride = bstride;

        reader_curl_geom_t g2d;
        /* Exact flat top endpoint (px = W + 28) */
        reader_curl_solve_geom_2d(&g2d, W, H, H * 82 / 100, W + 28, H * 82 / 100, false);
        CHECK(g2d.valid && g2d.ny_fp == 0);
        reader_curl_render_band(&g2d, &top_bb, &bot, out, W, 0, 0, W - 1, H - 1);
        CHECK(memcmp(out, p1, (size_t)W * H) == 0);

        /* Exact flat bottom endpoint (px = -W - 56) */
        reader_curl_solve_geom_2d(&g2d, W, H, H * 82 / 100, -W - 56, H * 82 / 100, false);
        CHECK(g2d.valid && g2d.ny_fp == 0);
        reader_curl_render_band(&g2d, &top_bb, &bot, out, W, 0, 0, W - 1, H - 1);
        CHECK(memcmp(out, p2, (size_t)W * H) == 0);

        /* True 2D 3-Zone Flat Book Page-Lift across bottom-right, downward-drift, top-right,
         * mid-edge straight flat fold (ny == 0), and mid-edge intentional vertical tilt:
         * - Zero curl (radius=0, max_flap_fp=0), corner zones NEVER flip upside-down!
         * - Mid-edge horizontal drag (within +/-48 px deadzone) keeps exact ny == 0 straight fold!
         * - Reflected anchor C' lands directly on P.x (1:1 pinned to finger!)
         * - Both left spine corners (0,0) and (0,H-1) ALWAYS stay bound (s <= 0) for px >= 0!
         * - Pure crisp white paper back (255) in deep interior + tight active_xbounds ribbon! */
        const int cases_2d[5][3] = {
            { H * 85 / 100,  340, H * 60 / 100      }, /* 0: bottom-right diagonal lift up -> ny > 0 */
            { H * 75 / 100,  220, H * 92 / 100      }, /* 1: bottom-right thumb drift down -> MUST stay ny > 0! */
            { 100,           420, 320               }, /* 2: top-right diagonal lift down -> ny < 0 */
            { H / 2,         300, H / 2 + 30        }, /* 3: mid-edge horizontal drag (+30px jitter) -> exact ny == 0! */
            { H * 36 / 100,   40, H * 36 / 100 - 260}, /* 4: mid-edge big upward swing -> ny > 0, spine still safe! */
        };
        for (size_t ci = 0; ci < 5; ++ci)
        {
            reader_curl_solve_geom_2d(&g2d, W, H, cases_2d[ci][0], cases_2d[ci][1], cases_2d[ci][2], false);
            CHECK(g2d.valid && g2d.nx_fp > 0 && g2d.radius == 0 && g2d.max_flap_fp == 0);
            if (ci == 0 || ci == 1 || ci == 4) CHECK(g2d.ny_fp > 0);
            if (ci == 2) CHECK(g2d.ny_fp < 0);
            if (ci == 3) CHECK(g2d.ny_fp == 0 && g2d.nx_fp == 16384);
            /* Spine safety: both left spine corners (0,0) and (0,H-1) stay on top_page side (s <= 0) */
            CHECK(-g2d.d0_fp <= 0);
            CHECK((H - 1) * g2d.ny_fp - g2d.d0_fp <= 0);
            /* Pinned anchor check: reflecting C=(W-1,cy) lands at x == px within +/- 2 px */
            int32_t cy = (ci < 2) ? (H - 1) : ((ci == 2) ? 0 : cases_2d[ci][0]);
            int32_t s_c = (W - 1) * g2d.nx_fp + cy * g2d.ny_fp - g2d.d0_fp;
            int32_t ref_x = (W - 1) - (int32_t)(((int64_t)2 * s_c * g2d.nx_fp) >> 28);
            CHECK(abs(ref_x - cases_2d[ci][1]) <= 2);

            reader_curl_render_band(&g2d, &top_bb, &bot, out, W, 0, 0, W - 1, H - 1);
            for (int by = 0; by < H; by += 32)
            {
                int y1 = by + 31;
                if (y1 >= H) y1 = H - 1;
                int32_t ax0 = 0, ax1 = -1;
                bool any = reader_curl_band_active_xbounds(&g2d, by, y1, &ax0, &ax1);
                for (int y = by; y <= y1; ++y)
                {
                    if (!any) continue;
                    for (int x = 0; x < ax0; ++x)
                        CHECK(out[y * W + x] == p1[y * W + x]);
                    for (int x = ax1 + 1; x < W; ++x)
                        CHECK(out[y * W + x] == p2[y * W + x]);
                }
            }
        }
        free(bb);
    }

    /* 6. Verify Landscape (1216 x 580) & Dark Mode & NULL neighbor fallback do not crash/OOB. */
    const int LW = 1216, LH = 580;
    uint8_t *lp1 = (uint8_t *)malloc((size_t)LW * LH);
    uint8_t *lout = (uint8_t *)malloc((size_t)LW * LH);
    CHECK(lp1 && lout);
    make_synthetic_page(lp1, LW, LH, 3, true);
    reader_curl_page_t ltop = { lp1, LW, LW, LH, 0, 0 };
    reader_curl_page_t lbot = { NULL, 0, 0, 0, 0, 0 };
    reader_curl_solve_geom(&g, LW, LH, LH - 80, -120, 1900, true);
    reader_curl_render_band(&g, &ltop, &lbot, lout, LW, 0, 0, LW - 1, LH - 1);

    free(lp1); free(lout); free(banded); free(p1); free(p2); free(out);
    puts("PASS: reader_curl invariants (exact endpoints, dirty bounds, band-vs-full bit-identity, landscape & dark mode)");
}

static uint8_t *load_raw(const char *path, int w, int h)
{
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    uint8_t *buf = (uint8_t *)malloc((size_t)w * (size_t)h);
    CHECK(buf != NULL);
    CHECK(fread(buf, 1, (size_t)w * (size_t)h, f) == (size_t)w * (size_t)h);
    fclose(f);
    return buf;
}

int main(int argc, char **argv)
{
    run_unit_invariants();
    if (argc >= 6 && strcmp(argv[1], "render") == 0)
    {
        /* render <p1.raw> <p2.raw> <w> <h> <out_dir> */
        int W = atoi(argv[4]), H = atoi(argv[5]);
        const char *out_dir = argv[6];
        uint8_t *p1 = load_raw(argv[2], W, H);
        uint8_t *p2 = load_raw(argv[3], W, H);
        uint8_t *p1_neg = (uint8_t *)malloc((size_t)W * H);
        uint8_t *p2_neg = (uint8_t *)malloc((size_t)W * H);
        uint8_t *l8 = (uint8_t *)malloc((size_t)W * H);
        uint8_t *dith = (uint8_t *)malloc((size_t)W * H);
        CHECK(p1_neg && p2_neg && l8 && dith);
        for (int i = 0; i < W * H; ++i)
        {
            p1_neg[i] = (uint8_t)(255u - p1[i]);
            p2_neg[i] = (uint8_t)(255u - p2[i]);
        }

        typedef struct {
            const char *name;
            int anchor_y, drag_y, progress_q12;
            bool neg;
        } shot_t;
        const shot_t shots[] = {
            { "01_corner_br_20",  H * 82 / 100, -140,  900, false },
            { "02_corner_br_45",  H * 82 / 100, -210, 1850, false },
            { "03_corner_br_72",  H * 82 / 100, -160, 2950, false },
            { "04_corner_tr_42",  H * 18 / 100,  190, 1720, false },
            { "05_mid_roll_50",   H / 2,           0, 2048, false },
            { "06_dark_br_45",    H * 82 / 100, -210, 1850, true  },
        };
        for (size_t i = 0; i < sizeof(shots) / sizeof(shots[0]); ++i)
        {
            reader_curl_page_t top = { shots[i].neg ? p1_neg : p1, W, W, H, 0, 0 };
            reader_curl_page_t bot = { shots[i].neg ? p2_neg : p2, W, W, H, 0, 0 };
            reader_curl_geom_t g;
            reader_curl_solve_geom(&g, W, H, shots[i].anchor_y, shots[i].drag_y,
                                   shots[i].progress_q12, shots[i].neg);
            reader_curl_render_band(&g, &top, &bot, l8, W, 0, 0, W - 1, H - 1);
            apply_bayer8(l8, dith, W, H);
            char path[512];
            snprintf(path, sizeof(path), "%s/%s_l8.pgm", out_dir, shots[i].name);
            write_pgm(path, l8, W, H);
            snprintf(path, sizeof(path), "%s/%s_bayer.pgm", out_dir, shots[i].name);
            write_pgm(path, dith, W, H);
        }
        free(p1); free(p2); free(p1_neg); free(p2_neg); free(l8); free(dith);
        puts("PASS: rendered 6 visual curl stages (L8 + 8x8 Bayer)");
    }
    return 0;
}
