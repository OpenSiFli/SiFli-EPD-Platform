/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_BATTERY_FULL_LATCH_H
#define EPD_BATTERY_FULL_LATCH_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Full-charge latch with Schmitt hysteresis aligned to LP4056HSPF hardware.
 *
 * LP4056HSPF terminates at 4.20 V (C/10) and keeps STAT1 high (not charging)
 * until VBAT falls below its recharge threshold V_RECHG (~4.00-4.05 V).
 * Without power-path or a coulomb counter, a single high static clamp
 * (4100 mV) creates a 4.05-4.10 V dead-band where USB is attached, the charger
 * does not recharge, yet the UI drops to 94%-97%.
 *
 * Policy:
 *  1. Charge-Done Latch: when USB stays connected and charging transitions
 *     true -> false (STAT1 rising), a post-termination voltage >=
 *     BATTERY_FULL_DONE_MIN_MV (4000 mV) latches 100%, filtering out abnormal
 *     low-voltage fault stops.
 *  2. Plug-in / Wake Alignment: when USB is connected and charger is idle
 *     (!charging), voltage >= BATTERY_FULL_ENTER_MV (4050 mV, aligned with
 *     LP4056HSPF V_RECHG) latches 100%.
 *  3. Hysteresis Hold: while latched on USB with !charging, holds 100% until
 *     voltage falls below BATTERY_FULL_EXIT_MV (3980 mV), USB is unplugged,
 *     charging resumes, or charger status becomes invalid.
 */
#define BATTERY_FULL_ENTER_MV    4050u
#define BATTERY_FULL_DONE_MIN_MV 4000u
#define BATTERY_FULL_EXIT_MV     3980u

typedef struct {
    bool latched;
    bool was_charging_on_usb;
    bool charge_done_pending;
} battery_full_latch_t;

static inline void battery_full_latch_reset(battery_full_latch_t *state)
{
    if (!state) return;
    state->latched = false;
    state->was_charging_on_usb = false;
    state->charge_done_pending = false;
}

static inline void battery_full_latch_observe_status(battery_full_latch_t *state,
                                                     bool charge_valid,
                                                     bool usb_present,
                                                     bool charging)
{
    if (!state) return;
    if (!charge_valid || !usb_present)
    {
        battery_full_latch_reset(state);
        return;
    }
    if (charging)
    {
        state->latched = false;
        state->charge_done_pending = false;
        state->was_charging_on_usb = true;
        return;
    }
    if (state->was_charging_on_usb)
    {
        state->charge_done_pending = true;
        state->was_charging_on_usb = false;
    }
}

static inline bool battery_full_latch_evaluate(battery_full_latch_t *state,
                                               bool charge_valid,
                                               bool usb_present,
                                               bool charging,
                                               bool voltage_valid,
                                               uint32_t voltage_mv,
                                               uint32_t valid_min_mv,
                                               uint32_t valid_max_mv)
{
    if (!state) return false;
    if (!charge_valid || !usb_present || charging)
    {
        battery_full_latch_observe_status(state, charge_valid, usb_present, charging);
        return false;
    }
    if (!voltage_valid || voltage_mv < valid_min_mv || voltage_mv > valid_max_mv)
        return state->latched;

    bool done_event = state->charge_done_pending;
    state->charge_done_pending = false;

    if (state->latched)
    {
        if (voltage_mv < BATTERY_FULL_EXIT_MV)
            state->latched = false;
    }
    else if (voltage_mv >= BATTERY_FULL_ENTER_MV ||
             (done_event && voltage_mv >= BATTERY_FULL_DONE_MIN_MV))
    {
        state->latched = true;
    }
    return state->latched;
}

#endif
