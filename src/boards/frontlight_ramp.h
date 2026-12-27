/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_FRONTLIGHT_RAMP_H
#define EPD_FRONTLIGHT_RAMP_H

#include <stdbool.h>
#include <stdint.h>
#include "frontlight_device.h"

/* 100 Hz (10 ms) perceptual-domain critically-damped spring interpolator for
 * AW99703 11-bit backlight dimming:
 * - State is tracked in Q8 perceptual percent (0..25600 = 0.00%..100.00%),
 *   linearly interpolated into the calibrated Gamma 2.2 11-bit LUT (0..1024).
 * - Exact analytical discrete-time critically damped spring (zeta = 1.0,
 *   omega = 30 rad/s, dt = 10 ms):
 *     e = exp(-0.30) = 0.74081822
 *     A = round(e * (1 + 0.30) * 4096) = 3945
 *     B = round(e * 4096)              = 3034
 *     C = round(e * 0.30^2 * 4096)     = 273
 *     D = round(e * (1 - 0.30) * 4096) = 2124
 *   Guarantees ZERO overshoot, C1-continuous velocity across dynamic slider
 *   drag targets (eliminating stepped "sawtooth" flicker), and ~240-320 ms
 *   silky fade-in / fade-out transitions. */

#define FRONTLIGHT_RAMP_TICK_MS   10u
#define FRONTLIGHT_Q8_SHIFT       8
#define FRONTLIGHT_Q8_ONE         (1 << FRONTLIGHT_Q8_SHIFT)
#define FRONTLIGHT_Q8_MAX         (100 << FRONTLIGHT_Q8_SHIFT)
#define FRONTLIGHT_Q8_MOONLIGHT   (FRONTLIGHT_Q8_ONE / 2)

#define FRONTLIGHT_SPRING_A       3945
#define FRONTLIGHT_SPRING_B       3034
#define FRONTLIGHT_SPRING_C       273
#define FRONTLIGHT_SPRING_D       2124
#define FRONTLIGHT_SPRING_SHIFT   12
#define FRONTLIGHT_SPRING_DENOM   (1 << FRONTLIGHT_SPRING_SHIFT)

#define FRONTLIGHT_SNAP_ERR_Q8    24
#define FRONTLIGHT_SNAP_VEL_Q8    10

/* 101-step strictly monotonic perceptual Gamma 2.2 LUT over 0..1024 (11-bit).
 * 1% starts at hardware level 1 (true moonlight for pitch-dark reading),
 * 50% maps to ~223 (~22% current = ~50% CIE perceived lightness), 100% = 1024. */
static const uint16_t frontlight_gamma_lut[101] = {
       0,    1,    2,    3,    4,    5,    6,    7,    8,    9,
      10,   11,   13,   15,   17,   19,   21,   23,   25,   28,
      30,   33,   37,   40,   44,   49,   53,   57,   62,   67,
      72,   78,   83,   89,   95,  102,  108,  115,  122,  129,
     136,  144,  152,  160,  168,  177,  186,  194,  204,  213,
     223,  233,  243,  253,  264,  275,  286,  297,  309,  321,
     333,  345,  358,  371,  384,  397,  410,  424,  438,  453,
     467,  482,  497,  512,  528,  544,  560,  576,  593,  610,
     627,  644,  662,  680,  698,  716,  735,  754,  773,  792,
     812,  832,  852,  873,  894,  915,  936,  958,  979, 1002,
    1024
};

typedef struct {
    int32_t cur_q8;
    int32_t target_q8;
    int32_t vel_q8;
} frontlight_ramp_t;

