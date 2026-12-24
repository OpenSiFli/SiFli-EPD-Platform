/* SPDX-FileCopyrightText: 2026 SiFli Technologies(Nanjing) Co., Ltd
 * SPDX-License-Identifier: Apache-2.0
 * TPS65185 registers: TI SLVSAQ8G, section 8.6.
 */
#include <rtthread.h>
#include <rtdevice.h>
#include <board.h>
#include "epd_tps.h"
#include "bsp_epd_pmic.h"

#define DBG_TAG "epd.tps"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define TPS_ADDR 0x68
#define REG_ENABLE 0x01
#define REG_VADJ 0x02
#define REG_VCOM1 0x03
#define REG_VCOM2 0x04
#define REG_INT1 0x07
#define REG_INT2 0x08
#define REG_PG 0x0f
#define REG_REVID 0x10
#define PG_ALL_RAILS 0xfa
#define VCOM2_VCOM8_MASK 0x01u
#define VCOM2_PROG_BIT 0x40u
#define INT1_PRGC_BIT 0x01u
/* TI TPS65185 unprogrammed factory EEPROM default is 0x07D (-1.25 V).
 * Treat 1300..2800 mV as a valid panel-calibrated EEPROM VCOM. */
#define TPS_VCOM_EEPROM_MIN_MV 1300u
#define TPS_VCOM_EEPROM_MAX_MV 2800u
#define TPS_WAKEUP_MS 10
/* TI SLVSAQ8G: pulling WAKEUP low runs the internal power-down / discharge FSM
 * (~100 ms VN discharge delay) before TPS65185 enters SLEEP and resets volatile
 * I2C registers. Hold WAKEUP low >= 200 ms whenever an EEPROM reload is needed. */
#define TPS_SLEEP_RESET_MS 200
#define TPS_VCOM_ON_MS 10
#define TPS_VCOM_OFF_MS 5
#define TPS_DISCHARGE_MS 150
#define TPS_RECOVERY_DISCHARGE_MS 40
#define TPS_POWERUP_ATTEMPT_MS 120
#define TPS_POWERUP_ATTEMPTS 3
#define TPS_PG_POLL_MS 2
#define TPS_PROG_TIMEOUT_MS 500
#define TPS_PROG_POLL_MS 5

static struct rt_i2c_bus_device *bus;
static rt_bool_t configured;
static rt_tick_t powerup_started;
static rt_tick_t wakeup_low_at;
static rt_bool_t wakeup_low_valid;
static uint16_t saved_vcom_mv;
static uint16_t eeprom_vcom_mv;
static rt_bool_t eeprom_vcom_valid;
static rt_bool_t vcom_override;

static rt_err_t read_reg(rt_uint8_t reg, rt_uint8_t *value)
{
    struct rt_i2c_msg msg[2] = {
        {.addr=TPS_ADDR, .flags=RT_I2C_WR, .len=1, .buf=&reg},
        {.addr=TPS_ADDR, .flags=RT_I2C_RD, .len=1, .buf=value},
    };
    return bus && rt_i2c_transfer(bus, msg, 2) == 2 ? RT_EOK : -RT_ERROR;
}

static rt_err_t write_reg(rt_uint8_t reg, rt_uint8_t value)
{
    rt_uint8_t data[2] = {reg, value};
    struct rt_i2c_msg msg = {.addr=TPS_ADDR, .flags=RT_I2C_WR, .len=2, .buf=data};
    return bus && rt_i2c_transfer(bus, &msg, 1) == 1 ? RT_EOK : -RT_ERROR;
}

static rt_err_t write_checked(rt_uint8_t reg, rt_uint8_t value)
{
    rt_uint8_t actual = 0;
    if (!bus) return -RT_ERROR;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        actual = 0;
        if (write_reg(reg, value) == RT_EOK &&
            read_reg(reg, &actual) == RT_EOK && actual == value)
            return RT_EOK;
        if (attempt == 0) rt_thread_mdelay(2);
    }
    LOG_E("register 0x%02x verify failed: want=%02x got=%02x", reg, value, actual);
    return -RT_ERROR;
}

