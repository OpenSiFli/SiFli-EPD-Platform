/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include "battery_full_latch.h"

#define VMIN 1500u
#define VMAX 5000u

static bool step(battery_full_latch_t *st, bool valid, bool usb, bool chg,
                 bool v_valid, uint32_t mv)
{
    battery_full_latch_observe_status(st, valid, usb, chg);
    return battery_full_latch_evaluate(st, valid, usb, chg, v_valid, mv, VMIN, VMAX);
}

static void test_plugin_aligned_threshold_and_hysteresis(void)
{
    battery_full_latch_t st;
    battery_full_latch_reset(&st);

    /* Unplugged at 96% (4078 mV): never latched. */
    assert(!step(&st, true, false, false, true, 4078u));
    assert(!st.latched);

    /* Plug in USB at 4049 mV without charging: just below 4050 mV enter floor. */
    assert(!step(&st, true, true, false, true, 4049u));
    assert(!st.latched);

    /* Plug in USB at 4050 mV (LP4056HSPF V_RECHG boundary) with !charging: latches 100%. */
    assert(step(&st, true, true, false, true, 4050u));
    assert(st.latched);

    /* Voltage drifts down through hysteresis window while still on USB: holds 100%. */
    assert(step(&st, true, true, false, true, 4078u));
    assert(step(&st, true, true, false, true, 4020u));
    assert(step(&st, true, true, false, true, 3980u));
    assert(st.latched);

    /* Drops below 3980 mV exit threshold without recharge: releases latch honestly. */
    assert(!step(&st, true, true, false, true, 3979u));
    assert(!st.latched);

    /* Once released, 4020 mV alone does not re-enter until >= 4050 mV or charge-done. */
    assert(!step(&st, true, true, false, true, 4020u));
    assert(!st.latched);
}

static void test_charge_done_latch_under_load_and_fault_rejection(void)
{
    battery_full_latch_t st;
    battery_full_latch_reset(&st);

    /* Active charging at 4180 mV: not latched (charging bolt stays active). */
    assert(!step(&st, true, true, true, true, 4180u));
    assert(!st.latched && st.was_charging_on_usb);

    /* Status-only IRQ observes STAT1 rising (charging true -> false) before ADC read. */
    battery_full_latch_observe_status(&st, true, true, false);
    assert(st.charge_done_pending && !st.was_charging_on_usb);

    /* Next ADC sample reads 4015 mV (below 4050 mV due to Wi-Fi/EPD load, >= 4000 mV):
     * charge-done event still latches 100%! */
    assert(battery_full_latch_evaluate(&st, true, true, false, true, 4015u, VMIN, VMAX));
    assert(st.latched && !st.charge_done_pending);

    /* Holds down to 3980 mV. */
    assert(step(&st, true, true, false, true, 3985u));

    /* Charger restarts top-up recharge: latch clears cleanly, charging resumes. */
    assert(!step(&st, true, true, true, true, 3985u));
    assert(!st.latched && st.was_charging_on_usb);

    /* Abnormal charger stop at low voltage (3820 mV, e.g. NTC fault): must NOT latch! */
    assert(!step(&st, true, true, false, true, 3820u));
    assert(!st.latched && !st.charge_done_pending);

    /* Subsequent rise to 4010 mV without charging must NOT use consumed done event. */
    assert(!step(&st, true, true, false, true, 4010u));
    assert(!st.latched);
}

static void test_unplug_invalid_telemetry_and_adc_glitch(void)
{
    battery_full_latch_t st;
    battery_full_latch_reset(&st);

    /* Corrupt high ADC reading (6500 mV > VMAX) must NOT falsely latch. */
    assert(!step(&st, true, true, false, true, 6500u));
    assert(!st.latched);

    /* Missing voltage sample must NOT latch. */
    assert(!step(&st, true, true, false, false, 4150u));
    assert(!st.latched);

    /* Latch normally at 4078 mV (matches user photo case). */
    assert(step(&st, true, true, false, true, 4078u));
    assert(st.latched);

    /* Temporary missing voltage sample while latched preserves latch. */
    assert(step(&st, true, true, false, false, 0u));
    assert(st.latched);

    /* Unplugging USB immediately clears latch. */
    assert(!step(&st, true, false, false, true, 4078u));
    assert(!st.latched && !st.was_charging_on_usb && !st.charge_done_pending);

    /* Re-latch then simulate charger telemetry error: immediately clears latch. */
    assert(step(&st, true, true, false, true, 4090u));
    assert(st.latched);
    assert(!step(&st, false, true, false, true, 4090u));
    assert(!st.latched);
}

static void test_sleep_wake_charge_completion(void)
{
    battery_full_latch_t st;
    battery_full_latch_reset(&st);

    /* Charging before Deep Sleep. */
    assert(!step(&st, true, true, true, true, 4120u));
    assert(st.was_charging_on_usb);

    /* Charger finishes during Deep Sleep; device wakes 2 hours later at 4005 mV on USB. */
    assert(step(&st, true, true, false, true, 4005u));
    assert(st.latched);

    /* Sleeps again while latched, wakes later with USB unplugged -> releases latch. */
    assert(!step(&st, true, false, false, true, 4060u));
    assert(!st.latched);
}

int main(void)
{
    test_plugin_aligned_threshold_and_hysteresis();
    test_charge_done_latch_under_load_and_fault_rejection();
    test_unplug_invalid_telemetry_and_adc_glitch();
    test_sleep_wake_charge_completion();
    printf("battery_full_latch: all 4 test groups passed.\n");
    return 0;
}