static inline uint16_t frontlight_ramp_level_q8(int32_t p_q8, frontlight_mode_t mode)
{
    uint32_t level;
    if (p_q8 <= 0)
        return 0u;
    if (p_q8 >= FRONTLIGHT_Q8_MAX)
    {
        level = frontlight_gamma_lut[100];
    }
    else
    {
        uint32_t idx = (uint32_t)p_q8 >> FRONTLIGHT_Q8_SHIFT;
        uint32_t frac = (uint32_t)p_q8 & (FRONTLIGHT_Q8_ONE - 1u);
        uint32_t l0 = frontlight_gamma_lut[idx];
        uint32_t l1 = frontlight_gamma_lut[idx + 1u];
        level = l0 + (((l1 - l0) * frac + (FRONTLIGHT_Q8_ONE >> 1)) >> FRONTLIGHT_Q8_SHIFT);
    }
    /* MIXED drives both cool & warm LED strings in parallel; scale by 0.54x
     * so switching COOL <-> MIXED <-> WARM preserves constant perceived brightness. */
    if (mode == FRONTLIGHT_MIXED && level > 0u)
    {
        uint32_t balanced = (level * 54u + 50u) / 100u;
        level = balanced > 0u ? balanced : 1u;
    }
    return (uint16_t)level;
}

static inline uint16_t frontlight_ramp_level_percent(uint8_t percent, frontlight_mode_t mode)
{
    if (percent > 100u) percent = 100u;
    return frontlight_ramp_level_q8((int32_t)percent << FRONTLIGHT_Q8_SHIFT, mode);
}

static inline void frontlight_ramp_reset(frontlight_ramp_t *r)
{
    r->cur_q8 = 0;
    r->target_q8 = 0;
    r->vel_q8 = 0;
}

static inline bool frontlight_ramp_is_active(const frontlight_ramp_t *r)
{
    return r->cur_q8 != r->target_q8 || r->vel_q8 != 0;
}

static inline void frontlight_ramp_set_target(frontlight_ramp_t *r,
                                              uint8_t target_percent,
                                              bool hw_was_off)
{
    if (target_percent > 100u) target_percent = 100u;
    int32_t tgt = (int32_t)target_percent << FRONTLIGHT_Q8_SHIFT;
    if (hw_was_off && target_percent > 0u)
    {
        /* Wake immediately at moonlight level 1 (0 ms dead delay) then glide smoothly. */
        r->cur_q8 = (target_percent == 1u) ? FRONTLIGHT_Q8_ONE : FRONTLIGHT_Q8_MOONLIGHT;
        r->vel_q8 = 0;
        r->target_q8 = tgt;
        return;
    }
    /* Preserve current velocity so rapid slider dragging glides C1-smoothly without stutter. */
    r->target_q8 = tgt;
}

static inline bool frontlight_ramp_step(frontlight_ramp_t *r)
{
    if (!frontlight_ramp_is_active(r))
        return false;

    int64_t x = (int64_t)r->cur_q8 - (int64_t)r->target_q8;
    int64_t v = (int64_t)r->vel_q8;
    int32_t nx = (int32_t)((FRONTLIGHT_SPRING_A * x + FRONTLIGHT_SPRING_B * v) /
                           FRONTLIGHT_SPRING_DENOM);
    int32_t nv = (int32_t)((FRONTLIGHT_SPRING_D * v - FRONTLIGHT_SPRING_C * x) /
                           FRONTLIGHT_SPRING_DENOM);
    int32_t cur = r->target_q8 + nx;

    if (cur < 0)
    {
        cur = 0;
        nv = 0;
    }
    else if (cur > FRONTLIGHT_Q8_MAX)
    {
        cur = FRONTLIGHT_Q8_MAX;
        nv = 0;
    }

    /* Once fading to OFF drops below moonlight (< 0.5%, DAC level 0), settle cleanly
     * so AW99703 can enter its built-in 8 ms analog soft-off without wasted dark ticks. */
    if (r->target_q8 == 0 && cur < FRONTLIGHT_Q8_MOONLIGHT && nv <= 0)
    {
        cur = 0;
        nv = 0;
    }
    else
    {
        int32_t err = cur - r->target_q8;
        int32_t aerr = err < 0 ? -err : err;
        int32_t avel = nv < 0 ? -nv : nv;
        if (aerr <= FRONTLIGHT_SNAP_ERR_Q8 && avel <= FRONTLIGHT_SNAP_VEL_Q8)
        {
            cur = r->target_q8;
            nv = 0;
        }
    }

    r->cur_q8 = cur;
    r->vel_q8 = nv;
    return frontlight_ramp_is_active(r);
}

#endif
