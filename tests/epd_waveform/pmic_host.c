#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define RT_EOK 0
#define RT_ERROR 1
#define RT_TRUE true
#define RT_FALSE false
#define RT_NULL NULL
#define RT_I2C_WR 0
#define RT_I2C_RD 1
#define RT_DEVICE_FLAG_RDWR 1
#define RT_DEVICE_FLAG_INT_TX 2
#define RT_DEVICE_FLAG_INT_RX 4
#define PIN_MODE_OUTPUT 1
#define EPD_TPS_I2C_DEVICE_NAME "tps"
#define EPD_TPS_WAKEUP_PIN 42
#define EPD_TPS_PWRCOM_PIN 43
#define EPD_TPS_PWRUP_PIN 44
#define LOG_E(...) ((void)0)
#define LOG_W(...) ((void)0)
#define LOG_I(...) ((void)0)

typedef int rt_err_t;
typedef bool rt_bool_t;
typedef uint8_t rt_uint8_t;
typedef uint32_t rt_tick_t;
typedef void *rt_device_t;
struct rt_i2c_bus_device { int unused; };
struct rt_i2c_msg { uint16_t addr, flags, len; uint8_t *buf; };
struct rt_i2c_configuration { unsigned mode, addr, timeout, max_hz; };

static struct rt_i2c_bus_device mock_bus;
static rt_tick_t tick, pg_at;
static bool fail_read;
static uint8_t regs[256], pins[45];
static uint8_t nv_vcom1 = 0x7du, nv_vcom2 = 0x04u; /* TI factory default -1.25 V */
static unsigned eeprom_writes;
static rt_tick_t wakeup_fell_at;
static bool wakeup_ever_high;
static rt_tick_t edges[45];
static unsigned pg_reads, config_writes, pin_writes;

static rt_tick_t rt_tick_get(void) { return tick; }
static rt_tick_t rt_tick_from_millisecond(int delay) { return (rt_tick_t)delay; }
static void rt_thread_delay(rt_tick_t delay) { tick += delay; }
static void rt_thread_mdelay(int delay) { tick += (rt_tick_t)delay; }
static void rt_pin_mode(int pin, int mode) { (void)pin; CHECK(mode == PIN_MODE_OUTPUT); }
static void rt_pin_write(int pin, uint8_t on)
{
    uint8_t prev = pins[pin];
    pins[pin] = on;
    edges[pin] = tick;
    ++pin_writes;
    /* Simulate TI SLVSAQ8G: TPS65185 only enters SLEEP and reloads VCOM[8:0]
     * from internal EEPROM if WAKEUP stayed low past the 100 ms discharge delay. */
    if (pin == EPD_TPS_WAKEUP_PIN && prev && !on)
        wakeup_fell_at = tick;
    if (pin == EPD_TPS_WAKEUP_PIN && !prev && on)
    {
        if (!wakeup_ever_high || (tick - wakeup_fell_at) >= 100u)
        {
            regs[0x03] = nv_vcom1;
            regs[0x04] = nv_vcom2;
            regs[0x07] = 0;
            regs[0x08] = 0;
        }
        wakeup_ever_high = true;
    }
}
static rt_device_t rt_device_find(const char *name) { CHECK(name[0] == 't'); return &mock_bus; }
static int rt_device_open(rt_device_t dev, int flags) { CHECK(dev && flags); return RT_EOK; }
static int rt_i2c_configure(struct rt_i2c_bus_device *dev, const struct rt_i2c_configuration *cfg)
{ CHECK(dev == &mock_bus && cfg->max_hz == 400000); return RT_EOK; }
static bool bsp_epd_pmic_supported(uint8_t id) { return id == 5; }