static bool vcom_eeprom_in_range(uint16_t mv)
{
    return mv >= TPS_VCOM_EEPROM_MIN_MV && mv <= TPS_VCOM_EEPROM_MAX_MV;
}

static rt_err_t read_vcom_regs(uint16_t *out_mv)
{
    rt_uint8_t v1 = 0, v2 = 0;
    if (read_reg(REG_VCOM1, &v1) != RT_EOK || read_reg(REG_VCOM2, &v2) != RT_EOK)
        return -RT_ERROR;
    uint16_t code = (uint16_t)v1 | ((uint16_t)(v2 & VCOM2_VCOM8_MASK) << 8);
    if (out_mv) *out_mv = (uint16_t)(code * 10u);
    return RT_EOK;
}

static rt_err_t write_vcom_volatile(uint16_t vcom_mv)
{
    uint16_t code = (uint16_t)((vcom_mv + 5u) / 10u);
    if (write_checked(REG_VCOM1, (rt_uint8_t)(code & 0xffu)) ||
        write_checked(REG_VCOM2, (rt_uint8_t)((code >> 8) & VCOM2_VCOM8_MASK)))
        return -RT_ERROR;
    return RT_EOK;
}

static rt_err_t restore_config(void)
{
    /* WAKEUP low resets volatile registers; TPS65185 reloads VCOM[8:0] from
     * its internal EEPROM on WAKEUP high. Only write VCOM1/VCOM2 when EEPROM
     * holds the unprogrammed factory default or a runtime override is active. */
    if (write_checked(0x09, 0xb1) || write_checked(0x0a, 0x00) ||
        write_checked(0x0b, 0x4e) || write_checked(0x0c, 0x84) ||
        write_checked(REG_VADJ, 0x03))
        return -RT_ERROR;
    if ((!eeprom_vcom_valid || vcom_override) && write_vcom_volatile(saved_vcom_mv) != RT_EOK)
        return -RT_ERROR;
    configured = RT_TRUE;
    return RT_EOK;
}

rt_err_t tps_init(uint16_t vcom_mv)
{
    rt_uint8_t id = 0;
    uint16_t nv_mv = 0;
    struct rt_i2c_configuration cfg = {.mode=0, .addr=0, .timeout=500, .max_hz=400000};
    configured = RT_FALSE;
    eeprom_vcom_mv = 0;
    eeprom_vcom_valid = RT_FALSE;
    vcom_override = RT_FALSE;
    saved_vcom_mv = vcom_mv;
    rt_pin_mode(EPD_TPS_WAKEUP_PIN, PIN_MODE_OUTPUT);
    rt_pin_mode(EPD_TPS_PWRCOM_PIN, PIN_MODE_OUTPUT);
    rt_pin_mode(EPD_TPS_PWRUP_PIN, PIN_MODE_OUTPUT);
    rt_pin_write(EPD_TPS_PWRCOM_PIN, 0);
    rt_pin_write(EPD_TPS_PWRUP_PIN, 0);
    rt_thread_mdelay(TPS_DISCHARGE_MS);
    rt_pin_write(EPD_TPS_WAKEUP_PIN, 0);
    rt_thread_mdelay(TPS_SLEEP_RESET_MS);
    rt_pin_write(EPD_TPS_WAKEUP_PIN, 1);
    rt_thread_mdelay(TPS_WAKEUP_MS);

    bus = (struct rt_i2c_bus_device *)rt_device_find(EPD_TPS_I2C_DEVICE_NAME);
    if (!bus || rt_device_open((rt_device_t)bus,
        RT_DEVICE_FLAG_RDWR | RT_DEVICE_FLAG_INT_TX | RT_DEVICE_FLAG_INT_RX) != RT_EOK ||
        rt_i2c_configure(bus, &cfg) != RT_EOK || read_reg(REG_REVID, &id) != RT_EOK)
    {
        LOG_E("init failed on %s addr=0x68", EPD_TPS_I2C_DEVICE_NAME);
        return -RT_ERROR;
    }
    if (!bsp_epd_pmic_supported(id))
    {
        LOG_E("unsupported PMIC REVID=0x%02x", id);
        return -RT_ERROR;
    }
    /* Read VCOM reloaded from TPS65185 internal EEPROM before touching VCOM regs. */
    if (read_vcom_regs(&nv_mv) == RT_EOK)
    {
        eeprom_vcom_mv = nv_mv;
        if (vcom_eeprom_in_range(nv_mv))
        {
            eeprom_vcom_valid = RT_TRUE;
            saved_vcom_mv = nv_mv;
            LOG_I("TPS65185 VCOM loaded from EEPROM: -%u.%02uV",
                  (unsigned)(nv_mv / 1000u), (unsigned)((nv_mv % 1000u) / 10u));
        }
        else
        {
            LOG_I("TPS65185 EEPROM VCOM=%umV (unprogrammed), fallback=%umV",
                  (unsigned)nv_mv, (unsigned)vcom_mv);
        }
    }
    if (saved_vcom_mv > 5110 || restore_config() != RT_EOK)
    {
        LOG_E("config failed, REVID=0x%02x", id);
        return -RT_ERROR;
    }
    configured = RT_TRUE;
    return RT_EOK;
}

