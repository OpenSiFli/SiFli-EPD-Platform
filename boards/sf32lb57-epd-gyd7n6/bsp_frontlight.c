/* SPDX-License-Identifier: Apache-2.0 */
#include "rtconfig.h"
#ifdef BSP_USING_RTTHREAD
#include <rtthread.h>
#include <rtdevice.h>
#include "board.h"
#include "../../src/boards/frontlight_device.h"
#include "../../src/boards/frontlight_ramp.h"
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
#include <finsh.h>
#include <stdlib.h>
#endif

#define LOG_TAG "frontlight"
#define DBG_LEVEL DBG_INFO
#include "log.h"

#define AW99703_ADDR        0x36
#define AW99703_ENABLE_PIN  53
#define AW99703_MODE        0x02
#define AW99703_LEDCUR      0x03
#define AW99703_BSTCTR2     0x05
#define AW99703_LEDLSB      0x06
#define AW99703_LEDMSB      0x07
#define AW99703_LINEAR_I2C  0x14
#define AW99703_BACKLIGHT   0x01

#define FRONTLIGHT_RAMP_STACK_SIZE 1024
#define FRONTLIGHT_RAMP_PRIO       (RT_THREAD_PRIORITY_HIGH + 4)

static struct rt_device frontlight;
static struct rt_i2c_bus_device *frontlight_bus;
static uint8_t frontlight_percent;
static frontlight_mode_t frontlight_mode = FRONTLIGHT_MIXED;

static struct rt_mutex ramp_lock;
static struct rt_semaphore ramp_sem;
static struct rt_thread ramp_thread;
static ALIGN(RT_ALIGN_SIZE) rt_uint8_t ramp_stack[FRONTLIGHT_RAMP_STACK_SIZE];
static bool ramp_ready;
static bool ramp_active;
static bool hw_enabled;
static bool hw_standby_pending;
static bool pm_held;
static uint16_t cur_hw_level;
static frontlight_ramp_t ramp_state;

#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
static uint32_t dbg_ramp_steps;
static uint32_t dbg_ramp_i2c_writes;
static uint32_t dbg_ramp_start_ms;
static uint32_t dbg_ramp_last_ms;
#endif

static void frontlight_pm_set_locked(bool hold)
{
#ifdef RT_USING_PM
    if (hold && !pm_held)
    {
        rt_pm_request(PM_SLEEP_MODE_IDLE);
        pm_held = true;
    }
    else if (!hold && pm_held)
    {
        rt_pm_release(PM_SLEEP_MODE_IDLE);
        pm_held = false;
    }
#else
    (void)hold;
#endif
}

static uint8_t channel_current(frontlight_mode_t mode)
{
    uint8_t channels = mode == FRONTLIGHT_COOL ? 0x04 :
                       mode == FRONTLIGHT_WARM ? 0x02 : 0x06;
    return (19 << 3) | channels;
}

static rt_err_t aw99703_write(uint8_t reg, uint8_t value)
{
    uint8_t data[2] = {reg, value};
    struct rt_i2c_msg msg = {
        .addr = AW99703_ADDR,
        .flags = RT_I2C_WR,
        .buf = data,
        .len = sizeof(data),
    };

    return rt_i2c_transfer(frontlight_bus, &msg, 1) == 1 ? RT_EOK : -RT_EIO;
}

static void frontlight_hw_reset_locked(void)
{
    rt_pin_write(AW99703_ENABLE_PIN, PIN_LOW);
    frontlight_percent = 0;
    hw_enabled = false;
    hw_standby_pending = false;
    cur_hw_level = 0;
    frontlight_ramp_reset(&ramp_state);
    ramp_active = false;
    frontlight_pm_set_locked(false);
}

static void frontlight_ramp_wake_locked(void)
{
    if (!ramp_ready) return;
    if (!ramp_active)
    {
        ramp_active = true;
        frontlight_pm_set_locked(true);
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
        dbg_ramp_steps = 0;
        dbg_ramp_i2c_writes = 0;
        dbg_ramp_start_ms = rt_tick_get();
        dbg_ramp_last_ms = 0;
#endif
        rt_sem_release(&ramp_sem);
    }
}