static int rt_i2c_transfer(struct rt_i2c_bus_device *dev, struct rt_i2c_msg *msg, int count)
{
    CHECK(dev == &mock_bus && msg->flags == RT_I2C_WR && pins[EPD_TPS_WAKEUP_PIN]);
    uint8_t reg = msg->buf[0];
    if (count == 1)
    {
        CHECK(msg->len == 2 && !pins[EPD_TPS_PWRUP_PIN]);
        uint8_t val = msg->buf[1];
        if (reg == 0x04 && (val & 0x40u))
        {
            /* Simulate VCOM2.PROG committing VCOM[8:0] into EEPROM, clearing PROG,
             * and latching INT1.PRGC (bit 0). */
            nv_vcom1 = regs[0x03];
            nv_vcom2 = (uint8_t)(0x04u | (val & 0x01u));
            regs[0x04] = (uint8_t)(val & ~0x40u);
            regs[0x07] |= 0x01u;
            ++eeprom_writes;
        }
        else
        {
            regs[reg] = val;
        }
        ++config_writes;
    }
    else
    {
        CHECK(count == 2 && msg->len == 1 && msg[1].flags == RT_I2C_RD && msg[1].len == 1);
        if (reg == 0x0f)
        {
            ++pg_reads;
            if (fail_read) return 0;
            *msg[1].buf = pins[EPD_TPS_PWRUP_PIN] && tick >= pg_at ? 0xfa : 0;
        }
        else
        {
            *msg[1].buf = regs[reg];
            if (reg == 0x07 || reg == 0x08) regs[reg] = 0; /* read clears INT1/INT2 */
        }
    }
    return count;
}

#include "tps.inc"

