/* SPDX-License-Identifier: Apache-2.0 */
#include "frontlight_ramp.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(1); } } while (0)

static uint16_t legacy_level_for(uint8_t percent, frontlight_mode_t mode)
{
    if (percent == 0) return 0;
    if (percent > 100) percent = 100;
    uint16_t level = frontlight_gamma_lut[percent];
    if (mode == FRONTLIGHT_MIXED)
    {
        uint32_t balanced = ((uint32_t)level * 54u + 50u) / 100u;
        level = balanced > 0u ? (uint16_t)balanced : 1u;
    }
    return level;
}

static void test_exact_endpoints_and_monotonicity(void)
{
    for (int m = 0; m < FRONTLIGHT_MODE_COUNT; ++m)
    {
        frontlight_mode_t mode = (frontlight_mode_t)m;
        uint16_t prev = 0;
        for (int p = 0; p <= 100; ++p)
        {
            uint16_t got = frontlight_ramp_level_percent((uint8_t)p, mode);
            uint16_t exp = legacy_level_for((uint8_t)p, mode);
            CHECK(got == exp);
            CHECK(got >= prev);
            prev = got;
        }
        /* Continuous Q8 sweep must be monotonically non-decreasing across all 25601 points. */
        prev = 0;
        for (int q = 0; q <= FRONTLIGHT_Q8_MAX; ++q)
        {
            uint16_t got = frontlight_ramp_level_q8(q, mode);
            CHECK(got >= prev);
            CHECK(got <= 1024u);
            prev = got;
        }
    }
}

static void test_all_jump_pairs_converge_monotonically(void)
{
    /* Exhaustively test all 101 x 101 start->target transitions:
     * - Guaranteed finite convergence <= 450 ms (45 ticks)
     * - Strictly monotonic with ZERO overshoot
     * - Exact final target Q8 & zero velocity */
    int max_ticks_seen = 0;
    for (int s = 0; s <= 100; ++s)
    {
        for (int t = 0; t <= 100; ++t)
        {
            frontlight_ramp_t r;
            frontlight_ramp_reset(&r);
            r.cur_q8 = s << FRONTLIGHT_Q8_SHIFT;
            r.target_q8 = r.cur_q8;
            frontlight_ramp_set_target(&r, (uint8_t)t, s == 0);

            int32_t lo = r.cur_q8 < r.target_q8 ? r.cur_q8 : r.target_q8;
            int32_t hi = r.cur_q8 > r.target_q8 ? r.cur_q8 : r.target_q8;
            int32_t prev = r.cur_q8;
            int ticks = 0;
            while (frontlight_ramp_is_active(&r))
            {
                frontlight_ramp_step(&r);
                ++ticks;
                CHECK(ticks <= 45);
                CHECK(r.cur_q8 >= lo && r.cur_q8 <= hi);
                if (t > s) CHECK(r.cur_q8 >= prev);
                if (t < s) CHECK(r.cur_q8 <= prev);
                prev = r.cur_q8;
            }
            CHECK(r.cur_q8 == (t << FRONTLIGHT_Q8_SHIFT));
            CHECK(r.vel_q8 == 0);
            if (ticks > max_ticks_seen) max_ticks_seen = ticks;
        }
    }
    CHECK(max_ticks_seen >= 20 && max_ticks_seen <= 40);
}

static void test_0_to_30_and_30_to_0_silky_profile(void)
{
    /* User's exact scenario: 0% -> 30% must fade in smoothly (~200-300 ms, >=18 unique DAC levels) */
    frontlight_ramp_t r;
    frontlight_ramp_reset(&r);
    frontlight_ramp_set_target(&r, 30u, true);
    CHECK(frontlight_ramp_level_q8(r.cur_q8, FRONTLIGHT_COOL) == 1u);

    uint16_t prev_dac = frontlight_ramp_level_q8(r.cur_q8, FRONTLIGHT_COOL);
    int ticks = 0, unique = 1;
    while (frontlight_ramp_is_active(&r))
    {
        frontlight_ramp_step(&r);
        ++ticks;
        uint16_t dac = frontlight_ramp_level_q8(r.cur_q8, FRONTLIGHT_COOL);
        CHECK(dac >= prev_dac);
        if (dac != prev_dac) { ++unique; prev_dac = dac; }
    }
    CHECK(ticks >= 20 && ticks <= 32);
    CHECK(unique >= 18);
    CHECK(prev_dac == 72u);

    /* Fade back out 30% -> 0%: must glide smoothly down to 0 in ~180-240 ms */
    frontlight_ramp_set_target(&r, 0u, false);
    ticks = 0; unique = 1;
    while (frontlight_ramp_is_active(&r))
    {
        frontlight_ramp_step(&r);
        ++ticks;
        uint16_t dac = frontlight_ramp_level_q8(r.cur_q8, FRONTLIGHT_COOL);
        CHECK(dac <= prev_dac);
        if (dac != prev_dac) { ++unique; prev_dac = dac; }
    }
    CHECK(ticks >= 16 && ticks <= 26);
    CHECK(unique >= 14);
    CHECK(prev_dac == 0u);
}

static void test_choppy_slider_drag_and_reversal(void)
{
    /* Simulate choppy 50 ms UI drag jumping +10% per chunk: 0->10->20->30->40->50->60%,
     * then sudden reversal down to 15%! Verify continuous 100 Hz sub-stepped DAC motion
     * with ZERO giant jumps (eliminating sawtooth flicker) and exact final settling! */
    frontlight_ramp_t r;
    frontlight_ramp_reset(&r);
    frontlight_ramp_set_target(&r, 10u, true);

    int32_t prev_q8 = r.cur_q8;
    int max_step_q8 = 0;
    for (int k = 1; k <= 30; ++k)
    {
        if (k % 5 == 0)
        {
            uint8_t next_pct = (uint8_t)((k / 5 + 1) * 10);
            if (next_pct > 60u) next_pct = 60u;
            frontlight_ramp_set_target(&r, next_pct, false);
        }
        frontlight_ramp_step(&r);
        int32_t d = r.cur_q8 - prev_q8;
        CHECK(d >= 0); /* Monotonic throughout upward drag! */
        if (d > max_step_q8) max_step_q8 = d;
        prev_q8 = r.cur_q8;
    }
    /* Despite +10% (2560 Q8) UI chunks, per-10ms perceptual step stays smooth (<= 3.5%)! */
    CHECK(max_step_q8 > 0 && max_step_q8 <= (35 * FRONTLIGHT_Q8_ONE) / 10);

    /* Sudden mid-drag reversal to 15% must smoothly decelerate, reverse, and settle cleanly! */
    frontlight_ramp_set_target(&r, 15u, false);
    int rev_ticks = 0;
    while (frontlight_ramp_is_active(&r))
    {
        frontlight_ramp_step(&r);
        ++rev_ticks;
        CHECK(rev_ticks <= 50);
        CHECK(r.cur_q8 >= 0 && r.cur_q8 <= FRONTLIGHT_Q8_MAX);
    }
    CHECK(r.cur_q8 == (15 << FRONTLIGHT_Q8_SHIFT));
    CHECK(r.vel_q8 == 0);
}

int main(void)
{
    test_exact_endpoints_and_monotonicity();
    test_all_jump_pairs_converge_monotonically();
    test_0_to_30_and_30_to_0_silky_profile();
    test_choppy_slider_drag_and_reversal();
    puts("PASS: frontlight_ramp (101x3 LUT endpoints, 10201 jump pairs zero-overshoot, 0->30% silky curve, choppy drag & reversal)");
    return 0;
}
