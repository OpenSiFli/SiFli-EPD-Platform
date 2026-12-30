#include "platform/epd_render_profile.h"
/*
 * SPDX-FileCopyrightText: 2026 SiFli Technologies(Nanjing) Co., Ltd
 * SPDX-License-Identifier: Apache-2.0
 */
#include <rtthread.h>
#include <rtdevice.h>
#include <rthw.h>
#include <stdlib.h>
#include <string.h>
#ifdef RT_USING_FINSH
#include <finsh.h>
#endif
#include "board.h"
#include "drv_io.h"
#include "drv_lcd.h"
#include "mem_section.h"
#include "epd_memory.h"
#include "epd_e0470a03_timing.h"
#include "epd_tps.h"
#include "epd_waveform.h"
#include "gyd7n6/reference_waveform.h"
#include "../epd_display_chunks.h"
#include "../epd_gray_pixels.h"
#include "../epd_panel_pm.h"
#include "../../board_pm.h"
#ifdef RT_USING_PM
#include "platform/epd_power.h"
#if defined(SF32LB57X) && defined(SOC_BF0_HCPU)
#include "bf0_pm.h"
#ifdef BSP_USING_NOR_FLASH2
#include "drv_flash.h"
#endif
#ifdef RT_USING_SDIO
#include <drivers/mmcsd_core.h>
#endif
#include "platform/epd_pcm_output.h"
#include "services/sleep_guard.h"
#if defined(RT_USING_WIFI) && defined(AIC8800_USE_RT_WLAN)
#include <wlan_control.h>
#else
static inline bool wlan_radio_bus_active(void) { return false; }
#endif
#include "../../battery/battery.h"
static inline bool epd_thermal_load_active(void)
{
    return battery_is_charging() || wlan_radio_bus_active();
}
#define EPD_SCAN_DVFS 1
#endif
#endif
#ifndef EPD_SCAN_DVFS
static inline bool epd_thermal_load_active(void) { return false; }
#endif

#define DBG_LEVEL DBG_ERROR
#define LOG_TAG "epd.reference57"
#include "log.h"
#define THE_LCD_ID 0x19357
#define PANEL_WIDTH 1216
#define PANEL_HEIGHT 684
#define EPD_STATS_APP_LUT 32
#define EPD_STATS_APP_GC 33
#define EPD_STATS_PIPE 34
#define PIPE_EPOCHS 60u
#define PIPE_BAND_B_END  0u                 /* idx   0.. 59: +B until end_e -> settles 0x00 (q = Q_b - rem) */
#define PIPE_BAND_SHADOW PIPE_EPOCHS        /* idx  60..119: 3B + 9W from birth_e -> settles 0xFF (0 stripes!) */
#define PIPE_BAND_W_END  (2u * PIPE_EPOCHS) /* idx 120..179: -W until end_e -> settles 0xFF (q = rem) */
#define PIPE_BAND_W_PRE  (3u * PIPE_EPOCHS) /* idx 180..239: pre_b B + drive_w W from birth_e -> settles 0xFF */
#define PIPE_SHADOW_B    3u                 /* 3B + 9W = 140 ms asymmetric S-curve rail-clamping shadow */
#define PIPE_SHADOW_W    9u                 /* 3x -W white-rail recovery eliminates moving gray stripes! */
#define PIPE_MAX_SUBFRAMES 3000u
#define PIPE_IDLE_SUBFRAMES 108u /* 1264 ms: > VSCROLL_KEEPALIVE_MS (1050 ms), retired every 48 ms */
#define EPD_DEPOL_THRESHOLD_DEFAULT 16u
#define EPD_POLISH_HALF_DEFAULT 0u /* 0 = auto vendor GC16 0xFF zero-DC polish (18B/18W @ 21-38C) */
#define EPD_AUTO_GL16_UI_ERASE_MIN 4096u     /* ~0.5% screen: UI page switch / modal close -> Mode 5 GL16 */
#define EPD_AUTO_GL16_READER_ERASE_MIN 16384u /* Truly sparse chapter-end / post-cover page exposing large blank white */
#define PIPE_SHADOW_BANDS (PANEL_WIDTH / 32u)
#define PIPE_TILE_COLS ((PANEL_HEIGHT + 31u) / 32u)
#define PIPE_TILE_COUNT (PIPE_SHADOW_BANDS * PIPE_TILE_COLS)
#define PIPE_CURL_ROW_WORDS (PANEL_WIDTH / 64u)
enum { PIPE_TILE_UNKNOWN = 0u, PIPE_TILE_WHITE = 1u, PIPE_TILE_BLACK = 2u, PIPE_TILE_MIXED = 3u };
typedef struct {
    uint8_t tag[PIPE_TILE_COUNT];
    uint32_t h1[PIPE_TILE_COUNT];
    uint32_t h2[PIPE_TILE_COUNT];
    epd_gray_dirty_t frame_dirty;
} pipe_tile_cache_t;
typedef struct {
    const uint8_t *pixels;
    uint64_t sig;
    int32_t stride, width, height, off_x, off_y;
    uint16_t canvas_x, canvas_y;
    int32_t canvas_w, canvas_h;
    bool negative;
    bool valid;
} pipe_curl_pg_key_t;
typedef struct {
    uint8_t zone;     /* 1 = pure top_page, 2 = pure bot_page, 3 = active */
    uint8_t has_top;  /* 1 if column may read top_page */
    uint8_t has_bot;  /* 1 if column may read bot_page */
    uint8_t horiz_in; /* 1 if ny == 0 & whole col is deep clean paper back + 2px top/bot edge */
    int16_t act_y0;   /* inclusive non-flat y range (empty if act_y0 > act_y1) */
    int16_t act_y1;
    int16_t bot_y0;   /* inclusive pure flat bot_page y range (s >= sh_b_fp) */
    int16_t bot_y1;
    int16_t in_y0;    /* inclusive deep interior paper_pat y range */
    int16_t in_y1;
} pipe_lift_col_t;
typedef struct {
    uint64_t glass[PANEL_HEIGHT][PIPE_CURL_ROW_WORDS];
    uint64_t pg[2][PANEL_HEIGHT][PIPE_CURL_ROW_WORDS];
    pipe_lift_col_t cur_cols[PANEL_HEIGHT];
    pipe_lift_col_t prev_cols[PANEL_HEIGHT];
    epd_gray_dirty_t midgray;
    pipe_curl_pg_key_t key[2];
    uint32_t midgray_count;
    uint16_t glass_mask;
    uint16_t pg_mask[2];
    uint16_t sync_y0, sync_y1;
    uint16_t mg_clean_x0, mg_clean_x1, mg_clean_y0, mg_clean_y1;
    bool glass_valid;
    bool mg_clean_valid;
} pipe_curl_bp_t;
typedef char pipe_curl_bp_fits_prepared_nibble_half_[
    (sizeof(pipe_curl_bp_t) <= EPD_GRAY_BYTES / 2u) ? 1 : -1];
#define APP_ERASE_POLARITY_FRAMES 8u
#define APP_ERASE_FIRST 0x0fu /* black to white */
#define APP_ERASE_LAST  0x8fu /* dark gray to white */
L2_RET_BSS_SECT_BEGIN(epd_app_lut)
static const uint8_t *app_lut L2_RET_BSS_SECT(epd_app_lut);
static uint8_t staged_lut_count L2_RET_BSS_SECT(epd_app_lut);
static epd_frame_transition_t frame_transition L2_RET_BSS_SECT(epd_app_lut);
static bool app_lut_active L2_RET_BSS_SECT(epd_app_lut);
L2_RET_BSS_SECT_END

void epd_display_stage_frame(const uint8_t *phases, uint8_t count, epd_frame_transition_t transition)
{
    app_lut = phases;
    staged_lut_count = count;
    frame_transition = transition;
}
static LCDC_InitTypeDef lcdc_config;
/* Keep bulk pixel & secondary shadow buffers in L2 PSRAM; place hot dirty/pair
 * control structures (~1.9 KB) in L1 SRAM to avoid PSRAM bus contention. */
L2_NON_RET_BSS_SECT_BEGIN(reference57_pixels)
L2_NON_RET_BSS_SECT(reference57_pixels, ALIGN(64) static uint8_t mixed[PANEL_WIDTH * PANEL_HEIGHT]);
L2_NON_RET_BSS_SECT(reference57_pixels, static epd_gray_dirty_t sync_dirty);
L2_NON_RET_BSS_SECT(reference57_pixels, static epd_gray_dirty_t prepared_dirty);
L2_NON_RET_BSS_SECT(reference57_pixels, static epd_gray_dirty_t coverage_dirty);
L2_NON_RET_BSS_SECT(reference57_pixels, static uint8_t frame_coverage[EPD_GRAY_COVERAGE_BYTES]);
L2_NON_RET_BSS_SECT(reference57_pixels, static epd_gray_dirty_t fast_polish_dirty);
L2_NON_RET_BSS_SECT(reference57_pixels, static epd_gray_dirty_t pipe_dirty);
L2_NON_RET_BSS_SECT(reference57_pixels, static epd_gray_dirty_t pipe_frame_dirty);
L2_NON_RET_BSS_SECT(reference57_pixels, static epd_gray_dirty_t pipe_clamp_dirty);
L2_NON_RET_BSS_SECT(reference57_pixels, static uint32_t pipe_grp_min_sf[EPD_GRAY_DIRTY_WORDS]);
L2_NON_RET_BSS_SECT_END
static epd_gray_dirty_t frame_dirty;
static uint8_t present_pairs[256];
static rt_timer_t rail_idle_timer;
static uint32_t rail_keepalive_ms;
static uint32_t vcom_keepalive_ms;
static rt_tick_t last_vcom_off_at;
static volatile bool idle_poweroff_req;
static volatile bool vcom_timeout_req;
static volatile bool powering_off;
static bool vcom_active;
static bool standby_hot;
static bool standby_hot_enabled = true;
#ifdef EPD_SCAN_DVFS
static volatile bool scan_dvfs_active, discharge_dvfs_active;
static bool dvfs_enabled = true;
static uint32_t dvfs_scan_hits, dvfs_scan_skips, dvfs_discharge_hits, dvfs_last_scan_mhz;

static void dvfs_lock_buses(void)
{
#ifdef BSP_USING_NOR_FLASH2
    rt_flash_lock(FLASH2_BASE_ADDR);
#endif
#ifdef RT_USING_SDIO
    rt_mmcsd_lock();
#endif
}

static void dvfs_unlock_buses(void)
{
#ifdef RT_USING_SDIO
    rt_mmcsd_unlock();
#endif
#ifdef BSP_USING_NOR_FLASH2
    rt_flash_unlock(FLASH2_BASE_ADDR);
#endif
}

static bool dvfs_work_active(void)
{
    sleep_guard_snapshot_t guard;
    sleep_guard_snapshot(&guard);
    return guard.held_count > guard.draining_count;
}

static bool dvfs_try_enter(uint8_t mode, uint32_t expected_hz)
{
    if (!dvfs_enabled || epd_audio_is_active() || dvfs_work_active() || wlan_radio_bus_active())
        return false;
    dvfs_lock_buses();
    bool ok = false;
    uint8_t cur = rt_pm_run_mode_get();
    if (cur == mode && HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) == expected_hz)
    {
        ok = true;
    }
    else if (mode < cur)
    {
        rt_pm_run_enter(mode);
        ok = HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) == expected_hz;
    }
    else if (mode + 1u < PM_RUN_MODE_MAX)
    {
        /* rt_pm_run_enter() applies frequency changes synchronously when
         * target < current run_mode, and defers to tidle when target > current.
         * Stepping through (mode + 1) in a critical section applies the
         * downgrade deterministically even while rdview prefetches next page. */
        rt_enter_critical();
        rt_pm_run_enter((uint8_t)(mode + 1u));
        rt_pm_run_enter(mode);
        rt_exit_critical();
        ok = HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) == expected_hz;
    }
    if (ok) board_pm_tf_guard_clk_div();
    dvfs_unlock_buses();
    return ok;
}

static void dvfs_restore_high(void)
{
    if (rt_pm_run_mode_get() == PM_RUN_MODE_HIGH_SPEED &&
        HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) == 240000000u)
    {
        board_pm_tf_guard_clk_div();
        return;
    }
    dvfs_lock_buses();
    board_pm_sdio_prepare_hclk_up(240000000u);
    rt_pm_run_enter(PM_RUN_MODE_HIGH_SPEED);
    board_pm_tf_guard_clk_div();
    dvfs_unlock_buses();
}
#endif
static bool direct_active;
static int32_t direct_changed;
static bool temp_manual_override;
static uint32_t lut[HAL_LCDC_LOOKUP_TABLE_SIZE >> 2];
static struct rt_semaphore finished;
static rt_thread_t finish_thread;
static LCDC_HandleTypeDef *active_lcdc;
static LCDC_HandleTypeDef *panel_lcdc;
static volatile bool pipe_active, pipe_stop_req, pipe_abort_req, pipe_closing, pipe_polish_after, pipe_failed;
static volatile bool pipe_continuous, pipe_dc_balanced, pipe_vsync_waiting;
static bool last_pipe_dc_balanced;
static volatile uint32_t pipe_subframe, pipe_active_until, pipe_last_commit_sf, pipe_ingest_busy, pipe_vsync_target_sf;
static struct rt_semaphore pipe_vsync_sem;
static bool pipe_vsync_inited;
static uint32_t pipe_retire_cursor, pipe_last_retire_sf, pipe_sweep_start_sf, pipe_min_end_sf, pipe_batch_birth_sf, pipe_batch_birth_e;
static bool pipe_has_shadow;
static uint8_t pipe_drive_b, pipe_drive_w, pipe_pre_b, pipe_shadow_b, pipe_shadow_w, pipe_batch_b_stagger, pipe_max_b_stagger;
static bool pipe_batch_open, pipe_exited_lp, pipe_pm_held, pipe_dither, pipe_tiles_unknown_all;
static pipe_tile_cache_t *pipe_tiles;
static pipe_curl_bp_t *pipe_curl_bp;
static bool pipe_curl_bp_owned;
static uint8_t pipe_to_b[256];
static uint8_t pipe_to_w[256];
static uint8_t pipe_is_idle_w[256];

/* Screen-locked 8x8 Bayer ordered dithering thresholds (values 2..254 step 4):
 * preserves pure black (0..1 -> black) and pure white (254..255 -> white)
 * while converting L8 shadows, highlights, and anti-aliased grays into clean
 * 1-bit stipple patterns at 85.4 Hz with zero inter-frame phase shimmer. */
static const uint8_t pipe_bayer8[8][8] = {
    {   2u, 130u,  34u, 162u,  10u, 138u,  42u, 170u },
    { 194u,  66u, 226u,  98u, 202u,  74u, 234u, 106u },
    {  50u, 178u,  18u, 146u,  58u, 186u,  26u, 154u },
    { 242u, 114u, 210u,  82u, 250u, 122u, 218u,  90u },
    {  14u, 142u,  46u, 174u,   6u, 134u,  38u, 166u },
    { 206u,  78u, 238u, 110u, 198u,  70u, 230u, 102u },
    {  62u, 190u,  30u, 158u,  54u, 182u,  22u, 150u },
    { 254u, 126u, 222u,  94u, 246u, 118u, 214u,  86u },
};
static void (*sdk_complete)(LCDC_HandleTypeDef *);
static void (*sdk_error)(LCDC_HandleTypeDef *);
static HAL_LCDC_PixelFormat input_format;
static uint32_t frame_count, next_frame;
static volatile bool drawing, powered, collecting, pending, finishing;
static volatile bool resume_pending;
static volatile bool frame_succeeded;
static bool initialized, failed;
/* Low nibbles retain the desired image even when a request fails. */
static bool shadow_known, scan_started, recovery_init, init_only;
static int32_t changed;
static uint8_t *prepared_pixels;
static uint8_t *fast_erased_mask;
static rt_device_t prepared_lcd;
ALIGN(4) static uint16_t prepared_token;
static volatile bool prepared_busy, prepared_in_flight, bench_active;
static bool pairs_ready, fast_polish_pending;
static volatile bool clear_polish_req;
static bool fast_polish_enabled = true;
static uint8_t polish_slot;
static uint8_t polish_half_phases = EPD_POLISH_HALF_DEFAULT;
static uint8_t polish_active_half;
static uint32_t polish_phase_start;
static bool pipe_clamp_pending;
static uint8_t pipe_clamp_w_slot, pipe_clamp_b_slot;
static uint32_t pipe_clamp_start, pipe_clamp_len;
#define PIPE_CLAMP_PHASES 10u
static uint32_t fast_depol_budget;
static uint32_t fast_depol_threshold = EPD_DEPOL_THRESHOLD_DEFAULT;
static bool auto_gl16_enabled = true;
static uint32_t auto_gl16_hits;
static uint32_t last_erased_white, last_drawn_dark;
static EpdDrawMode prepared_mode;
static struct { const void *pixels; uint32_t stride; bool first, last; } chunk;
extern void BSP_EPD_BusIdle(void);

typedef struct {
    rt_tick_t prepare, poweron, scan, poweroff, commit, eof;
} request_timing_t;
typedef struct {
    int last_mode;
    uint32_t frame_count, skipped_frames, elapsed_ms, input_pixels;
    uint32_t completed, input, gl, gc, init, other, errors;
    request_timing_t timing;
} panel_stats_t;
static panel_stats_t panel_stats = {.last_mode = -1};
static request_timing_t request_timing;
static rt_tick_t request_started, scan_started_at;
static uint32_t request_frames, request_skipped, request_input_pixels;
static bool scan_timing_active;

static uint32_t stats_ms(rt_tick_t ticks)
{
    return (uint32_t)((uint64_t)ticks * 1000u / RT_TICK_PER_SECOND);
}

/* Count committed requests, including all scans of INIT + GC recovery.
 * Unchanged requests do not drive the panel and do not enter these counters. */
static void stats_finish_request(bool success)
{
    int mode = pipe_active ? EPD_STATS_PIPE :
               (app_lut_active ? EPD_STATS_APP_LUT : ref57_wave_get_selected_mode());
    if (!pipe_active && frame_transition == EPD_FRAME_APP_SWITCH) mode = EPD_STATS_APP_GC;
    rt_tick_t elapsed = rt_tick_get() - request_started;
    uint32_t elapsed_ms = stats_ms(elapsed);
    rt_base_t level = rt_hw_interrupt_disable();
    if (success)
    {
        panel_stats.last_mode = mode;
        panel_stats.frame_count = request_frames;
        panel_stats.skipped_frames = request_skipped;
        panel_stats.elapsed_ms = elapsed_ms;
        panel_stats.input_pixels = request_input_pixels;
        panel_stats.timing = request_timing;
        ++panel_stats.completed;
        if (mode == 1 || mode == EPD_WAVE_DU_FAST || mode == EPD_WAVE_A2_ULTRA) ++panel_stats.input;
        else if (mode == EPD_WAVE_GL16_FAST || mode == 5) ++panel_stats.gl;
        else if (mode == 0 || mode == EPD_STATS_APP_GC) ++panel_stats.gc;
        else if (mode == 3) ++panel_stats.init;
        else ++panel_stats.other;
    }
    else ++panel_stats.errors;
    rt_hw_interrupt_enable(level);
}

static void epd_sample_ambient_temp(bool post_deep_sleep)
{
    /* SF32LB57X on-chip TSEN is hardware-unusable and this board has no
     * external NTC on TPS65185 Pin 47 (TS). Keep EPD_DEFAULT_TEMP_C (21 C)
     * initialized by epd_wave_table() without overwriting explicit overrides. */
    (void)post_deep_sleep;
}

static void power_off(void);

#ifdef RT_USING_FINSH
static bool epd_panel_is_busy(void)
{
    return drawing || pipe_active || collecting || finishing ||
           prepared_busy || prepared_in_flight;
}

static bool epd_wait_panel_idle(uint32_t timeout_ms)
{
    rt_tick_t start = rt_tick_get();
    rt_tick_t limit = rt_tick_from_millisecond((int)timeout_ms);
    while (epd_panel_is_busy())
    {
        if (rt_tick_get() - start >= limit) return false;
        rt_thread_mdelay(20);
    }
    return true;
}

static void epd_vcom(int argc, char **argv)
{
    bool live_read = (argc == 1) || (argc == 2 && !strcmp(argv[1], "read"));
    if (live_read)
    {
#ifdef RT_USING_PM
        rt_pm_request(PM_SLEEP_MODE_IDLE);
#endif
        bool idle = epd_wait_panel_idle(3000u);
        if (idle)
        {
            uint16_t live_nv = 0;
            power_off();
            rt_err_t rc = tps_reload_eeprom_vcom(&live_nv);
            if (rc != RT_EOK)
            {
#ifdef RT_USING_PM
                rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
                rt_kprintf("epd_vcom: live EEPROM read failed\n");
                return;
            }
        }
#ifdef RT_USING_PM
        rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
        bool eep_valid = false;
        uint16_t eep_mv = tps_get_eeprom_vcom(&eep_valid);
        uint16_t act_mv = tps_get_vcom();
        rt_kprintf("epd_vcom active=%umV (-%u.%02uV) eeprom=%umV valid=%u fallback=%umV temp=%dC(z%d)%s\n",
                   (unsigned)act_mv, (unsigned)(act_mv / 1000u), (unsigned)((act_mv % 1000u) / 10u),
                   (unsigned)eep_mv, (unsigned)eep_valid, (unsigned)EPD_VCOM_MV,
                   epd_wave_get_temperature(), epd_wave_get_tempzone(),
                   idle ? "" : " (cached)");
        return;
    }
    if (argc == 3 && !strcmp(argv[1], "set"))
    {
        int mv = atoi(argv[2]);
        if (mv < 1300 || mv > 2800) goto usage;
#ifdef RT_USING_PM
        rt_pm_request(PM_SLEEP_MODE_IDLE);
#endif
        if (!epd_wait_panel_idle(3000u))
        {
#ifdef RT_USING_PM
            rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
            rt_kprintf("epd_vcom: panel busy, retry when idle\n");
            return;
        }
        power_off();
        rt_err_t rc = tps_set_vcom((uint16_t)mv);
#ifdef RT_USING_PM
        rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
        if (rc != RT_EOK)
        {
            rt_kprintf("epd_vcom: set %d mV failed\n", mv);
            return;
        }
        rt_kprintf("epd_vcom: volatile VCOM set to %u mV (-%u.%02uV)\n",
                   (unsigned)tps_get_vcom(), (unsigned)(tps_get_vcom() / 1000u),
                   (unsigned)((tps_get_vcom() % 1000u) / 10u));
        return;
    }
    if (argc == 3 && !strcmp(argv[1], "burn"))
    {
        int mv = atoi(argv[2]);
        if (mv < 1300 || mv > 2800) goto usage;
#ifdef RT_USING_PM
        rt_pm_request(PM_SLEEP_MODE_IDLE);
#endif
        if (!epd_wait_panel_idle(3000u))
        {
#ifdef RT_USING_PM
            rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
            rt_kprintf("epd_vcom: panel busy, retry when idle\n");
            return;
        }
        power_off();
        rt_err_t rc = tps_program_vcom((uint16_t)mv);
#ifdef RT_USING_PM
        rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
        if (rc != RT_EOK)
        {
            rt_kprintf("epd_vcom: EEPROM burn %d mV FAILED\n", mv);
            return;
        }
        bool eep_valid = false;
        uint16_t eep_mv = tps_get_eeprom_vcom(&eep_valid);
        rt_kprintf("epd_vcom: EEPROM burned & verified %u mV (-%u.%02uV) valid=%u\n",
                   (unsigned)eep_mv, (unsigned)(eep_mv / 1000u),
                   (unsigned)((eep_mv % 1000u) / 10u), (unsigned)eep_valid);
        return;
    }
usage:
    rt_kprintf("usage: epd_vcom [read | set <1300..2800> | burn <1300..2800>]\n");
}
MSH_CMD_EXPORT(epd_vcom, read/set/burn TPS65185 VCOM EEPROM (mV));
#endif

#if defined(RT_USING_FINSH) && (defined(EPD_DEBUG_CONSOLE) || (defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED))
static const char *stats_mode_name(int mode)
{
    switch (mode)
    {
    case -1: return "NONE";
    case 0: return "GC";
    case 1: return "INPUT_DU";
    case 3: return "INIT";
    case EPD_WAVE_GL16_FAST: return "GL_FAST";
    case 5: return "GL";
    case EPD_WAVE_TEXT: return "TEXT";
    case EPD_WAVE_DU_FAST: return "DU_FAST";
    case EPD_WAVE_A2_ULTRA: return "A2_ULTRA";
    case EPD_STATS_APP_LUT: return "APP_LUT";
    case EPD_STATS_APP_GC: return "APP_GC";
    case EPD_STATS_PIPE: return "PIPE";
    default: return "OTHER";
    }
}

static void epd_stats(int argc, char **argv)
{
    bool reset = argc == 2 && !strcmp(argv[1], "reset");
    if (argc != 1 && !reset)
    {
        rt_kprintf("usage: epd_stats [reset]\n");
        return;
    }
    rt_base_t level = rt_hw_interrupt_disable();
    if (reset)
    {
        /* In-flight requests count when they finish, even after a reset. */
        memset(&panel_stats, 0, sizeof(panel_stats));
        panel_stats.last_mode = -1;
    }
    panel_stats_t snapshot = panel_stats;
    rt_hw_interrupt_enable(level);
    rt_kprintf("epd_stats last_mode=%s mode=%d frame_count=%lu elapsed_ms=%lu\n",
               stats_mode_name(snapshot.last_mode), snapshot.last_mode,
               (unsigned long)snapshot.frame_count, (unsigned long)snapshot.elapsed_ms);
    rt_kprintf("epd_stats completed=%lu input=%lu gl=%lu gc=%lu init=%lu other=%lu errors=%lu\n",
               (unsigned long)snapshot.completed, (unsigned long)snapshot.input,
               (unsigned long)snapshot.gl, (unsigned long)snapshot.gc,
               (unsigned long)snapshot.init, (unsigned long)snapshot.other,
               (unsigned long)snapshot.errors);
    rt_kprintf("epd_stats prepare_ms=%lu poweron_ms=%lu scan_ms=%lu poweroff_ms=%lu commit_ms=%lu eof_ms=%lu input_pixels=%lu\n",
               (unsigned long)stats_ms(snapshot.timing.prepare),
               (unsigned long)stats_ms(snapshot.timing.poweron),
               (unsigned long)stats_ms(snapshot.timing.scan),
               (unsigned long)stats_ms(snapshot.timing.poweroff),
               (unsigned long)stats_ms(snapshot.timing.commit),
               (unsigned long)stats_ms(snapshot.timing.eof),
               (unsigned long)snapshot.input_pixels);
}
MSH_CMD_EXPORT(epd_stats, read or reset panel completion statistics);
#endif

#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
#ifdef BSP_USING_LCDC
static void epd_wave_rescan(bool clear_first);
#endif

static unsigned full_refresh_hz_x10(void)
{
    uint32_t line_clks = 388u + (uint32_t)ref57_wave_get_full_lel();
    return (unsigned)(240000000ull / (689ull * line_clks));
}

static void epd_wave_tune(int argc, char **argv)
{
    uint8_t du_b = 0, du_w = 0, du_pre = 0, a2_b = 0, a2_w = 0, a2_pre = 0;
    uint8_t full_w = 0, full_b = 0;
    bool bw_preshake = true;
    ref57_wave_get_fast_profile(&du_b, &du_w, &du_pre, &a2_b, &a2_w, &a2_pre, &bw_preshake);
    ref57_wave_get_full_boost(&full_w, &full_b);
    if (argc >= 2 && !strcmp(argv[1], "auto_temp"))
    {
        temp_manual_override = false;
        epd_wave_set_temperature(21);
    }
#ifdef EPD_SCAN_DVFS
    else if (argc >= 2 && !strcmp(argv[1], "dvfs"))
    {
        if (argc == 3)
        {
            dvfs_enabled = atoi(argv[2]) != 0;
            if (!dvfs_enabled && !scan_dvfs_active) dvfs_restore_high();
        }
    }
#endif
    else if (argc >= 2 && !strcmp(argv[1], "full_hz"))
    {
        if (argc != 3) goto usage;
        int hz = atoi(argv[2]);
        if (hz < 54 || hz > 85) goto usage;
        if (hz >= 85) ref57_wave_set_full_lel(EPD_WAVE_LEL_FAST);
        else
        {
            uint32_t clks = (24000000u + 689u * (uint32_t)hz / 2u) / (689u * (uint32_t)hz);
            uint32_t lel = clks > 388u ? clks - 388u : EPD_WAVE_LEL_FAST;
            if (lel < EPD_WAVE_LEL_FAST) lel = EPD_WAVE_LEL_FAST;
            if (lel > 255u) lel = 255u;
            ref57_wave_set_full_lel((uint8_t)lel);
        }
    }
    else if (argc >= 2 && !strcmp(argv[1], "wboost"))
    {
        if (argc < 3 || argc > 4) goto usage;
        int w = atoi(argv[2]);
        int b = argc == 4 ? atoi(argv[3]) : 0;
        if (w < 0 || w > 24 || b < 0 || b > 24) goto usage;
        ref57_wave_set_full_boost((uint8_t)w, (uint8_t)b);
    }
#ifdef BSP_USING_LCDC
    else if (argc >= 2 && !strcmp(argv[1], "rescan"))
    {
        bool clear = argc >= 3 && !strcmp(argv[2], "clear");
        epd_wave_rescan(clear);
        return;
    }
#endif
    else if (argc >= 2 && !strcmp(argv[1], "auto_gl16"))
    {
        if (argc == 3) auto_gl16_enabled = atoi(argv[2]) != 0;
    }
    else if (argc >= 2 && !strcmp(argv[1], "standby"))
    {
        if (argc == 3) standby_hot_enabled = atoi(argv[2]) != 0;
    }
    else if (argc >= 2 && !strcmp(argv[1], "polish"))
    {
        if (argc == 3) fast_polish_enabled = atoi(argv[2]) != 0;
    }
    else if (argc >= 2 && !strcmp(argv[1], "polish_half"))
    {
        if (argc == 3)
        {
            int v = atoi(argv[2]);
            if (v != 0 && (v < 3 || v > 36)) goto usage;
            polish_half_phases = (uint8_t)v;
        }
    }
    else if (argc >= 2 && !strcmp(argv[1], "depol"))
    {
        if (argc == 3)
        {
            int v = atoi(argv[2]);
            if (v < 0 || v > 500) goto usage;
            fast_depol_threshold = (uint32_t)v;
        }
    }
    else if (argc >= 2 && !strcmp(argv[1], "preshake"))
    {
        if (argc == 3)
            ref57_wave_set_fast_profile(du_b, du_w, du_pre, a2_b, a2_w, a2_pre, atoi(argv[2]) != 0);
    }
    else if (argc >= 2 && !strcmp(argv[1], "temp"))
    {
        if (argc == 3) { temp_manual_override = true; epd_wave_set_temperature(atoi(argv[2])); }
    }
    else if (argc >= 2 && !strcmp(argv[1], "vcom"))
    {
        if (argc == 3)
        {
            int mv = atoi(argv[2]);
            if (mv < 1500 || mv > 2500) goto usage;
            if (drawing || pipe_active || collecting || finishing ||
                prepared_busy || prepared_in_flight)
            {
                rt_kprintf("epd_wave: panel busy, retry when idle\n");
                return;
            }
            power_off();
            if (tps_set_vcom((uint16_t)mv) != RT_EOK)
            {
                rt_kprintf("epd_wave: set vcom=%d mV failed\n", mv);
                return;
            }
        }
    }
    else if (argc >= 2 && !strcmp(argv[1], "mode"))
    {
        if (argc == 3) epd_wave_set_mode(atoi(argv[2]));
    }
    else if (argc >= 4 && !strcmp(argv[1], "du"))
    {
        int b = atoi(argv[2]), w = atoi(argv[3]);
        int pre = argc >= 5 ? atoi(argv[4]) : (int)du_pre;
        if (b < 3 || b > 22 || w < 3 || w > 22 || pre < 0 || pre > 6) goto usage;
        ref57_wave_set_fast_profile((uint8_t)b, (uint8_t)w, (uint8_t)pre,
                                    a2_b, a2_w, a2_pre, bw_preshake);
    }
    else if (argc >= 4 && !strcmp(argv[1], "a2"))
    {
        int b = atoi(argv[2]), w = atoi(argv[3]);
        int pre = argc >= 5 ? atoi(argv[4]) : (int)a2_pre;
        if (b < 3 || b > 22 || w < 3 || w > 22 || pre < 0 || pre > 6) goto usage;
        ref57_wave_set_fast_profile(du_b, du_w, du_pre,
                                    (uint8_t)b, (uint8_t)w, (uint8_t)pre, bw_preshake);
    }
    else if (argc >= 2)
    {
        int d = atoi(argv[1]);
        int a = argc >= 3 ? atoi(argv[2]) : (int)a2_w;
        int p = argc >= 4 ? atoi(argv[3]) : (int)bw_preshake;
        if (d < 3 || d > 22 || a < 3 || a > 22) goto usage;
        ref57_wave_set_fast_params((uint8_t)d, (uint8_t)a, p != 0);
        if (argc >= 5)
        {
            temp_manual_override = true;
            epd_wave_set_temperature(atoi(argv[4]));
        }
    }
    ref57_wave_get_fast_profile(&du_b, &du_w, &du_pre, &a2_b, &a2_w, &a2_pre, &bw_preshake);
    ref57_wave_get_full_boost(&full_w, &full_b);
    unsigned eff_pol = polish_half_phases ? polish_half_phases : ref57_wave_polish_half_phases();
    unsigned fhz = full_refresh_hz_x10();
    bool eep_valid = false;
    uint16_t eep_mv = tps_get_eeprom_vcom(&eep_valid);
    rt_kprintf("epd_wave du=%u/%u+%u a2=%u/%u+%u gl_bw_preshake=%u auto_gl16=%u(%lu ew=%lu dd=%lu) polish=%u(%uB%uW%s) depol=%lu/%lu dc_bal=%u mode_override=%d temp_c=%d zone=%d vcom_mv=%u(eep=%u%s) full_hz=%u.%u(lel=%u) wboost=%u/%u standby_hot=%u vcom_ka_ms=%lu skipped=%lu\n",
               (unsigned)du_b, (unsigned)du_w, (unsigned)du_pre,
               (unsigned)a2_b, (unsigned)a2_w, (unsigned)a2_pre,
               (unsigned)bw_preshake, (unsigned)auto_gl16_enabled,
               (unsigned long)auto_gl16_hits, (unsigned long)last_erased_white,
               (unsigned long)last_drawn_dark, (unsigned)fast_polish_enabled,
               eff_pol, eff_pol, polish_half_phases ? "" : ":auto",
               (unsigned long)fast_depol_budget, (unsigned long)fast_depol_threshold,
               (unsigned)(pipe_active ? pipe_dc_balanced : last_pipe_dc_balanced),
               epd_wave_get_mode(), epd_wave_get_temperature(), epd_wave_get_tempzone(),
               (unsigned)tps_get_vcom(), (unsigned)eep_mv, eep_valid ? "" : ":unset",
               fhz / 10u, fhz % 10u, (unsigned)ref57_wave_get_full_lel(),
               (unsigned)full_w, (unsigned)full_b,
               (unsigned)standby_hot_enabled,
               (unsigned long)vcom_keepalive_ms, (unsigned long)panel_stats.skipped_frames);
#ifdef EPD_SCAN_DVFS
    rt_kprintf("epd_dvfs en=%u hclk_now=%luM scan_mhz=%lu hits=%lu skips=%lu disch=%lu\n",
               (unsigned)dvfs_enabled, (unsigned long)(HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) / 1000000u),
               (unsigned long)dvfs_last_scan_mhz, (unsigned long)dvfs_scan_hits,
               (unsigned long)dvfs_scan_skips, (unsigned long)dvfs_discharge_hits);
#endif
    return;
usage:
    rt_kprintf("usage: epd_wave_tune [du <b> <w> [pre] | a2 <b> <w> [pre] | preshake <0|1> | auto_gl16 <0|1> | polish <0|1> | polish_half <0|3..36> | depol <0..500>]\n");
    rt_kprintf("       epd_wave_tune [temp <C> | auto_temp | vcom <1500..2500> | full_hz <54..85> | wboost <0..24> [bboost] | rescan [clear] | standby <0|1> | mode <-1|0|1|4|5|17|18>]\n");
}
MSH_CMD_EXPORT(epd_wave_tune, inspect or tune fast EPD waveform and standby settings);
#endif

static void panel_quiesce(void)
{
    epd_e0470a03_timing_stop();
    /* Stop panel drive even when the next scan reuses the powered rails. */
    HAL_PIN_Set(PAD_PA26, GPIO_A26, PIN_NOPULL, 1);
    BSP_GPIO_Set(26, 0, 1);
    BSP_LCD_GMODE_Set(0);
    HAL_Delay_us(20);
}

static void panel_enable_oe(void)
{
    GPIO_InitTypeDef oe = {.Pin = 26, .Mode = GPIO_MODE_INPUT, .Pull = GPIO_NOPULL};
    HAL_GPIO_Init(hwp_gpio1, &oe);
    HAL_PIN_Set(PAD_PA26, LCDC1_TCON_SDOE, PIN_NOPULL, 1);
}

static void finish_power_off(rt_tick_t vcom_disabled_at, bool keep_standby)
{
    /* LCDC/PTM1 are already quiesced and VCOM is off. Release IDLE before the
     * 150 ms passive rail discharge so the MCU can enter LIGHT sleep while
     * powered/powering_off keep DEEP sleep and new power-ups gated. */
#ifdef EPD_SCAN_DVFS
    scan_dvfs_active = false;
#endif
#ifdef RT_USING_PM
    rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
#ifdef EPD_SCAN_DVFS
    /* Drop to 48 MHz D1 (DLL1/DLL2 off) across the 150 ms passive discharge
     * for single non-burst turns so SoC floor drops from ~18 mA to ~3 mA. */
    if (!keep_standby && rail_keepalive_ms == 0u && !pipe_active && !bench_active)
    {
        if (dvfs_try_enter(PM_RUN_MODE_MEDIUM_SPEED, 48000000u))
        {
            discharge_dvfs_active = true;
            ++dvfs_discharge_hits;
        }
    }
    else
    {
        dvfs_restore_high();
    }
#endif
    if (keep_standby)
    {
        tps_finish_standby(vcom_disabled_at);
        standby_hot = true;
    }
    else
    {
        tps_finish_powerdown(vcom_disabled_at);
        standby_hot = false;
    }
#ifdef EPD_SCAN_DVFS
    bool was_discharge_dvfs = discharge_dvfs_active;
    discharge_dvfs_active = false;
    if (was_discharge_dvfs && (epd_audio_is_active() || dvfs_work_active() || wlan_radio_bus_active()))
        dvfs_restore_high();
#endif
    BSP_EPD_BusIdle();
    epd_e0470a03_timing_release();
    powered = false;
    vcom_active = false;
}

static void rail_idle_timeout(void *parameter)
{
    (void)parameter;
    if (vcom_active) vcom_timeout_req = true;
    else idle_poweroff_req = true;
    rt_sem_release(&finished);
}

void epd_display_set_rail_keepalive_ms(uint32_t ms)
{
    rail_keepalive_ms = ms;
    if (ms == 0u) vcom_keepalive_ms = 0u;
}

void epd_display_set_vcom_keepalive_ms(uint32_t ms)
{
    vcom_keepalive_ms = ms;
}

void epd_panel_sleep(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool drop = standby_hot && !powered && !powering_off &&
                !drawing && !collecting && !finishing;
    if (drop)
    {
        standby_hot = false;
        powering_off = true;
    }
    rt_hw_interrupt_enable(level);
    if (drop)
    {
        tps_drop_standby();
        powering_off = false;
    }
}

bool epd_panel_clock_owned(void)
{
#ifdef EPD_SCAN_DVFS
    return scan_dvfs_active || discharge_dvfs_active ||
           ((idle_poweroff_req || powering_off) && rail_keepalive_ms == 0u &&
            !pipe_active && !bench_active);
#else
    return false;
#endif
}

static void power_off(void)
{
    if (rail_idle_timer) rt_timer_stop(rail_idle_timer);
    rt_base_t level = rt_hw_interrupt_disable();
    idle_poweroff_req = false;
    vcom_timeout_req = false;
    rt_hw_interrupt_enable(level);
    while (powering_off) rt_thread_mdelay(2);
    if (!powered)
    {
        if (standby_hot)
        {
            tps_drop_standby();
            standby_hot = false;
        }
        return;
    }
    panel_quiesce();
    rt_tick_t vcom_at = vcom_active ? tps_disable_vcom() : last_vcom_off_at;
    vcom_active = false;
    finish_power_off(vcom_at, false);
}

static int start_power_on(LCDC_HandleTypeDef *lcdc, bool *cold)
{
    if (rail_idle_timer) rt_timer_stop(rail_idle_timer);
    rt_base_t level = rt_hw_interrupt_disable();
    idle_poweroff_req = false;
    vcom_timeout_req = false;
    rt_hw_interrupt_enable(level);
    while (powering_off) rt_thread_mdelay(2);
    /* Idle power-down may have finished while this request was waiting. */
    *cold = !powered;
    if (!*cold)
    {
        /* Keep the TCON claim and rails across warm handoffs; check PG first
         * (75 us I2C read), then skip VCOM bounce delay if already active. */
        if (!tps_rails_good()) return -RT_ERROR;
        if (!vcom_active)
        {
            tps_enable_vcom();
            vcom_active = true;
        }
        return RT_EOK;
    }
#ifdef RT_USING_PM
    rt_pm_request(PM_SLEEP_MODE_IDLE);
#endif
    BSP_LCD_PowerUp();
    /* SDK DEEP sleep stops the clocks without issuing LCD CTRL_RESUME.
     * Restore the TCON before enabling panel power. */
    bool woke_deep = resume_pending;
    if (resume_pending)
    {
        if (HAL_LCDC_Resume(lcdc) != HAL_OK) goto fail;
        HAL_LCDC_SetROIArea(lcdc, 0, 0, PANEL_WIDTH - 1, PANEL_HEIGHT - 1);
        resume_pending = false;
    }
    epd_sample_ambient_temp(woke_deep);
#ifdef EPD_SCAN_DVFS
    /* Keep HCLK at 240 MHz during panel scan (only the 150 ms passive rail
     * discharge drops to 48 MHz D1) so SDMMC1/SDMMC2 never enter the 144 MHz
     * odd div=3 (6.94 ns) clock state while keeping 48 MHz High-Speed stable. */
    scan_dvfs_active = false;
    dvfs_restore_high();
    dvfs_last_scan_mhz = HAL_RCC_GetHCLKFreq(CORE_ID_HCPU) / 1000000u;
    HAL_LCDC_SetFreq(lcdc, lcdc_config.freq);
#endif
    panel_enable_oe();
    if (!epd_e0470a03_timing_prepare(lcdc)) goto fail;
    if (tps_start_powerup() != RT_EOK)
    {
        panel_quiesce();
        tps_enter_sleep();
        standby_hot = false;
        goto fail;
    }
    standby_hot = false;
    powered = true; /* Also owns a started ramp until failure cleanup. */
    return RT_EOK;

fail:
#ifdef EPD_SCAN_DVFS
    scan_dvfs_active = false;
    dvfs_restore_high();
#endif
    BSP_EPD_BusIdle();
    epd_e0470a03_timing_release();
#ifdef RT_USING_PM
    rt_pm_release(PM_SLEEP_MODE_IDLE);
#endif
    return -RT_ERROR;
}

static void launch_scan(LCDC_HandleTypeDef *lcdc, int frames);
static EPD_GRAY_HOT bool start_pipe_subframe(LCDC_HandleTypeDef *lcdc, uint32_t sf);
static EPD_GRAY_HOT void epd_active_pairs_collect(bool partial_diag_zero,
                                                  uint32_t *erased_white_out,
                                                  uint32_t *drawn_dark_out);

static void clear_fast_polish(void)
{
    if (!fast_polish_pending) return;
    if (fast_erased_mask)
    {
        unsigned next = 0, offset, length;
        while (epd_gray_next_span(&fast_polish_dirty, &next, &offset, &length))
            memset(fast_erased_mask + offset / 8u, 0, length / 8u);
    }
    memset(&fast_polish_dirty, 0, sizeof(fast_polish_dirty));
    fast_polish_pending = false;
}

static EPD_GRAY_HOT unsigned apply_fast_polish(uint8_t slot)
{
    if (!fast_polish_pending || !fast_erased_mask || !slot) return 0u;
    const uint32_t slot4 = (uint32_t)slot * 0x01010101u;
    const uint32_t zero = 0u;
    unsigned polished = 0u, next = 0, offset, length;
    while (epd_gray_next_span(&fast_polish_dirty, &next, &offset, &length))
    {
        /* offset and length are multiples of EPD_GRAY_BLOCK_BYTES (64 pixels = 8 mask bytes). */
        unsigned b0 = offset >> 3, b1 = (offset + length) >> 3;
        for (unsigned bi = b0; bi < b1; bi += 8u)
        {
            uint32_t m0, m1;
            memcpy(&m0, fast_erased_mask + bi, 4u);
            memcpy(&m1, fast_erased_mask + bi + 4u, 4u);
            if (!(m0 | m1)) continue;
            memcpy(fast_erased_mask + bi, &zero, 4u);
            memcpy(fast_erased_mask + bi + 4u, &zero, 4u);
            bool block_marked = false;
            uint32_t words[2] = {m0, m1};
            for (unsigned wi = 0; wi < 2u; ++wi)
            {
                uint32_t mw = words[wi];
                if (!mw) continue;
                unsigned wbase = (bi + wi * 4u) << 3;
                if (mw == 0xffffffffu)
                {
                    for (unsigned off = 0; off < 32u; off += 4u)
                    {
                        uint32_t cur4;
                        memcpy(&cur4, mixed + wbase + off, 4u);
                        if (cur4 == 0xffffffffu)
                        {
                            memcpy(mixed + wbase + off, &slot4, 4u);
                            polished += 4u;
                            block_marked = true;
                        }
                        else if ((cur4 & 0xf0u) == 0xf0u ||
                                 (cur4 & 0x0000f000u) == 0x0000f000u ||
                                 (cur4 & 0x00f00000u) == 0x00f00000u ||
                                 (cur4 & 0xf0000000u) == 0xf0000000u)
                        {
                            for (unsigned k = 0; k < 4u; ++k)
                            {
                                uint8_t cur = mixed[wbase + off + k];
                                if (cur == 0xffu)
                                {
                                    mixed[wbase + off + k] = slot;
                                    ++polished;
                                    block_marked = true;
                                }
                                else if ((cur >> 4) == 15u && (cur & 15u) > 0u)
                                {
                                    uint8_t reset_pair = (uint8_t)(cur & 15u);
                                    mixed[wbase + off + k] = reset_pair;
                                    present_pairs[reset_pair] = 1u;
                                    block_marked = true;
                                }
                            }
                        }
                    }
                    continue;
                }
                while (mw)
                {
                    unsigned bit = (unsigned)__builtin_ctz(mw);
                    mw &= mw - 1u;
                    unsigned idx = wbase + bit;
                    uint8_t cur = mixed[idx];
                    if (cur == 0xffu)
                    {
                        mixed[idx] = slot;
                        ++polished;
                        block_marked = true;
                    }
                    else if ((cur >> 4) == 15u && (cur & 15u) > 0u)
                    {
                        /* Fast-erased pixels landing on a non-white gray (e.g. #EEEEEE
                         * card/dock surface) may retain residual dark pigment. Re-seed
                         * source to 0 so GL16 drives a full W->B->gray reset instead of
                         * a white-to-light-gray nudge that bakes the ghost in. */
                        uint8_t reset_pair = (uint8_t)(cur & 15u);
                        mixed[idx] = reset_pair;
                        present_pairs[reset_pair] = 1u;
                        block_marked = true;
                    }
                }
            }
            if (block_marked)
                epd_gray_mark(&frame_dirty, bi << 3);
        }
    }
    memset(&fast_polish_dirty, 0, sizeof(fast_polish_dirty));
    fast_polish_pending = false;
    return polished;
}

static void clear_pipe_clamp(void)
{
    if (!pipe_clamp_pending) return;
    memset(&pipe_clamp_dirty, 0, sizeof(pipe_clamp_dirty));
    pipe_clamp_pending = false;
}

static EPD_GRAY_HOT unsigned apply_pipe_clamp(uint8_t w_slot, uint8_t b_slot,
                                              bool *used_w, bool *used_b)
{
    if (!pipe_clamp_pending || (!w_slot && !b_slot)) return 0u;
    const uint32_t w4 = (uint32_t)w_slot * 0x01010101u;
    const uint32_t b4 = (uint32_t)b_slot * 0x01010101u;
    unsigned clamped = 0u, next = 0, offset, length;
    bool did_w = false, did_b = false;
    while (epd_gray_next_span(&pipe_clamp_dirty, &next, &offset, &length))
    {
        for (unsigned blk_off = offset; blk_off < offset + length; blk_off += EPD_GRAY_BLOCK_BYTES)
        {
            bool block_marked = false;
            for (unsigned i = blk_off; i < blk_off + EPD_GRAY_BLOCK_BYTES; i += 4u)
            {
                uint32_t cur4;
                memcpy(&cur4, mixed + i, 4u);
                if (cur4 == 0xffffffffu && w_slot)
                {
                    memcpy(mixed + i, &w4, 4u);
                    clamped += 4u;
                    did_w = true;
                    block_marked = true;
                }
                else if (cur4 == 0x00000000u && b_slot)
                {
                    memcpy(mixed + i, &b4, 4u);
                    clamped += 4u;
                    did_b = true;
                    block_marked = true;
                }
                else
                {
                    for (unsigned k = 0u; k < 4u; ++k)
                    {
                        uint8_t cur = mixed[i + k];
                        if (cur == 0xffu && w_slot)
                        {
                            mixed[i + k] = w_slot;
                            ++clamped;
                            did_w = true;
                            block_marked = true;
                        }
                        else if (cur == 0x00u && b_slot)
                        {
                            mixed[i + k] = b_slot;
                            ++clamped;
                            did_b = true;
                            block_marked = true;
                        }
                    }
                }
            }
            if (block_marked)
                epd_gray_mark(&frame_dirty, blk_off);
        }
    }
    memset(&pipe_clamp_dirty, 0, sizeof(pipe_clamp_dirty));
    pipe_clamp_pending = false;
    if (used_w) *used_w = did_w;
    if (used_b) *used_b = did_b;
    return clamped;
}

static EPD_GRAY_HOT void apply_polish_lut_override(uint32_t *target_lut, uint32_t frame_idx)
{
    if (polish_slot)
    {
        uint32_t half = polish_active_half ? polish_active_half : polish_half_phases;
        uint32_t code = 0u;
        if (frame_idx >= polish_phase_start)
        {
            uint32_t rel = frame_idx - polish_phase_start;
            if (rel < half) code = 1u;              /* +B rail-saturated stiction break */
            else if (rel < 2u * half) code = 2u;    /* -W exact zero-DC bright white rail */
        }
        target_lut[polish_slot] = 0xff000000u | code;
    }
    if (pipe_clamp_w_slot || pipe_clamp_b_slot)
    {
        bool active = (frame_idx >= pipe_clamp_start &&
                       frame_idx < pipe_clamp_start + pipe_clamp_len);
        if (pipe_clamp_w_slot)
            target_lut[pipe_clamp_w_slot] = active ? 0xff000002u : 0xff000000u;
        if (pipe_clamp_b_slot)
            target_lut[pipe_clamp_b_slot] = active ? 0xff000001u : 0xff000000u;
    }
}

static EPD_GRAY_HOT void commit_pixels(void)
{
    int mode = ref57_wave_get_selected_mode();
    bool record_fast = fast_polish_enabled && fast_erased_mask && !app_lut_active &&
                       (mode == EPD_WAVE_A2_ULTRA || mode == EPD_WAVE_DU_FAST);
    unsigned next = 0, offset, length;
    while (epd_gray_next_span(&frame_dirty, &next, &offset, &length))
    {
        if (record_fast)
        {
            const uint32_t *words = (const uint32_t *)(mixed + offset);
            unsigned nbytes = length >> 3;
            uint8_t *mask = fast_erased_mask + (offset >> 3);
            bool any = false;
            for (unsigned bi = 0; bi < nbytes; ++bi)
            {
                uint32_t w0 = words[bi * 2u], w1 = words[bi * 2u + 1u];
                uint32_t d0 = (w0 ^ (w0 >> 4)) & 0x0f0f0f0fu;
                uint32_t d1 = (w1 ^ (w1 >> 4)) & 0x0f0f0f0fu;
                if (!(d0 | d1)) continue;
                uint8_t set_m = 0u, clr_m = 0u;
                for (unsigned k = 0; k < 4u; ++k)
                {
                    uint32_t p0 = (w0 >> (k * 8u)) & 0xffu;
                    if ((p0 & 15u) == 15u) { if (p0 < 0x80u) set_m |= (uint8_t)(1u << k); }
                    else clr_m |= (uint8_t)(1u << k);
                    uint32_t p1 = (w1 >> (k * 8u)) & 0xffu;
                    if ((p1 & 15u) == 15u) { if (p1 < 0x80u) set_m |= (uint8_t)(1u << (k + 4u)); }
                    else clr_m |= (uint8_t)(1u << (k + 4u));
                }
                if (set_m)
                {
                    mask[bi] = (uint8_t)((mask[bi] & ~clr_m) | set_m);
                    any = true;
                }
                else if (clr_m && mask[bi])
                {
                    mask[bi] &= (uint8_t)~clr_m;
                }
            }
            if (any)
            {
                unsigned b0 = offset / EPD_GRAY_BLOCK_BYTES;
                unsigned b1 = (offset + length - 1u) / EPD_GRAY_BLOCK_BYTES;
                for (unsigned b = b0; b <= b1; ++b)
                    epd_gray_mark(&fast_polish_dirty, b * EPD_GRAY_BLOCK_BYTES);
                fast_polish_pending = true;
            }
        }
        epd_gray_settle_span(mixed + offset, length);
    }
    if (mode == 0 || mode == 3)
    {
        clear_fast_polish();
        fast_depol_budget = 0u;
    }
    else if (mode == EPD_WAVE_DU_FAST || mode == EPD_WAVE_A2_ULTRA)
        ++fast_depol_budget;
    for (unsigned i = 0; i < EPD_GRAY_DIRTY_WORDS; ++i)
        sync_dirty.blocks[i] |= frame_dirty.blocks[i];
    memset(&frame_dirty, 0, sizeof(frame_dirty));
}

static EPD_GRAY_HOT uint8_t pipe_encode_idx(uint32_t idx)
{
    uint32_t hi = idx / 15u;
    uint32_t r = idx - hi * 15u;
    uint32_t lo = r < hi ? r : r + 1u;
    return (uint8_t)((hi << 4) | lo);
}

static EPD_GRAY_HOT uint8_t pipe_encode_b_end(uint32_t end_e) { return pipe_encode_idx(PIPE_BAND_B_END + end_e); }
static EPD_GRAY_HOT uint8_t pipe_encode_shadow(uint32_t birth_e) { return pipe_encode_idx(PIPE_BAND_SHADOW + birth_e); }
static EPD_GRAY_HOT uint8_t pipe_encode_w_end(uint32_t end_e) { return pipe_encode_idx(PIPE_BAND_W_END + end_e); }
static EPD_GRAY_HOT uint8_t pipe_encode_w_pre(uint32_t birth_e) { return pipe_encode_idx(PIPE_BAND_W_PRE + birth_e); }
static EPD_GRAY_HOT uint8_t pipe_encode_b(uint32_t birth_e)
{
    return pipe_encode_b_end((birth_e + (uint32_t)pipe_drive_b) % PIPE_EPOCHS);
}
static EPD_GRAY_HOT uint8_t pipe_encode_w(uint32_t birth_e)
{
    return pipe_pre_b > 0u ? pipe_encode_w_pre(birth_e)
                           : pipe_encode_w_end((birth_e + (uint32_t)pipe_drive_w) % PIPE_EPOCHS);
}

static EPD_GRAY_HOT void pipe_fill_lut(uint32_t cur_sf)
{
    uint32_t cur_e = cur_sf % PIPE_EPOCHS;
    for (unsigned i = 0; i < 256u; ++i) lut[i] = 0xff000000u;
    uint32_t b_len = pipe_drive_b;
    uint32_t s_b = pipe_shadow_b;
    uint32_t s_w = pipe_shadow_w;
    uint32_t w_len = pipe_drive_w;
    uint32_t pre = pipe_pre_b;
    /* Band 0 (B_END): drive +B when 1 <= rem <= b_len (end_e = cur_e + rem). */
    for (uint32_t rem = 1u; rem <= b_len; ++rem)
    {
        uint32_t end_e = (cur_e + rem) % PIPE_EPOCHS;
        lut[pipe_encode_b_end(end_e)] = 0xff000001u;
    }
    /* Band 1 (SHADOW): 3B + 9W asymmetric S-curve rail-clamping shadow (0 stripes!). */
    for (uint32_t age = 0u; age < s_b + s_w; ++age)
    {
        uint32_t e = (cur_e + PIPE_EPOCHS - age) % PIPE_EPOCHS;
        lut[pipe_encode_shadow(e)] = (age < s_b) ? 0xff000001u : 0xff000002u;
    }
    /* Band 2 (W_END): drive pure -W when 1 <= rem <= w_len (Coulomb reversal & proportional DU). */
    for (uint32_t rem = 1u; rem <= w_len; ++rem)
    {
        uint32_t end_e = (cur_e + rem) % PIPE_EPOCHS;
        lut[pipe_encode_w_end(end_e)] = 0xff000002u;
    }
    /* Band 3 (W_PRE): pre_b B + drive_w W for settled 0x00 full black -> rail white. */
    if (pre > 0u)
    {
        for (uint32_t age = 0u; age < pre + w_len; ++age)
        {
            uint32_t e = (cur_e + PIPE_EPOCHS - age) % PIPE_EPOCHS;
            lut[pipe_encode_w_pre(e)] = (age < pre) ? 0xff000001u : 0xff000002u;
        }
    }
}

static inline bool pipe_needs_polish(void)
{
    return fast_polish_enabled && fast_erased_mask != NULL &&
           pipe_drive_w < ref57_wave_polish_half_phases();
}

/* Precompute 256-byte rail-convergent transition LUTs once per frame (~3 us):
 * - Evaluates active waves through birth_e (cur_e + delta) so the 7-9 ms D-cache
 *   flush window on async LCDC DMA never drops reversal pulses or burns scratches.
 * - Supports b_stagger (9 sf = 105 ms in light-mode page curl with pre_b==0) so old
 *   text is already 90-98% erased BEFORE new text darkens (ZERO double-exposure!).
 * - Uses S-curve rail-convergent over-drive (2*q + 2) INTO the physical 0xFF/0x00 stops. */
static void pipe_build_trans_lut(uint32_t cur_e, uint32_t birth_e, uint8_t b_stagger)
{
    uint32_t qb = pipe_drive_b;
    uint32_t qw = pipe_drive_w;
    uint32_t pre = pipe_pre_b;
    uint32_t sb = pipe_shadow_b;
    uint32_t sw = pipe_shadow_w;
    uint32_t delta = (birth_e + PIPE_EPOCHS - cur_e) % PIPE_EPOCHS;
    if (delta < 1u) delta = 1u;
    if (delta > 3u) delta = 3u;
    uint32_t stag = b_stagger;
    if (qb + delta + stag > 31u)
        stag = (qb + delta < 31u) ? (31u - qb - delta) : 0u;
    if (stag > pipe_batch_b_stagger)
        pipe_batch_b_stagger = (uint8_t)stag;
    if (stag > pipe_max_b_stagger)
        pipe_max_b_stagger = (uint8_t)stag;
    uint32_t live_delta = delta > 2u ? delta : 2u;
    uint32_t live_rem_b = qb + live_delta + (uint32_t)pipe_max_b_stagger;
    uint32_t max_past_b = (live_rem_b + 1u < PIPE_EPOCHS) ? (PIPE_EPOCHS - 1u - live_rem_b) : 12u;
    uint32_t live_rem_w = qw + live_delta;
    uint32_t max_past_w = (live_rem_w + 1u < PIPE_EPOCHS) ? (PIPE_EPOCHS - 1u - live_rem_w) : 12u;
    uint32_t b_birth_e = (birth_e + stag) % PIPE_EPOCHS;
    uint8_t b_full = pipe_encode_b(b_birth_e);
    uint8_t b_now = pipe_encode_b(birth_e);
    uint8_t w_full = pipe_encode_w(birth_e);
    /* Strict subframe-level Coulomb conservation (zero net DC across arbitrary
     * mid-flight reversals) when pipe_dc_balanced is enabled on symmetric
     * zero-pre-black drives (pre_b == 0 && drive_b == drive_w).
     * Potential invariant Phi in [0..Q]: 0xFF -> 0, 0x00 -> Q,
     * B_END(rem) -> Q - rem, W_END(rem) -> rem. Every reversal preserves Phi. */
    bool exact_dc = pipe_dc_balanced && pre == 0u && qb == qw;
#ifdef BSP_USING_LCDC
    /* Async LCDC DMA scans cur_sf while commit cleans D-cache: half the panel
     * switches on cur_sf (eff_d=0) and half on cur_sf+1 (eff_d=1). Alternating
     * eff_d = cur_sf & 1 yields 0.00 time-averaged DC bias across full glass. */
    uint32_t dc_delta = pipe_subframe & 1u;
#else
    uint32_t dc_delta = delta;
#endif
    uint32_t dc_birth_e = (cur_e + dc_delta) % PIPE_EPOCHS;

    for (unsigned i = 0u; i < 256u; ++i)
    {
        uint8_t cur = (uint8_t)i;
        uint8_t hi = (uint8_t)(i >> 4), lo = (uint8_t)(i & 15u);
        pipe_is_idle_w[i] = 0u;
        if (hi == lo)
        {
            if (lo == 0u)
            {
                pipe_to_b[i] = cur;
                pipe_to_w[i] = w_full;
            }
            else if (lo == 15u)
            {
                pipe_is_idle_w[i] = 1u;
                pipe_to_b[i] = b_full;
                pipe_to_w[i] = cur;
            }
            else
            {
                /* Settled anti-aliased mid-gray 0x11..0xEE: rail-convergent drive. */
                uint32_t q = ((15u - (uint32_t)lo) * qb + 7u) / 15u;
                if (q < 1u) q = 1u;
                if (q >= qb) q = qb - 1u;
                if (exact_dc)
                {
                    pipe_to_b[i] = pipe_encode_b_end((dc_birth_e + (qb - q)) % PIPE_EPOCHS);
                    pipe_to_w[i] = pipe_encode_w_end((dc_birth_e + q) % PIPE_EPOCHS);
                }
                else
                {
                    if (lo <= 2u)
                        pipe_to_b[i] = 0x00u;
                    else
                    {
                        uint32_t need_b = (qb - q) + 2u;
                        pipe_to_b[i] = (need_b >= qb) ? b_full
                                                      : pipe_encode_b_end((b_birth_e + need_b) % PIPE_EPOCHS);
                    }
                    if (lo >= 8u && pre > 0u)
                    {
                        uint32_t rem_w = q + 2u;
                        if (rem_w >= qw) pipe_to_w[i] = w_full;
                        else             pipe_to_w[i] = pipe_encode_w_end((birth_e + rem_w) % PIPE_EPOCHS);
                    }
                    else
                        pipe_to_w[i] = w_full;
                }
            }
            continue;
        }

        uint32_t cidx = (uint32_t)hi * 15u + (lo < hi ? lo : (uint32_t)(lo - 1u));
        uint32_t band = cidx / PIPE_EPOCHS;
        uint32_t ep = cidx - band * PIPE_EPOCHS;

        if (band == 0u)
        {
            /* Band 0: B_END(end_e) -> S-curve rail-convergent white reversal at birth_e. */
            uint32_t rem = (ep + PIPE_EPOCHS - cur_e) % PIPE_EPOCHS;
            uint32_t past = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            pipe_to_b[i] = cur;
            if (rem == 0u || (past >= 1u && past <= max_past_b))
            {
                if (pre == 0u && qw > qb && qb + 9u < qw)
                    pipe_to_w[i] = pipe_encode_w_end((birth_e + qb + 9u) % PIPE_EPOCHS);
                else
                    pipe_to_w[i] = w_full;
            }
            else if (exact_dc)
            {
                uint32_t rem_at_eff = (rem > dc_delta) ? (rem - dc_delta) : 0u;
                if (rem_at_eff >= qb)
                    pipe_to_w[i] = 0xffu;
                else if (rem_at_eff == 0u)
                    pipe_to_w[i] = pipe_encode_w_end((dc_birth_e + qw) % PIPE_EPOCHS);
                else
                {
                    uint32_t need_w = qb - rem_at_eff;
                    pipe_to_w[i] = pipe_encode_w_end((dc_birth_e + need_w) % PIPE_EPOCHS);
                }
            }
            else
            {
                uint32_t rem_at_birth = (rem > delta) ? (rem - delta) : 0u;
                if (pipe_max_b_stagger > 0u &&
                    rem_at_birth >= qb + 2u &&
                    rem_at_birth <= qb + (uint32_t)pipe_max_b_stagger)
                {
                    /* Staggered future B_END still >= 2 sf away from firing -> clean 0-pulse cancel! */
                    pipe_to_w[i] = 0xffu;
                }
                else if (pre == 0u)
                {
                    /* Zero-pre-black drives (0 black pre-flash):
                     * - Symmetric pipes (20B/20W keyboard, 26B/26W page lift): always emit
                     *   full rail-to-rail w_full on any started/unretired B_END pixel.
                     * - Asymmetric shallow-well scroll pipe (qw > qb, e.g. 11B/26W):
                     *   settled GL16 ink gets full 26W, while mid-flight shallow B_END
                     *   gets (b_fired + 9)W (117-222 ms: ultra-snappy finger tracking
                     *   with +105 ms white-rail overdrive and zero ghosting!). */
                    if (qw > qb)
                    {
                        if (rem_at_birth >= qb)
                        {
                            pipe_to_w[i] = (delta >= 2u)
                                ? pipe_encode_w_end((birth_e + 4u) % PIPE_EPOCHS)
                                : 0xffu;
                        }
                        else
                        {
                            uint32_t b_fired = qb - rem_at_birth;
                            uint32_t rem_w = b_fired + 9u;
                            if (rem_w >= qw) pipe_to_w[i] = w_full;
                            else             pipe_to_w[i] = pipe_encode_w_end((birth_e + rem_w) % PIPE_EPOCHS);
                        }
                    }
                    else
                        pipe_to_w[i] = w_full;
                }
                else if (rem_at_birth >= qb)
                {
                    /* Not started by birth_e: 0xFF on host; 2W spill guard on async DMA. */
                    pipe_to_w[i] = (delta >= 2u)
                        ? pipe_encode_w_end((birth_e + 2u) % PIPE_EPOCHS)
                        : 0xffu;
                }
                else
                {
                    uint32_t q_at_birth = qb - rem_at_birth;
                    uint32_t rem_w = q_at_birth * 2u + 2u;
                    if (rem_w >= qw)
                        pipe_to_w[i] = w_full;
                    else
                        pipe_to_w[i] = pipe_encode_w_end((birth_e + rem_w) % PIPE_EPOCHS);
                }
            }
        }
        else if (band == 1u)
        {
            /* Band 1: SHADOW(birth_e) = sb B + sw W -> settles 0xFF */
            uint32_t age = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            pipe_to_w[i] = cur;
            if (age >= sb + sw && age < PIPE_EPOCHS - 8u)
                pipe_is_idle_w[i] = 1u;
            pipe_to_b[i] = b_full;
        }
        else if (band == 2u)
        {
            /* Band 2: W_END(end_e) -> immediate rail-convergent recovery to 0x00 at birth_e! */
            uint32_t rem = (ep + PIPE_EPOCHS - cur_e) % PIPE_EPOCHS;
            uint32_t past = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            pipe_to_w[i] = cur;
            if (rem == 0u || (past >= 1u && past <= max_past_w))
            {
                pipe_is_idle_w[i] = 1u;
                pipe_to_b[i] = b_full;
            }
            else if (exact_dc)
            {
                uint32_t rem_at_eff = (rem > dc_delta) ? (rem - dc_delta) : 0u;
                if (rem_at_eff >= qw)
                    pipe_to_b[i] = 0x00u;
                else if (rem_at_eff == 0u)
                    pipe_to_b[i] = pipe_encode_b_end((dc_birth_e + qb) % PIPE_EPOCHS);
                else
                {
                    uint32_t need_b = qw - rem_at_eff;
                    pipe_to_b[i] = pipe_encode_b_end((dc_birth_e + need_b) % PIPE_EPOCHS);
                }
            }
            else if (pre == 0u)
            {
                /* Pure W_END erase interrupted by black ink: recover (qb/2 + w_fired)
                 * clamped to qb so overlapping strokes/borders during continuous scroll
                 * keep a strict constant charge ceiling (1.5*qb < qw for 16B/30W) while
                 * still guaranteeing >= qb/2 crisp black contrast on white->B->W->B hits. */
                if (qb > 8u)
                {
                    uint32_t rem_at_birth = (rem > delta) ? (rem - delta) : 0u;
                    uint32_t w_fired = (rem_at_birth < qw) ? (qw - rem_at_birth) : 0u;
                    uint32_t need_b = (qb >> 1) + w_fired;
                    if (need_b >= qb)
                        pipe_to_b[i] = b_now;
                    else
                        pipe_to_b[i] = pipe_encode_b_end((birth_e + need_b) % PIPE_EPOCHS);
                }
                else
                    pipe_to_b[i] = b_now;
            }
            else
            {
                uint32_t rem_at_birth = (rem > delta) ? (rem - delta) : 0u;
                uint32_t q_lower = (rem_at_birth > 2u) ? ((rem_at_birth - 2u) / 2u) : 0u;
                if (q_lower >= qb) q_lower = qb - 1u;
                uint32_t need_b = (qb - q_lower) + 2u;
                if (need_b >= qb)
                    pipe_to_b[i] = b_now;
                else
                    pipe_to_b[i] = pipe_encode_b_end((birth_e + need_b) % PIPE_EPOCHS);
            }
        }
        else
        {
            /* Band 3: W_PRE(birth_e) = pre B + qw W -> rail-clamped recovery to 0x00. */
            uint32_t age = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            pipe_to_w[i] = cur;
            if (age >= pre + qw && age < PIPE_EPOCHS - 8u)
            {
                pipe_is_idle_w[i] = 1u;
                pipe_to_b[i] = b_full;
            }
            else if (age >= PIPE_EPOCHS - 8u)
            {
                pipe_to_b[i] = 0x00u;
            }
            else
            {
                uint32_t age_at_birth = age + delta;
                if (age_at_birth < pre || (delta == 1u && age_at_birth <= pre))
                {
                    pipe_to_b[i] = 0x00u;
                }
                else
                {
                    uint32_t w_fired = age_at_birth - pre;
                    uint32_t need_b = w_fired * 2u + 2u;
                    if (need_b >= qb)
                        pipe_to_b[i] = b_now;
                    else
                        pipe_to_b[i] = pipe_encode_b_end((birth_e + need_b) % PIPE_EPOCHS);
                }
            }
        }
    }
}

static inline EPD_GRAY_HOT bool pipe_apply_pixel_target(uint32_t idx, bool want_white,
                                                        bool record_polish)
{
    uint8_t cur = mixed[idx];
    uint8_t nxt = want_white ? pipe_to_w[cur] : pipe_to_b[cur];
    if (nxt == cur) return false;
    mixed[idx] = nxt;
    if (want_white && record_polish && nxt != 0xffu)
        fast_polish_pending = true;
    return true;
}

static void pipe_build_retire_tables(uint32_t cur_sf, bool active_frame,
                                     uint8_t retire_map[256], uint8_t retire_rem[256],
                                     uint32_t *out_urgent_age, uint32_t *out_due_age)
{
    uint32_t cur_e = cur_sf % PIPE_EPOCHS;
    uint32_t s_len = (uint32_t)pipe_shadow_b + (uint32_t)pipe_shadow_w;
    uint32_t wpre_len = (uint32_t)pipe_pre_b + (uint32_t)pipe_drive_w;
    uint32_t live_b = (uint32_t)pipe_drive_b + 3u + (uint32_t)pipe_max_b_stagger;
    uint32_t max_past_b = (live_b + 1u < PIPE_EPOCHS) ? (PIPE_EPOCHS - 1u - live_b) : 12u;
    uint32_t live_w = (uint32_t)pipe_drive_w + 3u;
    uint32_t max_past_w = (live_w + 1u < PIPE_EPOCHS) ? (PIPE_EPOCHS - 1u - live_w) : 12u;
    for (unsigned i = 0u; i < 256u; ++i)
    {
        uint8_t hi = (uint8_t)(i >> 4), lo = (uint8_t)(i & 15u);
        if (hi == lo) { retire_map[i] = 0u; retire_rem[i] = 0u; continue; }
        uint32_t cidx = (uint32_t)hi * 15u + (lo < hi ? lo : (uint32_t)(lo - 1u));
        uint32_t band = cidx / PIPE_EPOCHS;
        uint32_t ep = cidx - band * PIPE_EPOCHS;
        if (band == 0u)
        {
            uint32_t past = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            if (past >= 1u && past <= max_past_b) { retire_map[i] = 2u; retire_rem[i] = 0u; }
            else
            {
                uint32_t rem = (ep + PIPE_EPOCHS - cur_e) % PIPE_EPOCHS;
                retire_map[i] = 1u;
                retire_rem[i] = (rem == 0u) ? 1u : (uint8_t)rem;
            }
        }
        else if (band == 1u)
        {
            uint32_t age = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            if (age >= s_len + 1u && age < PIPE_EPOCHS - 8u) { retire_map[i] = 4u; retire_rem[i] = 0u; }
            else
            {
                uint32_t rem = (age < s_len + 1u) ? (s_len + 1u - age)
                                                  : ((PIPE_EPOCHS - age) + s_len + 1u);
                retire_map[i] = 1u;
                retire_rem[i] = (rem == 0u) ? 1u : (uint8_t)(rem < PIPE_EPOCHS ? rem : PIPE_EPOCHS);
            }
        }
        else if (band == 2u)
        {
            uint32_t past = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            if (past >= 1u && past <= max_past_w) { retire_map[i] = 3u; retire_rem[i] = 0u; }
            else
            {
                uint32_t rem = (ep + PIPE_EPOCHS - cur_e) % PIPE_EPOCHS;
                retire_map[i] = 1u;
                retire_rem[i] = (rem == 0u) ? 1u : (uint8_t)rem;
            }
        }
        else
        {
            uint32_t age = (cur_e + PIPE_EPOCHS - ep) % PIPE_EPOCHS;
            if (age >= wpre_len + 1u && age < PIPE_EPOCHS - 8u) { retire_map[i] = 3u; retire_rem[i] = 0u; }
            else
            {
                uint32_t rem = (age < wpre_len + 1u) ? (wpre_len + 1u - age)
                                                     : ((PIPE_EPOCHS - age) + wpre_len + 1u);
                retire_map[i] = 1u;
                retire_rem[i] = (rem == 0u) ? 1u : (uint8_t)(rem < PIPE_EPOCHS ? rem : PIPE_EPOCHS);
            }
        }
    }
    uint32_t min_past = max_past_b < max_past_w ? max_past_b : max_past_w;
    uint32_t urgent_age = (min_past > 6u) ? (min_past - 4u) : 6u;
    uint32_t due_age = 1u;
    if (active_frame)
    {
        due_age = urgent_age >> 1;
        if (due_age > 8u) due_age = 8u;
        if (due_age < 2u) due_age = 2u;
    }
    if (out_urgent_age) *out_urgent_age = urgent_age;
    if (out_due_age) *out_due_age = due_age;
}

static inline uint32_t pipe_urgent_age_limit(void)
{
    uint32_t live_b = (uint32_t)pipe_drive_b + 3u + (uint32_t)pipe_max_b_stagger;
    uint32_t max_past_b = (live_b + 1u < PIPE_EPOCHS) ? (PIPE_EPOCHS - 1u - live_b) : 12u;
    uint32_t live_w = (uint32_t)pipe_drive_w + 3u;
    uint32_t max_past_w = (live_w + 1u < PIPE_EPOCHS) ? (PIPE_EPOCHS - 1u - live_w) : 12u;
    uint32_t min_past = max_past_b < max_past_w ? max_past_b : max_past_w;
    return (min_past > 6u) ? (min_past - 4u) : 6u;
}

/* Retire one 32-block dirty word (2 KB of mixed[]) in-place; returns true if any byte changed. */
static EPD_GRAY_HOT bool pipe_retire_word_inline(unsigned wi, uint32_t cur_sf,
                                                 const uint8_t retire_map[256],
                                                 const uint8_t retire_rem[256])
{
    uint32_t mask = pipe_dirty.blocks[wi];
    if (!mask) return false;
    uint32_t new_mask = mask;
    uint32_t word_min_rem = PIPE_EPOCHS + 8u;
    uint32_t rem_bits = mask;
    bool any_dirty = false;
    while (rem_bits)
    {
        unsigned bit = (unsigned)__builtin_ctz(rem_bits);
        rem_bits &= rem_bits - 1u;
        unsigned blk = (wi << 5) + bit;
        if (blk >= EPD_GRAY_BLOCKS) { new_mask &= ~(1u << bit); continue; }
        unsigned off = blk * EPD_GRAY_BLOCK_BYTES;
        bool dirty_out = false, still_active = false;
        uint32_t *wp = (uint32_t *)(mixed + off);
        for (unsigned i = 0u; i < (EPD_GRAY_BLOCK_BYTES >> 2); ++i)
        {
            uint32_t w = wp[i];
            if (w == 0xffffffffu || w == 0x00000000u) continue;
            uint32_t d = (w ^ (w >> 4)) & 0x0f0f0f0fu;
            if (!d) continue;
            uint32_t out_w = w;
            for (unsigned k = 0u; k < 4u; ++k)
            {
                if (!((d >> (k * 8u)) & 0x0fu)) continue;
                uint8_t code = (uint8_t)((w >> (k * 8u)) & 0xffu);
                uint8_t act = retire_map[code];
                if (!act) continue;
                if (act == 1u)
                {
                    still_active = true;
                    uint32_t r = retire_rem[code];
                    if (r < word_min_rem) word_min_rem = r;
                    continue;
                }
                uint32_t rep = (act >= 3u) ? 0xffu : 0x00u;
                out_w = (out_w & ~(0xffu << (k * 8u))) | (rep << (k * 8u));
            }
            if (out_w != w)
            {
                wp[i] = out_w;
                dirty_out = true;
            }
        }
        if (dirty_out)
        {
            any_dirty = true;
            epd_gray_mark(&sync_dirty, off);
        }
        if (!still_active)
            new_mask &= ~(1u << bit);
    }
    pipe_dirty.blocks[wi] = new_mask;
    if (!new_mask)
        pipe_grp_min_sf[wi] = 0u;
    else
        pipe_grp_min_sf[wi] = cur_sf + (word_min_rem <= PIPE_EPOCHS ? word_min_rem : 1u);
    return any_dirty;
}

static EPD_GRAY_HOT void pipe_retire_blocks(bool retire_all, uint32_t cur_sf, bool active_frame)
{
    bool record_polish = pipe_needs_polish();
    if (retire_all)
    {
        unsigned next = 0, offset, length;
        uint32_t clean_bytes = 0u;
        uint32_t clean_offs[32], clean_lens[32];
        uint32_t clean_spans = 0u;
        while (epd_gray_next_span(&pipe_dirty, &next, &offset, &length))
        {
            bool dirty_out = false, polish_any = false;
            for (unsigned i = offset; i < offset + length; i += 4u)
            {
                uint32_t w;
                memcpy(&w, mixed + i, 4u);
                if (w == 0xffffffffu || w == 0x00000000u) continue;
                uint32_t d = (w ^ (w >> 4)) & 0x0f0f0f0fu;
                if (!d) continue;
                for (unsigned k = 0; k < 4u; ++k)
                {
                    uint32_t idx = i + k;
                    uint8_t cur = mixed[idx];
                    uint8_t hi = (uint8_t)(cur >> 4), lo = (uint8_t)(cur & 15u);
                    if (hi == lo) continue;
                    uint32_t cidx = (uint32_t)hi * 15u + (lo < hi ? lo : (uint32_t)(lo - 1u));
                    uint32_t band = cidx / PIPE_EPOCHS;
                    bool is_w = (band != 0u);
                    bool is_shadow = (band == 1u);
                    if (pipe_abort_req)
                    {
                        mixed[idx] = is_w ? 0xffu : 0x88u;
                        if (is_w && !is_shadow && record_polish)
                        {
                            fast_erased_mask[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
                            polish_any = true;
                        }
                        else if (!is_w && fast_erased_mask)
                            fast_erased_mask[idx >> 3] &= (uint8_t)~(1u << (idx & 7u));
                    }
                    else
                    {
                        mixed[idx] = is_w ? 0xffu : 0x00u;
                        if (is_w && !is_shadow && record_polish)
                        {
                            fast_erased_mask[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
                            polish_any = true;
                        }
                        else if (!is_w && fast_erased_mask)
                            fast_erased_mask[idx >> 3] &= (uint8_t)~(1u << (idx & 7u));
                    }
                    dirty_out = true;
                }
            }
            if (polish_any)
            {
                unsigned b0 = offset / EPD_GRAY_BLOCK_BYTES;
                unsigned b1 = (offset + length - 1u) / EPD_GRAY_BLOCK_BYTES;
                for (unsigned b = b0; b <= b1; ++b)
                    epd_gray_mark(&fast_polish_dirty, b * EPD_GRAY_BLOCK_BYTES);
                fast_polish_pending = true;
            }
            if (dirty_out)
            {
                if (clean_spans < 32u)
                {
                    clean_offs[clean_spans] = offset;
                    clean_lens[clean_spans] = length;
                }
                ++clean_spans;
                clean_bytes += length;
                unsigned b0 = offset / EPD_GRAY_BLOCK_BYTES;
                unsigned b1 = (offset + length - 1u) / EPD_GRAY_BLOCK_BYTES;
                for (unsigned b = b0; b <= b1; ++b)
                    epd_gray_mark(&sync_dirty, b * EPD_GRAY_BLOCK_BYTES);
            }
        }
        if (clean_bytes > 16384u || clean_spans > 32u)
            mpu_dcache_clean(mixed, sizeof(mixed));
        else
            for (uint32_t ci = 0u; ci < clean_spans; ++ci)
                mpu_dcache_clean(mixed + clean_offs[ci], clean_lens[ci]);
        memset(&pipe_dirty, 0, sizeof(pipe_dirty));
        memset(pipe_grp_min_sf, 0, sizeof(pipe_grp_min_sf));
        pipe_retire_cursor = 0u;
        pipe_sweep_start_sf = 0u;
        pipe_min_end_sf = pipe_subframe;
        pipe_has_shadow = false;
        return;
    }

    /* Fast skip while zero pixels in pipe_dirty can possibly have completed their drive. */
    if (cur_sf <= pipe_min_end_sf)
        return;

    /* Per-word exact-deadline wrap-proof retirement across all 4 bands:
     * 1) Tracks exact earliest completion subframe per 32-block (2 KB) dirty word.
     * 2) Immediately retires ONLY genuinely urgent words (within 8 sf of ring wrap)
     *    instead of triggering blind 831 KB full-screen sweeps mid-scroll!
     * 3) Smoothly retires non-urgent due words in bounded 1024-block (~3 ms) slices
     *    and advances each scanned word's deadline to its exact surviving min_rem. */
    uint8_t retire_map[256]; /* 0=idle, 1=active, 2=done B, 3=done W, 4=done SHADOW */
    uint8_t retire_rem[256]; /* Lower-bound subframes from cur_sf until completion */
    uint32_t urgent_age = 18u, due_age = 1u;
    pipe_build_retire_tables(cur_sf, active_frame, retire_map, retire_rem, &urgent_age, &due_age);
    unsigned budget = active_frame ? 2048u : 4096u;
    uint32_t clean_offs[64];
    uint32_t clean_cnt = 0u;

    /* Pass 1: retire any genuinely urgent dirty word; Pass 2: smooth budgeted due sweep. */
    for (unsigned pass = 0u; pass < 2u; ++pass)
    {
        unsigned start_w = (pass == 0u) ? 0u : (pipe_retire_cursor >> 5);
        if (start_w >= EPD_GRAY_DIRTY_WORDS) start_w = 0u;
        unsigned scanned_words = 0u;
        for (unsigned step = 0u; step < EPD_GRAY_DIRTY_WORDS; ++step)
        {
            if (pass == 1u && budget == 0u) break;
            unsigned wi = start_w + step;
            if (wi >= EPD_GRAY_DIRTY_WORDS) wi -= EPD_GRAY_DIRTY_WORDS;
            uint32_t mask = pipe_dirty.blocks[wi];
            if (!mask) continue;
            uint32_t gsf = pipe_grp_min_sf[wi];
            uint32_t need_age = (pass == 0u) ? urgent_age : due_age;
            if (cur_sf < gsf + need_age) continue;

            uint32_t new_mask = mask;
            uint32_t word_min_rem = PIPE_EPOCHS + 8u;
            uint32_t rem_bits = mask;
            while (rem_bits)
            {
                unsigned bit = (unsigned)__builtin_ctz(rem_bits);
                rem_bits &= rem_bits - 1u;
                unsigned blk = (wi << 5) + bit;
                if (blk >= EPD_GRAY_BLOCKS) { new_mask &= ~(1u << bit); continue; }
                unsigned off = blk * EPD_GRAY_BLOCK_BYTES;
                bool dirty_out = false, still_active = false, polish_any = false;
                for (unsigned i = off; i < off + EPD_GRAY_BLOCK_BYTES; i += 4u)
                {
                    uint32_t w;
                    memcpy(&w, mixed + i, 4u);
                    if (w == 0xffffffffu || w == 0x00000000u) continue;
                    uint32_t d = (w ^ (w >> 4)) & 0x0f0f0f0fu;
                    if (!d) continue;
                    for (unsigned k = 0; k < 4u; ++k)
                    {
                        uint8_t code = (uint8_t)((w >> (k * 8u)) & 0xffu);
                        uint8_t act = retire_map[code];
                        if (!act) continue;
                        if (act == 1u)
                        {
                            still_active = true;
                            uint32_t r = retire_rem[code];
                            if (r < word_min_rem) word_min_rem = r;
                            continue;
                        }
                        uint32_t idx = i + k;
                        bool is_w = (act >= 3u);
                        mixed[idx] = is_w ? 0xffu : 0x00u;
                        if (act == 3u && record_polish)
                        {
                            fast_erased_mask[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
                            polish_any = true;
                        }
                        else if (act == 2u && fast_erased_mask)
                            fast_erased_mask[idx >> 3] &= (uint8_t)~(1u << (idx & 7u));
                        dirty_out = true;
                    }
                }
                if (polish_any)
                {
                    epd_gray_mark(&fast_polish_dirty, off);
                    fast_polish_pending = true;
                }
                if (dirty_out)
                {
                    if (clean_cnt < 64u) clean_offs[clean_cnt] = off;
                    ++clean_cnt;
                    epd_gray_mark(&sync_dirty, off);
                }
                if (!still_active)
                    new_mask &= ~(1u << bit);
                if (pass == 1u && budget > 0u) --budget;
            }
            pipe_dirty.blocks[wi] = new_mask;
            if (!new_mask)
                pipe_grp_min_sf[wi] = 0u;
            else
                pipe_grp_min_sf[wi] = cur_sf + (word_min_rem <= PIPE_EPOCHS ? word_min_rem : 1u);
            ++scanned_words;
            if (pass == 1u)
            {
                unsigned next_w = wi + 1u;
                pipe_retire_cursor = (next_w < EPD_GRAY_DIRTY_WORDS) ? (next_w << 5) : 0u;
            }
        }
        (void)scanned_words;
    }

    if (clean_cnt > 64u)
        mpu_dcache_clean(mixed, sizeof(mixed));
    else
        for (uint32_t ci = 0u; ci < clean_cnt; ++ci)
            mpu_dcache_clean(mixed + clean_offs[ci], EPD_GRAY_BLOCK_BYTES);

    uint32_t min_sf = UINT32_MAX;
    bool any_dirty = false;
    for (unsigned wi = 0u; wi < EPD_GRAY_DIRTY_WORDS; ++wi)
    {
        if (!pipe_dirty.blocks[wi]) continue;
        any_dirty = true;
        if (pipe_grp_min_sf[wi] < min_sf) min_sf = pipe_grp_min_sf[wi];
    }
    if (!any_dirty)
    {
        pipe_has_shadow = false;
        pipe_min_end_sf = cur_sf;
    }
    else
    {
        pipe_min_end_sf = min_sf;
    }
    pipe_sweep_start_sf = 0u;
}

static void finish_pipe_request(void)
{
    /* Block new pipe ingest/commit callers immediately while quiescing. */
    rt_base_t plevel = rt_hw_interrupt_disable();
    pipe_closing = true;
    pipe_stop_req = true;
    rt_hw_interrupt_enable(plevel);

    rt_tick_t started = rt_tick_get();
    rt_tick_t vcom_disabled_at = 0;
    bool warm_rails = !failed && rail_keepalive_ms > 0u && rail_idle_timer != RT_NULL;
    bool keep_vcom_hot = powered && warm_rails && vcom_active && vcom_keepalive_ms > 0u;
    if (powered)
    {
        panel_quiesce();
        if (!keep_vcom_hot)
        {
            vcom_disabled_at = vcom_active ? tps_disable_vcom() : last_vcom_off_at;
            vcom_active = false;
            request_timing.poweroff += vcom_disabled_at - started;
        }
    }
    /* Wait for any in-flight ingest on epic_task/main to exit before retiring
     * mixed[] or freeing pipe_tiles (prevents cross-thread UAF/state tear). */
    while (pipe_ingest_busy > 0u)
        rt_thread_mdelay(1);

    started = rt_tick_get();
    if (!failed)
    {
        /* Preserve fast_erased_mask even when pipe_end(false) is called (e.g.
         * lock/screen-switch abort) so the very next GL16 frame still polishes
         * every pixel physically fast-erased on the glass. */
        pipe_retire_blocks(true, 0u, false);
        last_pipe_dc_balanced = pipe_dc_balanced;
        if ((uint32_t)pipe_drive_b + (uint32_t)pipe_pre_b != (uint32_t)pipe_drive_w)
            fast_depol_budget += 4u;
        else if (pipe_continuous && pipe_subframe >= 5120u)
        {
            /* Account for long continuous runtime (~60s+ per 5120 subframes)
             * to guard against gradual analog VCOM/rail drift. */
            uint32_t mins = pipe_subframe / 5120u;
            fast_depol_budget += (mins >= 4u) ? 16u : (mins * 4u);
        }
        request_timing.commit += rt_tick_get() - started;
        frame_succeeded = true;
    }
    else
    {
        memset(&pipe_dirty, 0, sizeof(pipe_dirty));
        clear_fast_polish();
        clear_pipe_clamp();
        if (scan_started) shadow_known = false;
        frame_succeeded = false;
    }
    memset(&pipe_frame_dirty, 0, sizeof(pipe_frame_dirty));
    pipe_batch_open = false;
    if (pipe_tiles) { epd_app_free(pipe_tiles); pipe_tiles = NULL; }
    if (pipe_curl_bp)
    {
        if (pipe_curl_bp_owned) epd_app_free(pipe_curl_bp);
        pipe_curl_bp = NULL;
        pipe_curl_bp_owned = false;
    }

    bool keep_rails = powered && !failed && rail_keepalive_ms > 0u && rail_idle_timer != RT_NULL;
    if (powered && !keep_rails)
    {
        started = rt_tick_get();
        finish_power_off(vcom_disabled_at, !failed && standby_hot_enabled);
        request_timing.poweroff += rt_tick_get() - started;
    }
    else if (keep_rails)
    {
        uint32_t wait_ms = rail_keepalive_ms;
        if (keep_vcom_hot)
        {
            if (vcom_keepalive_ms < wait_ms) wait_ms = vcom_keepalive_ms;
        }
        else last_vcom_off_at = vcom_disabled_at;
        rt_tick_t ticks = rt_tick_from_millisecond(wait_ms);
        rt_timer_control(rail_idle_timer, RT_TIMER_CTRL_SET_TIME, &ticks);
        rt_timer_start(rail_idle_timer);
    }

    request_frames = pipe_subframe;
    stats_finish_request(frame_succeeded);
    if (active_lcdc)
    {
        HAL_LCDC_LayerSetFormat(active_lcdc, HAL_LCDC_LAYER_DEFAULT, input_format);
        active_lcdc->XferCpltCallback = sdk_complete;
        active_lcdc->XferErrorCallback = sdk_error;
#ifdef BSP_USING_LCDC
        if (pipe_exited_lp)
        {
            HAL_LCDC_Enter_LP(active_lcdc);
            pipe_exited_lp = false;
        }
#endif
    }
    sdk_complete = RT_NULL;
    sdk_error = RT_NULL;
    active_lcdc = NULL;
#ifdef RT_USING_PM
    if (pipe_pm_held)
    {
        rt_pm_release(PM_SLEEP_MODE_IDLE);
        rt_pm_hw_device_stop();
        pipe_pm_held = false;
    }
#endif
    rt_base_t level = rt_hw_interrupt_disable();
    pipe_active = false;
    pipe_continuous = false;
    bool wake_vsync = pipe_vsync_waiting;
    pipe_vsync_waiting = false;
    pipe_stop_req = false;
    pipe_abort_req = false;
    pipe_closing = false;
    drawing = false;
    finishing = false;
    rt_hw_interrupt_enable(level);
    if (wake_vsync && pipe_vsync_inited) rt_sem_release(&pipe_vsync_sem);
#ifdef RT_USING_PM
    epd_power_notify();
#endif
}

/* Finish the scan and power-down before releasing the SDK LCD request. */
static void finish_request(void)
{
    if (pipe_active)
    {
        finish_pipe_request();
        return;
    }
    LCDC_HandleTypeDef *lcdc = active_lcdc;
    rt_tick_t started = rt_tick_get();
    if (!failed && recovery_init)
    {
        panel_quiesce();
        /* INIT establishes white independently of the old image. Retain every
         * desired target for GC16 without another TPS power cycle. */
        for (size_t i = 0; i < sizeof(mixed); ++i) mixed[i] |= 0xf0u;
        memset(&frame_dirty, 0xff, sizeof(frame_dirty));
        shadow_known = true;
        recovery_init = scan_started = false;
        finishing = false;
        int frames = ref57_wave_prepare_mode(0) == 0 ? (int)ref57_wave_get_frames() : -RT_ERROR;
        request_timing.prepare += rt_tick_get() - started;
        launch_scan(lcdc, frames);
        return;
    }
    rt_tick_t vcom_disabled_at = 0;
    bool warm_rails =
#ifdef EPD_SCAN_DVFS
        !scan_dvfs_active &&
#endif
        !failed && rail_keepalive_ms > 0u && rail_idle_timer != RT_NULL;
    bool keep_vcom_hot = powered && warm_rails && vcom_active && vcom_keepalive_ms > 0u;
    if (powered)
    {
        panel_quiesce();
#ifdef EPD_SCAN_DVFS
        scan_dvfs_active = false;
#endif
        if (!keep_vcom_hot)
        {
            vcom_disabled_at = vcom_active ? tps_disable_vcom() : last_vcom_off_at;
            vcom_active = false;
            request_timing.poweroff += vcom_disabled_at - started;
        }
    }
    started = rt_tick_get();
    if (!failed)
    {
        if (init_only)
        {
            memset(mixed, 0xff, sizeof(mixed));
            memset(&frame_dirty, 0xff, sizeof(frame_dirty));
        }
        commit_pixels();
        shadow_known = true;
    }
    else if (scan_started) shadow_known = false;
    rt_tick_t settled = rt_tick_get();
    request_timing.commit += settled - started;
    bool async_poweroff = false;
    if (powered)
    {
        if (keep_vcom_hot)
        {
            uint32_t vcom_ms = vcom_keepalive_ms < rail_keepalive_ms ?
                               vcom_keepalive_ms : rail_keepalive_ms;
            rt_tick_t ticks = rt_tick_from_millisecond(vcom_ms);
            rt_timer_control(rail_idle_timer, RT_TIMER_CTRL_SET_TIME, &ticks);
            rt_timer_start(rail_idle_timer);
        }
        else if (warm_rails)
        {
            last_vcom_off_at = vcom_disabled_at;
            rt_tick_t ticks = rt_tick_from_millisecond(rail_keepalive_ms);
            rt_timer_control(rail_idle_timer, RT_TIMER_CTRL_SET_TIME, &ticks);
            rt_timer_start(rail_idle_timer);
        }
        else if (!failed)
        {
            last_vcom_off_at = vcom_disabled_at;
            idle_poweroff_req = true;
            async_poweroff = true;
        }
        else
        {
            finish_power_off(vcom_disabled_at, false);
            request_timing.poweroff += rt_tick_get() - settled;
        }
    }
    started = rt_tick_get();
    epd_wave_finish_frame(mixed, sizeof(mixed), !failed);
    HAL_LCDC_LayerSetFormat(lcdc, HAL_LCDC_LAYER_DEFAULT, input_format);
    void (*callback)(LCDC_HandleTypeDef *) = sdk_complete;
    sdk_complete = RT_NULL;
    lcdc->XferCpltCallback = callback;
    lcdc->XferErrorCallback = sdk_error;
    frame_succeeded = !failed;
    request_timing.commit += rt_tick_get() - started;
    stats_finish_request(frame_succeeded);
    frame_transition = EPD_FRAME_NORMAL;
    polish_slot = 0u;
    pipe_clamp_w_slot = pipe_clamp_b_slot = 0u;
    drawing = finishing = false;
    if (callback) callback(lcdc);
    if (async_poweroff) rt_sem_release(&finished);
#ifdef RT_USING_PM
    epd_power_notify_idle();
#endif
}

static void finish_pending(void)
{
    if (finishing)
    {
        finish_request();
        return;
    }
    if (vcom_timeout_req)
    {
        rt_base_t level = rt_hw_interrupt_disable();
        bool drop_vcom = vcom_timeout_req && powered && vcom_active &&
                         !drawing && !finishing && !collecting;
        vcom_timeout_req = false;
        rt_hw_interrupt_enable(level);
        if (drop_vcom)
        {
            last_vcom_off_at = tps_disable_vcom();
            vcom_active = false;
            if (rail_keepalive_ms > vcom_keepalive_ms && rail_idle_timer)
            {
                rt_tick_t ticks = rt_tick_from_millisecond(rail_keepalive_ms - vcom_keepalive_ms);
                rt_timer_control(rail_idle_timer, RT_TIMER_CTRL_SET_TIME, &ticks);
                rt_timer_start(rail_idle_timer);
                return;
            }
            idle_poweroff_req = true;
        }
    }
    if (idle_poweroff_req)
    {
        rt_base_t level = rt_hw_interrupt_disable();
        bool run = idle_poweroff_req && powered && !drawing && !finishing && !collecting;
        idle_poweroff_req = false;
        if (run) powering_off = true;
        rt_hw_interrupt_enable(level);
        if (run)
        {
            rt_tick_t vcom_at = vcom_active ? tps_disable_vcom() : last_vcom_off_at;
            vcom_active = false;
            finish_power_off(vcom_at, standby_hot_enabled && rail_keepalive_ms > 0u);
            powering_off = false;
#ifdef RT_USING_PM
            epd_power_notify_idle();
#endif
        }
    }
}

static void finish_entry(void *parameter)
{
    (void)parameter;
    for (;;)
    {
        rt_sem_take(&finished, RT_WAITING_FOREVER);
        finish_pending();
    }
}

static void finish_scan(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool signal = !finishing;
    finishing = true;
    if (signal && scan_timing_active)
    {
        rt_tick_t now = rt_tick_get();
        request_timing.scan += now - scan_started_at;
        /* Offset from request start, not another additive phase. Recovery
         * replaces the INIT endpoint with the final successful GC endpoint. */
        if (!failed) request_timing.eof = now - request_started;
        scan_timing_active = false;
    }
    rt_hw_interrupt_enable(level);
    if (signal) rt_sem_release(&finished);
}

/* Extend the erase only over existing HOLD slots, preserving the net drive. */
static bool app_erase_fits(void)
{
    for (unsigned frame = 0; frame < 2u * APP_ERASE_POLARITY_FRAMES; ++frame)
    {
        epd_wave_table_fill_lut(lut, frame);
        for (unsigned i = APP_ERASE_FIRST; i <= APP_ERASE_LAST; i += 16u)
            if (lut[i] & 3u) return false;
    }
    return true;
}

static EPD_GRAY_HOT bool start_frame(LCDC_HandleTypeDef *lcdc, uint32_t index)
{
    if (index >= frame_count) return false;
    if (app_lut_active)
    {
        const uint8_t *phase = app_lut + index * EPD_LUT_PHASE_BYTES;
        for (unsigned i = 0; i < 256; ++i)
            lut[i] = 0xff000000u | ((phase[i / 4u] >> (2u * (i % 4u))) & 3u);
    }
    else
    {
        epd_wave_table_fill_lut(lut, index);
        apply_polish_lut_override(lut, index);
        if (frame_transition == EPD_FRAME_APP_SWITCH && index < 2u * APP_ERASE_POLARITY_FRAMES)
        {
            uint32_t drive = index < APP_ERASE_POLARITY_FRAMES ? 1u : 2u;
            for (unsigned i = APP_ERASE_FIRST; i <= APP_ERASE_LAST; i += 16u)
                lut[i] |= drive;
        }
    }
    epd_e0470a03_timing_set_lel(lcdc, app_lut_active ? EPD_WAVE_LEL_FAST : ref57_wave_frame_lel(index));
    BSP_LCD_GMODE_Set(0);
    HAL_Delay_us(1);
    BSP_LCD_GMODE_Set(1);
    if (!epd_e0470a03_timing_arm()) { failed = true; return false; }
    if (HAL_LCDC_SendLayerData_IT(lcdc) == HAL_OK) return true;
    failed = true;
    LOG_E("frame %u failed", index);
    return false;
}

static EPD_GRAY_HOT bool start_pipe_subframe(LCDC_HandleTypeDef *lcdc, uint32_t sf)
{
    pipe_fill_lut(sf);
    BSP_LCD_GMODE_Set(0);
    HAL_Delay_us(1);
    BSP_LCD_GMODE_Set(1);
    if (!epd_e0470a03_timing_arm()) { failed = true; return false; }
    if (HAL_LCDC_SendLayerData_IT(lcdc) == HAL_OK) return true;
    failed = true;
#ifdef BSP_USING_LCDC
    LOG_E("pipe sf %u failed state=%d err=0x%lx", sf, (int)lcdc->State, (unsigned long)lcdc->ErrorCode);
#endif
    return false;
}

static void frame_complete(LCDC_HandleTypeDef *lcdc)
{
    bool timing_ok = epd_e0470a03_timing_complete();
    /* The HAL records ICB overflow but still dispatches the EOF callback. */
    if (!timing_ok || (lcdc->ErrorCode & HAL_LCDC_ERROR_OVERFLOW))
    {
        failed = true;
        if (pipe_active) pipe_failed = true;
        finish_scan();
        return;
    }
    if (pipe_active)
    {
        uint32_t next_sf = ++pipe_subframe;
        if (pipe_vsync_waiting && (int32_t)(next_sf - pipe_vsync_target_sf) >= 0)
        {
            pipe_vsync_waiting = false;
            if (pipe_vsync_inited) rt_sem_release(&pipe_vsync_sem);
        }
        if (pipe_abort_req ||
            (pipe_stop_req && next_sf >= pipe_active_until) ||
            (next_sf >= pipe_active_until && (next_sf - pipe_last_commit_sf) >= PIPE_IDLE_SUBFRAMES) ||
            (!pipe_continuous && next_sf >= PIPE_MAX_SUBFRAMES))
        {
            if (pipe_vsync_waiting)
            {
                pipe_vsync_waiting = false;
                if (pipe_vsync_inited) rt_sem_release(&pipe_vsync_sem);
            }
            finish_scan();
            return;
        }
        if (!start_pipe_subframe(lcdc, next_sf)) finish_scan();
        return;
    }
    if (!start_frame(lcdc, next_frame++)) finish_scan();
}

static void frame_error(LCDC_HandleTypeDef *lcdc)
{
    (void)lcdc;
    failed = true;
    finish_scan();
}

void epd_display_queue_chunk(const void *pixels, uint32_t stride, bool first, bool last)
{
    rt_base_t level = rt_hw_interrupt_disable();
    RT_ASSERT(pixels && !chunk.pixels);
    chunk.stride = stride;
    chunk.first = first;
    chunk.last = last;
    chunk.pixels = pixels;
    rt_hw_interrupt_enable(level);
}

void epd_display_set_pending(bool value) { pending = value; }
void epd_panel_resume(void) { resume_pending = true; }
bool epd_panel_last_frame_succeeded(void) { return frame_succeeded; }
void epd_panel_get_stats(uint32_t *full_count, uint32_t *partial_count, uint32_t *error_count)
{
    rt_base_t level = rt_hw_interrupt_disable();
    uint32_t full = panel_stats.gc + panel_stats.init;
    uint32_t partial = panel_stats.gl + panel_stats.input + panel_stats.other;
    uint32_t errs = panel_stats.errors;
    rt_hw_interrupt_enable(level);
    if (full_count) *full_count = full;
    if (partial_count) *partial_count = partial;
    if (error_count) *error_count = errs;
}
bool epd_panel_idle(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool idle = !drawing && !pipe_active && !powered && !powering_off && !collecting &&
                !chunk.pixels && !pending && !prepared_in_flight && !direct_active;
    rt_hw_interrupt_enable(level);
    return idle;
}

bool epd_display_prepare_init(void)
{
    prepared_lcd = rt_device_find("lcd");
    if (!prepared_lcd) return false;
    prepared_pixels = epd_app_alloc(EPD_GRAY_PREPARE_BYTES, EPD_APP_PSRAM);
    if (!prepared_pixels) return false;
    memset(prepared_pixels, 0, EPD_GRAY_PREPARE_BYTES);
    if (!fast_erased_mask)
    {
        fast_erased_mask = epd_app_alloc(EPD_GRAY_COVERAGE_BYTES, EPD_APP_PSRAM);
        if (fast_erased_mask) memset(fast_erased_mask, 0, EPD_GRAY_COVERAGE_BYTES);
    }
    return true;
}

static bool prepared_ready(void) { return prepared_pixels && !prepared_busy && !pipe_active; }

/* Post page-lift landing: the pipe already painted the next page as crisp 1-bit ink on the
 * glass (exactly like the reference demo). Quantizing the landing redraw to the same 1-bit
 * targets (L8 >= 128 -> white) leaves ZERO content transitions, so the settle frame only
 * runs the silent rail clamp (pure -W on white, pure +B on black): no re-render flash. */
static bool prepare_binary;
static uint8_t bin_byte_lut[256];
static bool bin_byte_lut_ready;

void epd_display_set_prepare_binary(bool enable)
{
    if (enable && !bin_byte_lut_ready)
    {
        for (unsigned b = 0u; b < 256u; ++b)
            bin_byte_lut[b] = (uint8_t)(((b & 0x0fu) >= 8u ? 0x0fu : 0u) | ((b >> 4) >= 8u ? 0xf0u : 0u));
        bin_byte_lut_ready = true;
    }
    prepare_binary = enable;
}

static void binarize_prepared_run(unsigned off, unsigned len)
{
    if (!prepared_pixels || !len) return;
    uint8_t *p = prepared_pixels;
    unsigned end = off + len;
    if (off & 1u)
    {
        uint8_t v = p[off >> 1];
        p[off >> 1] = (uint8_t)((v & 0x0fu) | (((v >> 4) >= 8u) ? 0xf0u : 0u));
        ++off;
    }
    for (; off + 2u <= end; off += 2u)
        p[off >> 1] = bin_byte_lut[p[off >> 1]];
    if (off < end)
    {
        uint8_t v = p[off >> 1];
        p[off >> 1] = (uint8_t)((v & 0xf0u) | (((v & 0x0fu) >= 8u) ? 0x0fu : 0u));
    }
}

static void binarize_mixed_run(unsigned off, unsigned len)
{
    for (unsigned i = off; i < off + len; ++i)
    {
        uint8_t v = mixed[i];
        mixed[i] = (uint8_t)((v & 0xf0u) | (((v & 0x0fu) >= 8u) ? 0x0fu : 0u));
    }
}

static void prepare_l8_portrait_impl(const uint8_t *pixels, uint32_t stride,
                                     uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
static bool direct_ready(void)
{
    return prepared_pixels && !prepared_busy && !prepared_in_flight &&
           !drawing && !pipe_active && !collecting && !finishing;
}
bool epd_display_can_prepare(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool ready = !bench_active && prepared_pixels && !prepared_busy &&
                 (!pipe_active || pipe_abort_req);
    rt_hw_interrupt_enable(level);
    return ready;
}
bool epd_display_can_direct(void) { return !bench_active && direct_ready(); }
bool epd_display_prepared_in_flight(void) { return prepared_in_flight; }

static EPD_GRAY_HOT void prepare_portrait_unaligned(const uint8_t *pixels, uint32_t stride,
                                       uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    /* Tile portrait L8 -> panel (y, 683-x) in 16x8 blocks so PSRAM writes stay
     * sequential along y per panel row instead of striding 608 B per pixel. */
    enum { TILE_W = 16u, TILE_H = 8u };
    uint8_t tile[TILE_W][TILE_H];
    uint8_t *valid = prepared_pixels + EPD_GRAY_BYTES / 2u;
    for (unsigned ty = y0; ty <= y1; ty += TILE_H)
    {
        unsigned height = (unsigned)y1 - ty + 1u;
        if (height > TILE_H) height = TILE_H;
        for (unsigned tx = x0; tx <= x1; tx += TILE_W)
        {
            unsigned width = (unsigned)x1 - tx + 1u;
            if (width > TILE_W) width = TILE_W;
            const uint8_t *src = pixels + (ty - y0) * stride + (tx - x0);
            for (unsigned y = 0; y < height; ++y)
            {
                const uint8_t *row = src + y * stride;
                unsigned x = 0;
                for (; x + 4u <= width; x += 4u)
                {
                    uint32_t w;
                    memcpy(&w, row + x, sizeof(w));
                    w = (w >> 4) & 0x0f0f0f0fu;
                    tile[x][y]      = (uint8_t)w;
                    tile[x + 1u][y] = (uint8_t)(w >> 8);
                    tile[x + 2u][y] = (uint8_t)(w >> 16);
                    tile[x + 3u][y] = (uint8_t)(w >> 24);
                }
                for (; x < width; ++x) tile[x][y] = row[x] >> 4;
            }
            for (unsigned x = 0; x < width; ++x)
            {
                unsigned base = (PANEL_HEIGHT - 1u - tx - x) * PANEL_WIDTH + ty;
                const uint8_t *col = tile[x];
                unsigned y = 0;
                if ((base & 1u) && y < height)
                {
                    epd_gray_prepare_pixel(prepared_pixels, valid, base, col[0]);
                    ++y;
                }
                for (; y + 2u <= height; y += 2u)
                {
                    unsigned off = base + y;
                    prepared_pixels[off >> 1] = (uint8_t)(col[y] | (col[y + 1u] << 4));
                    valid[off >> 3] |= (uint8_t)(3u << (off & 7u));
                }
                if (y < height)
                    epd_gray_prepare_pixel(prepared_pixels, valid, base + y, col[y]);
            }
        }
    }
}

void epd_display_prepare_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                     uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    if (!epd_display_can_prepare() || x0 > x1 || y0 > y1 ||
        x1 >= PANEL_HEIGHT || y1 >= PANEL_WIDTH) return;
    prepare_l8_portrait_impl(pixels, stride, x0, y0, x1, y1);
    if (prepare_binary)
        for (unsigned x = x0; x <= x1; ++x)
            binarize_prepared_run((PANEL_HEIGHT - 1u - x) * PANEL_WIDTH + y0, (unsigned)(y1 - y0) + 1u);
}

static void prepare_l8_portrait_impl(const uint8_t *pixels, uint32_t stride,
                                     uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    for (unsigned x = x0; x <= x1; ++x)
    {
        unsigned offset = (PANEL_HEIGHT - 1u - x) * PANEL_WIDTH;
        unsigned last = (offset + y1) / EPD_GRAY_BLOCK_BYTES;
        for (unsigned block = (offset + y0) / EPD_GRAY_BLOCK_BYTES; block <= last; ++block)
            epd_gray_mark(&prepared_dirty, block * EPD_GRAY_BLOCK_BYTES);
    }
    uint16_t ay0 = (uint16_t)((y0 + 7u) & ~7u);
    uint16_t ay1 = (uint16_t)(((uint32_t)y1 + 1u) & ~7u);
    if (ay1 > ay0)
    {
        if (y0 < ay0)
            prepare_portrait_unaligned(pixels, stride, x0, y0, x1, (uint16_t)(ay0 - 1u));
        const epd_gray_area_t area = {x0, ay0, x1, (uint16_t)(ay1 - 1u)};
        const uint8_t *mid = pixels + (uint32_t)(ay0 - y0) * stride;
        epd_gray_prepare_l8_packed(prepared_pixels, mid, stride, &area);
        if (ay1 <= y1)
            prepare_portrait_unaligned(pixels + (uint32_t)(ay1 - y0) * stride, stride,
                                       x0, ay1, x1, y1);
        return;
    }
    prepare_portrait_unaligned(pixels, stride, x0, y0, x1, y1);
}

void epd_display_prepare_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                      uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    if (!epd_display_can_prepare() || x0 > x1 || y0 > y1 ||
        x1 >= PANEL_WIDTH || y1 >= PANEL_HEIGHT) return;
    const epd_gray_area_t area = {x0, y0, x1, y1};
    epd_gray_prepare_l8_native(prepared_pixels, &prepared_dirty, pixels, stride, &area);
    if (prepare_binary)
        for (unsigned y = y0; y <= y1; ++y)
            binarize_prepared_run(y * PANEL_WIDTH + x0, (unsigned)(x1 - x0) + 1u);
}

static void clear_coverage(void)
{
    unsigned next = 0, offset, length;
    while (epd_gray_next_span(&coverage_dirty, &next, &offset, &length))
        memset(frame_coverage + offset / 8u, 0, length / 8u);
    memset(&coverage_dirty, 0, sizeof(coverage_dirty));
}

static EPD_GRAY_HOT int32_t count_dirty_changed(void)
{
    int32_t total = 0;
    unsigned next = 0, offset, length;
    while (epd_gray_next_span(&frame_dirty, &next, &offset, &length))
        for (unsigned i = offset; i < offset + length; ++i)
            total += (mixed[i] >> 4) != (mixed[i] & 15u);
    return total;
}

void epd_display_direct_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                    uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    if (!epd_display_can_direct() || x0 > x1 || y0 > y1 ||
        x1 >= PANEL_HEIGHT || y1 >= PANEL_WIDTH) return;
    if (!direct_active)
    {
        clear_coverage();
        direct_changed = count_dirty_changed();
        direct_active = true;
    }
    const epd_gray_area_t area = {x0, y0, x1, y1};
    direct_changed += epd_gray_direct_l8_portrait(mixed, &frame_dirty,
        frame_coverage, &coverage_dirty, pixels, stride, &area);
    if (prepare_binary)
        for (unsigned x = x0; x <= x1; ++x)
            binarize_mixed_run((PANEL_HEIGHT - 1u - x) * PANEL_WIDTH + y0, (unsigned)(y1 - y0) + 1u);
}

void epd_display_direct_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                     uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    if (!direct_ready() || x0 > x1 || y0 > y1 ||
        x1 >= PANEL_WIDTH || y1 >= PANEL_HEIGHT) return;
    if (!direct_active)
    {
        clear_coverage();
        direct_changed = count_dirty_changed();
        direct_active = true;
    }
    const epd_gray_area_t area = {x0, y0, x1, y1};
    direct_changed += epd_gray_direct_l8_native(mixed, &frame_dirty,
        frame_coverage, &coverage_dirty, pixels, stride, &area);
    if (prepare_binary)
        for (unsigned y = y0; y <= y1; ++y)
            binarize_mixed_run(y * PANEL_WIDTH + x0, (unsigned)(x1 - x0) + 1u);
}

static EPD_GRAY_HOT void consume_prepared(bool apply)
{
    unsigned next = 0, offset, length;
    if (apply)
    {
        if (direct_active)
        {
            for (unsigned i = 0; i < EPD_GRAY_DIRTY_WORDS; ++i)
                coverage_dirty.blocks[i] |= prepared_dirty.blocks[i];
        }
        else
            coverage_dirty = prepared_dirty;
    }
    while (epd_gray_next_span(&prepared_dirty, &next, &offset, &length))
    {
        uint8_t *coverage = prepared_pixels + EPD_GRAY_BYTES / 2u + offset / 8u;
        if (apply)
        {
            changed += epd_gray_apply_prepared(mixed, &frame_dirty, prepared_pixels, offset, length);
            uint8_t *dst = frame_coverage + offset / 8u;
            if (direct_active)
            {
                for (unsigned k = 0; k < length / 8u; ++k) dst[k] |= coverage[k];
            }
            else
                memcpy(dst, coverage, length / 8u);
        }
        memset(coverage, 0, length / 8u);
    }
    memset(&prepared_dirty, 0, sizeof(prepared_dirty));
    if (apply) direct_active = false;
}

void epd_display_discard_prepared(void)
{
    RT_ASSERT(epd_display_can_prepare());
    prepare_binary = false;
    consume_prepared(false);
    direct_active = false;
    direct_changed = 0;
}

static rt_err_t prepared_complete(rt_device_t lcd, void *pixels)
{
    (void)lcd;
    if (pixels == &prepared_token)
    {
        if (prepared_busy)
        {
            consume_prepared(false);
            prepared_busy = false;
        }
        prepared_in_flight = false;
    }
    return RT_EOK;
}

void epd_display_submit_prepared(EpdDrawMode mode)
{
    RT_ASSERT(prepared_ready() && !prepared_in_flight);
    prepare_binary = false;
    prepared_mode = mode;
    prepared_busy = prepared_in_flight = true;
    frame_succeeded = false;
    rt_device_set_tx_complete(prepared_lcd, prepared_complete);
    const struct rt_device_graphic_ops *ops = rt_graphix_ops(prepared_lcd);
    /* The SDK serializes this request with its LCD controls. The board driver
     * recognizes the token and consumes the already prepared pixels. */
    ops->set_window(0, 0, 0, 0);
    ops->draw_rect_async((const char *)&prepared_token, 0, 0, 0, 0);
}

static void begin_pixels(void)
{
    frame_succeeded = false;
    uint32_t trace = epd_render_profile_begin(EPD_RENDER_SETTLE);
    /* A failed pre-scan request or direct L8 merge already populated frame_dirty. */
    if (direct_active)
    {
        changed = direct_changed;
        direct_changed = 0;
    }
    else
    {
        changed = count_dirty_changed();
        clear_coverage();
    }
    epd_render_profile_end(EPD_RENDER_SETTLE, trace);
}

static void sync_pixels(void)
{
    for (unsigned i = 0; i < EPD_GRAY_DIRTY_WORDS; ++i)
        sync_dirty.blocks[i] |= frame_dirty.blocks[i];
    unsigned next = 0, offset, length;
    while (epd_gray_next_span(&sync_dirty, &next, &offset, &length))
        mpu_dcache_clean(mixed + offset, length);
    memset(&sync_dirty, 0, sizeof(sync_dirty));
}

static EPD_GRAY_HOT void copy_pixels(const uint8_t *pixels, uint32_t stride,
                        const epd_gray_area_t *area, HAL_LCDC_PixelFormat format)
{
    RT_ASSERT(format == LCDC_PIXEL_FORMAT_A4);
    for (unsigned x = area->x0; x <= area->x1; ++x)
        epd_gray_cover_span(frame_coverage, &coverage_dirty,
            (PANEL_HEIGHT - 1u - x) * PANEL_WIDTH + area->y0, area->y1 - area->y0 + 1u);
    for (uint32_t y = area->y0; y <= area->y1; ++y)
    {
        const uint8_t *row = pixels + (y - area->y0) * stride;
        for (uint32_t x = area->x0; x <= area->x1; ++x)
        {
            uint32_t sx = x - area->x0;
            uint8_t value = (row[sx / 2u] >> ((sx & 1u) * 4u)) & 15u;
            changed += epd_gray_store(mixed, &frame_dirty,
                                      (PANEL_HEIGHT - 1u - x) * PANEL_WIDTH + y, value);
        }
    }
}

static void LCD_Init(LCDC_HandleTypeDef *lcdc)
{
    if (!finish_thread)
    {
        rt_err_t result = rt_sem_init(&finished, "epd_end", 0, RT_IPC_FLAG_FIFO);
        RT_ASSERT(result == RT_EOK);
        finish_thread = rt_thread_create("epd_pwr", finish_entry, RT_NULL,
                                         2048, RT_THREAD_PRIORITY_HIGH + 2, 10);
        RT_ASSERT(finish_thread);
        result = rt_thread_startup(finish_thread);
        RT_ASSERT(result == RT_EOK);
        (void)result;
        rail_keepalive_ms = 250u;
        vcom_keepalive_ms = 0u;
        last_vcom_off_at = 0;
        idle_poweroff_req = false;
        vcom_timeout_req = false;
        powering_off = false;
        vcom_active = false;
        standby_hot = false;
        standby_hot_enabled = true;
        direct_active = false;
        direct_changed = 0;
        rail_idle_timer = rt_timer_create("epd_rail", rail_idle_timeout, RT_NULL,
                                          rt_tick_from_millisecond(250),
                                          RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
    power_off();
    vcom_keepalive_ms = 0u;
    vcom_active = false;
    standby_hot = false;
    standby_hot_enabled = true;
    temp_manual_override = false;
    panel_lcdc = lcdc;
    lcdc_config = epd_e0470a03_gyd7n6_config;
    lcdc->Init = lcdc_config;
    HAL_LCDC_Init(lcdc);
    HAL_LCDC_SetROIArea(lcdc, 0, 0, PANEL_WIDTH - 1, PANEL_HEIGHT - 1);
    resume_pending = false;
    memset(mixed, 0xff, sizeof(mixed));
    memset(&frame_dirty, 0, sizeof(frame_dirty));
    memset(&sync_dirty, 0xff, sizeof(sync_dirty));
    memset(&coverage_dirty, 0, sizeof(coverage_dirty));
    memset(frame_coverage, 0, sizeof(frame_coverage));
    memset(&fast_polish_dirty, 0, sizeof(fast_polish_dirty));
    memset(&pipe_dirty, 0, sizeof(pipe_dirty));
    memset(&pipe_frame_dirty, 0, sizeof(pipe_frame_dirty));
    memset(&pipe_clamp_dirty, 0, sizeof(pipe_clamp_dirty));
    memset(pipe_grp_min_sf, 0, sizeof(pipe_grp_min_sf));
    pipe_clamp_pending = false;
    pipe_clamp_w_slot = pipe_clamp_b_slot = 0u;
    pipe_clamp_start = pipe_clamp_len = 0u;
    pipe_active = pipe_stop_req = pipe_abort_req = pipe_polish_after = pipe_failed = false;
    pipe_batch_open = false;
    pipe_subframe = pipe_active_until = pipe_last_commit_sf = pipe_retire_cursor = pipe_last_retire_sf = pipe_sweep_start_sf = pipe_min_end_sf = 0u;
    pipe_has_shadow = false;
    if (fast_erased_mask) memset(fast_erased_mask, 0, EPD_GRAY_COVERAGE_BYTES);
    fast_polish_pending = false;
    clear_polish_req = false;
    fast_polish_enabled = true;
    polish_slot = 0u;
    polish_half_phases = EPD_POLISH_HALF_DEFAULT;
    polish_phase_start = 0u;
    fast_depol_budget = 0u;
    fast_depol_threshold = EPD_DEPOL_THRESHOLD_DEFAULT;
    auto_gl16_enabled = true;
    auto_gl16_hits = 0u;
    last_erased_white = last_drawn_dark = 0u;
    memset(&chunk, 0, sizeof(chunk));
    collecting = drawing = pending = finishing = false;
    frame_succeeded = false;
    shadow_known = scan_started = recovery_init = init_only = false;
    app_lut = NULL;
    staged_lut_count = 0;
    frame_transition = EPD_FRAME_NORMAL;
    app_lut_active = false;
    epd_wave_table();
    epd_sample_ambient_temp(true);
    initialized = tps_init(EPD_VCOM_MV) == RT_EOK;
    tps_enter_sleep();
    BSP_EPD_BusIdle();
}

static EPD_GRAY_HOT int epd_quantize_input_fast(uint8_t *buf, size_t len)
{
    uint32_t *words = (uint32_t *)buf;
    size_t n = len >> 2;
    if (!n) return 0;
    uint32_t chg = 0, prev = ~words[0];
    for (size_t i = 0; i < n; ++i)
    {
        uint32_t w = words[i];
        uint32_t d = (w ^ (w >> 4)) & 0x0f0f0f0fu;
        uint32_t out = w;
        if (d)
        {
            uint32_t m = (((d + 0x0f0f0f0fu) >> 4) & 0x01010101u) * 15u;
            uint32_t q = ((w & 0x08080808u) >> 3) * 15u;
            out = (w & ~m) | (q & m);
            if (out != w) words[i] = out;
            chg |= (out ^ (out >> 4)) & 0x0f0f0f0fu;
        }
        if (out != prev)
        {
            prev = out;
            present_pairs[out & 0xffu] = 1;
            present_pairs[(out >> 8) & 0xffu] = 1;
            present_pairs[(out >> 16) & 0xffu] = 1;
            present_pairs[out >> 24] = 1;
        }
    }
    return chg != 0;
}

static void LCD_WriteMultiplePixels(LCDC_HandleTypeDef *lcdc, const uint8_t *pixels,
                                    uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    const epd_gray_area_t area = {x0, y0, x1, y1};
    bool is_prepared = pixels == (const uint8_t *)&prepared_token;
    bool is_chunk = chunk.pixels == pixels;
    bool first = !is_chunk || chunk.first;
    bool last = !is_chunk || chunk.last;
    uint32_t stride = is_chunk ? chunk.stride : (x1 - x0 + 2u) / 2u;
    RT_ASSERT(!drawing && x0 <= x1 && y0 <= y1 && x1 < PANEL_HEIGHT && y1 < PANEL_WIDTH);
    if (first)
    {
        RT_ASSERT(!collecting);
        if (is_prepared) epd_wave_submit_frame(prepared_mode);
        epd_wave_begin_frame();
        begin_pixels();
        collecting = true;
    }
    RT_ASSERT(collecting);
    if (is_chunk) chunk.pixels = RT_NULL;
    uint32_t trace = epd_render_profile_begin(EPD_RENDER_COPY);
    if (is_prepared)
    {
        consume_prepared(true);
        prepared_busy = false;
    }
    else copy_pixels(pixels, stride, &area, lcdc->Layer[HAL_LCDC_LAYER_DEFAULT].data_format);
    epd_render_profile_end(EPD_RENDER_COPY, trace);
    if (!last)
    {
        if (lcdc->XferCpltCallback) lcdc->XferCpltCallback(lcdc);
        return;
    }
    if (!shadow_known && epd_wave_get_mode() != 3) epd_wave_request_full();
    request_started = rt_tick_get();
    request_frames = request_skipped = request_input_pixels = 0;
    memset(&request_timing, 0, sizeof(request_timing));
    scan_timing_active = false;
    pairs_ready = false;
    if (epd_wave_binary_target())
    {
        /* frame_dirty also retains targets from failed requests. Quantization
         * must cover those spans without replacing their physical source, and
         * simultaneously collects present_pairs in one PSRAM pass. */
        memset(present_pairs, 0, sizeof(present_pairs));
        changed = 0;
        unsigned next = 0, offset, length;
        while (epd_gray_next_span(&frame_dirty, &next, &offset, &length))
        {
            changed |= epd_quantize_input_fast(mixed + offset, length);
            request_input_pixels += length;
        }
        pairs_ready = true;
    }
    if (clear_polish_req && !epd_wave_binary_target())
    {
        clear_polish_req = false;
        clear_fast_polish();
    }
    bool will_polish = fast_polish_enabled && fast_polish_pending && shadow_known &&
                       !epd_wave_binary_target();
    bool will_clamp = !will_polish && pipe_clamp_pending && shadow_known &&
                      !epd_wave_binary_target() && epd_wave_get_mode() != 0 &&
                      epd_wave_get_mode() != 3;
    bool need_depol = fast_depol_threshold > 0u && fast_depol_budget >= fast_depol_threshold &&
                      shadow_known && !epd_wave_binary_target() &&
                      epd_wave_get_mode() != 0 && epd_wave_get_mode() != 3;
    if (need_depol) epd_wave_request_full();
    int frames = epd_wave_prepare_frame(changed != 0 || will_polish || will_clamp || need_depol);
    int mode = ref57_wave_get_selected_mode();
    /* Full refreshes, input waveforms and unknown-shadow recovery remain
     * driven by the calibrated system table. */
    app_lut_active = staged_lut_count && frames > 0 && shadow_known &&
        (mode == EPD_WAVE_GL16_FAST || mode == 5);
    if (app_lut_active) frames = (int)staged_lut_count;
    staged_lut_count = 0;
    bool clear_first = frame_transition == EPD_FRAME_CLEAR_FIRST;
    if (frame_transition == EPD_FRAME_CLEAR_FIRST ||
        (frame_transition == EPD_FRAME_APP_SWITCH &&
         (!shadow_known || mode != 0 || frames != 44 || !app_erase_fits())))
        frame_transition = EPD_FRAME_NORMAL;
    if (frames == 0)
    {
        frame_transition = EPD_FRAME_NORMAL;
        collecting = false;
        commit_pixels();
        frame_succeeded = true;
        if (lcdc->XferCpltCallback) lcdc->XferCpltCallback(lcdc);
        return;
    }
    polish_slot = 0u;
    polish_phase_start = 0u;
    pipe_clamp_w_slot = pipe_clamp_b_slot = 0u;
    pipe_clamp_start = pipe_clamp_len = 0u;
    if (mode == 0 || mode == 3 || clear_first)
    {
        clear_fast_polish();
        clear_pipe_clamp();
    }
    else if (will_polish && !app_lut_active &&
             (mode == EPD_WAVE_GL16_FAST || mode == 5 || mode == EPD_WAVE_TEXT))
    {
        clear_pipe_clamp();
        uint32_t want_half = polish_half_phases ? polish_half_phases : ref57_wave_polish_half_phases();
        /* Promote this settle frame to vendor GL16 (mode 5, zero full-screen flash)
         * when GL16_FAST (29f) is too short for the factory zero-DC white rail
         * saturation pulse (e.g. 18B/18W + 1 HOLD = 37f at 21..38 C). Suppress
         * diagonal gray_repaint so untouched black UI/text never flashes white. */
        if (mode != 5 && (uint32_t)frames < 2u * want_half + 1u &&
            ref57_wave_prepare_mode(5) == 0)
        {
            ref57_wave_suppress_gray_repaint();
            frames = (int)ref57_wave_get_frames();
            mode = ref57_wave_get_selected_mode();
        }
        uint8_t slot = 0u;
        if (!changed)
        {
            slot = 0x0fu;
            memset(present_pairs, 0, sizeof(present_pairs));
            pairs_ready = true;
        }
        else
        {
            epd_active_pairs_collect(true, NULL, NULL);
            pairs_ready = true;
            for (int g = 14; g >= 0; --g)
            {
                uint8_t cand = (uint8_t)(((unsigned)g << 4) | 0x0fu);
                if (!present_pairs[cand]) { slot = cand; break; }
            }
        }
        if (slot)
        {
            unsigned polished = apply_fast_polish(slot);
            if (polished)
            {
                polish_slot = slot;
                present_pairs[slot] = 1u;
                uint32_t max_half = frames > 2 ? (uint32_t)(frames - 1) / 2u : 1u;
                uint32_t half = want_half;
                if (half > max_half) half = max_half;
                polish_active_half = (uint8_t)half;
                uint32_t span = 2u * half;
                if (!changed || (uint32_t)frames <= span + 1u)
                    polish_phase_start = 0u;
                else
                    polish_phase_start = (uint32_t)frames - 1u - span;
            }
            else if (!changed)
            {
                frame_transition = EPD_FRAME_NORMAL;
                collecting = false;
                commit_pixels();
                frame_succeeded = true;
                if (lcdc->XferCpltCallback) lcdc->XferCpltCallback(lcdc);
                return;
            }
        }
    }
    else if (will_clamp && !app_lut_active &&
             (mode == EPD_WAVE_GL16_FAST || mode == 5))
    {
        /* Zero-flash post-pipe rail clamp: silently seats touched 0xFF white pixels
         * with pure -W (0 +B flash!) and touched 0x00 black pixels with pure +B
         * (0 -W blink!) inside the active GL16_FAST settle window. */
        if (!changed)
        {
            memset(present_pairs, 0, sizeof(present_pairs));
            pairs_ready = true;
        }
        else if (!pairs_ready)
        {
            epd_active_pairs_collect(true, NULL, NULL);
            pairs_ready = true;
        }
        uint8_t w_slot = 0u, b_slot = 0u;
        for (int g = 14; g >= 1; --g)
        {
            uint8_t cand = (uint8_t)(((unsigned)g << 4) | 0x0fu);
            if (!present_pairs[cand]) { w_slot = cand; break; }
        }
        for (int g = 1; g <= 14; ++g)
        {
            uint8_t cand = (uint8_t)((unsigned)g << 4);
            if (!present_pairs[cand]) { b_slot = cand; break; }
        }
        bool used_w = false, used_b = false;
        unsigned clamped = apply_pipe_clamp(w_slot, b_slot, &used_w, &used_b);
        if (clamped)
        {
            if (used_w) { pipe_clamp_w_slot = w_slot; present_pairs[w_slot] = 1u; }
            if (used_b) { pipe_clamp_b_slot = b_slot; present_pairs[b_slot] = 1u; }
            uint32_t max_len = frames > 2 ? (uint32_t)(frames - 1) : 1u;
            uint32_t len = PIPE_CLAMP_PHASES;
            if (len > max_len) len = max_len;
            pipe_clamp_len = len;
            pipe_clamp_start = (!changed || (uint32_t)frames <= len + 1u)
                             ? 0u : ((uint32_t)frames - 1u - len);
        }
        else if (!changed)
        {
            frame_transition = EPD_FRAME_NORMAL;
            collecting = false;
            commit_pixels();
            frame_succeeded = true;
            if (lcdc->XferCpltCallback) lcdc->XferCpltCallback(lcdc);
            return;
        }
    }
    active_lcdc = lcdc;
    sdk_complete = lcdc->XferCpltCallback;
    sdk_error = lcdc->XferErrorCallback;
    input_format = lcdc->Layer[HAL_LCDC_LAYER_DEFAULT].data_format;
    drawing = true;
    collecting = false;
    failed = scan_started = recovery_init = false;
    init_only = !clear_first && frames > 0 && mode == 3;
    if (frames > 0 && (clear_first || (!shadow_known && !init_only)))
    {
        recovery_init = true;
        frames = ref57_wave_prepare_mode(3) == 0 ? (int)ref57_wave_get_frames() : -RT_ERROR;
    }
    request_timing.prepare += rt_tick_get() - request_started;
    launch_scan(lcdc, frames);
}

/* Lossless leading & redundant trailing HOLD skip: collect present (old<<4|new)
 * pairs (scanning only frame_dirty for partial modes where diagonal pairs are
 * always HOLD), then trim both leading HOLDs and redundant trailing HOLDs while
 * strictly preserving one mandatory trailing 0 V capacitor-discharge HOLD phase. */
static EPD_GRAY_HOT void epd_collect_pairs_span(const uint8_t *buf, size_t len,
                                                uint32_t *erased_white_out,
                                                uint32_t *drawn_dark_out)
{
    const uint32_t *words = (const uint32_t *)buf;
    size_t nwords = len >> 2;
    if (!nwords) return;
    if (!erased_white_out)
    {
        uint32_t prev = ~words[0];
        for (size_t i = 0; i < nwords; ++i)
        {
            uint32_t w = words[i];
            if (w == prev) continue;
            prev = w;
            present_pairs[w & 0xffu] = 1;
            present_pairs[(w >> 8) & 0xffu] = 1;
            present_pairs[(w >> 16) & 0xffu] = 1;
            present_pairs[w >> 24] = 1;
        }
        return;
    }
    uint32_t prev = ~words[0];
    uint32_t prev_ew = 0u, prev_dd = 0u;
    uint32_t ew_sum = *erased_white_out;
    uint32_t dd_sum = drawn_dark_out ? *drawn_dark_out : 0u;
    for (size_t i = 0; i < nwords; ++i)
    {
        uint32_t w = words[i];
        if (w == prev)
        {
            ew_sum += prev_ew;
            dd_sum += prev_dd;
            continue;
        }
        prev = w;
        present_pairs[w & 0xffu] = 1;
        present_pairs[(w >> 8) & 0xffu] = 1;
        present_pairs[(w >> 16) & 0xffu] = 1;
        present_pairs[w >> 24] = 1;
        if (w == 0xffffffffu || w == 0x00000000u)
        {
            prev_ew = 0u;
            prev_dd = 0u;
            continue;
        }
        /* SWAR count of dark/mid-gray -> pure white (old < 12 && new == 15)
         * and pure white -> dark/mid-gray (old == 15 && new < 12) per 4 pixels. */
        uint32_t lo = w & 0x0f0f0f0fu;
        uint32_t hi = (w >> 4) & 0x0f0f0f0fu;
        uint32_t ew_bits = ((((lo + 0x01010101u) & ~(hi + 0x04040404u)) & 0x10101010u) >> 4);
        uint32_t dd_bits = ((((hi + 0x01010101u) & ~(lo + 0x04040404u)) & 0x10101010u) >> 4);
        prev_ew = (ew_bits * 0x01010101u) >> 24;
        prev_dd = (dd_bits * 0x01010101u) >> 24;
        ew_sum += prev_ew;
        dd_sum += prev_dd;
    }
    *erased_white_out = ew_sum;
    if (drawn_dark_out) *drawn_dark_out = dd_sum;
}

static EPD_GRAY_HOT void epd_active_pairs_collect(bool partial_diag_zero,
                                                  uint32_t *erased_white_out,
                                                  uint32_t *drawn_dark_out)
{
    memset(present_pairs, 0, sizeof(present_pairs));
    if (erased_white_out) *erased_white_out = 0u;
    if (drawn_dark_out) *drawn_dark_out = 0u;
    if (partial_diag_zero)
    {
        unsigned next = 0, offset, length;
        while (epd_gray_next_span(&frame_dirty, &next, &offset, &length))
            epd_collect_pairs_span(mixed + offset, length, erased_white_out, drawn_dark_out);
        return;
    }
    epd_collect_pairs_span(mixed, sizeof(mixed), erased_white_out, drawn_dark_out);
}

static EPD_GRAY_HOT void epd_active_phase_range(uint32_t total_frames,
                                                uint32_t *out_start,
                                                uint32_t *out_end)
{
    if (total_frames <= 1u || init_only || recovery_init ||
        frame_transition == EPD_FRAME_APP_SWITCH)
    {
        *out_start = 0u;
        *out_end = total_frames;
        return;
    }
    uint32_t first = total_frames, last = 0u;
    for (uint32_t f = 0; f < total_frames; ++f)
    {
        bool active = false;
        if (app_lut_active)
        {
            const uint8_t *phase = app_lut + f * EPD_LUT_PHASE_BYTES;
            for (unsigned i = 0; i < 256u; ++i)
                if (present_pairs[i] && ((phase[i / 4u] >> (2u * (i % 4u))) & 3u))
                {
                    active = true;
                    break;
                }
        }
        else
        {
            epd_wave_table_fill_lut(lut, f);
            apply_polish_lut_override(lut, f);
            for (unsigned i = 0; i < 256u; ++i)
                if (present_pairs[i] && (lut[i] & 3u))
                {
                    active = true;
                    break;
                }
        }
        if (active)
        {
            if (first == total_frames) first = f;
            last = f;
        }
    }
    if (first == total_frames)
    {
        *out_start = total_frames - 1u;
        *out_end = total_frames;
        return;
    }
    /* Keep exactly one trailing HOLD phase after last_active for pixel cap discharge. */
    uint32_t end = last + 2u;
    if (end > total_frames) end = total_frames;
    *out_start = first;
    *out_end = end;
}

static void launch_scan(LCDC_HandleTypeDef *lcdc, int frames)
{
    if (!initialized || frames <= 0)
    {
        failed = true;
        finish_scan();
        return;
    }
    bool cold;
    rt_tick_t started = rt_tick_get();
    int result = start_power_on(lcdc, &cold);
    request_timing.poweron += rt_tick_get() - started;
    if (result != RT_EOK) goto fail;

    const uint8_t *indices = app_lut_active ? NULL : epd_wave_gray_repaint_indices();
    bool skip_eligible = !init_only && !recovery_init &&
                         frame_transition != EPD_FRAME_APP_SWITCH && frames > 1;
    bool partial_diag_zero = app_lut_active ||
        ref57_wave_mode_partial_diag_zero(ref57_wave_get_selected_mode());
    uint32_t total_frames = (uint32_t)frames;
    uint32_t start_idx = 0u, end_idx = total_frames;
    if (!indices)
    {
        /* Write back ordinary transition bytes, collect present pairs (plus
         * zero-extra-read erase pixel counts) and scan active LUT phase range
         * while PWRUP is ramping. */
        started = rt_tick_get();
        bool check_auto_gl16 = auto_gl16_enabled && !bench_active && !app_lut_active &&
                               !polish_slot && !pipe_clamp_w_slot && !pipe_clamp_b_slot &&
                               shadow_known && skip_eligible &&
                               epd_wave_get_mode() < 0 &&
                               ref57_wave_get_selected_mode() == EPD_WAVE_GL16_FAST;
        uint32_t erased_white = 0u, drawn_dark = 0u;
        if (skip_eligible && (!(pairs_ready && partial_diag_zero) || check_auto_gl16))
            epd_active_pairs_collect(partial_diag_zero,
                                     check_auto_gl16 ? &erased_white : NULL,
                                     check_auto_gl16 ? &drawn_dark : NULL);
        pairs_ready = false;
        if (check_auto_gl16)
        {
            last_erased_white = erased_white;
            last_drawn_dark = drawn_dark;
            bool promote = (frame_transition == EPD_FRAME_READER_TURN)
                ? (erased_white >= EPD_AUTO_GL16_READER_ERASE_MIN &&
                   erased_white >= drawn_dark * 4u)
                : (erased_white >= EPD_AUTO_GL16_UI_ERASE_MIN);
            if (promote && ref57_wave_prepare_mode(5) == 0)
            {
                /* Keep untouched diagonal black pixels strictly HOLD while using
                 * Mode 5's stronger balanced erase on genuinely cleared regions. */
                ref57_wave_suppress_gray_repaint();
                ++auto_gl16_hits;
                total_frames = ref57_wave_get_frames();
                end_idx = total_frames;
                indices = epd_wave_gray_repaint_indices();
            }
        }
        if (!indices)
        {
            if (skip_eligible) epd_active_phase_range(total_frames, &start_idx, &end_idx);
            sync_pixels();
        }
        request_timing.prepare += rt_tick_get() - started;
    }
    if (cold)
    {
        started = rt_tick_get();
        result = tps_wait_powerup();
        request_timing.poweron += rt_tick_get() - started;
        if (result != RT_EOK) goto fail;
        vcom_active = true;
    }

    started = rt_tick_get();
    /* Repaint rewrites the source nibbles. Do not do it until power-good,
     * so a pre-scan power failure preserves the known physical image. */
    scan_started = true;
    if (indices)
    {
        unsigned next = 0, offset, length;
        while (epd_gray_next_span(&coverage_dirty, &next, &offset, &length))
            epd_gray_repaint_span(mixed, &frame_dirty, frame_coverage, indices, offset, length);
        if (skip_eligible) epd_active_pairs_collect(partial_diag_zero, NULL, NULL);
        sync_pixels();
        if (skip_eligible) epd_active_phase_range(total_frames, &start_idx, &end_idx);
    }
    frame_count = end_idx;
    request_skipped += start_idx + (total_frames - end_idx);
    request_frames += (end_idx - start_idx);
    if (!cold) panel_enable_oe();
    HAL_LCDC_LayerSetData(lcdc, HAL_LCDC_LAYER_DEFAULT, mixed, 0, 0, PANEL_WIDTH - 1, PANEL_HEIGHT - 1);
    HAL_LCDC_LayerSetFormat(lcdc, HAL_LCDC_LAYER_DEFAULT, LCDC_PIXEL_FORMAT_L8);
    HAL_LCDC_LayerSetLTab(lcdc, HAL_LCDC_LAYER_DEFAULT, (LCDC_AColorDef *)lut);
    lcdc->XferCpltCallback = frame_complete;
    lcdc->XferErrorCallback = frame_error;
    /* ErrorCode is sticky across transfers; this scan owns new overflow errors. */
    lcdc->ErrorCode &= ~HAL_LCDC_ERROR_OVERFLOW;
    next_frame = start_idx + 1u;
    scan_started_at = rt_tick_get();
    request_timing.prepare += scan_started_at - started;
    scan_timing_active = true;
    if (!start_frame(lcdc, start_idx)) finish_scan();
    return;

fail:
    failed = true;
    finish_scan();
}

static uint8_t pipe_scale_drive(uint8_t base, int temp_c)
{
    unsigned d = base;
    if (temp_c < 18) d = (base * 135u + 50u) / 100u;
    else if (temp_c >= 36) d = (base * 85u + 50u) / 100u;
    if (d < 3u) d = 3u;
    if (d > 32u) d = 32u;
    return (uint8_t)d;
}

bool epd_display_pipe_active(void) { return pipe_active; }

static void pipe_init_tiles_lazy(void)
{
    pipe_tiles_unknown_all = true;
    if (!pipe_tiles) return;
    /* Mark tiles UNKNOWN in O(1) (<10 us) instead of scanning all 831 KB of
     * PSRAM mixed[] (~7 ms): small partial updates (e.g. keyboard) then touch
     * only their dirty tiles, while full-screen frames populate tags on pass 1. */
    memset(pipe_tiles->tag, PIPE_TILE_UNKNOWN, PIPE_TILE_COUNT);
    memset(&pipe_tiles->frame_dirty, 0, sizeof(pipe_tiles->frame_dirty));
}

static uint8_t pipe_cur_state[256];
static bool pipe_cur_state_ready;

static void pipe_init_cur_state(void)
{
    if (pipe_cur_state_ready) return;
    /* Bit 0: logical 1-bit white polarity (matches L8 >= 128 threshold).
     * Bit 1: settled mid-gray 0x11..0xEE requiring rail cleanup on first touch. */
    for (unsigned i = 0u; i < 256u; ++i)
    {
        uint8_t hi = (uint8_t)(i >> 4), lo = (uint8_t)(i & 15u);
        if (hi == lo)
            pipe_cur_state[i] = (lo == 15u) ? 1u : (lo == 0u ? 0u : (lo >= 8u ? 3u : 2u));
        else
        {
            uint32_t cidx = (uint32_t)hi * 15u + (lo < hi ? lo : (uint32_t)(lo - 1u));
            pipe_cur_state[i] = (cidx >= PIPE_EPOCHS) ? 1u : 0u;
        }
    }
    pipe_cur_state_ready = true;
}

static EPD_GRAY_HOT void pipe_curl_sync_glass_strip(pipe_curl_bp_t *bp, uint32_t strip,
                                                    uint16_t scr_y_start, uint16_t scr_y_end);

static pipe_curl_bp_t *pipe_curl_bp_acquire(bool allow_alloc)
{
    if (pipe_curl_bp) return pipe_curl_bp;
    bool can_alias = prepared_pixels != NULL && !prepared_busy &&
                     !prepared_in_flight && !pipe_abort_req;
    if (can_alias)
    {
        for (unsigned i = 0u; i < EPD_GRAY_DIRTY_WORDS; ++i)
            if (prepared_dirty.blocks[i]) { can_alias = false; break; }
    }
    if (can_alias)
    {
        pipe_curl_bp = (pipe_curl_bp_t *)prepared_pixels;
        pipe_curl_bp_owned = false;
    }
    else if (allow_alloc)
    {
        pipe_curl_bp = (pipe_curl_bp_t *)epd_app_alloc(sizeof(pipe_curl_bp_t), EPD_APP_PSRAM);
        pipe_curl_bp_owned = (pipe_curl_bp != NULL);
    }
    if (pipe_curl_bp)
    {
        pipe_curl_bp->glass_valid = false;
        pipe_curl_bp->mg_clean_valid = false;
        pipe_curl_bp->glass_mask = 0u;
        pipe_curl_bp->pg_mask[0] = 0u;
        pipe_curl_bp->pg_mask[1] = 0u;
        pipe_curl_bp->key[0].valid = false;
        pipe_curl_bp->key[1].valid = false;
        memset(&pipe_curl_bp->midgray, 0, sizeof(pipe_curl_bp->midgray));
        pipe_curl_bp->midgray_count = 0u;
    }
    return pipe_curl_bp;
}

bool epd_display_pipe_begin(uint8_t drive_b, uint8_t drive_w, uint8_t pre_b)
{
    if (!initialized || !panel_lcdc || !shadow_known || pipe_active) return false;
    pipe_init_cur_state();
    int temp_c = epd_wave_get_temperature();
    if (temp_c < 10) return false;
    if (!drive_b || !drive_w)
    {
        uint8_t a2_b = 4u, a2_w = 7u, a2_pre = 3u;
        ref57_wave_get_fast_profile(NULL, NULL, NULL, &a2_b, &a2_w, &a2_pre, NULL);
        if (!drive_b) drive_b = a2_b;
        if (!drive_w) drive_w = a2_w;
        if (!pre_b) pre_b = a2_pre;
    }
    if (pre_b > 6u) pre_b = 6u;

    if (!pipe_vsync_inited)
    {
        if (rt_sem_init(&pipe_vsync_sem, "epd_vsync", 0, RT_IPC_FLAG_FIFO) == RT_EOK)
            pipe_vsync_inited = true;
    }
    rt_base_t level = rt_hw_interrupt_disable();
    bool busy = drawing || collecting || finishing || prepared_busy || prepared_in_flight;
    if (!busy)
    {
        drawing = true;
        pipe_active = true;
        pipe_continuous = false;
        pipe_dc_balanced = false;
        pipe_vsync_waiting = false;
        pipe_vsync_target_sf = 0u;
        pipe_closing = true;
        pipe_ingest_busy = 0u;
        pipe_stop_req = false;
        pipe_abort_req = false;
        pipe_polish_after = true;
        pipe_failed = false;
        pipe_batch_open = false;
        pipe_dither = false;
        pipe_subframe = 0u;
        pipe_active_until = 2u;
        pipe_last_commit_sf = 0u;
        pipe_retire_cursor = 0u;
        pipe_last_retire_sf = 0u;
        pipe_sweep_start_sf = 0u;
        pipe_min_end_sf = 0u;
        pipe_has_shadow = false;
        pipe_max_b_stagger = 0u;
    }
    rt_hw_interrupt_enable(level);
    if (busy) return false;
    if (clear_polish_req)
    {
        clear_polish_req = false;
        clear_fast_polish();
    }

    pipe_drive_b = pipe_scale_drive(drive_b, temp_c);
    pipe_drive_w = pipe_scale_drive(drive_w, temp_c);
    if (pipe_drive_b > 26u) pipe_drive_b = 26u;
    if (pipe_drive_w > 30u) pipe_drive_w = 30u;
    if (pre_b == 0u && drive_b == drive_w && pipe_drive_w > pipe_drive_b)
        pipe_drive_w = pipe_drive_b;
    /* Keep bipolar pipeline strictly zero-DC (drive_b + pre_b == drive_w) across
     * all temperature zones whenever pre-shake is enabled. */
    if (pre_b > 0u && pipe_drive_w > pipe_drive_b)
    {
        unsigned need = (unsigned)(pipe_drive_w - pipe_drive_b);
        if (need > 6u)
        {
            pipe_pre_b = 6u;
            pipe_drive_w = (uint8_t)(pipe_drive_b + 6u);
        }
        else pipe_pre_b = (uint8_t)need;
    }
    else pipe_pre_b = pre_b;
    /* Keep total W_PRE length <= 36 (< PIPE_EPOCHS - 24) across extreme cold zones. */
    if ((unsigned)pipe_pre_b + (unsigned)pipe_drive_w > 36u)
    {
        pipe_drive_w = (uint8_t)(36u - pipe_pre_b);
        if (pipe_pre_b > 0u && pipe_drive_b > pipe_drive_w - pipe_pre_b)
            pipe_drive_b = (uint8_t)(pipe_drive_w - pipe_pre_b);
    }
    if (pipe_drive_b >= 2u * PIPE_SHADOW_B)
    {
        pipe_shadow_b = PIPE_SHADOW_B;
        pipe_shadow_w = PIPE_SHADOW_W;
    }
    else
    {
        pipe_shadow_b = (pipe_drive_b >= 4u) ? 2u : 1u;
        pipe_shadow_w = (uint8_t)(pipe_shadow_b * 3u);
    }
    if (pipe_shadow_w > pipe_drive_w) pipe_shadow_w = pipe_drive_w;
    memset(&pipe_dirty, 0, sizeof(pipe_dirty));
    memset(&pipe_frame_dirty, 0, sizeof(pipe_frame_dirty));
    memset(&pipe_clamp_dirty, 0, sizeof(pipe_clamp_dirty));
    memset(pipe_grp_min_sf, 0, sizeof(pipe_grp_min_sf));
    pipe_clamp_pending = false;
    pipe_clamp_w_slot = pipe_clamp_b_slot = 0u;
    pipe_clamp_start = pipe_clamp_len = 0u;
    if (pipe_tiles) { epd_app_free(pipe_tiles); pipe_tiles = NULL; }
    if (pipe_curl_bp)
    {
        if (pipe_curl_bp_owned) epd_app_free(pipe_curl_bp);
        pipe_curl_bp = NULL;
        pipe_curl_bp_owned = false;
    }
    pipe_tiles = (pipe_tile_cache_t *)epd_app_alloc(sizeof(pipe_tile_cache_t), EPD_APP_PSRAM);

    active_lcdc = panel_lcdc;
    sdk_complete = panel_lcdc->XferCpltCallback;
    sdk_error = panel_lcdc->XferErrorCallback;
    input_format = panel_lcdc->Layer[HAL_LCDC_LAYER_DEFAULT].data_format;
    pipe_exited_lp = false;
    pipe_pm_held = false;
    failed = false;
    scan_started = false;
    request_started = rt_tick_get();
    request_frames = request_skipped = request_input_pixels = 0u;
    memset(&request_timing, 0, sizeof(request_timing));

#ifdef RT_USING_PM
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    rt_pm_hw_device_start();
    pipe_pm_held = true;
#endif
#ifdef BSP_USING_LCDC
    if (panel_lcdc->State == HAL_LCDC_STATE_LOWPOWER)
    {
        if (HAL_LCDC_Exit_LP(panel_lcdc) != HAL_OK) goto fail;
        pipe_exited_lp = true;
    }
    HAL_LCDC_SetROIArea(panel_lcdc, 0, 0, PANEL_WIDTH - 1, PANEL_HEIGHT - 1);
#endif

    bool cold;
    rt_tick_t started = rt_tick_get();
    int result = start_power_on(panel_lcdc, &cold);
    request_timing.poweron += rt_tick_get() - started;
    if (result != RT_EOK) goto fail;
    sync_pixels();
    pipe_init_tiles_lazy();
    /* Pre-sync full-screen 1-bit glass mirror BEFORE starting 71 MB/s LCDC DMA
     * (~3 ms uncontested PSRAM vs ~35 ms contested on Frame 0, and overlapped
     * completely with the ~20-25 ms TPS65185 boost ramp on cold start!). */
    {
        pipe_curl_bp_t *bp = pipe_curl_bp_acquire(false);
        if (bp)
        {
            bp->sync_y0 = 0u;
            bp->sync_y1 = PANEL_WIDTH;
            bp->glass_valid = true;
            for (uint32_t st = 0u; st <= ((PANEL_HEIGHT - 1u) >> 6); ++st)
                pipe_curl_sync_glass_strip(bp, st, 0u, PANEL_WIDTH);
        }
    }
    if (cold)
    {
        started = rt_tick_get();
        result = tps_wait_powerup();
        request_timing.poweron += rt_tick_get() - started;
        if (result != RT_EOK) goto fail;
        vcom_active = true;
    }
    else panel_enable_oe();

    epd_e0470a03_timing_set_lel(panel_lcdc, EPD_WAVE_LEL_FAST);
    HAL_LCDC_LayerSetData(panel_lcdc, HAL_LCDC_LAYER_DEFAULT, mixed, 0, 0, PANEL_WIDTH - 1, PANEL_HEIGHT - 1);
    HAL_LCDC_LayerSetFormat(panel_lcdc, HAL_LCDC_LAYER_DEFAULT, LCDC_PIXEL_FORMAT_L8);
    HAL_LCDC_LayerSetLTab(panel_lcdc, HAL_LCDC_LAYER_DEFAULT, (LCDC_AColorDef *)lut);
    panel_lcdc->XferCpltCallback = frame_complete;
    panel_lcdc->XferErrorCallback = frame_error;
    panel_lcdc->ErrorCode &= ~HAL_LCDC_ERROR_OVERFLOW;
    scan_started_at = rt_tick_get();
    scan_timing_active = true;
    scan_started = true;
    if (!start_pipe_subframe(panel_lcdc, 0u))
    {
        scan_started = false;
        goto fail;
    }
    level = rt_hw_interrupt_disable();
    pipe_closing = false;
    rt_hw_interrupt_enable(level);
    return true;

fail:
    failed = true;
    pipe_failed = true;
    finish_scan();
    while (pipe_active) rt_thread_mdelay(1);
    return false;
}

static EPD_GRAY_HOT bool pipe_update_pixel(uint32_t idx, bool want_white, bool record_polish)
{
    return pipe_apply_pixel_target(idx, want_white, record_polish);
}

static epd_gray_dirty_t *pipe_cur_dirty(void)
{
    return pipe_tiles ? &pipe_tiles->frame_dirty : &pipe_frame_dirty;
}

static inline uint32_t pipe_popcount32(uint32_t v)
{
    v -= (v >> 1) & 0x55555555u;
    v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
    return (((v + (v >> 4)) & 0x0f0f0f0fu) * 0x01010101u) >> 24;
}

static void pipe_flush_dirty(void)
{
    epd_gray_dirty_t *fd = pipe_cur_dirty();
    uint32_t dirty_blocks = 0u;
    for (unsigned i = 0u; i < EPD_GRAY_DIRTY_WORDS; ++i)
        if (fd->blocks[i]) dirty_blocks += pipe_popcount32(fd->blocks[i]);
    if (!dirty_blocks) return;

    /* On dense scrolling/page-lift frames (> 256 blocks = 16 KB), one whole-cache
     * SCB_CleanDCache() avoids ~684 disconnected span calls (23k DCCMVAC + 684 DSB). */
    if (dirty_blocks > 256u)
    {
        mpu_dcache_clean(mixed, sizeof(mixed));
    }
    else
    {
        unsigned next = 0, offset, length;
        while (epd_gray_next_span(fd, &next, &offset, &length))
            mpu_dcache_clean(mixed + offset, length);
    }
    {
        uint32_t min_len = pipe_dc_balanced ? 1u
            : ((pipe_pre_b == 0u && !pipe_has_shadow)
                ? ((pipe_drive_b > 8u) ? (pipe_drive_b >> 1) : pipe_drive_b)
                : 2u);
        if (pipe_drive_w < min_len) min_len = pipe_drive_w;
        uint32_t est_end = pipe_batch_birth_sf + min_len;
        uint32_t had_dirty = 0u;
        bool need_clamp = (pipe_drive_w < 24u);
        for (unsigned i = 0; i < EPD_GRAY_DIRTY_WORDS; ++i)
        {
            uint32_t fdb = fd->blocks[i];
            uint32_t prev_b = pipe_dirty.blocks[i];
            had_dirty |= prev_b;
            if (!fdb) continue;
            if (!prev_b || est_end < pipe_grp_min_sf[i])
                pipe_grp_min_sf[i] = est_end;
            pipe_dirty.blocks[i] = prev_b | fdb;
            if (need_clamp) pipe_clamp_dirty.blocks[i] |= fdb;
        }
        if (need_clamp) pipe_clamp_pending = true;
        if (!had_dirty)
        {
            pipe_min_end_sf = est_end;
            pipe_sweep_start_sf = 0u;
        }
        else if (est_end < pipe_min_end_sf)
        {
            pipe_min_end_sf = est_end;
        }
        memset(fd, 0, sizeof(*fd));
        uint32_t max_len = pipe_pre_b + pipe_drive_w;
        uint32_t s_len = (uint32_t)pipe_shadow_b + (uint32_t)pipe_shadow_w;
        if (s_len > max_len) max_len = s_len;
        uint32_t b_span = (uint32_t)pipe_drive_b + (uint32_t)pipe_batch_b_stagger;
        if (b_span > max_len) max_len = b_span;
        uint32_t until = pipe_batch_birth_sf + max_len + 1u;
        rt_base_t level = rt_hw_interrupt_disable();
        if (until > pipe_active_until) pipe_active_until = until;
        rt_hw_interrupt_enable(level);
    }
}

static void pipe_open_batch_ex(bool skip_pre_retire)
{
    uint32_t cur_sf = pipe_subframe;
    if (!skip_pre_retire && !pipe_batch_open && cur_sf > pipe_min_end_sf &&
        (cur_sf - pipe_min_end_sf) >= pipe_urgent_age_limit())
    {
        pipe_retire_blocks(false, cur_sf, true);
        pipe_last_retire_sf = cur_sf;
    }
    pipe_last_commit_sf = cur_sf;
#ifdef BSP_USING_LCDC
    uint32_t min_sf = cur_sf + 2u;
    uint32_t init_sf = cur_sf + 2u;
#else
    uint32_t min_sf = cur_sf + 1u;
    uint32_t init_sf = cur_sf + 1u;
#endif
    if (pipe_batch_open && min_sf > pipe_batch_birth_sf)
        pipe_flush_dirty();
    if (!pipe_batch_open || min_sf > pipe_batch_birth_sf)
    {
        pipe_batch_birth_sf = init_sf;
        pipe_batch_birth_e = init_sf % PIPE_EPOCHS;
        pipe_batch_b_stagger = 0u;
        pipe_batch_open = true;
    }
}

static void pipe_open_batch(void)
{
    pipe_open_batch_ex(false);
}

static bool pipe_ingest_enter(bool allow_stop_req)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool ok = pipe_active && !pipe_closing && (allow_stop_req || !pipe_stop_req);
    if (ok) ++pipe_ingest_busy;
    rt_hw_interrupt_enable(level);
    return ok;
}

static void pipe_ingest_exit(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    if (pipe_ingest_busy > 0u) --pipe_ingest_busy;
    rt_hw_interrupt_enable(level);
}

void epd_display_pipe_set_dither(bool enable)
{
    if (!pipe_ingest_enter(false)) return;
    if (pipe_dither != enable)
    {
        pipe_dither = enable;
        if (pipe_tiles)
            memset(pipe_tiles->tag, PIPE_TILE_UNKNOWN, PIPE_TILE_COUNT);
    }
    pipe_ingest_exit();
}

void epd_display_pipe_set_continuous(bool enable)
{
    rt_base_t level = rt_hw_interrupt_disable();
    if (pipe_active && !pipe_closing)
        pipe_continuous = enable;
    rt_hw_interrupt_enable(level);
}

void epd_display_pipe_set_dc_balanced(bool enable)
{
    rt_base_t level = rt_hw_interrupt_disable();
    if (pipe_active && !pipe_closing)
        pipe_dc_balanced = enable;
    rt_hw_interrupt_enable(level);
}

uint32_t epd_display_pipe_subframe(void)
{
    return pipe_active ? pipe_subframe : 0u;
}

bool epd_display_pipe_wait_vsync(uint32_t stride_sf, uint32_t timeout_ms)
{
    if (!pipe_active || pipe_closing || !pipe_vsync_inited) return false;
    if (stride_sf == 0u) stride_sf = 1u;

    rt_base_t level = rt_hw_interrupt_disable();
    if (!pipe_active || pipe_closing || pipe_stop_req)
    {
        rt_hw_interrupt_enable(level);
        return false;
    }
    while (rt_sem_trytake(&pipe_vsync_sem) == RT_EOK) {}
    uint32_t cur = pipe_subframe;
    pipe_vsync_target_sf = ((cur / stride_sf) + 1u) * stride_sf;
    pipe_vsync_waiting = true;
    rt_hw_interrupt_enable(level);

    rt_tick_t ticks = timeout_ms ? rt_tick_from_millisecond(timeout_ms)
                                 : rt_tick_from_millisecond(60u);
    rt_err_t err = rt_sem_take(&pipe_vsync_sem, ticks);
    level = rt_hw_interrupt_disable();
    pipe_vsync_waiting = false;
    bool alive = (err == RT_EOK) && pipe_active && !pipe_closing && !pipe_stop_req;
    rt_hw_interrupt_enable(level);
    return alive;
}

/* Portrait L8 -> Ring-LUT mixed[] injector.
 * Touches ONLY ONE PSRAM array (mixed[]) and ONLY on tiles that actually changed
 * according to the L1 SRAM 836-tile cache (0 PSRAM bytes on unchanged tiles;
 * 4-byte SWAR skip + 32-byte uniform batch write on changed tiles). */
EPD_GRAY_HOT void epd_display_pipe_l8_portrait(const uint8_t *pixels, uint32_t stride,
                                               uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    if (!pixels || x0 > x1 || y0 > y1 ||
        x1 >= PANEL_HEIGHT || y1 >= PANEL_WIDTH) return;
    if (!pipe_ingest_enter(false)) return;
    pipe_curl_bp_t *bp = pipe_curl_bp;
    bool sync_bp = (bp != NULL && bp->glass_valid &&
                    bp->sync_y0 == 0u && bp->sync_y1 == PANEL_WIDTH);
    if (bp && !sync_bp) bp->glass_valid = false;
    pipe_tile_cache_t *tiles = pipe_tiles;
    pipe_open_batch();
    uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
    uint32_t birth_e = pipe_batch_birth_e;
    pipe_build_trans_lut(cur_e, birth_e, 0u);
    uint8_t b_new = pipe_encode_b(birth_e);
    uint8_t w_new = pipe_encode_w(birth_e);
    bool record_polish = pipe_needs_polish();
    bool dither = pipe_dither;
    epd_gray_dirty_t *fd = tiles ? &tiles->frame_dirty : &pipe_frame_dirty;
    uint8_t tile[32][32];
    unsigned x_len = (unsigned)(x1 - x0 + 1u);

    for (unsigned py = y0; py <= y1; )
    {
        unsigned wy = py >> 5;
        unsigned py_end = py | 31u;
        if (py_end > y1) py_end = y1;
        unsigned th = py_end - py + 1u;
        uint32_t bp_w = py >> 6;
        uint32_t bp_b0 = py & 63u;
        uint64_t bp_wm = ((1ull << th) - 1ull) << bp_b0;
        for (unsigned tx = 0u, tw; tx < x_len; tx += tw)
        {
            unsigned ax = (unsigned)x0 + tx;
            unsigned rem_align = 32u - (ax & 31u);
            tw = x_len - tx;
            if (tw > rem_align) tw = rem_align;
            bool full_aligned = (tw == 32u) && (th == 32u) && ((ax & 31u) == 0u);
            unsigned tidx = wy * PIPE_TILE_COLS + (ax >> 5);
            bool uniform = false;
            bool uni_white = false;
            uint32_t th1 = 2166136261u, th2 = 0x9e3779b9u;
            if (tw == 32u)
            {
                uint32_t and_acc = 0xffffffffu, or_acc = 0u;
                for (unsigned ly = 0u; ly < th; ++ly)
                {
                    const uint8_t *src = pixels + (uint32_t)(py + ly - y0) * stride + tx;
                    for (unsigned k = 0u; k < 32u; k += 4u)
                    {
                        uint32_t w;
                        memcpy(&w, src + k, 4u);
                        and_acc &= w;
                        or_acc |= w;
                        if (full_aligned && tiles)
                        {
                            uint32_t bw = dither ? w : (w & 0x80808080u);
                            th1 = (th1 ^ bw) * 16777619u;
                            th2 = ((th2 << 5) - th2) ^ (dither ? bw : (bw >> 7));
                        }
                    }
                }
                if (dither)
                {
                    if ((and_acc & 0xfefefefeu) == 0xfefefefeu) { uniform = true; uni_white = true; }
                    else if ((or_acc & 0xfefefefeu) == 0u) { uniform = true; uni_white = false; }
                }
                else
                {
                    if ((and_acc & 0x80808080u) == 0x80808080u) { uniform = true; uni_white = true; }
                    else if ((or_acc & 0x80808080u) == 0u) { uniform = true; uni_white = false; }
                }
            }
            if (tiles)
            {
                if (full_aligned)
                {
                    uint8_t want_tag = uniform ? (uni_white ? PIPE_TILE_WHITE : PIPE_TILE_BLACK) : PIPE_TILE_MIXED;
                    if (tiles->tag[tidx] == want_tag &&
                        (want_tag != PIPE_TILE_MIXED ||
                         (tiles->h1[tidx] == th1 && tiles->h2[tidx] == th2)))
                        continue;
                }
                else
                {
                    tiles->tag[tidx] = PIPE_TILE_UNKNOWN;
                    unsigned tidx2 = wy * PIPE_TILE_COLS + ((ax + tw - 1u) >> 5);
                    if (tidx2 != tidx) tiles->tag[tidx2] = PIPE_TILE_UNKNOWN;
                }
            }

            if (uniform)
            {
                uint32_t target4 = uni_white ? 0xffffffffu : 0x00000000u;
                uint32_t t4 = uni_white ? 0x80808080u : 0x00000000u;
                uint32_t opp4 = ~target4;
                uint8_t code_new = uni_white ? w_new : b_new;
                for (unsigned lx = 0u; lx < tw; ++lx)
                {
                    uint32_t panel_row = PANEL_HEIGHT - 1u - (ax + lx);
                    if (sync_bp && (bp->glass_mask & (uint16_t)(1u << ((ax + lx) >> 6))))
                    {
                        if (uni_white) bp->glass[panel_row][bp_w] |= bp_wm;
                        else           bp->glass[panel_row][bp_w] &= ~bp_wm;
                    }
                    uint32_t row_base = panel_row * PANEL_WIDTH;
                    uint32_t idx_base = row_base + py;
                    uint8_t *dst = mixed + idx_base;
                    if (th == 32u)
                    {
                        const uint32_t *mp = (const uint32_t *)dst;
                        if ((mp[0] == target4) & (mp[1] == target4) & (mp[2] == target4) & (mp[3] == target4) &
                            (mp[4] == target4) & (mp[5] == target4) & (mp[6] == target4) & (mp[7] == target4))
                            continue;
                        if ((mp[0] == opp4) & (mp[1] == opp4) & (mp[2] == opp4) & (mp[3] == opp4) &
                            (mp[4] == opp4) & (mp[5] == opp4) & (mp[6] == opp4) & (mp[7] == opp4))
                        {
                            memset(dst, code_new, 32u);
                            if (uni_white && record_polish) fast_polish_pending = true;
                            epd_gray_mark(fd, idx_base);
                            continue;
                        }
                    }
                    bool row_chg = false;
                    unsigned ly = 0u;
                    for (; ly + 4u <= th; ly += 4u)
                    {
                        uint32_t m4;
                        memcpy(&m4, dst + ly, 4u);
                        if (m4 == target4) continue;
                        if (((m4 ^ t4) & 0x80808080u) == 0u &&
                            (m4 & ~(t4 >> 1) & 0x40404040u) == 0u)
                        {
                            uint32_t d = (m4 ^ (m4 >> 4)) & 0x0f0f0f0fu;
                            if (((d - 0x01010101u) & ~d & 0x80808080u) == 0u) continue;
                        }
                        if (m4 == opp4)
                        {
                            uint32_t fill = (uint32_t)code_new * 0x01010101u;
                            memcpy(dst + ly, &fill, 4u);
                            if (uni_white && record_polish) fast_polish_pending = true;
                            row_chg = true;
                            continue;
                        }
                        for (unsigned k = 0u; k < 4u; ++k)
                            row_chg |= pipe_update_pixel(idx_base + ly + k, uni_white, record_polish);
                    }
                    for (; ly < th; ++ly)
                        row_chg |= pipe_update_pixel(idx_base + ly, uni_white, record_polish);
                    if (row_chg) epd_gray_mark(fd, idx_base);
                }
            }
            else
            {
                if (dither)
                {
                    for (unsigned ly = 0u; ly < th; ++ly)
                    {
                        const uint8_t *src = pixels + (uint32_t)(py + ly - y0) * stride + tx;
                        const uint8_t *brow = pipe_bayer8[(py + ly) & 7u];
                        for (unsigned lx = 0u; lx < tw; ++lx)
                            tile[lx][ly] = src[lx] >= brow[(ax + lx) & 7u] ? 0x80u : 0x00u;
                    }
                }
                else
                {
                    for (unsigned ly = 0u; ly < th; ++ly)
                    {
                        const uint8_t *src = pixels + (uint32_t)(py + ly - y0) * stride + tx;
                        for (unsigned lx = 0u; lx < tw; ++lx)
                            tile[lx][ly] = src[lx] & 0x80u;
                    }
                }
                for (unsigned lx = 0u; lx < tw; ++lx)
                {
                    uint32_t panel_row = PANEL_HEIGHT - 1u - (ax + lx);
                    uint32_t row_base = panel_row * PANEL_WIDTH;
                    uint32_t idx_base = row_base + py;
                    uint8_t *dst = mixed + idx_base;
                    const uint8_t *tr = tile[lx];
                    if (sync_bp && (bp->glass_mask & (uint16_t)(1u << ((ax + lx) >> 6))))
                    {
                        uint32_t bits32 = 0u;
                        unsigned by = 0u;
                        for (; by + 4u <= th; by += 4u)
                        {
                            uint32_t b4;
                            memcpy(&b4, tr + by, 4u);
                            bits32 |= ((((b4 & 0x80808080u) * 0x00204081u) >> 28) << by);
                        }
                        for (; by < th; ++by)
                            if (tr[by]) bits32 |= (1u << by);
                        bp->glass[panel_row][bp_w] =
                            (bp->glass[panel_row][bp_w] & ~bp_wm) | (((uint64_t)bits32) << bp_b0);
                    }
                    bool row_chg = false;
                    unsigned ly = 0u;
                    for (; ly + 4u <= th; ly += 4u)
                    {
                        uint32_t m4, t4;
                        memcpy(&m4, dst + ly, 4u);
                        memcpy(&t4, tr + ly, 4u);
                        if ((m4 == 0xffffffffu && t4 == 0x80808080u) ||
                            (m4 == 0x00000000u && t4 == 0x00000000u))
                            continue;
                        if (((m4 ^ t4) & 0x80808080u) == 0u &&
                            (m4 & ~(t4 >> 1) & 0x40404040u) == 0u)
                        {
                            uint32_t d = (m4 ^ (m4 >> 4)) & 0x0f0f0f0fu;
                            if (((d - 0x01010101u) & ~d & 0x80808080u) == 0u) continue;
                        }
                        for (unsigned k = 0u; k < 4u; ++k)
                            row_chg |= pipe_update_pixel(idx_base + ly + k, tr[ly + k] != 0u, record_polish);
                    }
                    for (; ly < th; ++ly)
                        row_chg |= pipe_update_pixel(idx_base + ly, tr[ly] != 0u, record_polish);
                    if (row_chg) epd_gray_mark(fd, idx_base);
                }
            }
            if (full_aligned && tiles)
            {
                pipe_tiles_unknown_all = false;
                if (uniform)
                    tiles->tag[tidx] = uni_white ? PIPE_TILE_WHITE : PIPE_TILE_BLACK;
                else
                {
                    tiles->tag[tidx] = PIPE_TILE_MIXED;
                    tiles->h1[tidx] = th1;
                    tiles->h2[tidx] = th2;
                }
            }
        }
        py = py_end + 1u;
    }
    pipe_ingest_exit();
}

EPD_GRAY_HOT void epd_display_pipe_l8_landscape(const uint8_t *pixels, uint32_t stride,
                                                uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    if (!pixels || x0 > x1 || y0 > y1 ||
        x1 >= PANEL_WIDTH || y1 >= PANEL_HEIGHT) return;
    if (!pipe_ingest_enter(false)) return;
    if (pipe_curl_bp) pipe_curl_bp->glass_valid = false;
    pipe_tile_cache_t *tiles = pipe_tiles;
    if (tiles) memset(tiles->tag, PIPE_TILE_UNKNOWN, PIPE_TILE_COUNT);
    pipe_open_batch();
    uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
    pipe_build_trans_lut(cur_e, pipe_batch_birth_e, 0u);
    bool record_polish = pipe_needs_polish();
    bool dither = pipe_dither;
    epd_gray_dirty_t *fd = tiles ? &tiles->frame_dirty : &pipe_frame_dirty;
    unsigned x_len = (unsigned)(x1 - x0 + 1u);
    for (unsigned y = y0; y <= y1; ++y)
    {
        const uint8_t *row = pixels + (uint32_t)(y - y0) * stride;
        const uint8_t *brow = pipe_bayer8[y & 7u];
        uint32_t row_base = y * PANEL_WIDTH + x0;
        uint8_t *dst = mixed + row_base;
        unsigned lx = 0u;
        if (dither)
        {
            for (; lx + 4u <= x_len; lx += 4u)
            {
                uint32_t m4;
                memcpy(&m4, dst + lx, 4u);
                uint32_t xbase = (uint32_t)x0 + lx;
                uint8_t b0 = row[lx + 0u] >= brow[(xbase + 0u) & 7u] ? 0x80u : 0x00u;
                uint8_t b1 = row[lx + 1u] >= brow[(xbase + 1u) & 7u] ? 0x80u : 0x00u;
                uint8_t b2 = row[lx + 2u] >= brow[(xbase + 2u) & 7u] ? 0x80u : 0x00u;
                uint8_t b3 = row[lx + 3u] >= brow[(xbase + 3u) & 7u] ? 0x80u : 0x00u;
                uint32_t t4 = (uint32_t)b0 | ((uint32_t)b1 << 8) | ((uint32_t)b2 << 16) | ((uint32_t)b3 << 24);
                if ((m4 == 0xffffffffu && t4 == 0x80808080u) ||
                    (m4 == 0x00000000u && t4 == 0x00000000u))
                    continue;
                if (((m4 ^ t4) & 0x80808080u) == 0u &&
                    (m4 & ~(t4 >> 1) & 0x40404040u) == 0u)
                {
                    uint32_t d = (m4 ^ (m4 >> 4)) & 0x0f0f0f0fu;
                    if (((d - 0x01010101u) & ~d & 0x80808080u) == 0u) continue;
                }
                uint32_t idx0 = row_base + lx;
                bool chg = false;
                chg |= pipe_update_pixel(idx0 + 0u, b0 != 0u, record_polish);
                chg |= pipe_update_pixel(idx0 + 1u, b1 != 0u, record_polish);
                chg |= pipe_update_pixel(idx0 + 2u, b2 != 0u, record_polish);
                chg |= pipe_update_pixel(idx0 + 3u, b3 != 0u, record_polish);
                if (chg)
                {
                    epd_gray_mark(fd, idx0);
                    epd_gray_mark(fd, idx0 + 3u);
                }
            }
            for (; lx < x_len; ++lx)
            {
                uint32_t idx = row_base + lx;
                bool want = row[lx] >= brow[((uint32_t)x0 + lx) & 7u];
                if (pipe_update_pixel(idx, want, record_polish))
                    epd_gray_mark(fd, idx);
            }
        }
        else
        {
            for (; lx + 4u <= x_len; lx += 4u)
            {
                uint32_t m4, s4;
                memcpy(&m4, dst + lx, 4u);
                memcpy(&s4, row + lx, 4u);
                uint32_t t4 = s4 & 0x80808080u;
                if ((m4 == 0xffffffffu && t4 == 0x80808080u) ||
                    (m4 == 0x00000000u && t4 == 0x00000000u))
                    continue;
                if (((m4 ^ t4) & 0x80808080u) == 0u &&
                    (m4 & ~(t4 >> 1) & 0x40404040u) == 0u)
                {
                    uint32_t d = (m4 ^ (m4 >> 4)) & 0x0f0f0f0fu;
                    if (((d - 0x01010101u) & ~d & 0x80808080u) == 0u) continue;
                }
                uint32_t idx0 = row_base + lx;
                bool chg = false;
                for (unsigned k = 0u; k < 4u; ++k)
                    chg |= pipe_update_pixel(idx0 + k, row[lx + k] >= 128u, record_polish);
                if (chg)
                {
                    epd_gray_mark(fd, idx0);
                    epd_gray_mark(fd, idx0 + 3u);
                }
            }
            for (; lx < x_len; ++lx)
            {
                uint32_t idx = row_base + lx;
                if (pipe_update_pixel(idx, row[lx] >= 128u, record_polish))
                    epd_gray_mark(fd, idx);
            }
        }
    }
    pipe_ingest_exit();
}

static inline bool pipe_point_in_capsule(int32_t px, int32_t py,
                                         int32_t x0, int32_t y0,
                                         int32_t x1, int32_t y1,
                                         int32_t dx, int32_t dy,
                                         int64_t len2, int64_t r2)
{
    int64_t vx = (int64_t)(px - x0);
    int64_t vy = (int64_t)(py - y0);
    if (len2 == 0)
        return vx * vx + vy * vy <= r2;
    int64_t proj = vx * (int64_t)dx + vy * (int64_t)dy;
    if (proj <= 0)
        return vx * vx + vy * vy <= r2;
    if (proj >= len2)
    {
        int64_t ux = (int64_t)(px - x1);
        int64_t uy = (int64_t)(py - y1);
        return ux * ux + uy * uy <= r2;
    }
    int64_t cross = vx * (int64_t)dy - vy * (int64_t)dx;
    return cross * cross <= r2 * len2;
}

EPD_GRAY_HOT void epd_display_pipe_stroke_portrait(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                                   uint16_t radius, bool want_white,
                                                   int32_t clip_x0, int32_t clip_y0,
                                                   int32_t clip_x1, int32_t clip_y1)
{
    int32_t r = (int32_t)radius;
    int32_t bx0 = (x0 < x1 ? x0 : x1) - r;
    int32_t bx1 = (x0 > x1 ? x0 : x1) + r;
    int32_t by0 = (y0 < y1 ? y0 : y1) - r;
    int32_t by1 = (y0 > y1 ? y0 : y1) + r;
    if (clip_x0 < 0) clip_x0 = 0;
    if (clip_y0 < 0) clip_y0 = 0;
    if (clip_x1 >= PANEL_HEIGHT) clip_x1 = PANEL_HEIGHT - 1;
    if (clip_y1 >= PANEL_WIDTH) clip_y1 = PANEL_WIDTH - 1;
    if (bx0 < clip_x0) bx0 = clip_x0;
    if (bx1 > clip_x1) bx1 = clip_x1;
    if (by0 < clip_y0) by0 = clip_y0;
    if (by1 > clip_y1) by1 = clip_y1;
    if (bx0 > bx1 || by0 > by1) return;
    if (!pipe_ingest_enter(false)) return;
    if (pipe_curl_bp) pipe_curl_bp->glass_valid = false;

    pipe_tile_cache_t *tiles = pipe_tiles;
    pipe_open_batch();
    uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
    pipe_build_trans_lut(cur_e, pipe_batch_birth_e, 0u);
    bool record_polish = pipe_needs_polish();
    epd_gray_dirty_t *fd = tiles ? &tiles->frame_dirty : &pipe_frame_dirty;
    int32_t dx = x1 - x0, dy = y1 - y0;
    int64_t len2 = (int64_t)dx * dx + (int64_t)dy * dy;
    int64_t r2 = (int64_t)r * r;

    if (tiles)
    {
        unsigned wy0 = (unsigned)by0 >> 5, wy1 = (unsigned)by1 >> 5;
        unsigned tx0 = (unsigned)bx0 >> 5, tx1 = (unsigned)bx1 >> 5;
        for (unsigned wy = wy0; wy <= wy1; ++wy)
            for (unsigned tx = tx0; tx <= tx1; ++tx)
                tiles->tag[wy * PIPE_TILE_COLS + tx] = PIPE_TILE_UNKNOWN;
    }

    for (int32_t px = bx0; px <= bx1; ++px)
    {
        uint32_t row_base = (uint32_t)(PANEL_HEIGHT - 1 - px) * PANEL_WIDTH;
        for (int32_t py = by0; py <= by1; ++py)
        {
            if (!pipe_point_in_capsule(px, py, x0, y0, x1, y1, dx, dy, len2, r2))
                continue;
            uint32_t idx = row_base + (uint32_t)py;
            if (pipe_update_pixel(idx, want_white, record_polish))
                epd_gray_mark(fd, idx);
        }
    }
    pipe_ingest_exit();
}

EPD_GRAY_HOT void epd_display_pipe_stroke_landscape(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                                    uint16_t radius, bool want_white,
                                                    int32_t clip_x0, int32_t clip_y0,
                                                    int32_t clip_x1, int32_t clip_y1)
{
    int32_t r = (int32_t)radius;
    int32_t bx0 = (x0 < x1 ? x0 : x1) - r;
    int32_t bx1 = (x0 > x1 ? x0 : x1) + r;
    int32_t by0 = (y0 < y1 ? y0 : y1) - r;
    int32_t by1 = (y0 > y1 ? y0 : y1) + r;
    if (clip_x0 < 0) clip_x0 = 0;
    if (clip_y0 < 0) clip_y0 = 0;
    if (clip_x1 >= PANEL_WIDTH) clip_x1 = PANEL_WIDTH - 1;
    if (clip_y1 >= PANEL_HEIGHT) clip_y1 = PANEL_HEIGHT - 1;
    if (bx0 < clip_x0) bx0 = clip_x0;
    if (bx1 > clip_x1) bx1 = clip_x1;
    if (by0 < clip_y0) by0 = clip_y0;
    if (by1 > clip_y1) by1 = clip_y1;
    if (bx0 > bx1 || by0 > by1) return;
    if (!pipe_ingest_enter(false)) return;
    if (pipe_curl_bp) pipe_curl_bp->glass_valid = false;

    pipe_tile_cache_t *tiles = pipe_tiles;
    if (tiles) memset(tiles->tag, PIPE_TILE_UNKNOWN, PIPE_TILE_COUNT);
    pipe_open_batch();
    uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
    pipe_build_trans_lut(cur_e, pipe_batch_birth_e, 0u);
    bool record_polish = pipe_needs_polish();
    epd_gray_dirty_t *fd = tiles ? &tiles->frame_dirty : &pipe_frame_dirty;
    int32_t dx = x1 - x0, dy = y1 - y0;
    int64_t len2 = (int64_t)dx * dx + (int64_t)dy * dy;
    int64_t r2 = (int64_t)r * r;

    for (int32_t py = by0; py <= by1; ++py)
    {
        uint32_t row_base = (uint32_t)py * PANEL_WIDTH;
        for (int32_t px = bx0; px <= bx1; ++px)
        {
            if (!pipe_point_in_capsule(px, py, x0, y0, x1, y1, dx, dy, len2, r2))
                continue;
            uint32_t idx = row_base + (uint32_t)px;
            if (pipe_update_pixel(idx, want_white, record_polish))
                epd_gray_mark(fd, idx);
        }
    }
    pipe_ingest_exit();
}

/* Pure 1D/2D flat book page-lift engine (direct-to-mixed[] via 1-bit panel-oriented
 * bitplanes: crisp page borders & self-erasing zero-DC shadows, ~5-9 ms/frame = 75-85 Hz!). */

static inline uint64_t pipe_curl_make_bayer_col_pat64(uint8_t val, uint32_t scr_x)
{
    uint32_t bx = scr_x & 7u;
    uint32_t b8 = 0u;
    for (uint32_t r = 0u; r < 8u; ++r)
        if (val >= pipe_bayer8[r][bx]) b8 |= (1u << r);
    return (uint64_t)b8 * 0x0101010101010101ull;
}

/* Hacker's Delight 5-stage 32x32 bit-matrix transpose:
 * Input a[ly] bit lx -> Output a[lx] bit ly (~1 us per 1024 pixels). */
static inline EPD_GRAY_HOT void pipe_transpose_32x32(uint32_t a[32])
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

static uint64_t pipe_curl_page_sig(const epd_display_curl_page_t *p)
{
    if (!p || !p->pixels || p->width <= 0 || p->height <= 0) return 0ull;
    uint64_t h = 14695981039346656037ull;
    int32_t nrows = p->height < 32 ? p->height : 32;
    int32_t step_y = p->height / nrows;
    int32_t w4 = p->width & ~3;
    for (int32_t i = 0; i < nrows; ++i)
    {
        int32_t y = i * step_y + (step_y >> 1);
        if (y >= p->height) y = p->height - 1;
        const uint8_t *row = p->pixels + (uint32_t)y * (uint32_t)p->stride;
        if (w4 >= 16)
        {
            uint32_t v0, v1, v2, v3;
            memcpy(&v0, row + ((w4 >> 3) & ~3), 4u);
            memcpy(&v1, row + (((w4 * 3) >> 3) & ~3), 4u);
            memcpy(&v2, row + (((w4 * 5) >> 3) & ~3), 4u);
            memcpy(&v3, row + (((w4 * 7) >> 3) & ~3), 4u);
            h = (h ^ ((uint64_t)v0 | ((uint64_t)v1 << 32))) * 1099511628211ull;
            h = (h ^ ((uint64_t)v2 | ((uint64_t)v3 << 32))) * 1099511628211ull;
        }
        else
        {
            for (int32_t x = 0; x < p->width; ++x)
                h = (h ^ row[x]) * 1099511628211ull;
        }
    }
    return h;
}

static bool pipe_curl_key_eq(const pipe_curl_pg_key_t *a, const pipe_curl_pg_key_t *b)
{
    return a->valid && b->valid &&
           a->pixels == b->pixels && a->sig == b->sig &&
           a->stride == b->stride && a->width == b->width && a->height == b->height &&
           a->off_x == b->off_x && a->off_y == b->off_y &&
           a->canvas_x == b->canvas_x && a->canvas_y == b->canvas_y &&
           a->canvas_w == b->canvas_w && a->canvas_h == b->canvas_h &&
           a->negative == b->negative;
}

/* Lazy 64-row strip sync of glass[] polarity mirror + mid-gray dirty mask:
 * ~2.5-3.5 ms per strip, eliminating the ~42 ms full-screen cold-start pause! */
static EPD_GRAY_HOT void pipe_curl_sync_glass_strip(pipe_curl_bp_t *bp, uint32_t strip,
                                                    uint16_t scr_y_start, uint16_t scr_y_end)
{
    uint32_t sx0 = strip << 6;
    uint32_t sx1 = sx0 + 64u;
    if (sx1 > PANEL_HEIGHT) sx1 = PANEL_HEIGHT;
    if (sx0 >= sx1) return;
    uint32_t w_first = (uint32_t)scr_y_start >> 6;
    uint32_t w_last = ((uint32_t)scr_y_end - 1u) >> 6;
    uint64_t wmasks[PIPE_CURL_ROW_WORDS];
    for (uint32_t w = w_first; w <= w_last; ++w)
    {
        uint64_t m = ~0ull;
        uint32_t wy0 = w << 6;
        uint32_t wy1 = wy0 + 64u;
        if (scr_y_start > wy0) m &= (~0ull << (scr_y_start - wy0));
        if (scr_y_end < wy1)   m &= ((1ull << (scr_y_end - wy0)) - 1ull);
        wmasks[w] = m;
    }
    uint32_t row0 = PANEL_HEIGHT - sx1;
    uint32_t row1 = PANEL_HEIGHT - sx0;
    for (uint32_t row = row0; row < row1; ++row)
    {
        uint32_t row_blk0 = row * PIPE_CURL_ROW_WORDS;
        for (uint32_t w = w_first; w <= w_last; ++w)
        {
            uint32_t blk = row_blk0 + w;
            uint32_t mg_b = 1u << (blk & 31u);
            if (bp->midgray.blocks[blk >> 5] & mg_b)
            {
                bp->midgray.blocks[blk >> 5] &= ~mg_b;
                if (bp->midgray_count > 0u) --bp->midgray_count;
            }
            const uint32_t *mp = (const uint32_t *)(mixed + (blk << 6));
            uint32_t and_a = mp[0] & mp[1] & mp[2] & mp[3] & mp[4] & mp[5] & mp[6] & mp[7] &
                             mp[8] & mp[9] & mp[10] & mp[11] & mp[12] & mp[13] & mp[14] & mp[15];
            uint32_t or_a  = mp[0] | mp[1] | mp[2] | mp[3] | mp[4] | mp[5] | mp[6] | mp[7] |
                             mp[8] | mp[9] | mp[10] | mp[11] | mp[12] | mp[13] | mp[14] | mp[15];
            if (and_a == 0xffffffffu)
            {
                bp->glass[row][w] = ~0ull;
                continue;
            }
            if (or_a == 0u)
            {
                bp->glass[row][w] = 0ull;
                continue;
            }
            uint64_t wm = wmasks[w];
            uint32_t lo = 0u, hi = 0u;
            bool has_mg = false;
            for (uint32_t g = 0u; g < 16u; ++g)
            {
                uint32_t m4 = mp[g];
                uint32_t nib;
                if (m4 == 0xffffffffu) nib = 0xfu;
                else if (m4 == 0x00000000u) nib = 0u;
                else if (((m4 ^ (m4 >> 4)) & 0x0f0f0f0fu) == 0u)
                {
                    /* Settled GL16/GC16 bytes (hi == lo): SWAR polarity + midgray check. */
                    nib = ((m4 & 0x80808080u) * 0x00204081u) >> 28;
                    if (!has_mg)
                    {
                        uint32_t diff1 = (m4 ^ (m4 >> 1)) & 0x7f7f7f7fu;
                        if (diff1)
                        {
                            uint32_t nm = (uint32_t)((wm >> (g * 4u)) & 0xfu);
                            if (nm == 0xfu ||
                                ((nm & 1u) && (diff1 & 0x0000007fu)) ||
                                ((nm & 2u) && (diff1 & 0x00007f00u)) ||
                                ((nm & 4u) && (diff1 & 0x007f0000u)) ||
                                ((nm & 8u) && (diff1 & 0x7f000000u)))
                                has_mg = true;
                        }
                    }
                }
                else
                {
                    uint8_t s0 = pipe_cur_state[m4 & 0xffu];
                    uint8_t s1 = pipe_cur_state[(m4 >> 8) & 0xffu];
                    uint8_t s2 = pipe_cur_state[(m4 >> 16) & 0xffu];
                    uint8_t s3 = pipe_cur_state[m4 >> 24];
                    nib = (uint32_t)((s0 & 1u) | ((s1 & 1u) << 1) |
                                     ((s2 & 1u) << 2) | ((s3 & 1u) << 3));
                    if (!has_mg && ((wm >> (g * 4u)) & 0xfu))
                    {
                        uint32_t nm = (uint32_t)((wm >> (g * 4u)) & 0xfu);
                        if (((nm & 1u) && (s0 & 2u)) || ((nm & 2u) && (s1 & 2u)) ||
                            ((nm & 4u) && (s2 & 2u)) || ((nm & 8u) && (s3 & 2u)))
                            has_mg = true;
                    }
                }
                if (g < 8u) lo |= nib << (g * 4u);
                else        hi |= nib << ((g - 8u) * 4u);
            }
            bp->glass[row][w] = (uint64_t)lo | ((uint64_t)hi << 32);
            if (has_mg)
            {
                bp->midgray.blocks[blk >> 5] |= mg_b;
                ++bp->midgray_count;
                bp->mg_clean_valid = false;
            }
        }
    }
    bp->glass_mask |= (uint16_t)(1u << strip);
}

/* Lazy 64-column strip pack of L8 page into 1-bit panel-oriented layout:
 * Destination 64 rows x 152 B = 9.7 KB stays 100% L1 D-cache resident (0 write
 * amplification) while reading 64-byte aligned L8 spans (~2.5-3 ms per strip!). */
static EPD_GRAY_HOT void pipe_curl_pack_page_strip(
    uint64_t dst[PANEL_HEIGHT][PIPE_CURL_ROW_WORDS], uint32_t strip,
    const epd_display_curl_page_t *pg,
    uint16_t canvas_x, uint16_t canvas_y, int32_t W, int32_t H, bool neg)
{
    int32_t sx0 = (int32_t)(strip << 6);
    int32_t sx1 = sx0 + 64;
    if (sx1 > PANEL_HEIGHT) sx1 = PANEL_HEIGHT;
    int32_t x_start = sx0 - (int32_t)canvas_x;
    int32_t x_end = sx1 - (int32_t)canvas_x;
    if (x_start < 0) x_start = 0;
    if (x_end > W) x_end = W;
    if (x_start >= x_end) return;

    uint32_t w_first = (uint32_t)canvas_y >> 6;
    uint32_t w_last = ((uint32_t)canvas_y + (uint32_t)H - 1u) >> 6;
    uint32_t paper32 = neg ? 0u : 0xffffffffu;
    uint64_t paper64 = neg ? 0ull : ~0ull;
    if (!pg || !pg->pixels || pg->width <= 0 || pg->height <= 0)
    {
        for (int32_t x = x_start; x < x_end; ++x)
        {
            uint32_t row = PANEL_HEIGHT - 1u - ((uint32_t)canvas_x + (uint32_t)x);
            for (uint32_t w = w_first; w <= w_last; ++w)
                dst[row][w] = paper64;
        }
        return;
    }

    uint32_t rlo[32], rhi[32], rlo2[32], rhi2[32];
    const uint32_t pstr = (uint32_t)pg->stride;
    const bool full_x64 = (x_end - x_start == 64) &&
                          x_start >= pg->off_x && x_end <= pg->off_x + pg->width;
    for (uint32_t w = w_first; w <= w_last; ++w)
    {
        int32_t y_lo = (int32_t)(w << 6) - (int32_t)canvas_y;
        int32_t y_hi = y_lo + 63;
        bool y_full = (y_lo >= 0 && y_hi < H &&
                       y_lo >= pg->off_y && y_hi < pg->off_y + pg->height);
        if (y_full && full_x64)
        {
            /* Single contiguous 64-byte PSRAM burst per scanline for both 32-col halves! */
            const uint8_t *base = pg->pixels + (uint32_t)(y_lo - pg->off_y) * pstr +
                                  (uint32_t)(x_start - pg->off_x);
            for (uint32_t half = 0u; half < 2u; ++half)
            {
                uint32_t *rows0 = half ? rhi : rlo;
                uint32_t *rows1 = half ? rhi2 : rlo2;
                const uint8_t *srow = base + (half ? 32u : 0u) * pstr;
                uint32_t and0 = 0xffffffffu, or0 = 0u;
                uint32_t and1 = 0xffffffffu, or1 = 0u;
                for (uint32_t ly = 0u; ly < 32u; ++ly, srow += pstr)
                {
                    uint32_t v0, v1, v2, v3, v4, v5, v6, v7;
                    memcpy(&v0, srow + 0u, 4u);  memcpy(&v1, srow + 4u, 4u);
                    memcpy(&v2, srow + 8u, 4u);  memcpy(&v3, srow + 12u, 4u);
                    memcpy(&v4, srow + 16u, 4u); memcpy(&v5, srow + 20u, 4u);
                    memcpy(&v6, srow + 24u, 4u); memcpy(&v7, srow + 28u, 4u);
                    uint32_t a8 = v0 & v1 & v2 & v3 & v4 & v5 & v6 & v7;
                    uint32_t o8 = v0 | v1 | v2 | v3 | v4 | v5 | v6 | v7;
                    uint32_t m0;
                    if ((a8 & 0x80808080u) == 0x80808080u) m0 = 0xffffffffu;
                    else if ((o8 & 0x80808080u) == 0u)     m0 = 0u;
                    else
                    {
                        m0 = ((((v0 & 0x80808080u) * 0x00204081u) >> 28))
                           | ((((v1 & 0x80808080u) * 0x00204081u) >> 28) << 4)
                           | ((((v2 & 0x80808080u) * 0x00204081u) >> 28) << 8)
                           | ((((v3 & 0x80808080u) * 0x00204081u) >> 28) << 12)
                           | ((((v4 & 0x80808080u) * 0x00204081u) >> 28) << 16)
                           | ((((v5 & 0x80808080u) * 0x00204081u) >> 28) << 20)
                           | ((((v6 & 0x80808080u) * 0x00204081u) >> 28) << 24)
                           | ((((v7 & 0x80808080u) * 0x00204081u) >> 28) << 28);
                    }
                    rows0[ly] = m0; and0 &= m0; or0 |= m0;

                    memcpy(&v0, srow + 32u, 4u); memcpy(&v1, srow + 36u, 4u);
                    memcpy(&v2, srow + 40u, 4u); memcpy(&v3, srow + 44u, 4u);
                    memcpy(&v4, srow + 48u, 4u); memcpy(&v5, srow + 52u, 4u);
                    memcpy(&v6, srow + 56u, 4u); memcpy(&v7, srow + 60u, 4u);
                    a8 = v0 & v1 & v2 & v3 & v4 & v5 & v6 & v7;
                    o8 = v0 | v1 | v2 | v3 | v4 | v5 | v6 | v7;
                    uint32_t m1;
                    if ((a8 & 0x80808080u) == 0x80808080u) m1 = 0xffffffffu;
                    else if ((o8 & 0x80808080u) == 0u)     m1 = 0u;
                    else
                    {
                        m1 = ((((v0 & 0x80808080u) * 0x00204081u) >> 28))
                           | ((((v1 & 0x80808080u) * 0x00204081u) >> 28) << 4)
                           | ((((v2 & 0x80808080u) * 0x00204081u) >> 28) << 8)
                           | ((((v3 & 0x80808080u) * 0x00204081u) >> 28) << 12)
                           | ((((v4 & 0x80808080u) * 0x00204081u) >> 28) << 16)
                           | ((((v5 & 0x80808080u) * 0x00204081u) >> 28) << 20)
                           | ((((v6 & 0x80808080u) * 0x00204081u) >> 28) << 24)
                           | ((((v7 & 0x80808080u) * 0x00204081u) >> 28) << 28);
                    }
                    rows1[ly] = m1; and1 &= m1; or1 |= m1;
                }
                if (and0 != 0xffffffffu && or0 != 0u) pipe_transpose_32x32(rows0);
                if (and1 != 0xffffffffu && or1 != 0u) pipe_transpose_32x32(rows1);
            }
            for (uint32_t lx = 0u; lx < 32u; ++lx)
            {
                dst[PANEL_HEIGHT - 1u - ((uint32_t)canvas_x + (uint32_t)x_start + lx)][w] =
                    (uint64_t)rlo[lx] | ((uint64_t)rhi[lx] << 32);
                dst[PANEL_HEIGHT - 1u - ((uint32_t)canvas_x + (uint32_t)x_start + 32u + lx)][w] =
                    (uint64_t)rlo2[lx] | ((uint64_t)rhi2[lx] << 32);
            }
            continue;
        }
        for (int32_t bx = x_start; bx < x_end; bx += 32)
        {
            uint32_t tw = (uint32_t)(x_end - bx);
            if (tw > 32u) tw = 32u;
            if (bx + (int32_t)tw <= pg->off_x || bx >= pg->off_x + pg->width ||
                y_hi < pg->off_y || y_lo >= pg->off_y + pg->height)
            {
                for (uint32_t lx = 0u; lx < tw; ++lx)
                    dst[PANEL_HEIGHT - 1u - ((uint32_t)canvas_x + (uint32_t)bx + lx)][w] = paper64;
                continue;
            }
            if (y_full && tw == 32u && bx >= pg->off_x && bx + 32 <= pg->off_x + pg->width)
            {
                const uint8_t *base = pg->pixels + (uint32_t)(y_lo - pg->off_y) * pstr +
                                      (uint32_t)(bx - pg->off_x);
                for (uint32_t half = 0u; half < 2u; ++half)
                {
                    uint32_t *rows = half ? rhi : rlo;
                    const uint8_t *srow = base + (half ? 32u : 0u) * pstr;
                    uint32_t and_m = 0xffffffffu, or_m = 0u;
                    for (uint32_t ly = 0u; ly < 32u; ++ly, srow += pstr)
                    {
                        uint32_t v0, v1, v2, v3, v4, v5, v6, v7;
                        memcpy(&v0, srow + 0u, 4u);  memcpy(&v1, srow + 4u, 4u);
                        memcpy(&v2, srow + 8u, 4u);  memcpy(&v3, srow + 12u, 4u);
                        memcpy(&v4, srow + 16u, 4u); memcpy(&v5, srow + 20u, 4u);
                        memcpy(&v6, srow + 24u, 4u); memcpy(&v7, srow + 28u, 4u);
                        uint32_t a8 = v0 & v1 & v2 & v3 & v4 & v5 & v6 & v7;
                        uint32_t o8 = v0 | v1 | v2 | v3 | v4 | v5 | v6 | v7;
                        uint32_t m;
                        if ((a8 & 0x80808080u) == 0x80808080u) m = 0xffffffffu;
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
                        rows[ly] = m;
                        and_m &= m;
                        or_m |= m;
                    }
                    if (and_m != 0xffffffffu && or_m != 0u)
                        pipe_transpose_32x32(rows);
                }
                for (uint32_t lx = 0u; lx < 32u; ++lx)
                    dst[PANEL_HEIGHT - 1u - ((uint32_t)canvas_x + (uint32_t)bx + lx)][w] =
                        (uint64_t)rlo[lx] | ((uint64_t)rhi[lx] << 32);
                continue;
            }
            int32_t lx0 = pg->off_x > bx ? (pg->off_x - bx) : 0;
            int32_t lx1 = (pg->off_x + pg->width) < (bx + (int32_t)tw)
                        ? (pg->off_x + pg->width - bx) : (int32_t)tw;
            uint32_t margin_mask = 0u;
            if (lx0 > 0) margin_mask |= (1u << lx0) - 1u;
            if (lx1 < (int32_t)tw)
            {
                uint32_t full_tw = (tw == 32u) ? 0xffffffffu : ((1u << tw) - 1u);
                margin_mask |= full_tw & ~((lx1 >= 32) ? 0xffffffffu : ((1u << lx1) - 1u));
            }
            uint32_t margin_bits = paper32 & margin_mask;
            uint32_t and_lo = 0xffffffffu, or_lo = 0u;
            uint32_t and_hi = 0xffffffffu, or_hi = 0u;
            for (uint32_t ly = 0u; ly < 64u; ++ly)
            {
                int32_t cy = y_lo + (int32_t)ly;
                uint32_t m = paper32;
                if (cy >= 0 && cy < H && cy >= pg->off_y && cy < pg->off_y + pg->height)
                {
                    const uint8_t *srow = pg->pixels + (size_t)(cy - pg->off_y) * pstr +
                                          (size_t)(bx + lx0 - pg->off_x);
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
                if (ly < 32u) { rlo[ly] = m; and_lo &= m; or_lo |= m; }
                else { rhi[ly - 32u] = m; and_hi &= m; or_hi |= m; }
            }
            if (and_lo != 0xffffffffu && or_lo != 0u) pipe_transpose_32x32(rlo);
            if (and_hi != 0xffffffffu && or_hi != 0u) pipe_transpose_32x32(rhi);
            for (uint32_t lx = 0u; lx < tw; ++lx)
                dst[PANEL_HEIGHT - 1u - ((uint32_t)canvas_x + (uint32_t)bx + lx)][w] =
                    (uint64_t)rlo[lx] | ((uint64_t)rhi[lx] << 32);
        }
    }
}

/* Commit 64 consecutive vertical pixels to mixed[] via glass[] logical mirror:
 * - Zero mixed[] reads/writes/dcache-cleans when diff == 0 & shad64 == 0
 * - Instant Coulomb-balanced zero-DC reversals via pipe_to_b[] / pipe_to_w[]
 * - Soft self-erasing zero-DC moving shadows (Band 1: 3B+3W) ONLY on idle white paper! */
static inline EPD_GRAY_HOT void pipe_curl_commit_word64(
    pipe_curl_bp_t *bp, uint32_t panel_row, uint32_t w_idx,
    uint64_t out64, uint64_t shad64, uint64_t wmask,
    uint8_t b_new, uint8_t s_new, uint8_t w_new,
    bool record_polish, epd_gray_dirty_t *fd)
{
    uint64_t old64 = bp->glass[panel_row][w_idx];
    if (wmask != ~0ull)
    {
        out64 = (old64 & ~wmask) | (out64 & wmask);
        shad64 &= wmask;
    }
    shad64 &= out64;
    uint64_t diff = out64 ^ old64;
    uint32_t blk = panel_row * PIPE_CURL_ROW_WORDS + w_idx;
    uint32_t mg_w = bp->midgray.blocks[blk >> 5];
    uint32_t mg_b = 1u << (blk & 31u);
    if (!diff && !shad64 && !(mg_w & mg_b))
        return;

    bp->glass[panel_row][w_idx] = out64;
    uint32_t base_idx = blk << 6;
    uint8_t *dst = mixed + base_idx;
    bool any = false;

    if (mg_w & mg_b)
    {
        if (!shad64)
        {
            for (uint32_t g = 0u; g < 16u; ++g)
            {
                uint32_t wm4 = (uint32_t)((wmask >> (g * 4u)) & 0xfu);
                if (!wm4) continue;
                uint32_t m4;
                memcpy(&m4, dst + g * 4u, 4u);
                uint32_t nib = (uint32_t)((out64 >> (g * 4u)) & 0xfu);
                if ((m4 == 0xffffffffu && nib == 0xfu) || (m4 == 0x00000000u && nib == 0u))
                    continue;
                uint32_t i0 = g * 4u;
                for (uint32_t k = 0u; k < 4u; ++k)
                {
                    if (!((wm4 >> k) & 1u)) continue;
                    any |= pipe_apply_pixel_target(base_idx + i0 + k, ((nib >> k) & 1u) != 0u, record_polish);
                }
            }
        }
        else
        {
            for (uint32_t i = 0u; i < 64u; ++i)
            {
                if (!((wmask >> i) & 1ull)) continue;
                bool want = ((out64 >> i) & 1ull) != 0u;
                any |= pipe_apply_pixel_target(base_idx + i, want, record_polish);
                if (want && ((shad64 >> i) & 1ull) && pipe_is_idle_w[dst[i]])
                {
                    dst[i] = s_new;
                    any = true;
                }
            }
        }
        bp->midgray.blocks[blk >> 5] = mg_w & ~mg_b;
        if (bp->midgray_count > 0u) --bp->midgray_count;
        if (any) fd->blocks[blk >> 5] |= mg_b;
        return;
    }

    if (diff == ~0ull && !shad64 && (out64 == ~0ull || out64 == 0ull))
    {
        bool want = (out64 != 0ull);
        uint32_t opp4 = want ? 0x00000000u : 0xffffffffu;
        const uint32_t *mp = (const uint32_t *)dst;
        bool all_opp = true;
        for (uint32_t g = 0u; g < 16u; ++g)
            if (mp[g] != opp4) { all_opp = false; break; }
        if (all_opp)
        {
            memset(dst, want ? w_new : b_new, 64u);
            if (want && record_polish) fast_polish_pending = true;
            fd->blocks[blk >> 5] |= mg_b;
            return;
        }
    }

    uint32_t dlo = (uint32_t)diff;
    uint32_t dhi = (uint32_t)(diff >> 32);
    uint32_t olo = (uint32_t)out64;
    uint32_t ohi = (uint32_t)(out64 >> 32);
    while (dlo)
    {
        uint32_t b = (uint32_t)__builtin_ctz(dlo);
        any |= pipe_apply_pixel_target(base_idx + b, ((olo >> b) & 1u) != 0u, record_polish);
        dlo &= dlo - 1u;
    }
    while (dhi)
    {
        uint32_t b = (uint32_t)__builtin_ctz(dhi);
        any |= pipe_apply_pixel_target(base_idx + 32u + b, ((ohi >> b) & 1u) != 0u, record_polish);
        dhi &= dhi - 1u;
    }

    if (shad64)
    {
        uint32_t slo = (uint32_t)shad64;
        uint32_t shi = (uint32_t)(shad64 >> 32);
        while (slo)
        {
            uint32_t b = (uint32_t)__builtin_ctz(slo);
            if (pipe_is_idle_w[dst[b]])
            {
                dst[b] = s_new;
                any = true;
                pipe_has_shadow = true;
            }
            slo &= slo - 1u;
        }
        while (shi)
        {
            uint32_t b = (uint32_t)__builtin_ctz(shi);
            if (pipe_is_idle_w[dst[32u + b]])
            {
                dst[32u + b] = s_new;
                any = true;
                pipe_has_shadow = true;
            }
            shi &= shi - 1u;
        }
        if (pipe_has_shadow)
        {
            uint32_t s_end = pipe_batch_birth_sf + (uint32_t)pipe_shadow_b + (uint32_t)pipe_shadow_w;
            if (s_end < pipe_min_end_sf) pipe_min_end_sf = s_end;
        }
    }

    if (any) fd->blocks[blk >> 5] |= mg_b;
}

static inline bool pipe_flip_sample_l8_bit(const epd_display_curl_page_t *p,
                                           int32_t x, int32_t y, bool neg)
{
    if (p && p->pixels)
    {
        int32_t lx = x - p->off_x;
        int32_t ly = y - p->off_y;
        if ((uint32_t)lx < (uint32_t)p->width && (uint32_t)ly < (uint32_t)p->height)
            return (p->pixels[(uint32_t)ly * (uint32_t)p->stride + (uint32_t)lx] & 0x80u) != 0u;
    }
    return !neg;
}

static inline int32_t pipe_lift_proj_max(const epd_display_curl_geom_t *g)
{
    return (g->width - 1) * g->nx_fp + (g->ny_fp > 0 ? (g->height - 1) * g->ny_fp : 0);
}

/* Intersect [y0, y1] with { y in Z : lo <= a0 + y * da <= hi }. */
static inline bool pipe_clip_linear_y(int32_t a0, int32_t da, int32_t lo, int32_t hi,
                                      int32_t *y0, int32_t *y1)
{
    if (da == 0)
        return (a0 >= lo && a0 <= hi);
    int32_t r0, r1;
    if (da > 0)
    {
        int32_t num0 = lo - a0;
        r0 = (num0 >= 0) ? ((num0 + da - 1) / da) : (num0 / da);
        int32_t num1 = hi - a0;
        r1 = (num1 >= 0) ? (num1 / da) : ((num1 - da + 1) / da);
    }
    else
    {
        int32_t p = -da;
        int32_t num0 = a0 - hi;
        r0 = (num0 >= 0) ? ((num0 + p - 1) / p) : (num0 / p);
        int32_t num1 = a0 - lo;
        r1 = (num1 >= 0) ? (num1 / p) : ((num1 - p + 1) / p);
    }
    if (r0 > *y0) *y0 = r0;
    if (r1 < *y1) *y1 = r1;
    return *y0 <= *y1;
}

#if defined(__GNUC__) || defined(__clang__)
#define EPD_LIFT_NOINLINE __attribute__((noinline))
#else
#define EPD_LIFT_NOINLINE
#endif

/* Exact Liang-Barsky 1D vertical interval solver for column x:
 * Computes pure bot_page, non-flat active, and deep clean paper-back y-intervals
 * in ~20 cycles so ~85% of columns/words skip in zero cycles without touching PSRAM! */
static EPD_GRAY_HOT EPD_LIFT_NOINLINE void pipe_lift_solve_col(
    const epd_display_curl_geom_t *g, int32_t x,
    int32_t dqx_dy, int32_t dqy_dy,
    bool flat_top_all, pipe_lift_col_t *c)
{
    c->bot_y0 = 1; c->bot_y1 = 0;
    c->act_y0 = 1; c->act_y1 = 0;
    c->in_y0  = 1; c->in_y1  = 0;
    c->has_top = 0u;
    c->has_bot = 0u;
    c->horiz_in = 0u;
    if (flat_top_all)
    {
        c->zone = 1u;
        c->has_top = 1u;
        return;
    }

    const int32_t W = g->width;
    const int32_t H = g->height;
    const int32_t nx = g->nx_fp;
    const int32_t ny = g->ny_fp;
    const int32_t d0 = g->d0_fp;
    const int32_t sh_b = g->shadow_back < 64 ? g->shadow_back : 64;
    const int32_t sh_f = g->shadow_flap < 32 ? g->shadow_flap : 32;
    const int32_t sh_b_fp = sh_b << 14;

    const int32_t s0 = x * nx - d0;
    const int32_t s_end = s0 + (H - 1) * ny;
    const int32_t s_min = s0 < s_end ? s0 : s_end;
    const int32_t s_max = s0 > s_end ? s0 : s_end;

    /* 1. Pure flat bot_page interval: s(y) >= sh_b_fp */
    int32_t by0 = 0, by1 = H - 1;
    if (ny == 0)
    {
        if (s0 < sh_b_fp) { by0 = 1; by1 = 0; }
    }
    else if (ny > 0)
    {
        int32_t num = sh_b_fp - s0;
        int32_t r0 = (num >= 0) ? ((num + ny - 1) / ny) : (num / ny);
        if (r0 > by0) by0 = r0;
    }
    else
    {
        int32_t p = -ny;
        int32_t num = s0 - sh_b_fp;
        int32_t r1 = (num >= 0) ? (num / p) : ((num - p + 1) / p);
        if (r1 < by1) by1 = r1;
    }
    if (by0 <= by1)
    {
        c->bot_y0 = (int16_t)by0;
        c->bot_y1 = (int16_t)by1;
        if (by0 == 0 && by1 == H - 1)
        {
            c->zone = 2u;
            c->has_bot = 1u;
            return;
        }
    }

    /* 2. Crease shadow interval: 0 <= s(y) <= sh_b_fp - 1 */
    int32_t cs0 = 0, cs1 = H - 1;
    bool has_cs = (sh_b_fp > 0) && pipe_clip_linear_y(s0, ny, 0, sh_b_fp - 1, &cs0, &cs1);

    /* 3. Lifted paper sheet + outer drop shadow: s(y) <= -1 & qx,qy within expanded bounds */
    int32_t fl0 = 0, fl1 = H - 1;
    bool has_fl = false;
    bool full_horiz_sheet = false;
    if (s_min < 0)
    {
        bool ok = true;
        if (ny > 0)
        {
            int32_t num = -1 - s0;
            int32_t r1 = (num >= 0) ? (num / ny) : ((num - ny + 1) / ny);
            if (r1 < fl1) fl1 = r1;
            ok = (fl0 <= fl1);
        }
        else if (ny < 0)
        {
            int32_t p = -ny;
            int32_t num = s0 + 1;
            int32_t r0 = (num >= 0) ? ((num + p - 1) / p) : (num / p);
            if (r0 > fl0) fl0 = r0;
            ok = (fl0 <= fl1);
        }
        if (ok)
        {
            int32_t qx0 = (x << 14) - (int32_t)(((int64_t)2 * s0 * nx) >> 14);
            int32_t qy0 = -(int32_t)(((int64_t)2 * s0 * ny) >> 14);
            const int32_t lo_qx = (-sh_f) << 14;
            const int32_t hi_qx = ((W + sh_f) << 14) - 1;
            const int32_t lo_qy = (-sh_f) << 14;
            const int32_t hi_qy = ((H + sh_f) << 14) - 1;
            if (pipe_clip_linear_y(qx0, dqx_dy, lo_qx, hi_qx, &fl0, &fl1) &&
                pipe_clip_linear_y(qy0, dqy_dy, lo_qy, hi_qy, &fl0, &fl1))
            {
                has_fl = true;
                if (ny == 0)
                {
                    int32_t qx = qx0 >> 14;
                    if ((uint32_t)qx < (uint32_t)W)
                    {
                        full_horiz_sheet = true;
                        if (s0 <= -(16 << 14) && qx < W - 2)
                        {
                            c->horiz_in = 1u;
                            c->in_y0 = 2;
                            c->in_y1 = (int16_t)(H - 3);
                        }
                    }
                }
                else
                {
                    /* Pad diagonal active range by +/-1 px for fixed-point rounding slack */
                    if (fl0 > 0) --fl0;
                    if (fl1 < H - 1) ++fl1;

                    /* Solve deep clean interior paper-back interval (shrunk +/-1 px for exactness) */
                    int32_t iy0 = fl0, iy1 = fl1;
                    bool iok = true;
                    const int32_t in_s_hi = -(16 << 14);
                    if (ny > 0)
                    {
                        int32_t num = in_s_hi - s0;
                        int32_t r1 = (num >= 0) ? (num / ny) : ((num - ny + 1) / ny);
                        if (r1 < iy1) iy1 = r1;
                        iok = (iy0 <= iy1);
                    }
                    else
                    {
                        int32_t p = -ny;
                        int32_t num = s0 - in_s_hi;
                        int32_t r0 = (num >= 0) ? ((num + p - 1) / p) : (num / p);
                        if (r0 > iy0) iy0 = r0;
                        iok = (iy0 <= iy1);
                    }
                    if (iok &&
                        pipe_clip_linear_y(qx0, dqx_dy, 0, ((W - 2) << 14) - 1, &iy0, &iy1) &&
                        pipe_clip_linear_y(qy0, dqy_dy, 2 << 14, ((H - 2) << 14) - 1, &iy0, &iy1))
                    {
                        ++iy0;
                        --iy1;
                        if (iy0 <= iy1)
                        {
                            c->in_y0 = (int16_t)iy0;
                            c->in_y1 = (int16_t)iy1;
                        }
                    }
                }
            }
        }
    }

    if (has_cs && has_fl)
    {
        c->act_y0 = (int16_t)(cs0 < fl0 ? cs0 : fl0);
        c->act_y1 = (int16_t)(cs1 > fl1 ? cs1 : fl1);
    }
    else if (has_cs)
    {
        c->act_y0 = (int16_t)cs0;
        c->act_y1 = (int16_t)cs1;
    }
    else if (has_fl)
    {
        c->act_y0 = (int16_t)fl0;
        c->act_y1 = (int16_t)fl1;
    }

    if (c->act_y0 > c->act_y1 && c->bot_y0 > c->bot_y1)
    {
        c->zone = 1u;
        c->has_top = 1u;
        return;
    }

    c->zone = 3u;
    c->has_bot = (s_max >= 0) ? 1u : 0u;
    c->has_top = (s_min < 0 && !full_horiz_sheet) ? 1u : 0u;
}

/* Classify 64-px vertical word [ya, yb] in column c:
 *   1 = 100% pure flat top_page
 *   2 = 100% pure flat bot_page
 *   3 = 100% deep interior clean paper back (paper_pat)
 *   0 = boundary word (requires rendering) */
static inline uint8_t pipe_lift_word_kind(const pipe_lift_col_t *c, int32_t ya, int32_t yb)
{
    if (c->zone == 1u) return 1u;
    if (c->zone == 2u) return 2u;
    if (ya >= c->bot_y0 && yb <= c->bot_y1) return 2u;
    if (ya >= c->in_y0 && yb <= c->in_y1) return 3u;
    if ((yb < c->act_y0 || ya > c->act_y1) &&
        (yb < c->bot_y0 || ya > c->bot_y1))
        return 1u;
    return 0u;
}

typedef struct {
    int32_t ny, dqx_dy, dqy_dy;
    int32_t W, H, sh_back, sh_flap;
    int32_t in_qx_hi, in_qy_lo, in_qy_hi;
    uint8_t edge_outer, edge_crease;
    bool neg, top_packed;
    int32_t x;
    const epd_display_curl_page_t *top_page;
    const uint8_t *crease_grad;
    const uint8_t *shad_l8;
    const uint8_t *flap_sh_l8;
    const uint8_t *bcol;
} pipe_lift_half_ctx_t;

static inline uint32_t pipe_lift_sample_top_half32(const epd_display_curl_page_t *p,
                                                   int32_t x, int32_t y0,
                                                   uint32_t k0, uint32_t k1, bool neg)
{
    uint32_t out = 0u;
    if (p && p->pixels)
    {
        int32_t lx = x - p->off_x;
        if ((uint32_t)lx < (uint32_t)p->width)
        {
            const uint8_t *col = p->pixels + (uint32_t)lx;
            const uint32_t stride = (uint32_t)p->stride;
            const int32_t off_y = p->off_y;
            const uint32_t ph = (uint32_t)p->height;
            uint32_t bit_m = 1u << k0;
            int32_t y = y0;
            for (uint32_t k = k0; k <= k1; ++k, bit_m <<= 1, ++y)
            {
                int32_t ly = y - off_y;
                bool w = ((uint32_t)ly < ph) ? ((col[(uint32_t)ly * stride] & 0x80u) != 0u) : !neg;
                if (w) out |= bit_m;
            }
            return out;
        }
    }
    if (!neg)
    {
        uint32_t n = k1 - k0 + 1u;
        out = (n == 32u ? 0xffffffffu : ((1u << n) - 1u)) << k0;
    }
    return out;
}

/* Compact, register-clean, L1 I-cache resident 32-pixel half-word kernel:
 * - Fast Sub-case A (all s >= 0): persistent dithered cast shadow + bot_page
 * - Fast Sub-case B (strictly inside sheet): persistent dithered paper-back roll shading
 * - Sub-case C (outer edge / drop shadow): exact 2D reflection only on ~1-2 half-words/col.
 * Every moving visual is a persistent screen-locked 1-bit Bayer pattern (no self-erasing
 * SHADOW band), so folds, edges and shadows never fade in/out while the finger rests. */
static EPD_GRAY_HOT EPD_LIFT_NOINLINE uint32_t pipe_lift_render_half32(
    const pipe_lift_half_ctx_t *ctx,
    uint32_t k0, uint32_t k1, int32_t y0, uint32_t top32, uint32_t bot32,
    int32_t s_fp, int32_t qx_fp, int32_t qy_fp)
{
    const int32_t ny = ctx->ny;
    const int32_t n = (int32_t)(k1 - k0);
    const int32_t s_end = s_fp + n * ny;
    const uint8_t *bcol = ctx->bcol;

    /* Fast Sub-case A: entire half-word is on uncovered next-page side (s >= 0) */
    if (s_fp >= 0 && s_end >= 0)
    {
        if (!bot32) return 0u;
        const int32_t sh_back = ctx->sh_back;
        const uint8_t *shad_l8 = ctx->shad_l8;
        uint32_t out32 = 0u;
        uint32_t bit_m = 1u << k0;
        for (uint32_t k = k0; k <= k1; ++k, bit_m <<= 1, s_fp += ny)
        {
            if (bot32 & bit_m)
            {
                int32_t d = s_fp >> 14;
                if (d >= sh_back || shad_l8[d] >= bcol[k & 7u])
                    out32 |= bit_m;
            }
        }
        return out32;
    }

    const int32_t dqx_dy = ctx->dqx_dy;
    const int32_t dqy_dy = ctx->dqy_dy;

    /* Fast Sub-case B: entire half-word is strictly inside lifted sheet (roll shading only) */
    if (s_fp < 0 && s_end < 0)
    {
        int32_t qx_end = qx_fp + n * dqx_dy;
        int32_t qy_end = qy_fp + n * dqy_dy;
        if (qx_fp >= 0 && qx_end >= 0 &&
            qx_fp < ctx->in_qx_hi && qx_end < ctx->in_qx_hi &&
            qy_fp >= ctx->in_qy_lo && qy_end >= ctx->in_qy_lo &&
            qy_fp < ctx->in_qy_hi && qy_end < ctx->in_qy_hi)
        {
            const uint8_t edge_crease = ctx->edge_crease;
            const uint8_t *crease_grad = ctx->crease_grad;
            uint32_t out32 = 0u;
            uint32_t bit_m = 1u << k0;
            for (uint32_t k = k0; k <= k1; ++k, bit_m <<= 1, s_fp += ny)
            {
                int32_t s_neg = (-s_fp) >> 14;
                uint8_t v = (s_neg <= 1) ? edge_crease : crease_grad[s_neg < 16 ? s_neg : 16];
                if (v >= bcol[k & 7u]) out32 |= bit_m;
            }
            return out32;
        }
    }

    /* Sub-case C: crosses outer paper edge, drop shadow, or exact s == 0 crease line */
    const int32_t W = ctx->W;
    const int32_t H = ctx->H;
    const int32_t sh_back = ctx->sh_back;
    const int32_t sh_flap = ctx->sh_flap;
    const uint8_t edge_outer = ctx->edge_outer;
    const uint8_t edge_crease = ctx->edge_crease;
    const uint8_t *crease_grad = ctx->crease_grad;
    const uint8_t *shad_l8 = ctx->shad_l8;
    const uint8_t *flap_sh_l8 = ctx->flap_sh_l8;

    uint32_t out32 = 0u;
    uint32_t bit_m = 1u << k0;
    for (uint32_t k = k0; k <= k1; ++k, bit_m <<= 1, s_fp += ny, qx_fp += dqx_dy, qy_fp += dqy_dy)
    {
        uint8_t bth = bcol[k & 7u];
        bool want;
        if (s_fp < 0)
        {
            int32_t qx = qx_fp >> 14;
            int32_t qy = qy_fp >> 14;
            if ((uint32_t)qx < (uint32_t)W && (uint32_t)qy < (uint32_t)H)
            {
                int32_t s_neg = (-s_fp) >> 14;
                uint8_t v;
                if (qx >= W - 2 || qy <= 1 || qy >= H - 2) v = edge_outer;
                else if (s_neg <= 1)                       v = edge_crease;
                else                                       v = crease_grad[s_neg < 16 ? s_neg : 16];
                want = v >= bth;
            }
            else
            {
                want = ctx->top_packed
                     ? ((top32 & bit_m) != 0u)
                     : pipe_flip_sample_l8_bit(ctx->top_page, ctx->x, y0 + (int32_t)(k - k0), ctx->neg);
                if (want)
                {
                    int32_t ox = (qx >= W) ? (qx - (W - 1)) : (qx < 0 ? -qx : 0);
                    int32_t oy = (qy >= H) ? (qy - (H - 1)) : (qy < 0 ? -qy : 0);
                    int32_t od = ox > oy ? ox : oy;
                    if (od > 0 && od <= sh_flap && flap_sh_l8[od - 1] < bth)
                        want = false;
                }
            }
        }
        else
        {
            want = (bot32 & bit_m) != 0u;
            int32_t d = s_fp >> 14;
            if (want && d < sh_back && shad_l8[d] < bth)
                want = false;
        }
        if (want) out32 |= bit_m;
    }
    return out32;
}

/* Conservative active x-interval on one horizontal scanline y (for Landscape path). */
static inline void pipe_lift_row_span(const epd_display_curl_geom_t *g, int32_t y,
                                      int32_t *out_x0, int32_t *out_x1)
{
    if (((pipe_lift_proj_max(g) - g->d0_fp) >> 14) <= 0)
    {
        *out_x0 = g->width;
        *out_x1 = g->width;
        return;
    }
    const int32_t W = g->width;
    const int32_t nx = g->nx_fp;
    const int32_t ny = g->ny_fp;
    const int32_t d0 = g->d0_fp;
    const int32_t sh_b = g->shadow_back < 64 ? g->shadow_back : 64;
    const int32_t sh_f = g->shadow_flap < 32 ? g->shadow_flap : 32;

    int32_t rhs = d0 - y * ny;
    int32_t x_cr = (rhs >= 0) ? (rhs / nx) : ((rhs - nx + 1) / nx);
    int32_t sb_dx = ((sh_b << 14) + nx - 1) / nx;
    int32_t rx1 = x_cr + sb_dx;

    int32_t k_qx = -g->step_qx_fp;
    int32_t qx_at_0 = (int32_t)(((int64_t)2 * nx * (d0 - y * ny)) >> 14);
    int32_t max_qx = (W - 1 + sh_f) << 14;
    int32_t rx0 = 0;
    if (qx_at_0 > max_qx && k_qx > 0)
        rx0 = (qx_at_0 - max_qx) / k_qx - 1;
    if (rx0 > x_cr - sh_f) rx0 = x_cr - sh_f;
    *out_x0 = rx0;
    *out_x1 = rx1;
}

#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
static inline uint32_t pipe_curl_cyccnt(void) { return DWT->CYCCNT; }
#endif

/* True 2D Flat Book Page-Lift ("真实平折揭页") hardware bitplane engine:
 * - Zero cylindrical roll, zero clamped narrow strip, full 2D finger-pinned lifted page.
 * - Clean uncluttered paper back ("纸背素净") -> ZERO mirrored PSRAM lookups; 85%+ of
 *   64-px words hit 1-cycle word-level fast paths (flat top / flat bot / clean paper back)! */
EPD_GRAY_HOT uint32_t epd_display_pipe_curl_frame(bool landscape, uint16_t canvas_x, uint16_t canvas_y,
                                                  const epd_display_curl_geom_t *cur,
                                                  const epd_display_curl_geom_t *prev,
                                                  int dir,
                                                  const epd_display_curl_page_t *top_page,
                                                  const epd_display_curl_page_t *bot_page)
{
    if (!cur || cur->width <= 0 || cur->height <= 0 || cur->nx_fp <= 0) return 0u;
    uint32_t scr_max_w = landscape ? PANEL_WIDTH : PANEL_HEIGHT;
    uint32_t scr_max_h = landscape ? PANEL_HEIGHT : PANEL_WIDTH;
    if ((uint32_t)canvas_x + (uint32_t)cur->width > scr_max_w ||
        (uint32_t)canvas_y + (uint32_t)cur->height > scr_max_h)
        return 0u;
    if (!pipe_ingest_enter(false)) return 0u;

#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    uint32_t cyc_prep = 0u, cyc_flat = 0u, cyc_act = 0u;
    uint32_t n_flat = 0u, n_act = 0u;
#endif

    const int32_t W = cur->width;
    const int32_t H = cur->height;
    const bool neg = cur->negative;
    const int32_t nx = cur->nx_fp;
    const int32_t ny = cur->ny_fp;
    const int32_t d0 = cur->d0_fp;
    const int32_t sh_back = cur->shadow_back < 64 ? cur->shadow_back : 64;
    const int32_t sh_flap = cur->shadow_flap < 32 ? cur->shadow_flap : 32;
    const int32_t max_peel_px = (pipe_lift_proj_max(cur) - d0) >> 14;
    const bool flat_top_all = (max_peel_px <= 0);

    pipe_tile_cache_t *tiles = pipe_tiles;
    if (landscape)
    {
        if (tiles) memset(tiles->tag, PIPE_TILE_UNKNOWN, PIPE_TILE_COUNT);
        if (pipe_curl_bp) pipe_curl_bp->glass_valid = false;
    }
    bool record_polish = pipe_needs_polish();
    epd_gray_dirty_t *fd = tiles ? &tiles->frame_dirty : &pipe_frame_dirty;

    /* Persistent crisp page edges & shadows on pure clean white paper back (255 light / 0 dark):
     * - Crisp near-black 2 px outer edge (24), dark crease line (72), 16 px roll shadow (128->255)
     * - Pure 255 white paper back eliminates 10%-stipple PSRAM write churn (2-3x faster diagonal
     *   FPS) AND avoids transient Bayer dots interrupting old-text erasure during slow drags. */
    const uint8_t edge_outer = neg ? 192u : 24u;
    const uint8_t edge_crease = neg ? 112u : 72u;
    const uint8_t paper_flat_v = neg ? 0u : 255u;

    uint8_t shad_l8[64];
    for (int32_t d = 0; d < sh_back; ++d)
    {
        int32_t atten = (int32_t)cur->shadow_back_lut[d];
        if (max_peel_px < 12)
        {
            int32_t p = max_peel_px < 0 ? 0 : max_peel_px;
            atten = 255 - (((255 - atten) * p) / 12);
        }
        shad_l8[d] = (uint8_t)((255 * atten) >> 8);
    }
    uint8_t flap_sh_l8[32];
    for (int32_t d = 0; d < sh_flap; ++d)
    {
        int32_t atten = (int32_t)cur->shadow_flap_lut[d];
        if (max_peel_px < 12)
        {
            int32_t p = max_peel_px < 0 ? 0 : max_peel_px;
            atten = 255 - (((255 - atten) * p) / 12);
        }
        flap_sh_l8[d] = (uint8_t)((255 * atten) >> 8);
    }
    uint8_t crease_grad[17];
    for (int32_t g_px = 0; g_px <= 16; ++g_px)
        crease_grad[g_px] = neg ? (uint8_t)(32 - (32 * g_px) / 16)
                                : (uint8_t)(128 + (127 * g_px) / 16);

    uint32_t active_cols = 0u;

    if (!landscape)
    {
        const int32_t dqx_dy = -(int32_t)(((int64_t)2 * nx * ny) >> 14);
        const int32_t dqy_dy = (1 << 14) - (int32_t)(((int64_t)2 * ny * ny) >> 14);
        const bool has_prev = (prev != NULL && prev->width == W && prev->height == H &&
                               prev->negative == neg && prev->nx_fp > 0);
        const bool prev_flat_top = has_prev ? (((pipe_lift_proj_max(prev) - prev->d0_fp) >> 14) <= 0) : false;
        const int32_t prev_dqx_dy = has_prev ? -(int32_t)(((int64_t)2 * prev->nx_fp * prev->ny_fp) >> 14) : 0;
        const int32_t prev_dqy_dy = has_prev ? ((1 << 14) - (int32_t)(((int64_t)2 * prev->ny_fp * prev->ny_fp) >> 14)) : (1 << 14);
        const bool same_geom = has_prev &&
                               cur->nx_fp == prev->nx_fp &&
                               cur->ny_fp == prev->ny_fp &&
                               cur->d0_fp == prev->d0_fp;

        if (same_geom)
        {
            pipe_ingest_exit();
            return 0u;
        }
        if (!pipe_curl_bp)
            (void)pipe_curl_bp_acquire(true);

        /* Pre-classify each column x ONCE via exact Liang-Barsky 1D vertical intervals
         * (cached directly in bp->cur_cols/prev_cols to avoid redundant re-solving!). */
        uint8_t col_op[PANEL_HEIGHT];
        uint16_t need_glass = 0u, need_top = 0u, need_bot = 0u;
        for (int32_t x = 0; x < W; ++x)
        {
            pipe_lift_col_t cur_tmp, prev_tmp;
            pipe_lift_col_t *cur_p = pipe_curl_bp ? &pipe_curl_bp->cur_cols[x] : &cur_tmp;
            pipe_lift_col_t *prev_p = pipe_curl_bp ? &pipe_curl_bp->prev_cols[x] : &prev_tmp;
            pipe_lift_solve_col(cur, x, dqx_dy, dqy_dy, flat_top_all, cur_p);
            if (has_prev)
            {
                pipe_lift_solve_col(prev, x, prev_dqx_dy, prev_dqy_dy, prev_flat_top, prev_p);
                if (cur_p->zone != 3u && cur_p->zone == prev_p->zone)
                {
                    col_op[x] = 0u; continue;
                }
                if (cur_p->horiz_in && prev_p->horiz_in)
                {
                    col_op[x] = 0u; continue;
                }
            }
            else if ((dir > 0 && cur_p->zone == 1u) || (dir < 0 && cur_p->zone == 2u))
            {
                col_op[x] = 0u; continue;
            }
            col_op[x] = cur_p->zone;
            ++active_cols;
            uint16_t sb = (uint16_t)(1u << (((uint32_t)canvas_x + (uint32_t)x) >> 6));
            need_glass |= sb;
            if (cur_p->zone == 1u ||
                (cur_p->has_top && (dir <= 0 || (has_prev && cur->d0_fp < prev->d0_fp))))
                need_top |= sb;
            if (cur_p->has_bot) need_bot |= sb;
        }
        if (active_cols == 0u)
        {
            pipe_ingest_exit();
            return 0u;
        }
        if (pipe_curl_bp)
        {
            pipe_curl_bp_t *bp = pipe_curl_bp;
            const uint16_t scr_y_start = canvas_y;
            const uint16_t scr_y_end = (uint16_t)(canvas_y + (uint16_t)H);
            const uint32_t w_first = (uint32_t)scr_y_start >> 6;
            const uint32_t w_last = ((uint32_t)scr_y_end - 1u) >> 6;

#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
            uint32_t tp0 = pipe_curl_cyccnt();
#endif
            if (!bp->glass_valid || bp->sync_y0 > scr_y_start || bp->sync_y1 < scr_y_end)
            {
                bp->glass_mask = 0u;
                memset(&bp->midgray, 0, sizeof(bp->midgray));
                bp->midgray_count = 0u;
                bp->mg_clean_valid = false;
                bp->sync_y0 = scr_y_start;
                bp->sync_y1 = scr_y_end;
                bp->glass_valid = true;
            }

            pipe_curl_pg_key_t top_k = {
                .pixels = top_page ? top_page->pixels : NULL,
                .sig = pipe_curl_page_sig(top_page),
                .stride = top_page ? top_page->stride : 0,
                .width = top_page ? top_page->width : 0,
                .height = top_page ? top_page->height : 0,
                .off_x = top_page ? top_page->off_x : 0,
                .off_y = top_page ? top_page->off_y : 0,
                .canvas_x = canvas_x, .canvas_y = canvas_y,
                .canvas_w = W, .canvas_h = H,
                .negative = neg, .valid = true
            };
            pipe_curl_pg_key_t bot_k = {
                .pixels = bot_page ? bot_page->pixels : NULL,
                .sig = pipe_curl_page_sig(bot_page),
                .stride = bot_page ? bot_page->stride : 0,
                .width = bot_page ? bot_page->width : 0,
                .height = bot_page ? bot_page->height : 0,
                .off_x = bot_page ? bot_page->off_x : 0,
                .off_y = bot_page ? bot_page->off_y : 0,
                .canvas_x = canvas_x, .canvas_y = canvas_y,
                .canvas_w = W, .canvas_h = H,
                .negative = neg, .valid = true
            };
            int top_slot = -1, bot_slot = -1;
            for (int s = 0; s < 2; ++s)
            {
                if (top_slot < 0 && pipe_curl_key_eq(&bp->key[s], &top_k)) top_slot = s;
                if (bot_slot < 0 && pipe_curl_key_eq(&bp->key[s], &bot_k)) bot_slot = s;
            }
            if (top_slot < 0)
            {
                top_slot = (bot_slot == 0) ? 1 : 0;
                bp->key[top_slot] = top_k;
                bp->pg_mask[top_slot] = 0u;
            }
            if (bot_slot < 0)
            {
                if (pipe_curl_key_eq(&top_k, &bot_k)) bot_slot = top_slot;
                else
                {
                    bot_slot = 1 - top_slot;
                    bp->key[bot_slot] = bot_k;
                    bp->pg_mask[bot_slot] = 0u;
                }
            }

            uint16_t miss_g = (uint16_t)(need_glass & ~bp->glass_mask);
            while (miss_g)
            {
                uint32_t st = (uint32_t)__builtin_ctz((uint32_t)miss_g);
                pipe_curl_sync_glass_strip(bp, st, scr_y_start, scr_y_end);
                miss_g &= (uint16_t)(miss_g - 1u);
            }
            uint16_t miss_t = (uint16_t)(need_top & ~bp->pg_mask[top_slot]);
            while (miss_t)
            {
                uint32_t st = (uint32_t)__builtin_ctz((uint32_t)miss_t);
                pipe_curl_pack_page_strip(bp->pg[top_slot], st, top_page, canvas_x, canvas_y, W, H, neg);
                bp->pg_mask[top_slot] |= (uint16_t)(1u << st);
                miss_t &= (uint16_t)(miss_t - 1u);
            }
            uint16_t miss_b = (uint16_t)(need_bot & ~bp->pg_mask[bot_slot]);
            while (miss_b)
            {
                uint32_t st = (uint32_t)__builtin_ctz((uint32_t)miss_b);
                pipe_curl_pack_page_strip(bp->pg[bot_slot], st, bot_page, canvas_x, canvas_y, W, H, neg);
                bp->pg_mask[bot_slot] |= (uint16_t)(1u << st);
                miss_b &= (uint16_t)(miss_b - 1u);
            }
#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
            cyc_prep += pipe_curl_cyccnt() - tp0;
#endif
            /* Lock batch birth_sf AFTER cold-strip packing so cold strips never
             * lose drive subframes or cause vertical ghosting bands!
             * Use a short 3-sf (35 ms) erase-first stagger when pre_b==0: old ink starts
             * erasing first while new ink follows almost immediately (no blank-paper blink). */
            pipe_open_batch();
            uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
            uint32_t birth_e = pipe_batch_birth_e;
            uint8_t b_stag = (pipe_pre_b == 0u && pipe_drive_b >= 12u) ? 3u : 0u;
            pipe_build_trans_lut(cur_e, birth_e, b_stag);
            uint8_t b_new = pipe_encode_b((birth_e + pipe_batch_b_stagger) % PIPE_EPOCHS);
            uint8_t s_new = pipe_encode_shadow(birth_e);
            uint8_t w_new = pipe_encode_w(birth_e);

            uint64_t wmasks[PIPE_CURL_ROW_WORDS];
            uint8_t wb0[PIPE_CURL_ROW_WORDS], wb1[PIPE_CURL_ROW_WORDS];
            int16_t wya[PIPE_CURL_ROW_WORDS], wyb[PIPE_CURL_ROW_WORDS];
            for (uint32_t w = w_first; w <= w_last; ++w)
            {
                uint64_t m = ~0ull;
                uint32_t wy0 = w << 6;
                uint32_t wy1 = wy0 + 64u;
                uint32_t b0 = 0u, b1 = 63u;
                if (scr_y_start > wy0) { b0 = scr_y_start - wy0; m &= (~0ull << b0); }
                if (scr_y_end < wy1)   { b1 = scr_y_end - wy0 - 1u; m &= ((1ull << (b1 + 1u)) - 1ull); }
                wmasks[w] = m;
                wb0[w] = (uint8_t)b0;
                wb1[w] = (uint8_t)b1;
                wya[w] = (int16_t)((int32_t)(wy0 + b0) - (int32_t)canvas_y);
                wyb[w] = (int16_t)((int32_t)(wy0 + b1) - (int32_t)canvas_y);
            }

            uint32_t wy0_tag = (uint32_t)scr_y_start >> 5;
            uint32_t wy1_tag = ((uint32_t)scr_y_end - 1u) >> 5;
            uint32_t last_tx_tag = 0xffffffffu;
            const uint8_t init_pwk = (dir > 0) ? 1u : ((dir < 0) ? 2u : 0u);

            for (int32_t x = 0; x < W; ++x)
            {
                uint8_t op = col_op[x];
                if (!op) continue;
                uint32_t sx = (uint32_t)canvas_x + (uint32_t)x;
                uint32_t panel_row = PANEL_HEIGHT - 1u - sx;
                if (tiles)
                {
                    uint32_t tx_tag = sx >> 5;
                    if (tx_tag != last_tx_tag)
                    {
                        last_tx_tag = tx_tag;
                        for (uint32_t wy = wy0_tag; wy <= wy1_tag; ++wy)
                            tiles->tag[wy * PIPE_TILE_COLS + tx_tag] = PIPE_TILE_UNKNOWN;
                    }
                }

                const pipe_lift_col_t prev_c = bp->prev_cols[x];

                if (op == 1u || op == 2u)
                {
#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
                    uint32_t t0 = pipe_curl_cyccnt();
                    ++n_flat;
#endif
                    const uint64_t *src = bp->pg[op == 1u ? top_slot : bot_slot][panel_row];
                    for (uint32_t w = w_first; w <= w_last; ++w)
                    {
                        if (has_prev && pipe_lift_word_kind(&prev_c, wya[w], wyb[w]) == op)
                            continue;
                        pipe_curl_commit_word64(bp, panel_row, w, src[w], 0ull, wmasks[w],
                                                b_new, s_new, w_new, record_polish, fd);
                    }
#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
                    cyc_flat += pipe_curl_cyccnt() - t0;
#endif
                    continue;
                }

#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
                uint32_t t0 = pipe_curl_cyccnt();
                ++n_act;
#endif
                const pipe_lift_col_t cur_c = bp->cur_cols[x];
                const uint32_t st_x = sx >> 6;
                const uint16_t sb_x = (uint16_t)(1u << st_x);
                bool top_packed = (bp->pg_mask[top_slot] & sb_x) != 0u;
                const uint64_t *tsrc = bp->pg[top_slot][panel_row];
                const uint64_t *bsrc = bp->pg[bot_slot][panel_row];
                const uint64_t paper_pat = pipe_curl_make_bayer_col_pat64(paper_flat_v, sx);
                const int32_t x_fp = x << 14;
                const int32_t s_base = x * nx - d0;

                if (ny == 0)
                {
                    /* O(1) word-level horizontal lift path: ZERO per-pixel bit loop! */
                    uint64_t h_pat, h_edge_pat = 0ull;
                    uint8_t h_mode; /* 0 = bot+shadow, 1 = lifted sheet (+2px edge), 2 = top+shadow */
                    if (s_base >= 0)
                    {
                        int32_t d = s_base >> 14;
                        h_pat = pipe_curl_make_bayer_col_pat64(shad_l8[d < sh_back ? d : (sh_back - 1)], sx);
                        h_mode = 0u;
                    }
                    else
                    {
                        int32_t qx = (x_fp - (int32_t)(((int64_t)2 * s_base * nx) >> 14)) >> 14;
                        if ((uint32_t)qx < (uint32_t)W)
                        {
                            int32_t s_neg = (-s_base) >> 14;
                            uint8_t cv = (qx >= W - 2) ? edge_outer
                                       : (s_neg <= 1 ? edge_crease
                                                     : crease_grad[s_neg < 16 ? s_neg : 16]);
                            h_pat = pipe_curl_make_bayer_col_pat64(cv, sx);
                            h_edge_pat = pipe_curl_make_bayer_col_pat64(edge_outer, sx);
                            h_mode = 1u;
                        }
                        else
                        {
                            int32_t od = (qx >= W) ? (qx - (W - 1)) : -qx;
                            h_pat = (od > 0 && od <= sh_flap)
                                ? pipe_curl_make_bayer_col_pat64(flap_sh_l8[od - 1], sx) : ~0ull;
                            h_mode = 2u;
                            if (!top_packed)
                            {
                                pipe_curl_pack_page_strip(bp->pg[top_slot], st_x, top_page,
                                                          canvas_x, canvas_y, W, H, neg);
                                bp->pg_mask[top_slot] |= sb_x;
                                top_packed = true;
                            }
                        }
                    }

                    for (uint32_t w = w_first; w <= w_last; ++w)
                    {
                        int32_t ya = wya[w], yb = wyb[w];
                        uint8_t wk = pipe_lift_word_kind(&cur_c, ya, yb);
                        uint8_t pwk = has_prev ? pipe_lift_word_kind(&prev_c, ya, yb) : init_pwk;
                        if (wk != 0u && wk == pwk) continue;

                        uint64_t out64;
                        if (h_mode == 0u)      out64 = bsrc[w] & h_pat;
                        else if (h_mode == 2u) out64 = tsrc[w] & h_pat;
                        else
                        {
                            out64 = h_pat;
                            if (ya <= 1 || yb >= H - 2)
                            {
                                uint64_t emask = 0ull;
                                if (ya <= 1)
                                {
                                    for (int32_t ty = ya; ty <= 1 && ty <= yb; ++ty)
                                        emask |= 1ull << ((uint32_t)(ty + (int32_t)canvas_y) & 63u);
                                }
                                if (yb >= H - 2)
                                {
                                    int32_t by = (H - 2) > ya ? (H - 2) : ya;
                                    for (int32_t ty = by; ty <= yb; ++ty)
                                        emask |= 1ull << ((uint32_t)(ty + (int32_t)canvas_y) & 63u);
                                }
                                out64 = (out64 & ~emask) | (h_edge_pat & emask);
                            }
                        }
                        pipe_curl_commit_word64(bp, panel_row, w, out64, 0ull, wmasks[w],
                                                b_new, s_new, w_new, record_polish, fd);
                    }
                }
                else
                {
                    /* Diagonal 2D corner lift: 0-cycle skip on unchanged words + 32-px half-word
                     * fast-path classification + register-clean Sub-case A/B/C boundary kernel! */
                    const uint32_t bx = sx & 7u;
                    uint8_t bcol[8];
                    for (uint32_t r = 0u; r < 8u; ++r) bcol[r] = pipe_bayer8[r][bx];
                    pipe_lift_half_ctx_t hctx = {
                        .ny = ny, .dqx_dy = dqx_dy, .dqy_dy = dqy_dy,
                        .W = W, .H = H, .sh_back = sh_back, .sh_flap = sh_flap,
                        .in_qx_hi = (W - 2) << 14, .in_qy_lo = 2 << 14, .in_qy_hi = (H - 2) << 14,
                        .edge_outer = edge_outer, .edge_crease = edge_crease, .neg = neg,
                        .top_packed = top_packed, .x = x, .top_page = top_page,
                        .crease_grad = crease_grad, .shad_l8 = shad_l8,
                        .flap_sh_l8 = flap_sh_l8, .bcol = bcol
                    };

                    for (uint32_t w = w_first; w <= w_last; ++w)
                    {
                        int32_t ya = wya[w], yb = wyb[w];
                        uint8_t wk = pipe_lift_word_kind(&cur_c, ya, yb);
                        uint8_t pwk = has_prev ? pipe_lift_word_kind(&prev_c, ya, yb) : init_pwk;
                        if (wk != 0u && wk == pwk) continue;

                        if (wk == 1u)
                        {
                            if (!top_packed)
                            {
                                pipe_curl_pack_page_strip(bp->pg[top_slot], st_x, top_page,
                                                          canvas_x, canvas_y, W, H, neg);
                                bp->pg_mask[top_slot] |= sb_x;
                                top_packed = true;
                                hctx.top_packed = true;
                            }
                            pipe_curl_commit_word64(bp, panel_row, w, tsrc[w], 0ull, wmasks[w],
                                                    b_new, s_new, w_new, record_polish, fd);
                            continue;
                        }
                        if (wk == 2u)
                        {
                            pipe_curl_commit_word64(bp, panel_row, w, bsrc[w], 0ull, wmasks[w],
                                                    b_new, s_new, w_new, record_polish, fd);
                            continue;
                        }
                        if (wk == 3u)
                        {
                            pipe_curl_commit_word64(bp, panel_row, w, paper_pat, 0ull, wmasks[w],
                                                    b_new, s_new, w_new, record_polish, fd);
                            continue;
                        }

                        uint64_t top64 = (cur_c.has_top && top_packed) ? tsrc[w] : 0ull;
                        uint64_t bot64 = cur_c.has_bot ? bsrc[w] : 0ull;
                        uint32_t b0 = wb0[w], b1 = wb1[w];
                        uint32_t lo32 = 0u, hi32 = 0u;
                        if (b0 <= 31u)
                        {
                            uint32_t k1_lo = b1 < 31u ? b1 : 31u;
                            int32_t y_lo1 = ya + (int32_t)(k1_lo - b0);
                            uint8_t hwk = pipe_lift_word_kind(&cur_c, ya, y_lo1);
                            if (hwk == 1u)
                                lo32 = top_packed ? (uint32_t)top64
                                                  : pipe_lift_sample_top_half32(top_page, x, ya, b0, k1_lo, neg);
                            else if (hwk == 2u) lo32 = (uint32_t)bot64;
                            else if (hwk == 3u) lo32 = (uint32_t)paper_pat;
                            else
                            {
                                int32_t s_fp = s_base + ya * ny;
                                int32_t qx_fp = x_fp - (int32_t)(((int64_t)2 * s_fp * nx) >> 14);
                                int32_t qy_fp = (ya << 14) - (int32_t)(((int64_t)2 * s_fp * ny) >> 14);
                                lo32 = pipe_lift_render_half32(
                                    &hctx, b0, k1_lo, ya, (uint32_t)top64, (uint32_t)bot64,
                                    s_fp, qx_fp, qy_fp);
                            }
                            if (b1 >= 32u)
                            {
                                int32_t y_hi0 = ya + (int32_t)(32u - b0);
                                uint8_t hwk2 = pipe_lift_word_kind(&cur_c, y_hi0, yb);
                                if (hwk2 == 1u)
                                    hi32 = top_packed ? (uint32_t)(top64 >> 32)
                                                      : pipe_lift_sample_top_half32(top_page, x, y_hi0, 0u, b1 - 32u, neg);
                                else if (hwk2 == 2u) hi32 = (uint32_t)(bot64 >> 32);
                                else if (hwk2 == 3u) hi32 = (uint32_t)(paper_pat >> 32);
                                else
                                {
                                    int32_t s_fp = s_base + y_hi0 * ny;
                                    int32_t qx_fp = x_fp - (int32_t)(((int64_t)2 * s_fp * nx) >> 14);
                                    int32_t qy_fp = (y_hi0 << 14) - (int32_t)(((int64_t)2 * s_fp * ny) >> 14);
                                    hi32 = pipe_lift_render_half32(
                                        &hctx, 0u, b1 - 32u, y_hi0, (uint32_t)(top64 >> 32), (uint32_t)(bot64 >> 32),
                                        s_fp, qx_fp, qy_fp);
                                }
                            }
                        }
                        else
                        {
                            int32_t s_fp = s_base + ya * ny;
                            int32_t qx_fp = x_fp - (int32_t)(((int64_t)2 * s_fp * nx) >> 14);
                            int32_t qy_fp = (ya << 14) - (int32_t)(((int64_t)2 * s_fp * ny) >> 14);
                            hi32 = pipe_lift_render_half32(
                                &hctx, b0 - 32u, b1 - 32u, ya, (uint32_t)(top64 >> 32), (uint32_t)(bot64 >> 32),
                                s_fp, qx_fp, qy_fp);
                        }
                        uint64_t out64 = (uint64_t)lo32 | ((uint64_t)hi32 << 32);
                        const uint64_t shad64 = 0ull;
                        pipe_curl_commit_word64(bp, panel_row, w, out64, shad64, wmasks[w],
                                                b_new, s_new, w_new, record_polish, fd);
                    }
                }
#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
                cyc_act += pipe_curl_cyccnt() - t0;
#endif
            }
        }
        else
        {
            /* Low-PSRAM direct fallback (zero extra allocation) */
            if (tiles) memset(tiles->tag, PIPE_TILE_UNKNOWN, PIPE_TILE_COUNT);
            pipe_open_batch();
            uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
            uint32_t birth_e = pipe_batch_birth_e;
            uint8_t b_stag = (pipe_pre_b == 0u && pipe_drive_b >= 12u) ? 3u : 0u;
            pipe_build_trans_lut(cur_e, birth_e, b_stag);
            for (int32_t x = 0; x < W; ++x)
            {
                uint8_t op = col_op[x];
                if (!op) continue;
                uint32_t sx = (uint32_t)canvas_x + (uint32_t)x;
                uint32_t row_base = (PANEL_HEIGHT - 1u - sx) * PANEL_WIDTH;
                uint32_t bx = sx & 7u;
                int32_t s_fp = x * nx - d0;
                int32_t qx_fp = (x << 14) - (int32_t)(((int64_t)2 * s_fp * nx) >> 14);
                int32_t qy_fp = -(int32_t)(((int64_t)2 * s_fp * ny) >> 14);
                for (int32_t y = 0; y < H; ++y, s_fp += ny, qx_fp += dqx_dy, qy_fp += dqy_dy)
                {
                    uint32_t sy = (uint32_t)canvas_y + (uint32_t)y;
                    uint8_t bth = pipe_bayer8[sy & 7u][bx];
                    bool want;
                    if (op == 1u) want = pipe_flip_sample_l8_bit(top_page, x, y, neg);
                    else if (op == 2u) want = pipe_flip_sample_l8_bit(bot_page, x, y, neg);
                    else if (s_fp < 0)
                    {
                        int32_t qx = qx_fp >> 14;
                        int32_t qy = qy_fp >> 14;
                        if ((uint32_t)qx < (uint32_t)W && (uint32_t)qy < (uint32_t)H)
                        {
                            int32_t s_neg = (-s_fp) >> 14;
                            if (qx >= W - 2 || qy <= 1 || qy >= H - 2)
                                want = edge_outer >= bth;
                            else if (s_neg <= 1)
                                want = edge_crease >= bth;
                            else
                                want = crease_grad[s_neg < 16 ? s_neg : 16] >= bth;
                        }
                        else
                        {
                            want = pipe_flip_sample_l8_bit(top_page, x, y, neg);
                            if (want)
                            {
                                int32_t ox = (qx >= W) ? (qx - (W - 1)) : (qx < 0 ? -qx : 0);
                                int32_t oy = (qy >= H) ? (qy - (H - 1)) : (qy < 0 ? -qy : 0);
                                int32_t od = ox > oy ? ox : oy;
                                if (od > 0 && od <= sh_flap && flap_sh_l8[od - 1] < bth)
                                    want = false;
                            }
                        }
                    }
                    else
                    {
                        want = pipe_flip_sample_l8_bit(bot_page, x, y, neg);
                        int32_t d = s_fp >> 14;
                        if (want && d < sh_back && shad_l8[d] < bth)
                            want = false;
                    }
                    uint32_t idx = row_base + sy;
                    if (pipe_update_pixel(idx, want, record_polish)) epd_gray_mark(fd, idx);
                }
            }
        }
    }
    else
    {
        /* Landscape 2D flat book page-lift (row-major sequential mixed[] bursts!) */
        pipe_open_batch();
        uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
        uint32_t birth_e = pipe_batch_birth_e;
        uint8_t b_stag = (pipe_pre_b == 0u && pipe_drive_b >= 12u) ? 3u : 0u;
        pipe_build_trans_lut(cur_e, birth_e, b_stag);
        const int32_t step_qx = cur->step_qx_fp;
        const int32_t step_qy = cur->step_qy_fp;
        for (int32_t y = 0; y < H; ++y)
        {
            int32_t cx0 = 0, cx1 = -1;
            pipe_lift_row_span(cur, y, &cx0, &cx1);
            int32_t ux0 = cx0, ux1 = cx1;
            if (prev)
            {
                int32_t px0 = 0, px1 = -1;
                pipe_lift_row_span(prev, y, &px0, &px1);
                if (px0 < ux0) ux0 = px0;
                if (px1 > ux1) ux1 = px1;
            }
            else if (dir > 0)
            {
                if (ux1 < W - 1) ux1 = W - 1;
            }
            else if (dir < 0)
            {
                if (ux0 > 0) ux0 = 0;
            }
            else
            {
                ux0 = 0; ux1 = W - 1;
            }
            if (ux0 < 0) ux0 = 0;
            if (ux1 >= W) ux1 = W - 1;
            if (ux0 > ux1) continue;
            if (y == H / 2) active_cols = (uint32_t)(ux1 - ux0 + 1);

            uint32_t sy = (uint32_t)canvas_y + (uint32_t)y;
            uint32_t row_base = sy * PANEL_WIDTH;
            const uint8_t *brow = pipe_bayer8[sy & 7u];
            int32_t s_fp = ux0 * nx + y * ny - d0;
            int32_t qx_fp = (ux0 << 14) - (int32_t)(((int64_t)2 * s_fp * nx) >> 14);
            int32_t qy_fp = (y << 14) - (int32_t)(((int64_t)2 * s_fp * ny) >> 14);
            for (int32_t x = ux0; x <= ux1; ++x, s_fp += nx, qx_fp += step_qx, qy_fp += step_qy)
            {
                uint32_t sx = (uint32_t)canvas_x + (uint32_t)x;
                uint8_t bth = brow[sx & 7u];
                bool want;
                if (flat_top_all)
                    want = pipe_flip_sample_l8_bit(top_page, x, y, neg);
                else if (s_fp < 0)
                {
                    int32_t qx = qx_fp >> 14;
                    int32_t qy = qy_fp >> 14;
                    if ((uint32_t)qx < (uint32_t)W && (uint32_t)qy < (uint32_t)H)
                    {
                        int32_t s_neg = (-s_fp) >> 14;
                        if (qx >= W - 2 || qy <= 1 || qy >= H - 2)
                            want = edge_outer >= bth;
                        else if (s_neg <= 1)
                            want = edge_crease >= bth;
                        else
                            want = crease_grad[s_neg < 16 ? s_neg : 16] >= bth;
                    }
                    else
                    {
                        want = pipe_flip_sample_l8_bit(top_page, x, y, neg);
                        if (want)
                        {
                            int32_t ox = (qx >= W) ? (qx - (W - 1)) : (qx < 0 ? -qx : 0);
                            int32_t oy = (qy >= H) ? (qy - (H - 1)) : (qy < 0 ? -qy : 0);
                            int32_t od = ox > oy ? ox : oy;
                            if (od > 0 && od <= sh_flap && flap_sh_l8[od - 1] < bth)
                                want = false;
                        }
                    }
                }
                else
                {
                    want = pipe_flip_sample_l8_bit(bot_page, x, y, neg);
                    int32_t d = s_fp >> 14;
                    if (want && d < sh_back && shad_l8[d] < bth)
                        want = false;
                }
                uint32_t idx = row_base + sx;
                if (pipe_update_pixel(idx, want, record_polish)) epd_gray_mark(fd, idx);
            }
        }
        if (active_cols == 0u) active_cols = 1u;
    }

#if defined(EPD_DEBUG_CONSOLE) && defined(BSP_USING_LCDC)
    if (active_cols > 0u)
        rt_kprintf("curl_kern prep=%luus act=%lu/%luus flat=%lu/%luus\n",
                   (unsigned long)(cyc_prep / 240u),
                   (unsigned long)n_act, (unsigned long)(cyc_act / 240u),
                   (unsigned long)n_flat, (unsigned long)(cyc_flat / 240u));
#endif

    pipe_ingest_exit();
    return active_cols;
}

/* 85.4 Hz 1-bit column-major ring-buffer vertical scroll directly into mixed[].
 * strip_bits stores vw columns (lx = 0..vw-1), each ring_words uint64_t words
 * (ring_words must be a power of 2; bit (ring_y & 63) of word (ring_y >> 6)
 * is 1 for white and 0 for black). Uses zero-heap pipe_curl_bp aliasing inside
 * idle prepared_pixels so unchanged 64-px words skip in ~1 cycle! */
EPD_GRAY_HOT uint32_t epd_display_pipe_vscroll_portrait(uint16_t vx, uint16_t vy,
                                                        uint16_t vw, uint16_t vh,
                                                        const uint64_t *strip_bits,
                                                        uint16_t strip_w,
                                                        uint16_t ring_words,
                                                        int32_t scroll_y)
{
    if (!strip_bits || vw == 0u || vh == 0u || strip_w < vw ||
        ring_words == 0u || (ring_words & (ring_words - 1u)) != 0u)
        return 0u;
    if ((uint32_t)vx + (uint32_t)vw > PANEL_HEIGHT ||
        (uint32_t)vy + (uint32_t)vh > PANEL_WIDTH)
        return 0u;
    if (!pipe_ingest_enter(false)) return 0u;

    const uint32_t word_mask = (uint32_t)ring_words - 1u;
    const uint32_t ring_bit_mask = ((uint32_t)ring_words << 6) - 1u;
    const uint16_t scr_y_start = vy;
    const uint16_t scr_y_end = (uint16_t)(vy + vh);
    const uint32_t w_first = (uint32_t)scr_y_start >> 6;
    const uint32_t w_last = ((uint32_t)scr_y_end - 1u) >> 6;

    pipe_tile_cache_t *tiles = pipe_tiles;
    bool record_polish = pipe_needs_polish();
    epd_gray_dirty_t *fd = tiles ? &tiles->frame_dirty : &pipe_frame_dirty;

    if (tiles && !pipe_tiles_unknown_all)
    {
        uint32_t wy0_tag = (uint32_t)scr_y_start >> 5;
        uint32_t wy1_tag = ((uint32_t)scr_y_end - 1u) >> 5;
        uint32_t tx0_tag = (uint32_t)vx >> 5;
        uint32_t tx1_tag = ((uint32_t)vx + (uint32_t)vw - 1u) >> 5;
        for (uint32_t wy = wy0_tag; wy <= wy1_tag; ++wy)
            for (uint32_t tx = tx0_tag; tx <= tx1_tag; ++tx)
                tiles->tag[wy * PIPE_TILE_COLS + tx] = PIPE_TILE_UNKNOWN;
        if (vx == 0u && vw == PANEL_HEIGHT && scr_y_start == 0u && scr_y_end == PANEL_WIDTH)
            pipe_tiles_unknown_all = true;
    }

    if (!pipe_curl_bp)
        (void)pipe_curl_bp_acquire(true);

    uint32_t dirty_words = 0u;
    if (pipe_curl_bp)
    {
        pipe_curl_bp_t *bp = pipe_curl_bp;
        if (!bp->glass_valid || bp->sync_y0 > scr_y_start || bp->sync_y1 < scr_y_end)
        {
            bp->glass_mask = 0u;
            memset(&bp->midgray, 0, sizeof(bp->midgray));
            bp->midgray_count = 0u;
            bp->mg_clean_valid = false;
            bp->sync_y0 = scr_y_start;
            bp->sync_y1 = scr_y_end;
            bp->glass_valid = true;
        }
        uint32_t st0 = (uint32_t)vx >> 6;
        uint32_t st1 = ((uint32_t)vx + (uint32_t)vw - 1u) >> 6;
        for (uint32_t st = st0; st <= st1; ++st)
        {
            if (!(bp->glass_mask & (uint16_t)(1u << st)))
                pipe_curl_sync_glass_strip(bp, st, scr_y_start, scr_y_end);
        }

        bool need_mg = (bp->midgray_count != 0u) &&
                       !(bp->mg_clean_valid &&
                         vx >= bp->mg_clean_x0 &&
                         (uint32_t)vx + (uint32_t)vw <= (uint32_t)bp->mg_clean_x1 &&
                         scr_y_start >= bp->mg_clean_y0 &&
                         scr_y_end <= bp->mg_clean_y1);
        bool will_inline_retire = !need_mg && !record_polish &&
                                  vx == 0u && vw == PANEL_HEIGHT &&
                                  pipe_subframe >= 2u && pipe_subframe > pipe_min_end_sf;

        /* Lock batch birth_sf AFTER cold-strip glass sync so Frame 0 gets full drive.
         * Skip redundant pre-retire sweep when the single cache-hot loop retires inline. */
        pipe_open_batch_ex(will_inline_retire);
        uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
        uint32_t birth_e = pipe_batch_birth_e;
        pipe_build_trans_lut(cur_e, birth_e, 0u);
        uint8_t b_new = pipe_encode_b(birth_e);
        uint8_t s_new = pipe_encode_shadow(birth_e);
        uint8_t w_new = pipe_encode_w(birth_e);

        uint64_t wmasks[PIPE_CURL_ROW_WORDS];
        uint32_t rw_a[PIPE_CURL_ROW_WORDS];
        uint32_t rw_b[PIPE_CURL_ROW_WORDS];
        const uint32_t sh = (uint32_t)(scroll_y - (int32_t)vy) & 63u;
        const uint32_t rsh = 64u - sh;
        for (uint32_t w = w_first; w <= w_last; ++w)
        {
            uint64_t m = ~0ull;
            uint32_t wy0 = w << 6;
            uint32_t wy1 = wy0 + 64u;
            if (scr_y_start > wy0) m &= (~0ull << (scr_y_start - wy0));
            if (scr_y_end < wy1)   m &= ((1ull << (scr_y_end - wy0)) - 1ull);
            wmasks[w] = m;
            uint32_t ry0 = (uint32_t)(scroll_y + (int32_t)wy0 - (int32_t)vy) & ring_bit_mask;
            rw_a[w] = ry0 >> 6;
            rw_b[w] = (rw_a[w] + 1u) & word_mask;
        }

        if (!need_mg && !record_polish)
        {
            /* Ultra-fast steady-state vscroll path (Frames 1..N):
             * - Ascending panel_row order (lx = vw-1 down to 0) streams bp->glass[]
             *   and mixed[] strictly forward in PSRAM!
             * - Piggybacks L1-cache-hot retirement onto the same forward pass
             *   (68 words = 1/6th of screen/frame), retiring each due 2 KB word
             *   right after its rows exit the 32 KB L1 D-cache -> eliminates
             *   redundant PSRAM reads & 45-68 ms retirement spikes! */
            uint32_t r_sf = pipe_subframe;
            bool do_inline_retire = (vx == 0u && vw == PANEL_HEIGHT &&
                                     r_sf >= 2u && r_sf > pipe_min_end_sf);
            uint8_t r_map[256], r_rem[256];
            uint32_t r_urgent = 26u, r_due = 8u;
            uint32_t r_win_a = 0u, r_win_b = 0u;
            unsigned r_next_wi = 0u;
            bool r_any_dirty = false;
            if (do_inline_retire)
            {
                pipe_build_retire_tables(r_sf, true, r_map, r_rem, &r_urgent, &r_due);
                /* Fixed 56-word cyclic slice (~7.3 frames/full screen <= 22 sf < r_urgent=26)
                 * with r_due=2 keeps per-frame inline retirement bounded and smooth. */
                r_due = 2u;
                r_win_a = pipe_retire_cursor >> 5;
                if (r_win_a >= EPD_GRAY_DIRTY_WORDS) r_win_a = 0u;
                r_win_b = r_win_a + 56u;
            }
            for (int32_t lx = (int32_t)vw - 1; lx >= 0; --lx)
            {
                const uint64_t *srow = strip_bits + (size_t)(uint32_t)lx * ring_words;
                uint32_t panel_row = PANEL_HEIGHT - 1u - ((uint32_t)vx + (uint32_t)lx);
                uint32_t row_blk0 = panel_row * PIPE_CURL_ROW_WORDS;
                uint64_t *grow = bp->glass[panel_row];
                uint8_t *row_mixed = mixed + (row_blk0 << 6);
                uint32_t row_dirty = 0u;
#if defined(__GNUC__)
                if (lx > 0)
                {
                    __builtin_prefetch(srow - ring_words + rw_a[w_first], 0, 0);
                    __builtin_prefetch(bp->glass[panel_row + 1u] + w_first, 0, 0);
                }
#endif
                if (sh == 0u)
                {
                    for (uint32_t w = w_first; w <= w_last; ++w)
                    {
                        uint64_t out64 = srow[rw_a[w]];
                        uint64_t old64 = grow[w];
                        uint64_t wm = wmasks[w];
                        uint64_t diff = (out64 ^ old64) & wm;
                        if (!diff) continue;
                        uint8_t *dst = row_mixed + (w << 6);
#if defined(__GNUC__)
                        __builtin_prefetch(dst, 1, 0);
#endif
                        grow[w] = old64 ^ diff;
                        uint64_t to_w = diff & out64;
                        uint64_t to_b = diff & ~out64;
                        uint32_t wlo = (uint32_t)to_w, blo = (uint32_t)to_b;
                        uint32_t whi = (uint32_t)(to_w >> 32), bhi = (uint32_t)(to_b >> 32);
#if defined(__GNUC__)
                        if (whi | bhi) __builtin_prefetch(dst + 32u, 1, 0);
#endif
                        while (wlo) { uint32_t b = (uint32_t)__builtin_ctz(wlo); dst[b] = pipe_to_w[dst[b]]; wlo &= wlo - 1u; }
                        while (blo) { uint32_t b = (uint32_t)__builtin_ctz(blo); dst[b] = pipe_to_b[dst[b]]; blo &= blo - 1u; }
                        while (whi) { uint32_t b = (uint32_t)__builtin_ctz(whi); dst[32u + b] = pipe_to_w[dst[32u + b]]; whi &= whi - 1u; }
                        while (bhi) { uint32_t b = (uint32_t)__builtin_ctz(bhi); dst[32u + b] = pipe_to_b[dst[32u + b]]; bhi &= bhi - 1u; }
                        row_dirty |= (1u << w);
                        ++dirty_words;
                    }
                }
                else
                {
                    uint64_t s_cur = srow[rw_a[w_first]];
                    for (uint32_t w = w_first; w <= w_last; ++w)
                    {
                        uint64_t s_nxt = srow[rw_b[w]];
                        uint64_t out64 = (s_cur >> sh) | (s_nxt << rsh);
                        s_cur = s_nxt;
                        uint64_t old64 = grow[w];
                        uint64_t wm = wmasks[w];
                        uint64_t diff = (out64 ^ old64) & wm;
                        if (!diff) continue;
                        uint8_t *dst = row_mixed + (w << 6);
#if defined(__GNUC__)
                        __builtin_prefetch(dst, 1, 0);
#endif
                        grow[w] = old64 ^ diff;
                        uint64_t to_w = diff & out64;
                        uint64_t to_b = diff & ~out64;
                        uint32_t wlo = (uint32_t)to_w, blo = (uint32_t)to_b;
                        uint32_t whi = (uint32_t)(to_w >> 32), bhi = (uint32_t)(to_b >> 32);
#if defined(__GNUC__)
                        if (whi | bhi) __builtin_prefetch(dst + 32u, 1, 0);
#endif
                        while (wlo) { uint32_t b = (uint32_t)__builtin_ctz(wlo); dst[b] = pipe_to_w[dst[b]]; wlo &= wlo - 1u; }
                        while (blo) { uint32_t b = (uint32_t)__builtin_ctz(blo); dst[b] = pipe_to_b[dst[b]]; blo &= blo - 1u; }
                        while (whi) { uint32_t b = (uint32_t)__builtin_ctz(whi); dst[32u + b] = pipe_to_w[dst[32u + b]]; whi &= whi - 1u; }
                        while (bhi) { uint32_t b = (uint32_t)__builtin_ctz(bhi); dst[32u + b] = pipe_to_b[dst[32u + b]]; bhi &= bhi - 1u; }
                        row_dirty |= (1u << w);
                        ++dirty_words;
                    }
                }
                if (row_dirty)
                {
                    uint32_t wi = row_blk0 >> 5;
                    uint32_t bit = row_blk0 & 31u;
                    fd->blocks[wi] |= (row_dirty << bit);
                    if (bit + PIPE_CURL_ROW_WORDS > 32u)
                        fd->blocks[wi + 1u] |= (row_dirty >> (32u - bit));
                }
                if (do_inline_retire)
                {
                    uint32_t row_end_blk = row_blk0 + PIPE_CURL_ROW_WORDS;
                    while (r_next_wi < EPD_GRAY_DIRTY_WORDS)
                    {
                        uint32_t wi_end_blk = (r_next_wi + 1u) << 5;
                        if (wi_end_blk > EPD_GRAY_BLOCKS) wi_end_blk = EPD_GRAY_BLOCKS;
                        if (row_end_blk < wi_end_blk) break;
                        unsigned wi = r_next_wi++;
                        if (pipe_dirty.blocks[wi])
                        {
                            uint32_t gsf = pipe_grp_min_sf[wi];
                            bool in_slice = (r_win_b <= EPD_GRAY_DIRTY_WORDS)
                                ? (wi >= r_win_a && wi < r_win_b)
                                : (wi >= r_win_a || wi < (r_win_b - EPD_GRAY_DIRTY_WORDS));
                            if (r_sf >= gsf + r_urgent || (in_slice && r_sf >= gsf + r_due))
                                r_any_dirty |= pipe_retire_word_inline(wi, r_sf, r_map, r_rem);
                        }
                    }
                }
            }
            if (do_inline_retire)
            {
                if (r_any_dirty && dirty_words <= 256u)
                    mpu_dcache_clean(mixed, sizeof(mixed));
                uint32_t next_win = (r_win_b >= EPD_GRAY_DIRTY_WORDS)
                                  ? (r_win_b - EPD_GRAY_DIRTY_WORDS) : r_win_b;
                pipe_retire_cursor = next_win << 5;
                uint32_t min_sf = UINT32_MAX;
                bool any_dirty = false;
                for (unsigned wi = 0u; wi < EPD_GRAY_DIRTY_WORDS; ++wi)
                {
                    if (!pipe_dirty.blocks[wi]) continue;
                    any_dirty = true;
                    if (pipe_grp_min_sf[wi] < min_sf) min_sf = pipe_grp_min_sf[wi];
                }
                if (!any_dirty)
                {
                    pipe_has_shadow = false;
                    pipe_min_end_sf = r_sf;
                }
                else
                {
                    pipe_min_end_sf = min_sf;
                }
                /* Stamp post-loop subframe so epd_display_pipe_commit() right after
                 * vscroll does not immediately trigger a redundant second retire pass! */
                pipe_last_retire_sf = pipe_subframe;
            }
        }
        else
        {
            for (uint32_t lx = 0u; lx < (uint32_t)vw; ++lx)
            {
                const uint64_t *srow = strip_bits + (size_t)lx * ring_words;
                uint32_t panel_row = PANEL_HEIGHT - 1u - ((uint32_t)vx + lx);
                uint32_t row_blk0 = panel_row * PIPE_CURL_ROW_WORDS;
                if (sh == 0u)
                {
                    for (uint32_t w = w_first; w <= w_last; ++w)
                    {
                        uint64_t out64 = srow[rw_a[w]];
                        uint64_t wm = wmasks[w];
                        uint32_t blk = row_blk0 + w;
                        if ((((out64 ^ bp->glass[panel_row][w]) & wm) == 0ull) &&
                            !(bp->midgray.blocks[blk >> 5] & (1u << (blk & 31u))))
                            continue;
                        pipe_curl_commit_word64(bp, panel_row, w, out64, 0ull, wm,
                                                b_new, s_new, w_new, record_polish, fd);
                        ++dirty_words;
                    }
                }
                else
                {
                    uint64_t s_cur = srow[rw_a[w_first]];
                    for (uint32_t w = w_first; w <= w_last; ++w)
                    {
                        uint64_t s_nxt = srow[rw_b[w]];
                        uint64_t out64 = (s_cur >> sh) | (s_nxt << rsh);
                        s_cur = s_nxt;
                        uint64_t wm = wmasks[w];
                        uint32_t blk = row_blk0 + w;
                        if ((((out64 ^ bp->glass[panel_row][w]) & wm) == 0ull) &&
                            !(bp->midgray.blocks[blk >> 5] & (1u << (blk & 31u))))
                            continue;
                        pipe_curl_commit_word64(bp, panel_row, w, out64, 0ull, wm,
                                                b_new, s_new, w_new, record_polish, fd);
                        ++dirty_words;
                    }
                }
            }
            if (need_mg)
            {
                bp->mg_clean_x0 = vx;
                bp->mg_clean_x1 = (uint16_t)(vx + vw);
                bp->mg_clean_y0 = scr_y_start;
                bp->mg_clean_y1 = scr_y_end;
                bp->mg_clean_valid = true;
            }
        }
    }
    else
    {
        /* Low-PSRAM direct fallback (zero extra allocation) */
        pipe_open_batch();
        uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
        pipe_build_trans_lut(cur_e, pipe_batch_birth_e, 0u);
        for (uint32_t lx = 0u; lx < (uint32_t)vw; ++lx)
        {
            const uint64_t *srow = strip_bits + (size_t)lx * ring_words;
            uint32_t panel_row = PANEL_HEIGHT - 1u - ((uint32_t)vx + lx);
            uint32_t row_base = panel_row * PANEL_WIDTH;
            bool col_any = false;
            for (uint32_t ly = 0u; ly < (uint32_t)vh; ++ly)
            {
                uint32_t ry = (uint32_t)(scroll_y + (int32_t)ly) & ring_bit_mask;
                bool want = ((srow[ry >> 6] >> (ry & 63u)) & 1ull) != 0u;
                uint32_t idx = row_base + (uint32_t)vy + ly;
                if (pipe_update_pixel(idx, want, record_polish))
                {
                    epd_gray_mark(fd, idx);
                    col_any = true;
                }
            }
            if (col_any) ++dirty_words;
        }
    }

    pipe_ingest_exit();
    return dirty_words;
}

/* Hardware 1-bit glass vertical blit-shift for OS-wide 60-85 Hz LVGL scrolling:
 * Shifts [vx, vx+vw) x [vy, vy+vh) vertically by delta_y pixels directly in
 * bp->glass[] + Ring-LUT mixed[] (~2.5-3.5 ms), leaving ONLY the newly exposed
 * |delta_y|-px edge strip for LVGL/EPIC to paint in the same subframe batch! */
EPD_GRAY_HOT bool epd_display_pipe_vshift_portrait(uint16_t vx, uint16_t vy,
                                                   uint16_t vw, uint16_t vh,
                                                   int32_t delta_y)
{
    if (vw == 0u || vh == 0u || delta_y == 0) return false;
    uint32_t shift = (uint32_t)(delta_y < 0 ? -delta_y : delta_y);
    if (shift >= (uint32_t)vh) return false;
    if ((uint32_t)vx + (uint32_t)vw > PANEL_HEIGHT ||
        (uint32_t)vy + (uint32_t)vh > PANEL_WIDTH)
        return false;
    if (!pipe_ingest_enter(false)) return false;

    if (!pipe_curl_bp)
        (void)pipe_curl_bp_acquire(true);
    if (!pipe_curl_bp)
    {
        pipe_ingest_exit();
        return false;
    }

    pipe_curl_bp_t *bp = pipe_curl_bp;
    if (!bp->glass_valid || bp->sync_y0 != 0u || bp->sync_y1 != PANEL_WIDTH)
    {
        bp->glass_mask = 0u;
        memset(&bp->midgray, 0, sizeof(bp->midgray));
        bp->midgray_count = 0u;
        bp->mg_clean_valid = false;
        bp->sync_y0 = 0u;
        bp->sync_y1 = PANEL_WIDTH;
        bp->glass_valid = true;
    }
    uint32_t st0 = (uint32_t)vx >> 6;
    uint32_t st1 = ((uint32_t)vx + (uint32_t)vw - 1u) >> 6;
    for (uint32_t st = st0; st <= st1; ++st)
    {
        if (!(bp->glass_mask & (uint16_t)(1u << st)))
            pipe_curl_sync_glass_strip(bp, st, 0u, PANEL_WIDTH);
    }

    const uint32_t dst_y0 = (delta_y < 0) ? (uint32_t)vy : ((uint32_t)vy + shift);
    const uint32_t dst_y1 = (delta_y < 0) ? ((uint32_t)vy + (uint32_t)vh - shift)
                                          : ((uint32_t)vy + (uint32_t)vh);
    const uint32_t w_first = dst_y0 >> 6;
    const uint32_t w_last = (dst_y1 - 1u) >> 6;
    const uint32_t src_w0 = (uint32_t)vy >> 6;
    const uint32_t src_w1 = ((uint32_t)vy + (uint32_t)vh - 1u) >> 6;

    pipe_tile_cache_t *tiles = pipe_tiles;
    bool record_polish = pipe_needs_polish();
    epd_gray_dirty_t *fd = tiles ? &tiles->frame_dirty : &pipe_frame_dirty;

    if (tiles)
    {
        uint32_t wy0_tag = dst_y0 >> 5;
        uint32_t wy1_tag = (dst_y1 - 1u) >> 5;
        uint32_t tx0_tag = (uint32_t)vx >> 5;
        uint32_t tx1_tag = ((uint32_t)vx + (uint32_t)vw - 1u) >> 5;
        for (uint32_t wy = wy0_tag; wy <= wy1_tag; ++wy)
            for (uint32_t tx = tx0_tag; tx <= tx1_tag; ++tx)
                tiles->tag[wy * PIPE_TILE_COLS + tx] = PIPE_TILE_UNKNOWN;
    }

    pipe_open_batch();
    uint32_t cur_e = pipe_subframe % PIPE_EPOCHS;
    uint32_t birth_e = pipe_batch_birth_e;
    pipe_build_trans_lut(cur_e, birth_e, 0u);
    uint8_t b_new = pipe_encode_b(birth_e);
    uint8_t s_new = pipe_encode_shadow(birth_e);
    uint8_t w_new = pipe_encode_w(birth_e);

    uint64_t wmasks[PIPE_CURL_ROW_WORDS];
    for (uint32_t w = w_first; w <= w_last; ++w)
    {
        uint64_t m = ~0ull;
        uint32_t wy0 = w << 6;
        uint32_t wy1 = wy0 + 64u;
        if (dst_y0 > wy0) m &= (~0ull << (dst_y0 - wy0));
        if (dst_y1 < wy1) m &= ((1ull << (dst_y1 - wy0)) - 1ull);
        wmasks[w] = m;
    }

    const uint32_t word_sh = shift >> 6;
    const uint32_t bit_sh = shift & 63u;
    const uint32_t rbit_sh = 64u - bit_sh;
    uint64_t src_col[PIPE_CURL_ROW_WORDS];

    /* Walk descending lx (ascending panel_row) so bp->glass[] and mixed[] stream
     * strictly forward in PSRAM, using the zero-branch inline Ring-LUT commit
     * path on clean non-midgray blocks (~2-3 ms/frame). */
    for (int32_t lx = (int32_t)vw - 1; lx >= 0; --lx)
    {
        uint32_t panel_row = PANEL_HEIGHT - 1u - ((uint32_t)vx + (uint32_t)lx);
        uint32_t row_blk0 = panel_row * PIPE_CURL_ROW_WORDS;
        uint64_t *grow = bp->glass[panel_row];
        uint8_t *row_mixed = mixed + (row_blk0 << 6);
        uint32_t row_dirty = 0u;
#if defined(__GNUC__)
        if (lx > 0)
            __builtin_prefetch(bp->glass[panel_row + 1u] + src_w0, 0, 0);
#endif
        for (uint32_t sw = src_w0; sw <= src_w1; ++sw)
            src_col[sw] = grow[sw];

        if (delta_y < 0)
        {
            for (uint32_t w = w_first; w <= w_last; ++w)
            {
                uint32_t sw = w + word_sh;
                uint64_t out64;
                if (bit_sh == 0u)
                    out64 = (sw <= src_w1) ? src_col[sw] : ~0ull;
                else
                {
                    uint64_t lo = (sw <= src_w1) ? src_col[sw] : ~0ull;
                    uint64_t hi = (sw + 1u <= src_w1) ? src_col[sw + 1u] : ~0ull;
                    out64 = (lo >> bit_sh) | (hi << rbit_sh);
                }
                uint64_t wm = wmasks[w];
                uint64_t old64 = grow[w];
                uint64_t diff = (out64 ^ old64) & wm;
                uint32_t blk = row_blk0 + w;
                bool has_mg = (bp->midgray.blocks[blk >> 5] & (1u << (blk & 31u))) != 0u;
                if (!diff && !has_mg) continue;
                if (!has_mg && !record_polish)
                {
                    uint8_t *dst = row_mixed + (w << 6);
#if defined(__GNUC__)
                    __builtin_prefetch(dst, 1, 0);
#endif
                    grow[w] = old64 ^ diff;
                    uint64_t to_w = diff & out64;
                    uint64_t to_b = diff & ~out64;
                    uint32_t wlo = (uint32_t)to_w, blo = (uint32_t)to_b;
                    uint32_t whi = (uint32_t)(to_w >> 32), bhi = (uint32_t)(to_b >> 32);
#if defined(__GNUC__)
                    if (whi | bhi) __builtin_prefetch(dst + 32u, 1, 0);
#endif
                    while (wlo) { uint32_t b = (uint32_t)__builtin_ctz(wlo); dst[b] = pipe_to_w[dst[b]]; wlo &= wlo - 1u; }
                    while (blo) { uint32_t b = (uint32_t)__builtin_ctz(blo); dst[b] = pipe_to_b[dst[b]]; blo &= blo - 1u; }
                    while (whi) { uint32_t b = (uint32_t)__builtin_ctz(whi); dst[32u + b] = pipe_to_w[dst[32u + b]]; whi &= whi - 1u; }
                    while (bhi) { uint32_t b = (uint32_t)__builtin_ctz(bhi); dst[32u + b] = pipe_to_b[dst[32u + b]]; bhi &= bhi - 1u; }
                    row_dirty |= (1u << w);
                }
                else
                {
                    pipe_curl_commit_word64(bp, panel_row, w, out64, 0ull, wm,
                                            b_new, s_new, w_new, record_polish, fd);
                }
            }
        }
        else
        {
            for (uint32_t w = w_first; w <= w_last; ++w)
            {
                int32_t sw = (int32_t)w - (int32_t)word_sh;
                uint64_t out64;
                if (bit_sh == 0u)
                    out64 = (sw >= (int32_t)src_w0) ? src_col[sw] : ~0ull;
                else
                {
                    uint64_t hi = (sw >= (int32_t)src_w0) ? src_col[sw] : ~0ull;
                    uint64_t lo = (sw - 1 >= (int32_t)src_w0) ? src_col[sw - 1] : ~0ull;
                    out64 = (hi << bit_sh) | (lo >> rbit_sh);
                }
                uint64_t wm = wmasks[w];
                uint64_t old64 = grow[w];
                uint64_t diff = (out64 ^ old64) & wm;
                uint32_t blk = row_blk0 + w;
                bool has_mg = (bp->midgray.blocks[blk >> 5] & (1u << (blk & 31u))) != 0u;
                if (!diff && !has_mg) continue;
                if (!has_mg && !record_polish)
                {
                    uint8_t *dst = row_mixed + (w << 6);
#if defined(__GNUC__)
                    __builtin_prefetch(dst, 1, 0);
#endif
                    grow[w] = old64 ^ diff;
                    uint64_t to_w = diff & out64;
                    uint64_t to_b = diff & ~out64;
                    uint32_t wlo = (uint32_t)to_w, blo = (uint32_t)to_b;
                    uint32_t whi = (uint32_t)(to_w >> 32), bhi = (uint32_t)(to_b >> 32);
#if defined(__GNUC__)
                    if (whi | bhi) __builtin_prefetch(dst + 32u, 1, 0);
#endif
                    while (wlo) { uint32_t b = (uint32_t)__builtin_ctz(wlo); dst[b] = pipe_to_w[dst[b]]; wlo &= wlo - 1u; }
                    while (blo) { uint32_t b = (uint32_t)__builtin_ctz(blo); dst[b] = pipe_to_b[dst[b]]; blo &= blo - 1u; }
                    while (whi) { uint32_t b = (uint32_t)__builtin_ctz(whi); dst[32u + b] = pipe_to_w[dst[32u + b]]; whi &= whi - 1u; }
                    while (bhi) { uint32_t b = (uint32_t)__builtin_ctz(bhi); dst[32u + b] = pipe_to_b[dst[32u + b]]; bhi &= bhi - 1u; }
                    row_dirty |= (1u << w);
                }
                else
                {
                    pipe_curl_commit_word64(bp, panel_row, w, out64, 0ull, wm,
                                            b_new, s_new, w_new, record_polish, fd);
                }
            }
        }
        if (row_dirty)
        {
            uint32_t wi = row_blk0 >> 5;
            uint32_t bit = row_blk0 & 31u;
            fd->blocks[wi] |= (row_dirty << bit);
            if (bit + PIPE_CURL_ROW_WORDS > 32u)
                fd->blocks[wi + 1u] |= (row_dirty >> (32u - bit));
        }
    }

    pipe_ingest_exit();
    return true;
}

void epd_display_pipe_commit(void)
{
    if (!pipe_ingest_enter(true)) return;
    uint32_t cur_sf = pipe_subframe;
    if (pipe_batch_open)
    {
        pipe_flush_dirty();
        pipe_batch_open = false;
        pipe_last_commit_sf = cur_sf;
        if (cur_sf >= 2u && cur_sf >= pipe_last_retire_sf + 2u)
        {
            pipe_retire_blocks(false, cur_sf, true);
            pipe_last_retire_sf = cur_sf;
        }
    }
    else if (cur_sf >= 2u && cur_sf >= pipe_last_retire_sf + 2u)
    {
        /* Background keep-alive retirement without extending idle watchdog. */
        pipe_retire_blocks(false, cur_sf, false);
        pipe_last_retire_sf = cur_sf;
    }
    pipe_ingest_exit();
}

void epd_display_pipe_request_stop(bool polish_after)
{
    if (!pipe_active) return;
    if (!pipe_abort_req) epd_display_pipe_commit();
    rt_base_t level = rt_hw_interrupt_disable();
    if (polish_after) pipe_polish_after = true;
    else if (!pipe_abort_req) pipe_polish_after = false;
    pipe_stop_req = true;
    rt_hw_interrupt_enable(level);
}

void epd_display_pipe_abort(void)
{
    if (!pipe_active) return;
    epd_display_set_rail_keepalive_ms(1250u);
    epd_display_set_vcom_keepalive_ms(350u);
    rt_base_t level = rt_hw_interrupt_disable();
    pipe_polish_after = true;
    pipe_stop_req = true;
    rt_hw_interrupt_enable(level);
    while (pipe_ingest_busy > 0u) rt_thread_mdelay(1);
    if (pipe_curl_bp && !pipe_curl_bp_owned)
        pipe_curl_bp = NULL;
    level = rt_hw_interrupt_disable();
    pipe_abort_req = true;
    rt_hw_interrupt_enable(level);
}

void epd_display_pipe_end(bool polish_after)
{
    if (!pipe_active) return;
    epd_display_pipe_request_stop(polish_after);
    while (pipe_active) rt_thread_mdelay(2);
}

void epd_display_clear_fast_polish(void)
{
    clear_polish_req = true;
}

static inline uint8_t shadow_byte_to_l8(uint8_t cur)
{
    uint8_t hi = cur >> 4, lo = cur & 15u;
    if (hi == lo) return (uint8_t)(lo * 17u);
    uint32_t cidx = (uint32_t)hi * 15u + (lo < hi ? lo : (uint32_t)(lo - 1u));
    return cidx >= PIPE_EPOCHS ? 255u : 0u;
}

bool epd_display_capture_shadow_l8(uint8_t *dst, uint32_t dst_stride, bool landscape)
{
    if (!initialized || !shadow_known || !dst) return false;
    if (landscape)
    {
        if (dst_stride < PANEL_WIDTH) return false;
        for (unsigned y = 0u; y < PANEL_HEIGHT; ++y)
        {
            const uint8_t *src = mixed + y * PANEL_WIDTH;
            uint8_t *out = dst + y * dst_stride;
            for (unsigned x = 0u; x < PANEL_WIDTH; ++x)
                out[x] = shadow_byte_to_l8(src[x]);
        }
    }
    else
    {
        if (dst_stride < PANEL_HEIGHT) return false;
        /* Tile 32x32 transpose so both mixed[] reads and dst writes stay L1-cache friendly. */
        uint8_t tile[32][32];
        for (unsigned py = 0u; py < PANEL_WIDTH; py += 32u)
        {
            unsigned th = PANEL_WIDTH - py;
            if (th > 32u) th = 32u;
            for (unsigned px = 0u; px < PANEL_HEIGHT; px += 32u)
            {
                unsigned tw = PANEL_HEIGHT - px;
                if (tw > 32u) tw = 32u;
                for (unsigned lx = 0u; lx < tw; ++lx)
                {
                    const uint8_t *src = mixed + (PANEL_HEIGHT - 1u - (px + lx)) * PANEL_WIDTH + py;
                    for (unsigned ly = 0u; ly < th; ++ly)
                        tile[ly][lx] = shadow_byte_to_l8(src[ly]);
                }
                for (unsigned ly = 0u; ly < th; ++ly)
                    memcpy(dst + (py + ly) * dst_stride + px, tile[ly], tw);
            }
        }
    }
    return true;
}

static uint32_t LCD_ReadID(LCDC_HandleTypeDef *lcdc) { (void)lcdc; return THE_LCD_ID; }
static void LCD_DisplayOn(LCDC_HandleTypeDef *lcdc) { (void)lcdc; }
static void LCD_DisplayOff(LCDC_HandleTypeDef *lcdc) { (void)lcdc; }
static void LCD_SetRegion(LCDC_HandleTypeDef *lcdc, uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{ (void)lcdc; (void)x0; (void)y0; (void)x1; (void)y1; }
static void LCD_WritePixel(LCDC_HandleTypeDef *lcdc, uint16_t x, uint16_t y, const uint8_t *pixel)
{ (void)lcdc; (void)x; (void)y; (void)pixel; }
static void LCD_SetColorMode(LCDC_HandleTypeDef *lcdc, uint16_t mode) { (void)lcdc; (void)mode; }
static void LCD_SetBrightness(LCDC_HandleTypeDef *lcdc, uint8_t brightness)
{
    (void)lcdc;
    rt_device_t light = rt_device_find("lcdlight");
    if (light && rt_device_open(light, RT_DEVICE_OFLAG_RDWR) == RT_EOK)
    {
        rt_device_write(light, 0, &brightness, 1);
        rt_device_close(light);
    }
}
static void IdleModeOn(LCDC_HandleTypeDef *lcdc) { (void)lcdc; power_off(); }
static void IdleModeOff(LCDC_HandleTypeDef *lcdc) { (void)lcdc; }

#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
#ifdef BSP_USING_LCDC
static void epd_wave_rescan(bool clear_first)
{
    rt_tick_t wait_start = rt_tick_get();
    bool acquired = false;
    while ((rt_tick_t)(rt_tick_get() - wait_start) < rt_tick_from_millisecond(1500u))
    {
        rt_base_t level = rt_hw_interrupt_disable();
        if (!bench_active && direct_ready())
        {
            bench_active = true;
            acquired = true;
        }
        rt_hw_interrupt_enable(level);
        if (acquired) break;
        rt_thread_mdelay(2);
    }
    if (!acquired)
    {
        rt_kprintf("epd_wave: panel busy, retry when idle\n");
        return;
    }
    rt_err_t (*saved_cb)(rt_device_t, void *) = prepared_lcd->tx_complete;
    uint32_t saved_rail_ka = rail_keepalive_ms;
    uint32_t saved_vcom_ka = vcom_keepalive_ms;
    epd_display_set_rail_keepalive_ms(0u);
    epd_display_set_vcom_keepalive_ms(0u);
    clear_coverage();
    memset(&frame_dirty, 0xff, sizeof(frame_dirty));
    direct_active = true;
    direct_changed = 1;
    if (clear_first) epd_display_stage_frame(NULL, 0, EPD_FRAME_CLEAR_FIRST);
    epd_display_submit_prepared(EPD_DRAW_MODE_FULL);
    while (prepared_busy || prepared_in_flight || drawing || finishing) rt_thread_mdelay(1);
    panel_stats_t snap = panel_stats;
    unsigned fhz = full_refresh_hz_x10();
    uint8_t fw = 0, fb = 0;
    ref57_wave_get_full_boost(&fw, &fb);
    rt_kprintf("epd_rescan clear=%u mode=%s ph=%lu scan_ms=%lu tot_ms=%lu full_hz=%u.%u wboost=%u/%u temp=%d vcom=%u err=%lu\n",
               (unsigned)clear_first, stats_mode_name(snap.last_mode),
               (unsigned long)snap.frame_count,
               (unsigned long)stats_ms(snap.timing.scan),
               (unsigned long)snap.elapsed_ms,
               fhz / 10u, fhz % 10u, (unsigned)fw, (unsigned)fb,
               epd_wave_get_temperature(), (unsigned)tps_get_vcom(),
               (unsigned long)snap.errors);
    epd_display_set_rail_keepalive_ms(saved_rail_ka);
    epd_display_set_vcom_keepalive_ms(saved_vcom_ka);
    rt_device_set_tx_complete(prepared_lcd, saved_cb);
    bench_active = false;
}
#endif

#if defined(EPD_HW_BENCH)
static void epd_fast_bench(int argc, char **argv)
{
    if (argc < 2)
    {
        rt_kprintf("usage: epd_fast_bench <a2|du_fast|input|gl_fast|gc> [count=6] [partial|full]\n");
        return;
    }
    EpdDrawMode draw_mode = EPD_DRAW_MODE_A2;
    uint32_t vcom_ka = 150u;
    if (!strcmp(argv[1], "a2")) { draw_mode = EPD_DRAW_MODE_A2; vcom_ka = 150u; }
    else if (!strcmp(argv[1], "du_fast")) { draw_mode = EPD_DRAW_MODE_FAST; vcom_ka = 150u; }
    else if (!strcmp(argv[1], "input")) { draw_mode = EPD_DRAW_MODE_INPUT; vcom_ka = 150u; }
    else if (!strcmp(argv[1], "gl_fast")) { draw_mode = EPD_DRAW_MODE_PARTIAL; vcom_ka = 0u; }
    else if (!strcmp(argv[1], "gc")) { draw_mode = EPD_DRAW_MODE_FULL; vcom_ka = 0u; }
    else
    {
        rt_kprintf("epd_fast_bench: unknown mode %s\n", argv[1]);
        return;
    }
    int count = argc >= 3 ? atoi(argv[2]) : 6;
    if (count < 1) count = 1;
    if (count > 20) count = 20;
    bool full_area = argc >= 4 && !strcmp(argv[3], "full");

    rt_tick_t wait_start = rt_tick_get();
    bool acquired = false;
    while ((rt_tick_t)(rt_tick_get() - wait_start) < rt_tick_from_millisecond(1500u))
    {
        rt_base_t level = rt_hw_interrupt_disable();
        if (!bench_active && direct_ready())
        {
            bench_active = true;
            acquired = true;
        }
        rt_hw_interrupt_enable(level);
        if (acquired) break;
        rt_thread_mdelay(2);
    }
    if (!acquired)
    {
        rt_kprintf("epd_fast_bench: display busy\n");
        return;
    }
    uint8_t *row = rt_malloc(PANEL_WIDTH);
    if (!row)
    {
        bench_active = false;
        rt_kprintf("epd_fast_bench: oom\n");
        return;
    }

    rt_err_t (*saved_cb)(rt_device_t, void *) = prepared_lcd->tx_complete;
    uint32_t saved_rail_ka = rail_keepalive_ms;
    uint32_t saved_vcom_ka = vcom_keepalive_ms;
    epd_display_set_rail_keepalive_ms(1250u);
    epd_display_set_vcom_keepalive_ms(vcom_ka);

    uint16_t x0 = full_area ? 0u : 200u, x1 = full_area ? (PANEL_WIDTH - 1u) : 519u;
    uint16_t y0 = full_area ? 0u : 100u, y1 = full_area ? (PANEL_HEIGHT - 1u) : 419u;
    uint32_t warm_total_ms = 0u, warm_frames = 0u, first_ms = 0u;
    rt_tick_t wall_warm_start = 0u;

    for (int i = 0; i < count; ++i)
    {
        uint8_t val = (i & 1) ? 0xffu : 0x00u;
        memset(row, val, (size_t)(x1 - x0 + 1u));
        for (uint16_t y = y0; y <= y1; ++y)
            epd_display_direct_l8_landscape(row, PANEL_WIDTH, x0, y, x1, y);
        if (i == 1) wall_warm_start = rt_tick_get();
        epd_display_submit_prepared(draw_mode);
        while (prepared_busy || prepared_in_flight || drawing || finishing) rt_thread_mdelay(1);
        panel_stats_t snap = panel_stats;
        rt_kprintf("bench[%d] mode=%s ph=%lu skip=%lu prep=%lu pwr=%lu scan=%lu cmt=%lu eof=%lu tot=%lu err=%lu\n",
                   i, stats_mode_name(snap.last_mode),
                   (unsigned long)snap.frame_count, (unsigned long)snap.skipped_frames,
                   (unsigned long)stats_ms(snap.timing.prepare),
                   (unsigned long)stats_ms(snap.timing.poweron),
                   (unsigned long)stats_ms(snap.timing.scan),
                   (unsigned long)stats_ms(snap.timing.commit),
                   (unsigned long)stats_ms(snap.timing.eof),
                   (unsigned long)snap.elapsed_ms,
                   (unsigned long)snap.errors);
        if (i == 0) first_ms = snap.elapsed_ms;
        else
        {
            warm_total_ms += snap.elapsed_ms;
            ++warm_frames;
        }
    }
    if (warm_frames)
    {
        uint32_t wall_ms = stats_ms(rt_tick_get() - wall_warm_start);
        uint32_t avg_ms = warm_total_ms / warm_frames;
        uint32_t fps_x10 = avg_ms ? (10000u / avg_ms) : 0u;
        uint32_t wall_fps_x10 = wall_ms ? ((warm_frames * 10000u) / wall_ms) : 0u;
        rt_kprintf("bench_summary mode=%s area=%s warm_n=%lu avg_ms=%lu fps=%lu.%lu wall_ms=%lu wall_fps=%lu.%lu\n",
                   argv[1], full_area ? "full" : "320x320",
                   (unsigned long)warm_frames, (unsigned long)avg_ms,
                   (unsigned long)(fps_x10 / 10u), (unsigned long)(fps_x10 % 10u),
                   (unsigned long)wall_ms,
                   (unsigned long)(wall_fps_x10 / 10u), (unsigned long)(wall_fps_x10 % 10u));
    }
    else
    {
        rt_kprintf("bench_summary mode=%s area=%s warm_n=0 first_ms=%lu\n",
                   argv[1], full_area ? "full" : "320x320", (unsigned long)first_ms);
    }

    epd_display_set_rail_keepalive_ms(saved_rail_ka);
    epd_display_set_vcom_keepalive_ms(saved_vcom_ka);
    rt_device_set_tx_complete(prepared_lcd, saved_cb);
    bench_active = false;
    rt_free(row);
}
MSH_CMD_EXPORT(epd_fast_bench, benchmark EPD refresh modes and FPS on live panel);

static EPD_GRAY_HOT void pipe_draw_sheet_row(uint8_t *row, uint16_t y, uint16_t sheet_h, bool anchored)
{
    memset(row, 0xffu, PANEL_HEIGHT);
    if (y >= sheet_h) return;
    /* Crisp 4 px bottom border + grab handle bar */
    if (y + 4u >= sheet_h) { memset(row, 0x00u, PANEL_HEIGHT); return; }
    if (sheet_h > 36u && y >= sheet_h - 24u && y < sheet_h - 17u)
        memset(row + 260, 0x00u, 164);
    /* Anchored unveil (cy = y) or rigid translating curtain (cy = y + 840 - h) */
    int32_t cy = anchored ? (int32_t)y : ((int32_t)y + (840 - (int32_t)sheet_h));
    if (cy < 0) return;
    /* Top header separator */
    if (cy >= 136 && cy < 140) memset(row + 40, 0x00u, PANEL_HEIGHT - 80);
    /* Brightness slider track (filled 70%) */
    if (cy >= 190 && cy < 236)
    {
        if (cy < 194 || cy >= 232) memset(row + 60, 0x00u, 564);
        else { memset(row + 60, 0x00u, 390); row[620] = row[621] = row[622] = row[623] = 0x00u; }
    }
    /* Volume slider track (filled 45%) */
    if (cy >= 280 && cy < 326)
    {
        if (cy < 284 || cy >= 322) memset(row + 60, 0x00u, 564);
        else { memset(row + 60, 0x00u, 260); row[620] = row[621] = row[622] = row[623] = 0x00u; }
    }
    /* 4 quick-toggle cards (2x2 grid) */
    for (int r = 0; r < 2; ++r)
    {
        int32_t ty = 380 + r * 190;
        if (cy >= ty && cy < ty + 150)
        {
            bool border = (cy < ty + 4 || cy >= ty + 146);
            bool fill_left = (r == 0); /* Wi-Fi tile active solid black */
            for (int c = 0; c < 2; ++c)
            {
                int32_t tx = 60 + c * 296;
                if (border || (fill_left && c == 0)) memset(row + tx, 0x00u, 268);
                else
                {
                    memset(row + tx, 0x00u, 4);
                    memset(row + tx + 264, 0x00u, 4);
                }
            }
        }
    }
}

static void epd_pipe_bench(int argc, char **argv)
{
    int fps = argc >= 2 ? atoi(argv[1]) : 30;
    int frames = argc >= 3 ? atoi(argv[2]) : 24;
    const char *kind = argc >= 4 ? argv[3] : "sheet";
    bool settle_after = argc >= 5 ? (atoi(argv[4]) != 0) : true;
    if (fps < 5) fps = 5;
    if (fps > 85) fps = 85;
    if (frames < 2) frames = 2;
    if (frames > 240) frames = 240;

    rt_tick_t wait_start = rt_tick_get();
    bool acquired = false;
    while ((rt_tick_t)(rt_tick_get() - wait_start) < rt_tick_from_millisecond(1500u))
    {
        rt_base_t level = rt_hw_interrupt_disable();
        if (!bench_active && direct_ready()) { bench_active = true; acquired = true; }
        rt_hw_interrupt_enable(level);
        if (acquired) break;
        rt_thread_mdelay(2);
    }
    if (!acquired) { rt_kprintf("epd_pipe_bench: display busy\n"); return; }

    uint16_t strip_rows = 32u;
    uint8_t *strip = rt_malloc((size_t)strip_rows * PANEL_HEIGHT);
    if (!strip)
    {
        strip_rows = 1u;
        strip = rt_malloc(PANEL_HEIGHT);
    }
    if (!strip) { bench_active = false; rt_kprintf("epd_pipe_bench: oom\n"); return; }

    rt_err_t (*saved_cb)(rt_device_t, void *) = prepared_lcd->tx_complete;
    uint32_t saved_rail_ka = rail_keepalive_ms;
    uint32_t saved_vcom_ka = vcom_keepalive_ms;
    epd_display_set_rail_keepalive_ms(1250u);
    epd_display_set_vcom_keepalive_ms(150u);

    uint32_t err_before = panel_stats.errors;
    if (!epd_display_pipe_begin(0u, 0u, 0u))
    {
        rt_kprintf("epd_pipe_bench: pipe_begin failed\n");
        epd_display_set_rail_keepalive_ms(saved_rail_ka);
        epd_display_set_vcom_keepalive_ms(saved_vcom_ka);
        bench_active = false;
        rt_free(strip);
        return;
    }

    rt_tick_t t_start = rt_tick_get();
    uint32_t inj_sum = 0u, inj_max = 0u;
    uint32_t draw_ticks = 0u, put_ticks = 0u, cmt_ticks = 0u;
    uint16_t prev_h = 0u;
    bool is_bar = !strcmp(kind, "bar");
    bool is_down = !strcmp(kind, "down");
    bool is_reveal = !strcmp(kind, "reveal");
    bool is_reveal_down = !strcmp(kind, "reveal_down");
    bool is_vscroll = !strcmp(kind, "vscroll");
    uint64_t *vsc_bits = NULL;
    if (is_vscroll)
    {
        vsc_bits = (uint64_t *)epd_app_alloc((size_t)PANEL_HEIGHT * 32u * sizeof(uint64_t), EPD_APP_PSRAM);
        if (vsc_bits)
        {
            memset(vsc_bits, 0xff, (size_t)PANEL_HEIGHT * 32u * sizeof(uint64_t));
            /* Realistic Chinese reading page density: ~16 lines/screen, 32px glyphs, 60px pitch, ~12% ink */
            for (uint32_t x = 40u; x < PANEL_HEIGHT - 40u; ++x)
            {
                if ((x & 31u) < 4u) continue;
                uint64_t *col = vsc_bits + (size_t)x * 32u;
                for (uint32_t y = 0u; y < 2048u; ++y)
                {
                    uint32_t ly = y % 60u;
                    if (ly < 32u && (((x + ly) % 7u) < 2u || ((x ^ ly) % 9u) == 0u))
                        col[y >> 6] &= ~(1ull << (y & 63u));
                }
            }
        }
    }

    for (int f = 0; f < frames; ++f)
    {
        rt_tick_t f_start = rt_tick_get();
        if (is_vscroll && vsc_bits)
        {
            rt_tick_t s1 = rt_tick_get();
            (void)epd_display_pipe_vscroll_portrait(0u, 60u, PANEL_HEIGHT, 1080u,
                                                    vsc_bits, PANEL_HEIGHT, 32u,
                                                    (int32_t)(f * 12));
            rt_tick_t s2 = rt_tick_get();
            put_ticks += s2 - s1;
        }
        else if (is_bar)
        {
            uint16_t bx = (uint16_t)(40u + ((uint32_t)f * 500u) / (uint32_t)(frames - 1));
            for (uint16_t y0 = 420u; y0 < 580u; y0 += strip_rows)
            {
                rt_tick_t s0 = rt_tick_get();
                uint16_t y1 = y0 + strip_rows - 1u;
                if (y1 >= 580u) y1 = 579u;
                for (uint16_t y = y0; y <= y1; ++y)
                {
                    uint8_t *row = strip + (uint32_t)(y - y0) * PANEL_HEIGHT;
                    memset(row, 0xffu, PANEL_HEIGHT);
                    if (y < 424u || y >= 576u) memset(row + 40, 0x00u, 604);
                    else
                    {
                        memset(row + 40, 0x00u, 4);
                        memset(row + 640, 0x00u, 4);
                        memset(row + bx, 0x00u, 100);
                    }
                }
                rt_tick_t s1 = rt_tick_get();
                epd_display_pipe_l8_portrait(strip, PANEL_HEIGHT, 0u, y0, PANEL_HEIGHT - 1u, y1);
                rt_tick_t s2 = rt_tick_get();
                draw_ticks += s1 - s0;
                put_ticks += s2 - s1;
            }
        }
        else
        {
            uint16_t h;
            bool anchored = is_reveal || is_reveal_down;
            if (is_down || is_reveal_down)
                h = (uint16_t)(60u + ((uint32_t)(f + 1) * 780u) / (uint32_t)frames);
            else
            {
                int half = frames / 2;
                if (f < half)
                    h = (uint16_t)(60u + ((uint32_t)(f + 1) * 780u) / (uint32_t)half);
                else
                    h = (uint16_t)(840u - ((uint32_t)(f - half + 1) * 840u) / (uint32_t)(frames - half));
            }
            uint16_t max_h = h > prev_h ? h : prev_h;
            if (max_h > PANEL_WIDTH) max_h = PANEL_WIDTH;
            for (uint16_t y0 = 0u; y0 < max_h; y0 += strip_rows)
            {
                rt_tick_t s0 = rt_tick_get();
                uint16_t y1 = y0 + strip_rows - 1u;
                if (y1 >= max_h) y1 = max_h - 1u;
                for (uint16_t y = y0; y <= y1; ++y)
                    pipe_draw_sheet_row(strip + (uint32_t)(y - y0) * PANEL_HEIGHT, y, h, anchored);
                rt_tick_t s1 = rt_tick_get();
                epd_display_pipe_l8_portrait(strip, PANEL_HEIGHT, 0u, y0, PANEL_HEIGHT - 1u, y1);
                rt_tick_t s2 = rt_tick_get();
                draw_ticks += s1 - s0;
                put_ticks += s2 - s1;
            }
            prev_h = h;
        }
        rt_tick_t c0 = rt_tick_get();
        epd_display_pipe_commit();
        rt_tick_t c1 = rt_tick_get();
        cmt_ticks += c1 - c0;
        uint32_t inj_ms = stats_ms(c1 - f_start);
        inj_sum += inj_ms;
        if (inj_ms > inj_max) inj_max = inj_ms;

        rt_tick_t target = t_start + rt_tick_from_millisecond(((uint32_t)(f + 1) * 1000u) / (uint32_t)fps);
        while ((int32_t)(target - rt_tick_get()) > 0) rt_thread_mdelay(1);
    }

    uint32_t anim_wall_ms = stats_ms(rt_tick_get() - t_start);
    epd_display_pipe_end(settle_after);
    uint32_t total_wall_ms = stats_ms(rt_tick_get() - t_start);
    uint32_t subframes = panel_stats.frame_count;
    uint32_t overflows = panel_stats.errors - err_before;
    uint32_t real_fps_x10 = anim_wall_ms ? (((uint32_t)frames * 10000u) / anim_wall_ms) : 0u;
    uint32_t settle_ms = 0u;
    if (settle_after && !overflows)
    {
        /* Trigger one crisp GL16_FAST auto-polish landing frame. */
        memset(strip, 0xffu, PANEL_HEIGHT);
        epd_display_direct_l8_portrait(strip, PANEL_HEIGHT, 0u, 0u, 15u, 0u);
        epd_display_submit_prepared(EPD_DRAW_MODE_PARTIAL);
        while (prepared_busy || prepared_in_flight || drawing || finishing) rt_thread_mdelay(1);
        settle_ms = panel_stats.elapsed_ms;
    }

    rt_kprintf("pipe_bench kind=%s target_fps=%d frames=%d anim_ms=%lu real_fps=%lu.%lu tail_ms=%lu subframes=%lu inj_avg_ms=%lu inj_max_ms=%lu (draw=%lu put=%lu cmt=%lu strip=%p) settle_ms=%lu err=%lu\n",
               kind, fps, frames, (unsigned long)anim_wall_ms,
               (unsigned long)(real_fps_x10 / 10u), (unsigned long)(real_fps_x10 % 10u),
               (unsigned long)(total_wall_ms - anim_wall_ms),
               (unsigned long)subframes,
               (unsigned long)(inj_sum / (uint32_t)frames), (unsigned long)inj_max,
               (unsigned long)(stats_ms(draw_ticks) / (uint32_t)frames),
               (unsigned long)(stats_ms(put_ticks) / (uint32_t)frames),
               (unsigned long)(stats_ms(cmt_ticks) / (uint32_t)frames),
               strip,
               (unsigned long)settle_ms, (unsigned long)overflows);

    epd_display_set_rail_keepalive_ms(saved_rail_ka);
    epd_display_set_vcom_keepalive_ms(saved_vcom_ka);
    rt_device_set_tx_complete(prepared_lcd, saved_cb);
    bench_active = false;
    if (vsc_bits) epd_app_free(vsc_bits);
    rt_free(strip);
}
MSH_CMD_EXPORT(epd_pipe_bench, benchmark 30-42 Hz pipelined Ring-LUT EPD animations);
#endif /* EPD_HW_BENCH */

typedef struct
{
    uint8_t b64_in[3];
    uint8_t b64_len;
    char line[76];
    uint8_t line_len;
    uint32_t enc_bytes;
    uint32_t lines_out;
} epd_dump_enc_t;

static uint32_t epd_dump_crc32_update(uint32_t crc, uint8_t b)
{
    static const uint32_t tab[16] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
    };
    crc ^= b;
    crc = (crc >> 4) ^ tab[crc & 0x0Fu];
    crc = (crc >> 4) ^ tab[crc & 0x0Fu];
    return crc;
}

static void epd_dump_flush_line(epd_dump_enc_t *enc)
{
    if (!enc->line_len) return;
    enc->line[enc->line_len] = '\0';
    rt_kprintf("%s\n", enc->line);
    enc->line_len = 0u;
    if ((++enc->lines_out & 7u) == 0u) rt_thread_mdelay(1);
}

static void epd_dump_emit_byte(epd_dump_enc_t *enc, uint8_t b)
{
    static const char b64[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    enc->enc_bytes++;
    enc->b64_in[enc->b64_len++] = b;
    if (enc->b64_len < 3u) return;
    uint32_t v = ((uint32_t)enc->b64_in[0] << 16) |
                 ((uint32_t)enc->b64_in[1] << 8) |
                 (uint32_t)enc->b64_in[2];
    enc->line[enc->line_len++] = b64[(v >> 18) & 0x3Fu];
    enc->line[enc->line_len++] = b64[(v >> 12) & 0x3Fu];
    enc->line[enc->line_len++] = b64[(v >> 6) & 0x3Fu];
    enc->line[enc->line_len++] = b64[v & 0x3Fu];
    enc->b64_len = 0u;
    if (enc->line_len >= 72u) epd_dump_flush_line(enc);
}

static void epd_dump_finish(epd_dump_enc_t *enc)
{
    static const char b64[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (enc->b64_len == 1u)
    {
        uint32_t v = (uint32_t)enc->b64_in[0] << 16;
        enc->line[enc->line_len++] = b64[(v >> 18) & 0x3Fu];
        enc->line[enc->line_len++] = b64[(v >> 12) & 0x3Fu];
        enc->line[enc->line_len++] = '=';
        enc->line[enc->line_len++] = '=';
    }
    else if (enc->b64_len == 2u)
    {
        uint32_t v = ((uint32_t)enc->b64_in[0] << 16) | ((uint32_t)enc->b64_in[1] << 8);
        enc->line[enc->line_len++] = b64[(v >> 18) & 0x3Fu];
        enc->line[enc->line_len++] = b64[(v >> 12) & 0x3Fu];
        enc->line[enc->line_len++] = b64[(v >> 6) & 0x3Fu];
        enc->line[enc->line_len++] = '=';
    }
    enc->b64_len = 0u;
    epd_dump_flush_line(enc);
}

static inline uint8_t epd_dump_pack_pair(uint32_t pair_idx, unsigned shift)
{
    uint32_t base = pair_idx << 1;
    if (pipe_active)
    {
        uint8_t p0 = (uint8_t)(shadow_byte_to_l8(mixed[base]) >> 4);
        uint8_t p1 = (uint8_t)(shadow_byte_to_l8(mixed[base + 1u]) >> 4);
        return (uint8_t)((p0 << 4) | p1);
    }
    uint8_t p0 = (uint8_t)((mixed[base] >> shift) & 0x0Fu);
    uint8_t p1 = (uint8_t)((mixed[base + 1u] >> shift) & 0x0Fu);
    return (uint8_t)((p0 << 4) | p1);
}

static void epd_dump(int argc, char **argv)
{
    bool high = false;
    bool wait_idle = false;
    for (int a = 1; a < argc; ++a)
    {
        if (!strcmp(argv[a], "high")) high = true;
        else if (!strcmp(argv[a], "low")) high = false;
        else if (!strcmp(argv[a], "wait")) wait_idle = true;
        else
        {
            rt_kprintf("usage: epd_dump [low|high] [wait]\n");
            return;
        }
    }
    if (wait_idle)
    {
        rt_tick_t start = rt_tick_get();
        while ((drawing || finishing || prepared_busy || prepared_in_flight) &&
               (rt_tick_t)(rt_tick_get() - start) < rt_tick_from_millisecond(2000u))
            rt_thread_mdelay(5);
    }

    const unsigned shift = high ? 4u : 0u;
    const uint32_t raw_len = ((uint32_t)PANEL_WIDTH * (uint32_t)PANEL_HEIGHT) >> 1;
    epd_dump_enc_t enc;
    memset(&enc, 0, sizeof(enc));
    uint32_t crc = 0xFFFFFFFFu;
    uint8_t lit[128];
    uint32_t lit_len = 0u;

    rt_kprintf("EPD_DUMP_BEGIN w=%u h=%u nibble=%s fmt=gray4_packbits raw=%lu busy=%u pipe=%u\n",
               (unsigned)PANEL_WIDTH, (unsigned)PANEL_HEIGHT,
               high ? "high" : "low", (unsigned long)raw_len,
               (unsigned)(drawing || finishing || prepared_busy || prepared_in_flight),
               (unsigned)pipe_active);

    uint32_t i = 0u;
    while (i < raw_len)
    {
        uint8_t b = epd_dump_pack_pair(i, shift);
        uint32_t run = 1u;
        while (run < 128u && (i + run) < raw_len && epd_dump_pack_pair(i + run, shift) == b)
            ++run;
        if (run >= 3u)
        {
            if (lit_len)
            {
                epd_dump_emit_byte(&enc, (uint8_t)(lit_len - 1u));
                for (uint32_t k = 0u; k < lit_len; ++k) epd_dump_emit_byte(&enc, lit[k]);
                lit_len = 0u;
            }
            epd_dump_emit_byte(&enc, (uint8_t)(257u - run));
            epd_dump_emit_byte(&enc, b);
            for (uint32_t k = 0u; k < run; ++k) crc = epd_dump_crc32_update(crc, b);
            i += run;
        }
        else
        {
            lit[lit_len++] = b;
            crc = epd_dump_crc32_update(crc, b);
            ++i;
            if (lit_len == 128u)
            {
                epd_dump_emit_byte(&enc, 127u);
                for (uint32_t k = 0u; k < 128u; ++k) epd_dump_emit_byte(&enc, lit[k]);
                lit_len = 0u;
            }
        }
    }
    if (lit_len)
    {
        epd_dump_emit_byte(&enc, (uint8_t)(lit_len - 1u));
        for (uint32_t k = 0u; k < lit_len; ++k) epd_dump_emit_byte(&enc, lit[k]);
    }
    epd_dump_finish(&enc);
    rt_kprintf("EPD_DUMP_END enc=%lu crc=%08lx\n",
               (unsigned long)enc.enc_bytes, (unsigned long)(crc ^ 0xFFFFFFFFu));
}
MSH_CMD_EXPORT(epd_dump, dump EPD push buffer as gray4 PackBits Base64);
#endif

static const LCD_DrvOpsDef operations = {
    LCD_Init, LCD_ReadID, LCD_DisplayOn, LCD_DisplayOff,
    LCD_SetRegion, LCD_WritePixel, LCD_WriteMultiplePixels, NULL,
    LCD_SetColorMode, LCD_SetBrightness, IdleModeOn, IdleModeOff,
    NULL, NULL, NULL, NULL,
};
LCD_DRIVER_EXPORT2(epd_e0470a03_57, THE_LCD_ID, &lcdc_config, &operations, 1);