uint16_t tps_get_vcom(void) { return saved_vcom_mv; }

uint16_t tps_get_eeprom_vcom(bool *valid)
{
    if (valid) *valid = (eeprom_vcom_valid != RT_FALSE);
    return eeprom_vcom_mv;
}

rt_err_t tps_set_vcom(uint16_t vcom_mv)
{
    if (vcom_mv < 1200u || vcom_mv > 2800u) return -RT_ERROR;
    saved_vcom_mv = vcom_mv;
    vcom_override = (!eeprom_vcom_valid || vcom_mv != eeprom_vcom_mv) ? RT_TRUE : RT_FALSE;
    if (!configured) return RT_EOK;
    if (write_vcom_volatile(saved_vcom_mv) != RT_EOK)
    {
        configured = RT_FALSE;
        return -RT_ERROR;
    }
    return RT_EOK;
}

rt_tick_t tps_disable_vcom(void)
{
    rt_pin_write(EPD_TPS_PWRCOM_PIN, 0);
    return rt_tick_get();
}

void tps_enable_vcom(void)
{
    rt_pin_write(EPD_TPS_PWRCOM_PIN, 1);
    rt_thread_mdelay(2);
}

static void tps_discharge_rails(rt_tick_t vcom_disabled_at)
{
    /* Pixel settlement may already have used part of the VCOM-off delay. */
    rt_tick_t wait = rt_tick_from_millisecond(TPS_VCOM_OFF_MS);
    rt_tick_t elapsed = rt_tick_get() - vcom_disabled_at;
    if (elapsed < wait) rt_thread_delay(wait - elapsed);
    rt_pin_write(EPD_TPS_PWRUP_PIN, 0);
    /* WAKEUP must stay high throughout the configured rail-down sequence.
     * On MainBoard_V1.1 all 5 rails use 4.7 uF caps with active *_DIS pins;
     * verify TP3..TP7 discharge curves on oscilloscope before reducing 150 ms. */
    rt_thread_mdelay(TPS_DISCHARGE_MS);
}

void tps_finish_powerdown(rt_tick_t vcom_disabled_at)
{
    tps_discharge_rails(vcom_disabled_at);
    rt_pin_write(EPD_TPS_WAKEUP_PIN, 0);
    wakeup_low_at = rt_tick_get();
    wakeup_low_valid = RT_TRUE;
    configured = RT_FALSE;
}