static bool frontlight_ramp_tick_locked(void)
{
    if (!ramp_active || !hw_enabled)
    {
        ramp_active = false;
        hw_standby_pending = false;
        frontlight_pm_set_locked(false);
        return false;
    }

    if (hw_standby_pending)
    {
        if (ramp_state.target_q8 == 0)
        {
            /* AW99703 completed its built-in 8 ms analog soft-off: cut HWEN for 0 uA. */
            rt_pin_write(AW99703_ENABLE_PIN, PIN_LOW);
            hw_enabled = false;
            hw_standby_pending = false;
            cur_hw_level = 0;
            frontlight_ramp_reset(&ramp_state);
            ramp_active = false;
            frontlight_pm_set_locked(false);
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
            dbg_ramp_last_ms = rt_tick_get() - dbg_ramp_start_ms;
#endif
            return false;
        }
        /* Target turned back on during the 10 ms soft-off window: resume cleanly. */
        hw_standby_pending = false;
        if (aw99703_write(AW99703_MODE, AW99703_LINEAR_I2C | AW99703_BACKLIGHT) != RT_EOK)
        {
            frontlight_hw_reset_locked();
            LOG_E("AW99703 I2C resume failed");
            return false;
        }
    }

    bool more = frontlight_ramp_step(&ramp_state);
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
    ++dbg_ramp_steps;
#endif
    uint16_t level = frontlight_ramp_level_q8(ramp_state.cur_q8, frontlight_mode);
    if (ramp_state.target_q8 > 0 && level == 0u)
        level = 1u;

    if (level != cur_hw_level)
    {
        if (aw99703_write(AW99703_LEDLSB, level & 0x07u) != RT_EOK ||
            aw99703_write(AW99703_LEDMSB, level >> 3) != RT_EOK)
        {
            frontlight_hw_reset_locked();
            LOG_E("AW99703 I2C ramp write failed");
            return false;
        }
        cur_hw_level = level;
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
        ++dbg_ramp_i2c_writes;
#endif
    }

    if (!more)
    {
        if (ramp_state.target_q8 == 0)
        {
            /* Trigger AW99703 built-in 8 ms analog turn-off ramp before dropping HWEN. */
            if (aw99703_write(AW99703_MODE, AW99703_LINEAR_I2C) != RT_EOK)
            {
                frontlight_hw_reset_locked();
                LOG_E("AW99703 I2C standby write failed");
                return false;
            }
            hw_standby_pending = true;
            return true;
        }
        ramp_active = false;
        frontlight_pm_set_locked(false);
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
        dbg_ramp_last_ms = rt_tick_get() - dbg_ramp_start_ms;
#endif
        return false;
    }
    return true;
}

static void frontlight_ramp_entry(void *parameter)
{
    (void)parameter;
    const rt_tick_t tick_step = rt_tick_from_millisecond(FRONTLIGHT_RAMP_TICK_MS);

    for (;;)
    {
        rt_sem_take(&ramp_sem, RT_WAITING_FOREVER);
        rt_tick_t next_tick = rt_tick_get() + tick_step;

        for (;;)
        {
            rt_tick_t now = rt_tick_get();
            rt_int32_t wait_ticks = (rt_int32_t)(next_tick - now);
            if (wait_ticks > 0)
                rt_thread_delay((rt_tick_t)wait_ticks);
            next_tick += tick_step;

            rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);
            bool keep_going = frontlight_ramp_tick_locked();
            rt_mutex_release(&ramp_lock);
            if (!keep_going)
                break;
        }
    }
}