int main(void)
{
    regs[0x10] = 5;
    CHECK(tps_init(2100) == RT_EOK && config_writes == 7);
    tps_enter_sleep();
    CHECK(!pins[EPD_TPS_WAKEUP_PIN] && edges[EPD_TPS_WAKEUP_PIN] - edges[EPD_TPS_PWRUP_PIN] == 150);

    CHECK(tps_start_powerup() == RT_EOK && config_writes == 14 && !pg_reads);
    rt_tick_t raised_at = edges[EPD_TPS_PWRUP_PIN];
    CHECK(raised_at - edges[EPD_TPS_WAKEUP_PIN] >= 10 && !pins[EPD_TPS_PWRCOM_PIN]);
    pg_at = raised_at + 12;
    tick += 7; /* CPU cache maintenance while the PMIC is ramping. */
    CHECK(tps_wait_powerup() == RT_EOK);
    CHECK(pg_reads == 4 && edges[EPD_TPS_PWRCOM_PIN] == raised_at + 13);
    CHECK(tick - edges[EPD_TPS_PWRCOM_PIN] == 10);
    unsigned writes = pin_writes;
    CHECK(tps_rails_good() && pin_writes == writes);

    rt_tick_t vcom_off = tps_disable_vcom();
    tick += 8; /* Pixel settlement already waited longer than the VCOM guard. */
    tps_finish_powerdown(vcom_off);
    CHECK(edges[EPD_TPS_PWRUP_PIN] == vcom_off + 8);
    CHECK(tick == vcom_off + 158 && !pins[EPD_TPS_WAKEUP_PIN]);

    CHECK(tps_start_powerup() == RT_EOK);
    fail_read = true;
    CHECK(tps_wait_powerup() != RT_EOK && !pins[EPD_TPS_PWRCOM_PIN]);
    tps_enter_sleep();
    CHECK(edges[EPD_TPS_PWRUP_PIN] - edges[EPD_TPS_PWRCOM_PIN] == 5);
    fail_read = false;
    CHECK(tps_start_powerup() == RT_EOK);
    raised_at = tick;
    pg_at = raised_at + 501;
    CHECK(tps_wait_powerup() != RT_EOK && tick == raised_at + 480 && !pins[EPD_TPS_PWRCOM_PIN]);
    tps_enter_sleep();

    /* Transient rail fault recovers automatically on retry attempt 2. */
    CHECK(tps_start_powerup() == RT_EOK);
    raised_at = tick;
    pg_at = raised_at + 200;
    CHECK(tps_wait_powerup() == RT_EOK && pins[EPD_TPS_PWRCOM_PIN]);
    tps_enter_sleep();

    /* STANDBY_HOT keeps WAKEUP high and retains registers across rail discharge. */
    CHECK(tps_start_powerup() == RT_EOK);
    pg_at = edges[EPD_TPS_PWRUP_PIN] + 6;
    CHECK(tps_wait_powerup() == RT_EOK);
    unsigned writes_before_standby = config_writes;
    rt_tick_t vcom_stdby = tps_disable_vcom();
    tps_finish_standby(vcom_stdby);
    CHECK(pins[EPD_TPS_WAKEUP_PIN] && !pins[EPD_TPS_PWRUP_PIN] && tps_in_standby());
    rt_tick_t hot_start = tick;
    CHECK(tps_start_powerup() == RT_EOK);
    CHECK(config_writes == writes_before_standby && edges[EPD_TPS_PWRUP_PIN] == hot_start);
    pg_at = hot_start + 4;
    CHECK(tps_wait_powerup() == RT_EOK);
    tps_finish_standby(tps_disable_vcom());
    CHECK(tps_get_vcom() == 2100);
    CHECK(tps_set_vcom(1100) != RT_EOK && tps_set_vcom(2900) != RT_EOK && tps_get_vcom() == 2100);
    unsigned writes_before_vcom = config_writes;
    CHECK(tps_set_vcom(1920) == RT_EOK && tps_get_vcom() == 1920);
    CHECK(config_writes == writes_before_vcom + 2 && regs[0x03] == 192 && regs[0x04] == 0);
    rt_tick_t drop_at = tick;
    tps_drop_standby();
    CHECK(tick == drop_at && !pins[EPD_TPS_WAKEUP_PIN] && !tps_in_standby());
    /* Cold-sleep VCOM update stores value and writes it on next power-up restore. */
    writes_before_vcom = config_writes;
    CHECK(tps_set_vcom(2250) == RT_EOK && tps_get_vcom() == 2250 && config_writes == writes_before_vcom);
    CHECK(tps_start_powerup() == RT_EOK && regs[0x03] == 225 && regs[0x04] == 0);
    tps_enter_sleep();

    /* VCOM EEPROM burn via VCOM2.PROG (bit 6), reload verify, skip redundant burn,
     * and cold boot adoption without overwriting VCOM1/VCOM2. */
    bool eep_valid = true;
    CHECK(tps_get_eeprom_vcom(&eep_valid) == 1250 && !eep_valid);
    CHECK(tps_program_vcom(1200) != RT_EOK && tps_program_vcom(2900) != RT_EOK);
    CHECK(eeprom_writes == 0);
    CHECK(tps_program_vcom(1980) == RT_EOK);
    CHECK(eeprom_writes == 1 && nv_vcom1 == 198 && (nv_vcom2 & 0x01u) == 0);
    CHECK(tps_get_vcom() == 1980 && tps_get_eeprom_vcom(&eep_valid) == 1980 && eep_valid);
    /* Redundant burn of the same value must skip EEPROM programming. */
    CHECK(tps_program_vcom(1980) == RT_EOK && eeprom_writes == 1);
    /* Test 9-bit VCOM (>2550 mV -> VCOM[8] == 1). */
    CHECK(tps_program_vcom(2620) == RT_EOK && eeprom_writes == 2);
    CHECK(nv_vcom1 == (262 & 0xff) && (nv_vcom2 & 0x01u) == 1);
    /* Cold init must adopt EEPROM VCOM (2620 mV) over fallback (2100 mV) and skip
     * writing VCOM1/VCOM2 (only 5 volatile sequence/VADJ writes). */
    unsigned writes_before_init = config_writes;
    CHECK(tps_init(2100) == RT_EOK);
    CHECK(config_writes == writes_before_init + 5);
    CHECK(tps_get_vcom() == 2620 && tps_get_eeprom_vcom(&eep_valid) == 2620 && eep_valid);
    uint16_t reloaded = 0;
    /* Volatile override in STANDBY_HOT must NOT fool live EEPROM reload! */
    CHECK(tps_set_vcom(1900) == RT_EOK && pins[EPD_TPS_WAKEUP_PIN] && regs[0x03] == 190);
    CHECK(tps_reload_eeprom_vcom(&reloaded) == RT_EOK && reloaded == 2620);

    puts("PASS: TPS production ramp, power-good polling, VCOM ordering, STANDBY_HOT, runtime VCOM, VCOM2.PROG EEPROM and discharge guards");
    return 0;
}