void tps_finish_standby(rt_tick_t vcom_disabled_at)
{
    tps_discharge_rails(vcom_disabled_at);
    /* Keep WAKEUP high (TPS65185 STANDBY: ~150 uA, registers preserved). */
}

void tps_drop_standby(void)
{
    if (!configured) return;
    rt_pin_write(EPD_TPS_WAKEUP_PIN, 0);
    wakeup_low_at = rt_tick_get();
    wakeup_low_valid = RT_TRUE;
    configured = RT_FALSE;
}

bool tps_in_standby(void)
{
    return configured != RT_FALSE;
}

void tps_enter_sleep(void)
{
    tps_finish_powerdown(tps_disable_vcom());
}

static void tps_clear_interrupts(rt_uint8_t *int1_out, rt_uint8_t *int2_out)
{
    rt_uint8_t i1 = 0, i2 = 0;
    (void)read_reg(REG_INT1, &i1);
    (void)read_reg(REG_INT2, &i2);
    if (int1_out) *int1_out = i1;
    if (int2_out) *int2_out = i2;
}

rt_err_t tps_start_powerup(void)
{
    if (!bus) return -RT_ERROR;
    rt_pin_write(EPD_TPS_PWRUP_PIN, 0);
    if (!configured)
    {
        /* Ensure WAKEUP stayed low for at least TPS_WAKEUP_MS before rising
         * again so a back-to-back powerdown->powerup handoff cannot catch the
         * PMIC mid-SLEEP/POR transition and NACK the first I2C write. */
        if (wakeup_low_valid)
        {
            rt_tick_t wait = rt_tick_from_millisecond(TPS_WAKEUP_MS);
            rt_tick_t elapsed = rt_tick_get() - wakeup_low_at;
            if (elapsed < wait) rt_thread_delay(wait - elapsed);
            wakeup_low_valid = RT_FALSE;
        }
        rt_err_t rc = -RT_ERROR;
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            if (attempt > 0)
            {
                rt_pin_write(EPD_TPS_WAKEUP_PIN, 0);
                rt_thread_mdelay(TPS_WAKEUP_MS);
            }
            rt_pin_write(EPD_TPS_WAKEUP_PIN, 1);
            rt_thread_mdelay(TPS_WAKEUP_MS);
            rc = restore_config();
            if (rc == RT_EOK) break;
        }
        if (rc != RT_EOK) return -RT_ERROR;
    }
    /* Clear any latched TPS65185 fault bits (INT1/INT2) before asserting the
     * edge-sensitive PWRUP pin so a prior transient UV cannot keep rails off. */
    tps_clear_interrupts(RT_NULL, RT_NULL);
    rt_pin_write(EPD_TPS_PWRUP_PIN, 1);
    powerup_started = rt_tick_get();
    return RT_EOK;
}

rt_err_t tps_wait_powerup(void)
{
    rt_uint8_t pg = 0, int1 = 0, int2 = 0, en = 0;
    for (int attempt = 0; attempt < TPS_POWERUP_ATTEMPTS; ++attempt)
    {
        if (attempt > 0)
        {
            rt_pin_write(EPD_TPS_PWRCOM_PIN, 0);
            rt_pin_write(EPD_TPS_PWRUP_PIN, 0);
            rt_thread_mdelay(TPS_RECOVERY_DISCHARGE_MS);
            rt_pin_write(EPD_TPS_WAKEUP_PIN, 0);
            wakeup_low_at = rt_tick_get();
            wakeup_low_valid = RT_TRUE;
            configured = RT_FALSE;
            if (tps_start_powerup() != RT_EOK) break;
        }
        pg = 0;
        while (rt_tick_get() - powerup_started < rt_tick_from_millisecond(TPS_POWERUP_ATTEMPT_MS))
        {
            if (read_reg(REG_PG, &pg) != RT_EOK) break;
            if ((pg & PG_ALL_RAILS) == PG_ALL_RAILS)
            {
                rt_pin_write(EPD_TPS_PWRCOM_PIN, 1);
                rt_thread_mdelay(TPS_VCOM_ON_MS);
                return RT_EOK;
            }
            rt_thread_mdelay(TPS_PG_POLL_MS);
        }
        tps_clear_interrupts(&int1, &int2);
        en = 0;
        (void)read_reg(REG_ENABLE, &en);
        if (attempt + 1 < TPS_POWERUP_ATTEMPTS)
        {
            LOG_W("powerup retry %d PG=%02x INT1=%02x INT2=%02x EN=%02x",
                  attempt + 1, pg, int1, int2, en);
        }
    }
    LOG_E("power failed PG=%02x INT1=%02x INT2=%02x EN=%02x", pg, int1, int2, en);
    return -RT_ERROR;
}