void bsp_frontlight_power_off(void)
{
    if (ramp_ready)
    {
        rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);
        rt_pin_mode(AW99703_ENABLE_PIN, PIN_MODE_OUTPUT);
        frontlight_hw_reset_locked();
        rt_mutex_release(&ramp_lock);
        return;
    }
    rt_pin_mode(AW99703_ENABLE_PIN, PIN_MODE_OUTPUT);
    rt_pin_write(AW99703_ENABLE_PIN, PIN_LOW);
    frontlight_percent = 0;
}

static rt_err_t frontlight_init(rt_device_t dev)
{
    (void)dev;
    frontlight_bus = rt_i2c_bus_device_find("i2c1");
    if (!frontlight_bus)
        return -RT_ENOSYS;

    rt_pin_mode(AW99703_ENABLE_PIN, PIN_MODE_OUTPUT);
    rt_pin_write(AW99703_ENABLE_PIN, PIN_LOW);
    rt_err_t res = rt_device_open(&frontlight_bus->parent,
                                  RT_DEVICE_OFLAG_RDWR | RT_DEVICE_FLAG_INT_TX |
                                  RT_DEVICE_FLAG_INT_RX);
    if (res != RT_EOK)
        return res;

    if (!ramp_ready)
    {
        rt_mutex_init(&ramp_lock, "fl_lck", RT_IPC_FLAG_PRIO);
        rt_sem_init(&ramp_sem, "fl_sem", 0, RT_IPC_FLAG_FIFO);
        frontlight_ramp_reset(&ramp_state);
        hw_enabled = false;
        hw_standby_pending = false;
        cur_hw_level = 0;
        ramp_active = false;
        pm_held = false;
        if (rt_thread_init(&ramp_thread, "fl_ramp", frontlight_ramp_entry, RT_NULL,
                           ramp_stack, sizeof(ramp_stack),
                           FRONTLIGHT_RAMP_PRIO, 5) == RT_EOK)
        {
            ramp_ready = true;
            rt_thread_startup(&ramp_thread);
        }
    }
    return RT_EOK;
}

static rt_size_t frontlight_read(rt_device_t dev, rt_off_t pos,
                                void *buffer, rt_size_t size)
{
    (void)dev;
    (void)pos;
    if (!buffer || size == 0)
        return 0;
    if (ramp_ready)
        rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);
    *(uint8_t *)buffer = frontlight_percent;
    if (ramp_ready)
        rt_mutex_release(&ramp_lock);
    return 1;
}