bool tps_rails_good(void)
{
    rt_uint8_t pg = 0;
    return read_reg(REG_PG, &pg) == RT_EOK && (pg & PG_ALL_RAILS) == PG_ALL_RAILS;
}

static rt_err_t wakeup_reload_nv(void)
{
    rt_uint8_t id = 0;
    if (!bus) return -RT_ERROR;
    rt_pin_write(EPD_TPS_PWRCOM_PIN, 0);
    rt_pin_write(EPD_TPS_PWRUP_PIN, 0);
    rt_pin_write(EPD_TPS_WAKEUP_PIN, 0);
    configured = RT_FALSE;
    rt_thread_mdelay(TPS_SLEEP_RESET_MS);
    rt_pin_write(EPD_TPS_WAKEUP_PIN, 1);
    rt_thread_mdelay(TPS_WAKEUP_MS);
    if (read_reg(REG_REVID, &id) != RT_EOK || !bsp_epd_pmic_supported(id))
        return -RT_ERROR;
    return RT_EOK;
}

static void wakeup_finish_sleep(void)
{
    rt_pin_write(EPD_TPS_PWRCOM_PIN, 0);
    rt_pin_write(EPD_TPS_PWRUP_PIN, 0);
    rt_pin_write(EPD_TPS_WAKEUP_PIN, 0);
    wakeup_low_at = rt_tick_get();
    wakeup_low_valid = RT_TRUE;
    configured = RT_FALSE;
}

rt_err_t tps_reload_eeprom_vcom(uint16_t *out_mv)
{
    uint16_t nv_mv = 0;
    rt_err_t rc = wakeup_reload_nv();
    if (rc == RT_EOK) rc = read_vcom_regs(&nv_mv);
    wakeup_finish_sleep();
    if (rc != RT_EOK) return -RT_ERROR;
    eeprom_vcom_mv = nv_mv;
    eeprom_vcom_valid = vcom_eeprom_in_range(nv_mv) ? RT_TRUE : RT_FALSE;
    if (out_mv) *out_mv = nv_mv;
    return RT_EOK;
}

rt_err_t tps_program_vcom(uint16_t vcom_mv)
{
    if (!bus || vcom_mv < TPS_VCOM_EEPROM_MIN_MV || vcom_mv > TPS_VCOM_EEPROM_MAX_MV)
        return -RT_ERROR;
    uint16_t code = (uint16_t)((vcom_mv + 5u) / 10u);
    uint16_t target_mv = (uint16_t)(code * 10u);
    uint16_t current_nv_mv = 0, verify_mv = 0;

    if (wakeup_reload_nv() != RT_EOK || read_vcom_regs(&current_nv_mv) != RT_EOK)
    {
        wakeup_finish_sleep();
        LOG_E("VCOM EEPROM wake/read failed");
        return -RT_ERROR;
    }
    if (current_nv_mv == target_mv)
    {
        eeprom_vcom_mv = target_mv;
        eeprom_vcom_valid = RT_TRUE;
        saved_vcom_mv = target_mv;
        vcom_override = RT_FALSE;
        wakeup_finish_sleep();
        LOG_I("TPS65185 EEPROM already -%u.%02uV, skipped write",
              (unsigned)(target_mv / 1000u), (unsigned)((target_mv % 1000u) / 10u));
        return RT_EOK;
    }

    /* TI SLVSAQ8G §8.4.3: write VCOM[8:0], clear INT1, assert VCOM2.PROG (bit 6),
     * wait for INT1.PRGC (bit 0) and PROG auto-clear. */
    if (write_vcom_volatile(target_mv) != RT_EOK)
    {
        wakeup_finish_sleep();
        return -RT_ERROR;
    }
    tps_clear_interrupts(RT_NULL, RT_NULL);
    rt_uint8_t prog_reg = (rt_uint8_t)(((code >> 8) & VCOM2_VCOM8_MASK) | VCOM2_PROG_BIT);
    if (write_reg(REG_VCOM2, prog_reg) != RT_EOK)
    {
        wakeup_finish_sleep();
        LOG_E("VCOM2.PROG write failed");
        return -RT_ERROR;
    }

    rt_bool_t prgc_seen = RT_FALSE;
    rt_bool_t prog_done = RT_FALSE;
    rt_uint8_t last_i1 = 0, last_v2 = VCOM2_PROG_BIT;
    rt_tick_t start = rt_tick_get();
    rt_tick_t limit = rt_tick_from_millisecond(TPS_PROG_TIMEOUT_MS);
    while (rt_tick_get() - start < limit)
    {
        rt_uint8_t i1 = 0, v2 = VCOM2_PROG_BIT;
        rt_thread_mdelay(TPS_PROG_POLL_MS);
        if (read_reg(REG_INT1, &i1) == RT_EOK)
        {
            last_i1 = i1;
            if (i1 & INT1_PRGC_BIT) prgc_seen = RT_TRUE;
        }
        if (read_reg(REG_VCOM2, &v2) == RT_EOK)
        {
            last_v2 = v2;
            if ((v2 & VCOM2_PROG_BIT) == 0 && prgc_seen)
            {
                prog_done = RT_TRUE;
                break;
            }
        }
    }
    if (!prog_done)
    {
        wakeup_finish_sleep();
        LOG_E("VCOM EEPROM PROG timeout (prgc=%u int1=0x%02x vcom2=0x%02x)",
              (unsigned)prgc_seen, last_i1, last_v2);
        return -RT_ERROR;
    }
    rt_thread_mdelay(10);

    /* Official TI verification: clear volatile VCOM[8:0] to 0x000, toggle WAKEUP
     * low->high to force EEPROM reload, and verify readback matches target. */
    if (write_checked(REG_VCOM1, 0x00) != RT_EOK ||
        write_checked(REG_VCOM2, 0x00) != RT_EOK ||
        wakeup_reload_nv() != RT_EOK ||
        read_vcom_regs(&verify_mv) != RT_EOK)
    {
        wakeup_finish_sleep();
        LOG_E("VCOM EEPROM verify sequence failed");
        return -RT_ERROR;
    }
    wakeup_finish_sleep();

    if (verify_mv != target_mv)
    {
        LOG_E("VCOM EEPROM verify mismatch: want=%umV got=%umV",
              (unsigned)target_mv, (unsigned)verify_mv);
        return -RT_ERROR;
    }
    eeprom_vcom_mv = target_mv;
    eeprom_vcom_valid = RT_TRUE;
    saved_vcom_mv = target_mv;
    vcom_override = RT_FALSE;
    LOG_I("TPS65185 EEPROM programmed & verified: -%u.%02uV",
          (unsigned)(target_mv / 1000u), (unsigned)((target_mv % 1000u) / 10u));
    return RT_EOK;
}