static rt_size_t frontlight_write(rt_device_t dev, rt_off_t pos,
                                 const void *buffer, rt_size_t size)
{
    (void)dev;
    (void)pos;
    uint8_t percent;

    if (!buffer || size == 0)
        return 0;
    percent = *(const uint8_t *)buffer;
    if (percent > 100)
        percent = 100;

    if (ramp_ready)
        rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);

    if (percent == frontlight_percent &&
        ((percent == 0 && !hw_enabled) || (percent > 0 && hw_enabled && !hw_standby_pending)))
    {
        if (ramp_ready)
            rt_mutex_release(&ramp_lock);
        return 1;
    }

    if (percent == 0)
    {
        if (!hw_enabled)
        {
            frontlight_hw_reset_locked();
            if (ramp_ready)
                rt_mutex_release(&ramp_lock);
            return 1;
        }
        frontlight_percent = 0;
        if (!ramp_ready)
        {
            frontlight_hw_reset_locked();
            return 1;
        }
        frontlight_ramp_set_target(&ramp_state, 0, false);
        frontlight_ramp_wake_locked();
        rt_mutex_release(&ramp_lock);
        return 1;
    }

    if (!hw_enabled)
    {
        rt_pin_write(AW99703_ENABLE_PIN, PIN_HIGH);
        rt_thread_mdelay(1); /* HWEN to I2C ready: at least 250 us. */
        /* PWM is unconnected. Keep standby until initial brightness is programmed. */
        if (aw99703_write(AW99703_MODE, AW99703_LINEAR_I2C) != RT_EOK ||
            /* 20 mA full scale; HVLED2 connects to WLED-, HVLED3 to CLED-. */
            aw99703_write(AW99703_LEDCUR, channel_current(frontlight_mode)) != RT_EOK ||
            /* L3 is 10 uH. */
            aw99703_write(AW99703_BSTCTR2, 0x40) != RT_EOK)
            goto failed;

        if (ramp_ready)
            frontlight_ramp_set_target(&ramp_state, percent, true);
        else
        {
            ramp_state.cur_q8 = (int32_t)percent << FRONTLIGHT_Q8_SHIFT;
            ramp_state.target_q8 = ramp_state.cur_q8;
            ramp_state.vel_q8 = 0;
        }

        uint16_t init_level = frontlight_ramp_level_q8(ramp_state.cur_q8, frontlight_mode);
        if (init_level == 0u) init_level = 1u;
        /* The chip latches the 11-bit brightness when LEDMSB is written. */
        if (aw99703_write(AW99703_LEDLSB, init_level & 0x07u) != RT_EOK ||
            aw99703_write(AW99703_LEDMSB, init_level >> 3) != RT_EOK ||
            aw99703_write(AW99703_MODE,
                          AW99703_LINEAR_I2C | AW99703_BACKLIGHT) != RT_EOK)
            goto failed;

        hw_enabled = true;
        hw_standby_pending = false;
        cur_hw_level = init_level;
        frontlight_percent = percent;
        if (ramp_ready && frontlight_ramp_is_active(&ramp_state))
            frontlight_ramp_wake_locked();
        if (ramp_ready)
            rt_mutex_release(&ramp_lock);
        return 1;
    }

    /* Already powered on: update spring target in < 5 us without blocking UI thread. */
    if (hw_standby_pending)
    {
        hw_standby_pending = false;
        frontlight_ramp_set_target(&ramp_state, percent, true);
        uint16_t init_level = frontlight_ramp_level_q8(ramp_state.cur_q8, frontlight_mode);
        if (init_level == 0u) init_level = 1u;
        if (aw99703_write(AW99703_LEDLSB, init_level & 0x07u) != RT_EOK ||
            aw99703_write(AW99703_LEDMSB, init_level >> 3) != RT_EOK ||
            aw99703_write(AW99703_MODE,
                          AW99703_LINEAR_I2C | AW99703_BACKLIGHT) != RT_EOK)
            goto failed;
        cur_hw_level = init_level;
    }
    else if (ramp_ready)
    {
        frontlight_ramp_set_target(&ramp_state, percent, false);
    }
    else
    {
        uint16_t level = frontlight_ramp_level_percent(percent, frontlight_mode);
        if (aw99703_write(AW99703_LEDLSB, level & 0x07u) != RT_EOK ||
            aw99703_write(AW99703_LEDMSB, level >> 3) != RT_EOK)
            goto failed;
        cur_hw_level = level;
        ramp_state.cur_q8 = (int32_t)percent << FRONTLIGHT_Q8_SHIFT;
        ramp_state.target_q8 = ramp_state.cur_q8;
        ramp_state.vel_q8 = 0;
    }

    frontlight_percent = percent;
    if (ramp_ready && frontlight_ramp_is_active(&ramp_state))
        frontlight_ramp_wake_locked();
    if (ramp_ready)
        rt_mutex_release(&ramp_lock);
    return 1;

failed:
    frontlight_hw_reset_locked();
    if (ramp_ready)
        rt_mutex_release(&ramp_lock);
    LOG_E("AW99703 I2C write failed");
    return 0;
}

static rt_err_t frontlight_control(rt_device_t dev, int command, void *argument)
{
    (void)dev;
    if (!argument) return -RT_EINVAL;

    if (command == FRONTLIGHT_CTRL_IS_RAMPING)
    {
        if (ramp_ready)
            rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);
        *(bool *)argument = ramp_active;
        if (ramp_ready)
            rt_mutex_release(&ramp_lock);
        return RT_EOK;
    }

    frontlight_mode_t *mode = argument;
    if (command == FRONTLIGHT_CTRL_GET_MODE)
    {
        if (ramp_ready)
            rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);
        *mode = frontlight_mode;
        if (ramp_ready)
            rt_mutex_release(&ramp_lock);
        return RT_EOK;
    }
    if (command != FRONTLIGHT_CTRL_SET_MODE) return -RT_ENOSYS;
    if ((unsigned)*mode >= FRONTLIGHT_MODE_COUNT) return -RT_EINVAL;

    if (ramp_ready)
        rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);
    if (*mode == frontlight_mode)
    {
        if (ramp_ready)
            rt_mutex_release(&ramp_lock);
        return RT_EOK;
    }
    if (hw_enabled && !hw_standby_pending)
    {
        /* Use current ramp position (cur_q8) so mode change mid-ramp never jumps. */
        uint16_t level = frontlight_ramp_level_q8(ramp_state.cur_q8, *mode);
        if (ramp_state.target_q8 > 0 && level == 0u) level = 1u;
        if (aw99703_write(AW99703_LEDCUR, channel_current(*mode)) != RT_EOK ||
            aw99703_write(AW99703_LEDLSB, level & 0x07u) != RT_EOK ||
            aw99703_write(AW99703_LEDMSB, level >> 3) != RT_EOK)
        {
            frontlight_hw_reset_locked();
            if (ramp_ready)
                rt_mutex_release(&ramp_lock);
            return -RT_EIO;
        }
        cur_hw_level = level;
    }
    frontlight_mode = *mode;
    if (ramp_ready)
        rt_mutex_release(&ramp_lock);
    return RT_EOK;
}

#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
static void fl_ramp_cmd(int argc, char **argv)
{
    if (argc >= 2 && rt_strcmp(argv[1], "set") == 0 && argc >= 3)
    {
        int pct = atoi(argv[2]);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        uint8_t val = (uint8_t)pct;
        rt_device_t dev = rt_device_find("lcdlight");
        if (!dev || rt_device_open(dev, RT_DEVICE_OFLAG_RDWR) != RT_EOK)
        {
            rt_kprintf("fl_ramp: open failed\n");
            return;
        }
        rt_size_t w = rt_device_write(dev, 0, &val, 1);
        uint8_t rb = 255;
        rt_device_read(dev, 0, &rb, 1);
        rt_device_close(dev);
        rt_kprintf("fl_ramp: set=%u write=%u readback=%u\n", val, (unsigned)w, rb);
        return;
    }
    if (ramp_ready) rt_mutex_take(&ramp_lock, RT_WAITING_FOREVER);
    rt_kprintf("fl_ramp: pct=%u mode=%u hw=%u standby=%u ramping=%u dac=%u cur_q8=%ld tgt_q8=%ld vel=%ld steps=%lu i2c=%lu last_ms=%lu\n",
               frontlight_percent, (unsigned)frontlight_mode,
               (unsigned)hw_enabled, (unsigned)hw_standby_pending,
               (unsigned)ramp_active, (unsigned)cur_hw_level,
               (long)ramp_state.cur_q8, (long)ramp_state.target_q8, (long)ramp_state.vel_q8,
               (unsigned long)dbg_ramp_steps, (unsigned long)dbg_ramp_i2c_writes,
               (unsigned long)dbg_ramp_last_ms);
    if (ramp_ready) rt_mutex_release(&ramp_lock);
}
MSH_CMD_EXPORT_ALIAS(fl_ramp_cmd, fl_ramp, Inspect or drive smooth frontlight ramp (fl_ramp | fl_ramp set <0..100>));
#endif

static int frontlight_register(void)
{
    frontlight.type = RT_Device_Class_Char;
    frontlight.init = frontlight_init;
    frontlight.read = frontlight_read;
    frontlight.write = frontlight_write;
    frontlight.control = frontlight_control;
    return rt_device_register(&frontlight, "lcdlight",
                              RT_DEVICE_FLAG_RDWR | RT_DEVICE_FLAG_STANDALONE);
}
INIT_COMPONENT_EXPORT(frontlight_register);
#endif
