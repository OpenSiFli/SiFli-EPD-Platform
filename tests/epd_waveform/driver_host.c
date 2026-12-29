#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>
static unsigned host_ctz(uint32_t value) { unsigned long bit; _BitScanForward(&bit,value); return bit; }
#define __builtin_ctz host_ctz
#include "rtthread.h"
#include "rthw.h"
#include "mem_section.h"
#include "epd_gray_pixels.h"
#include "epd_waveform.h"
#include "reference_waveform.h"
#include "epd_waveform_bin_reader.h"
#include "epd_display_chunks.h"
#define CHECK(x) do{if(!(x)){fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x);exit(2);}}while(0)
#include "wave_reader.h"
typedef int LCDC_InitTypeDef;
typedef int HAL_LCDC_PixelFormat;
typedef struct LCDC {int Init;volatile uint32_t ErrorCode;struct {int data_format;} Layer[1];void(*XferCpltCallback)(struct LCDC*);void(*XferErrorCallback)(struct LCDC*);} LCDC_HandleTypeDef;
typedef struct {int Pin,Mode,Pull;} GPIO_InitTypeDef;
typedef void *rt_thread_t;
typedef void *rt_device_t;
struct rt_semaphore {unsigned count;};
struct rt_device_graphic_ops {void(*set_window)(int,int,int,int);void(*draw_rect_async)(const char*,int,int,int,int);};
#define L2_NON_RET_BSS_SECT_BEGIN(x)
#define L2_NON_RET_BSS_SECT_END
#define L2_NON_RET_BSS_SECT(x,y) y
#define ALIGN(n) __declspec(align(n))
#define DBG_ERROR 1
#define LOG_E(...) ((void)0)
#define RT_NULL NULL
#define RT_EOK 0
#define RT_WAITING_FOREVER -1
#define RT_IPC_FLAG_FIFO 0
#define RT_TIMER_CTRL_SET_TIME 0
#define RT_TIMER_FLAG_ONE_SHOT 0
#define RT_TIMER_FLAG_SOFT_TIMER 2
#define RT_THREAD_PRIORITY_HIGH 5
#define HAL_LCDC_LOOKUP_TABLE_SIZE 1024
#define HAL_LCDC_LAYER_DEFAULT 0
#define HAL_OK 0
#define HAL_LCDC_ERROR_NONE 0x00000000U
#define HAL_LCDC_ERROR_OVERFLOW 0x00000002U
#define LCDC_PIXEL_FORMAT_RGB565 1
#define LCDC_PIXEL_FORMAT_A4 2
#define LCDC_PIXEL_FORMAT_L8 3
#define PAD_PA26 26
#define GPIO_A26 26
#define PIN_NOPULL 0
#define GPIO_MODE_INPUT 0
#define GPIO_NOPULL 0
#define LCDC1_TCON_SDOE 1
#define hwp_gpio1 0
#define EPD_APP_PSRAM 1
#define EPD_VCOM_MV 1
#define EPD_RENDER_SETTLE 1
#define EPD_RENDER_COPY 2
#define RT_USING_FINSH 1
#define MSH_CMD_EXPORT(...)
#define RT_TICK_PER_SECOND 1000
typedef uint32_t rt_tick_t;
static rt_tick_t host_tick;
static rt_tick_t rt_tick_get(void){return host_tick;}
static rt_tick_t rt_tick_from_millisecond(uint32_t ms) { return ms; }
static void (*delay_hook)(void);
static void rt_thread_mdelay(int ms)
{
    host_tick += (rt_tick_t)ms;
    if (delay_hook) delay_hook();
}
typedef struct {
    void (*callback)(void *);
    void *parameter;
    rt_tick_t period, deadline;
    bool armed;
} host_timer_t;
typedef host_timer_t *rt_timer_t;
static rt_timer_t rt_timer_create(const char *name, void (*callback)(void *),
                                  void *parameter, rt_tick_t period, unsigned flags)
{
    static host_timer_t timer;
    (void)name;
    CHECK(flags == (RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER));
    timer = (host_timer_t){.callback = callback, .parameter = parameter, .period = period};
    return &timer;
}
static void rt_timer_control(rt_timer_t timer, int command, const rt_tick_t *period)
{
    CHECK(command == RT_TIMER_CTRL_SET_TIME);
    timer->period = *period;
}
static void rt_timer_start(rt_timer_t timer)
{
    timer->deadline = host_tick + timer->period;
    timer->armed = true;
}
static void rt_timer_stop(rt_timer_t timer) { timer->armed = false; }
static unsigned clean_bytes;
static const int epd_e0470a03_gyd7n6_config=1;
static unsigned sends,completions,fail_send_at,fail_complete_at,callbacks,power_ons,power_offs;
static unsigned overflow_complete_at;
static unsigned power_good_waits, vcom_resumes, standby_offs, standby_drops;
static bool fail_power, mock_tps_standby;
static rt_tick_t rail_start;
static int modes_seen[4096];
static void BSP_LCD_PowerUp(void){++power_ons;}
static void BSP_LCD_GMODE_Set(int x){(void)x;}
static void BSP_GPIO_Set(int x,int y,int z){(void)x;(void)y;(void)z;}
void BSP_EPD_BusIdle(void){}
static void HAL_PIN_Set(int a,int b,int c,int d){(void)a;(void)b;(void)c;(void)d;}
static void HAL_Delay_us(int n){(void)n;}
static void HAL_GPIO_Init(int x,GPIO_InitTypeDef*y){(void)x;(void)y;}
static int HAL_LCDC_Resume(LCDC_HandleTypeDef*l){(void)l;return HAL_OK;}
static void HAL_LCDC_Init(LCDC_HandleTypeDef*l){(void)l;}
static void HAL_LCDC_SetROIArea(LCDC_HandleTypeDef*l,int a,int b,int c,int d){(void)l;(void)a;(void)b;(void)c;(void)d;}
static void HAL_LCDC_LayerSetFormat(LCDC_HandleTypeDef*l,int n,int f){l->Layer[n].data_format=f;}
static void HAL_LCDC_LayerSetData(LCDC_HandleTypeDef*l,int n,void*p,int a,int b,int c,int d){(void)l;(void)n;(void)p;(void)a;(void)b;(void)c;(void)d;}
typedef uint32_t LCDC_AColorDef;
static void HAL_LCDC_LayerSetLTab(LCDC_HandleTypeDef*l,int n,LCDC_AColorDef*p){(void)l;(void)n;(void)p;}
static uint8_t lels_seen[4096];
static uint8_t current_lel = 20u;
static int HAL_LCDC_SendLayerData_IT(LCDC_HandleTypeDef*l){CHECK(sends<4096);lels_seen[sends]=current_lel;modes_seen[sends++]=ref57_wave_get_selected_mode();if(sends==fail_send_at){if(l->XferErrorCallback)l->XferErrorCallback(l);return -1;}return HAL_OK;}
static void epd_e0470a03_timing_stop(void){}
static void epd_e0470a03_timing_release(void){}
static bool epd_e0470a03_timing_prepare(LCDC_HandleTypeDef*l){(void)l;return true;}
static bool epd_e0470a03_timing_arm(void){return true;}
static bool epd_e0470a03_timing_complete(void){return ++completions!=fail_complete_at;}
static void epd_e0470a03_timing_set_lel(LCDC_HandleTypeDef*l, uint8_t lel){(void)l;current_lel=lel;}
static uint16_t mock_vcom_mv = 2100, mock_eeprom_vcom_mv = 1250;
static bool mock_eeprom_valid = false;
static int tps_init(int v){mock_vcom_mv=mock_eeprom_valid?mock_eeprom_vcom_mv:(uint16_t)v;return RT_EOK;}
static int tps_set_vcom(uint16_t v){if(v<1200||v>2800)return -RT_ERROR;mock_vcom_mv=v;return RT_EOK;}
static uint16_t tps_get_vcom(void){return mock_vcom_mv;}
static uint16_t tps_get_eeprom_vcom(bool *valid){if(valid)*valid=mock_eeprom_valid;return mock_eeprom_vcom_mv;}
static int tps_reload_eeprom_vcom(uint16_t *out){if(out)*out=mock_eeprom_vcom_mv;return RT_EOK;}
static int tps_program_vcom(uint16_t v){if(v<1300||v>2800)return -RT_ERROR;mock_eeprom_vcom_mv=(uint16_t)(((v+5u)/10u)*10u);mock_eeprom_valid=true;mock_vcom_mv=mock_eeprom_vcom_mv;return RT_EOK;}
static rt_tick_t tps_disable_vcom(void){return host_tick;}
static void tps_finish_powerdown(rt_tick_t vcom_at){
    rt_tick_t elapsed=host_tick-vcom_at;
    if(elapsed<5)host_tick+=5-elapsed;
    host_tick+=155;
    mock_tps_standby=false;
    ++power_offs;
}
static void tps_finish_standby(rt_tick_t vcom_at){
    rt_tick_t elapsed=host_tick-vcom_at;
    if(elapsed<5)host_tick+=5-elapsed;
    host_tick+=155;
    mock_tps_standby=true;
    ++standby_offs;
    ++power_offs;
}
static void tps_drop_standby(void){
    if(mock_tps_standby){mock_tps_standby=false;++standby_drops;}
}
static bool tps_in_standby(void){return mock_tps_standby;}
static void tps_enter_sleep(void){tps_finish_powerdown(tps_disable_vcom());}
static int tps_start_powerup(void){rail_start=host_tick;if(!mock_tps_standby)host_tick+=3;return RT_EOK;}
static int tps_wait_powerup(void){++power_good_waits;rt_tick_t elapsed=host_tick-rail_start;if(elapsed<17)host_tick+=17-elapsed;return fail_power?-1:RT_EOK;}
static bool tps_rails_good(void){return !fail_power;}
static void tps_enable_vcom(void){++vcom_resumes;host_tick+=2;}
static int rt_sem_init(struct rt_semaphore*s,const char*n,int v,int f){(void)n;(void)f;s->count=v;return 0;}
static int rt_sem_release(struct rt_semaphore*s){++s->count;return 0;}
static int rt_sem_take(struct rt_semaphore*s,int t){(void)t;CHECK(s->count);--s->count;return 0;}
static int rt_sem_trytake(struct rt_semaphore*s){if(!s->count)return -1;--s->count;return 0;}
static rt_thread_t rt_thread_create(const char*n,void(*f)(void*),void*p,int stack,int prio,int tick){(void)n;(void)f;(void)p;(void)stack;(void)prio;(void)tick;return (void*)1;}
static int rt_thread_startup(rt_thread_t t){(void)t;return 0;}
static void *epd_app_alloc(size_t n,int place){(void)place;return malloc(n);}
static void epd_app_free(void *p){free(p);}
static rt_device_t rt_device_find(const char*n){(void)n;return (void*)1;}
static void rt_device_set_tx_complete(rt_device_t d,rt_err_t(*f)(rt_device_t,void*)){(void)d;(void)f;}
static struct rt_device_graphic_ops *rt_graphix_ops(rt_device_t d){(void)d;return NULL;}
static uint32_t epd_render_profile_begin(int p){(void)p;return 0;}
static void epd_render_profile_end(int p,uint32_t t){(void)p;(void)t;}
static void mpu_dcache_clean(void*p,unsigned n){(void)p;clean_bytes+=n;host_tick+=3;}
#include "driver.inc"
static LCDC_HandleTypeDef lcd;
static void complete_callback(LCDC_HandleTypeDef*l){(void)l;++callbacks;}
static void reset(void){
 fail_power=false;fail_send_at=fail_complete_at=overflow_complete_at=0;sends=completions=callbacks=power_ons=0;
 delay_hook=NULL;power_good_waits=vcom_resumes=standby_offs=standby_drops=0;mock_tps_standby=false;
 memset(&lcd,0,sizeof(lcd));lcd.Layer[0].data_format=LCDC_PIXEL_FORMAT_A4;lcd.XferCpltCallback=complete_callback;
 LCD_Init(&lcd);epd_display_set_rail_keepalive_ms(0);power_offs=0;standby_offs=0;standby_drops=0;memset(mixed,0x77,sizeof(mixed));shadow_known=true;
 epd_wave_submit_frame(EPD_DRAW_MODE_FULL);CHECK(epd_wave_get_temperature()==21&&epd_wave_get_tempzone()==8);CHECK(epd_wave_table_get_frames(21,EPD_DRAW_MODE_AUTO)==62);epd_wave_finish_frame(NULL,0,true);
}
static unsigned at(unsigned y){return (PANEL_HEIGHT-1)*PANEL_WIDTH+y;}
static void request(unsigned y,unsigned gray,EpdDrawMode mode){uint8_t pixel=gray;epd_wave_submit_frame(mode);LCD_WriteMultiplePixels(&lcd,&pixel,0,y,0,y);}
/* The real HAL records overflow, then calls the ordinary EOF callback. */
static void eof(void){host_tick+=7;if(completions+1==overflow_complete_at)lcd.ErrorCode|=HAL_LCDC_ERROR_OVERFLOW;CHECK(lcd.XferCpltCallback);lcd.XferCpltCallback(&lcd);}
static void pump_finish(void)
{
    CHECK(finished.count);
    --finished.count;
    host_tick += 5;
    finish_pending();
}
static void drain(void)
{
    unsigned guard = 0;
    while (drawing || finished.count) {
        CHECK(++guard < 500);
        if (finished.count) pump_finish();
        else eof();
    }
}
static void expire_rail_timer(void)
{
    CHECK(rail_idle_timer->armed);
    host_tick = rail_idle_timer->deadline;
    rail_idle_timer->armed = false;
    rail_idle_timer->callback(rail_idle_timer->parameter);
}
static void complete_peer_powerdown(void)
{
    CHECK(powering_off && powered);
    finish_power_off(last_vcom_off_at, standby_hot_enabled);
    powering_off = false;
    delay_hook = NULL;
}
static unsigned ingest_barrier_spins;
static uint32_t ingest_barrier_idx;
static void complete_inflight_ingest(void)
{
    ++ingest_barrier_spins;
    /* Must NOT free pipe_tiles or retire mixed[] while an ingest is in flight! */
    CHECK(pipe_closing && pipe_tiles != NULL && mixed[ingest_barrier_idx] != 0x00u);
    /* New ingest/commit callers must be rejected immediately once pipe_closing is set. */
    uint8_t px = 0x00u;
    uint8_t before = mixed[0];
    epd_display_pipe_l8_landscape(&px, 1, 0, 0, 0, 0);
    epd_display_pipe_l8_portrait(&px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    CHECK(mixed[0] == before);
    if (ingest_barrier_spins >= 2u)
    {
        pipe_ingest_busy = 0u;
        delay_hook = NULL;
    }
}

static void driver_p0_checks(void)
{
    /* 1. Default partial mode is GL16_FAST (Mode 4, 29f with anti-stiction 4B+22W
     * pre-shake by default: 27 scanned, 2 skipped; preshake=0 skips 9 leading HOLDs:
     * 19 scanned, 10 skipped), while explicit Mode 5 keeps full 44f GL16 + gray_repaint. */
    reset();
    memset(mixed, 0xff, sizeof(mixed));
    mixed[at(0)] = 0x00; /* black pixel to erase -> 0x0F */
    request(0, 15, EPD_DRAW_MODE_AUTO);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == EPD_WAVE_GL16_FAST);
    CHECK(panel_stats.frame_count == 28 && panel_stats.skipped_frames == 1);

    ref57_wave_set_fast_profile(10, 14, 2, 4, 7, 0, false);
    mixed[at(0)] = 0x00;
    request(0, 15, EPD_DRAW_MODE_AUTO);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == EPD_WAVE_GL16_FAST);
    CHECK(panel_stats.frame_count + panel_stats.skipped_frames == 29 && panel_stats.frame_count <= 23);
    ref57_wave_set_fast_profile(12, 14, 2, 4, 7, 3, true);

    epd_wave_set_mode(WAVE_MODE_PARTIAL);
    memset(mixed, 0x77, sizeof(mixed));
    request(0, 0, EPD_DRAW_MODE_AUTO);
    {
        const uint8_t *gr = epd_wave_gray_repaint_indices();
        CHECK(gr && mixed[at(0)] == gr[0x70] && !frame_succeeded);
    }
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == WAVE_MODE_PARTIAL);
    CHECK(panel_stats.frame_count + panel_stats.skipped_frames == 48);
    epd_wave_set_mode(-1);

    /* 1c. Split-speed 55 Hz / 85.38 Hz full refresh verification:
     * Verify INIT runs active phases at 55 Hz (LEL=245), GC16 keeps all 14 intermediate
     * gray levels (dst=1..14, e.g. #222222) bit-identical to 85.38 Hz vendor calibration
     * with 0 extra DC, while pure white (dst=15) & jet black (dst=0) get exact zero-DC
     * 55 Hz leading/trailing rail saturation phases across all temperature zones. */
    {
        uint32_t lut_buf[256], raw_buf[256];
        const int gc_temps[] = {10, 16, 19, 25, 28, 35, 40};
        for (unsigned ti = 0; ti < sizeof(gc_temps) / sizeof(gc_temps[0]); ++ti) {
            int tc = gc_temps[ti];
            epd_wave_set_temperature(tc);
            CHECK(ref57_wave_prepare_mode(3) == 0);
            uint32_t init_nf = ref57_wave_get_frames();
            for (uint32_t f = 0; f < init_nf; ++f)
                CHECK(ref57_wave_frame_lel(f) == (f + 2u < init_nf ? EPD_WAVE_LEL_FULL_DEFAULT : EPD_WAVE_LEL_FAST));

            CHECK(ref57_wave_prepare_mode(0) == 0);
            uint32_t gc_nf = ref57_wave_get_frames();
            uint32_t base_nf = waveform_bin_reader_get_frames(tc, (WAVE_TABLE_MODE_T)0);
            CHECK(gc_nf > base_nf && ((gc_nf - base_nf) % 2u) == 0u);
            uint32_t rail = (gc_nf - base_nf) / 2u;
            uint32_t body_end = base_nf - 2u;
            if (tc == 28) CHECK(rail == 7u && gc_nf == 58u);
            int dc_ms_x10[256] = {0};
            for (uint32_t f = 0; f < gc_nf; ++f) {
                uint8_t lel = ref57_wave_frame_lel(f);
                bool expect_slow = (f < rail) || (f >= rail + body_end && f < rail + body_end + rail);
                CHECK(lel == (expect_slow ? EPD_WAVE_LEL_FULL_DEFAULT : EPD_WAVE_LEL_FAST));
                ref57_wave_fill_lut(lut_buf, f);
                int w_clks = (int)(388u + lel);
                for (unsigned i = 0; i < 256u; ++i) {
                    unsigned c = lut_buf[i] & 3u;
                    unsigned dst = i & 15u;
                    if (expect_slow && dst >= 1u && dst <= 14u) CHECK(c == 0u);
                    if (f >= gc_nf - 2u) CHECK(c == 0u);
                    if (c == 1u) dc_ms_x10[i] -= w_clks;
                    else if (c == 2u) dc_ms_x10[i] += w_clks;
                }
                if (f >= rail && f < rail + body_end) {
                    waveform_bin_reader_fill_lut(raw_buf, f - rail);
                    for (unsigned i = 0; i < 256u; ++i) {
                        unsigned dst = i & 15u;
                        if (dst >= 1u && dst <= 14u)
                            CHECK((lut_buf[i] & 3u) == ((raw_buf[i] >> 3) & 3u));
                    }
                }
            }
            CHECK(dc_ms_x10[0xff] == 0 && dc_ms_x10[0x00] == 0);
            CHECK(dc_ms_x10[0x0f] + dc_ms_x10[0xf0] == 0);
        }
        epd_wave_set_temperature(28);
    }

    /* 1b. Multi-temperature dynamic calibration for GL16 (Mode 5) & GL16_FAST (Mode 4):
     * verify balanced bipolar stiction-breaking erase, exact zero-DC closure across all
     * gray cycles, 2-frame trailing discharge, gray_repaint >= 6 C, and runtime VCOM CLI. */
    {
        uint32_t lut_buf[256], raw_buf[256];
        const int gl16_temps[] = {7, 10, 16, 19, 22, 25, 28, 31, 35, 40};
        for (unsigned ti = 0; ti < sizeof(gl16_temps) / sizeof(gl16_temps[0]); ++ti) {
            int tc = gl16_temps[ti];
            epd_wave_set_temperature(tc);
            CHECK(ref57_wave_prepare_mode(WAVE_MODE_PARTIAL) == 0);
            uint32_t nf = ref57_wave_get_frames();
            CHECK(nf >= 33u);
            CHECK(epd_wave_gray_repaint_indices() != NULL);
            int e_b[15] = {0}, e_w[15] = {0}, d_dc[15] = {0}, raw_e_dc[15] = {0};
            for (uint32_t f = 0; f < nf; ++f) {
                ref57_wave_fill_lut(lut_buf, f);
                for (unsigned g = 0; g < 15u; ++g) {
                    uint32_t ce = lut_buf[(g << 4) | 15u] & 3u;
                    uint32_t cd = lut_buf[0xf0u | g] & 3u;
                    if (f >= nf - 2u) CHECK(ce == 0u);
                    if (ce == 1u) ++e_b[g]; else if (ce == 2u) ++e_w[g];
                    if (cd == 1u) ++d_dc[g]; else if (cd == 2u) --d_dc[g];
                }
            }
            CHECK(waveform_bin_reader_get_frames(tc, WAVE_MODE_PARTIAL) == nf);
            for (uint32_t f = 0; f < nf; ++f) {
                waveform_bin_reader_fill_lut(raw_buf, f);
                for (unsigned g = 0; g < 15u; ++g) {
                    uint32_t ce = (raw_buf[(g << 4) | 15u] >> 3) & 3u;
                    if (ce == 1u) ++raw_e_dc[g]; else if (ce == 2u) --raw_e_dc[g];
                }
            }
            /* Every zone gets strong bipolar 0->F pre-shake (>= 8B) and exact vendor DC! */
            CHECK(e_b[0] >= 8 && e_w[0] > e_b[0]);
            if (tc >= 24 && tc < 38) {
                CHECK(e_b[0] == 12 && e_w[0] == 30); /* Full 42-frame window utilized */
                CHECK(e_b[12] == 12 && e_w[12] == 22); /* Bloom #CCCCCC card stronger erase */
                CHECK(e_b[14] == 14 && e_w[14] == 21); /* Bloom #EEEEEE gentle +3W boost */
            }
            for (unsigned g = 0; g < 15u; ++g)
                CHECK((e_b[g] - e_w[g]) == raw_e_dc[g]);
        }

        const int gl29_temps[] = {10, 13, 16, 19, 22, 25, 28, 31, 35, 40};
        for (unsigned ti = 0; ti < sizeof(gl29_temps) / sizeof(gl29_temps[0]); ++ti) {
            int tc = gl29_temps[ti];
            epd_wave_set_temperature(tc);
            CHECK(ref57_wave_prepare_mode(EPD_WAVE_GL16_FAST) == 0);
            uint32_t nf = ref57_wave_get_frames();
            CHECK(nf >= 29u && nf <= 56u);
            int e_b[15] = {0}, e_w[15] = {0}, d_dc[15] = {0};
            for (uint32_t f = 0; f < nf; ++f) {
                ref57_wave_fill_lut(lut_buf, f);
                for (unsigned g = 0; g < 15u; ++g) {
                    uint32_t ce = lut_buf[(g << 4) | 15u] & 3u;
                    uint32_t cd = lut_buf[0xf0u | g] & 3u;
                    if (ce == 1u) ++e_b[g]; else if (ce == 2u) ++e_w[g];
                    if (cd == 1u) ++d_dc[g]; else if (cd == 2u) --d_dc[g];
                }
            }
            CHECK(e_b[0] >= 3);
            if (tc == 22) {
                /* z=8 [21..24C): must achieve full shift=6 (no collapse to shift=3) */
                CHECK(e_b[0] == 3 && e_w[0] == 24);
                CHECK((e_w[8] - e_b[8]) >= 9 && (e_w[12] - e_b[12]) == 7);
                CHECK(e_b[12] == 10 && e_w[12] == 17);
            }
            if (tc == 28) {
                /* z=10 [27..30C): relaxed AA cap lets gray 9..12 use full 27-frame budget */
                CHECK(e_b[0] == 4 && e_w[0] == 22);
                CHECK(e_b[12] == 10 && e_w[12] == 17);
            }
            for (unsigned g = 0; g < 15u; ++g)
                CHECK((e_b[g] - e_w[g]) + d_dc[g] == 0);
        }
        epd_wave_set_temperature(28);
        /* Verify auto-promotion to Mode 5 GL16 on heavy dark->white erase without
         * altering the 20-refresh full cadence, while keeping consecutive dense
         * reader page turns on fast 29f GL16_FAST. */
        reset();
        if (!prepared_pixels) CHECK(epd_display_prepare_init());
        epd_wave_set_part_times(20);
        memset(mixed, 0xff, sizeof(mixed));
        /* 1) Small UI erase (< 4096 px): stays GL16_FAST (Mode 4, 29f). */
        for (unsigned i = 0; i < 1000u; ++i) {
            mixed[i] = 0x0f;
            epd_gray_mark(&frame_dirty, i);
        }
        epd_wave_submit_frame(EPD_DRAW_MODE_AUTO);
        {
            uint8_t px = 15;
            LCD_WriteMultiplePixels(&lcd, &px, 0, 0, 0, 0);
        }
        drain();
        CHECK(frame_succeeded && ref57_wave_get_selected_mode() == EPD_WAVE_GL16_FAST);
        CHECK(auto_gl16_hits == 0u && last_erased_white == 1000u);

        /* 2) Heavy UI erase (>= 4096 px, e.g. Reader->Bookshelf or WLAN->Password):
         * promotes automatically to Mode 5 GL16 (48f @ default 22 C z=8) with zero full-screen flash. */
        for (unsigned i = 0; i < 6000u; ++i) {
            mixed[i] = (i & 1u) ? 0x0fu : 0x8fu;
            epd_gray_mark(&frame_dirty, i);
        }
        epd_wave_submit_frame(EPD_DRAW_MODE_AUTO);
        {
            /* Covered untouched black pixel at (0,0) must stay HOLD (no gray_repaint flash!). */
            mixed[at(0)] = 0x00u;
            uint8_t px = 0;
            LCD_WriteMultiplePixels(&lcd, &px, 0, 0, 0, 0);
        }
        CHECK(ref57_wave_get_selected_mode() == WAVE_MODE_PARTIAL &&
              epd_wave_gray_repaint_indices() == NULL && mixed[at(0)] == 0x00u);
        for (uint32_t f = 0; f < ref57_wave_get_frames(); ++f) {
            ref57_wave_fill_lut(lut_buf, f);
            CHECK((lut_buf[0x00u] & 3u) == 0u);
        }
        drain();
        CHECK(frame_succeeded && ref57_wave_get_selected_mode() == WAVE_MODE_PARTIAL);
        CHECK(auto_gl16_hits == 1u && last_erased_white == 6000u &&
              panel_stats.frame_count + panel_stats.skipped_frames == 48u &&
              mixed[at(0)] == 0x00u);
        mixed[at(0)] = 0xffu;

        /* 3) Consecutive dense reader turn (erased ~ drawn): stays fast 29f GL16_FAST. */
        for (unsigned i = 0; i < 20000u; ++i) {
            mixed[i] = 0x0fu;
            epd_gray_mark(&frame_dirty, i);
        }
        for (unsigned i = 20000u; i < 40000u; ++i) {
            mixed[i] = 0xf0u;
            epd_gray_mark(&frame_dirty, i);
        }
        epd_display_stage_frame(NULL, 0, EPD_FRAME_READER_TURN);
        epd_wave_submit_frame(EPD_DRAW_MODE_AUTO);
        {
            uint8_t px = 15;
            LCD_WriteMultiplePixels(&lcd, &px, 0, 0, 0, 0);
        }
        drain();
        CHECK(frame_succeeded && ref57_wave_get_selected_mode() == EPD_WAVE_GL16_FAST);
        CHECK(auto_gl16_hits == 1u && last_erased_white == 20000u && last_drawn_dark == 20000u);

        /* 4) Consecutive reader turn to sparse chapter-end page (erased >= 2*drawn):
         * promotes to Mode 5 GL16 to clear the newly exposed white void. */
        for (unsigned i = 0; i < 20000u; ++i) {
            mixed[i] = 0x0fu;
            epd_gray_mark(&frame_dirty, i);
        }
        for (unsigned i = 20000u; i < 24000u; ++i) {
            mixed[i] = 0xf0u;
            epd_gray_mark(&frame_dirty, i);
        }
        epd_display_stage_frame(NULL, 0, EPD_FRAME_READER_TURN);
        epd_wave_submit_frame(EPD_DRAW_MODE_AUTO);
        {
            uint8_t px = 15;
            LCD_WriteMultiplePixels(&lcd, &px, 0, 0, 0, 0);
        }
        drain();
        CHECK(frame_succeeded && ref57_wave_get_selected_mode() == WAVE_MODE_PARTIAL);
        CHECK(auto_gl16_hits == 2u && last_erased_white == 20000u && last_drawn_dark == 4000u);

        /* 5) Verify SF32LB57X keeps fixed 21 C (broken TSEN disabled). */
        epd_sample_ambient_temp(true);
        epd_sample_ambient_temp(false);
        CHECK(epd_wave_get_temperature() == 21 && epd_wave_get_tempzone() == 8);

        /* Verify epd_wave_tune vcom and epd_vcom burn commands update mock PMIC safely when idle. */
        char *vcom_set[] = {"epd_wave_tune", "vcom", "1950"};
        epd_wave_tune(3, vcom_set);
        CHECK(tps_get_vcom() == 1950);
        char *vcom_bad[] = {"epd_wave_tune", "vcom", "999"};
        epd_wave_tune(3, vcom_bad);
        CHECK(tps_get_vcom() == 1950);
        char *vcom_burn[] = {"epd_vcom", "burn", "2050"};
        epd_vcom(3, vcom_burn);
        bool eep_ok = false;
        CHECK(tps_get_vcom() == 2050 && tps_get_eeprom_vcom(&eep_ok) == 2050 && eep_ok);
        mock_eeprom_valid = false; mock_eeprom_vcom_mv = 1250; mock_vcom_mv = 2100;
    }

    /* 2. Strict zero-DC bipolar DU_FAST (12B / 2B+14W = 17 ph) and A2_ULTRA (4B / 3B+7W = 11 ph):
     * verify Sigma-DC == 0 across 14 C / 28 C / 40 C, trailing HOLD trim, mandatory all-HOLD
     * discharge, <10 C cold fallback, >=36 C warm scaling, zero-DC bipolar landing polish,
     * and cumulative depolarization GC16 auto-promotion. */
    reset();
    memset(mixed, 0xff, sizeof(mixed));
    uint32_t check_lut[256];
    const int test_temps[] = {14, 28, 40};
    for (unsigned ti = 0; ti < 3u; ++ti) {
        epd_wave_set_temperature(test_temps[ti]);
        for (int m = EPD_WAVE_DU_FAST; m <= EPD_WAVE_A2_ULTRA; ++m) {
            CHECK(ref57_wave_prepare_mode(m) == 0);
            uint32_t nf = ref57_wave_get_frames();
            CHECK(nf >= 6u);
            int dc_wb = 0, dc_bw = 0;
            for (uint32_t f = 0; f < nf; ++f) {
                ref57_wave_fill_lut(check_lut, f);
                uint32_t c_wb = check_lut[0xf0] & 3u, c_bw = check_lut[0x0f] & 3u;
                if (f + 1u == nf) {
                    for (unsigned i = 0; i < 256u; ++i) CHECK((check_lut[i] & 3u) == 0u);
                }
                if (c_wb == 1u) ++dc_wb; else if (c_wb == 2u) --dc_wb;
                if (c_bw == 1u) ++dc_bw; else if (c_bw == 2u) --dc_bw;
            }
            CHECK(dc_wb > 0 && dc_bw < 0 && dc_wb + dc_bw == 0); /* Strict Sigma-DC == 0! */
        }
    }
    epd_wave_set_temperature(28);
    request(0, 0, EPD_DRAW_MODE_FAST);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == EPD_WAVE_DU_FAST);
    /* W->B only takes 12B + 1 HOLD = 13 phases (4 trailing HOLDs trimmed automatically). */
    CHECK(panel_stats.frame_count == 13 && panel_stats.skipped_frames == 4);
    int bw_b = 0, bw_w = 0, wb_b = 0;
    for (uint32_t f = 0; f < 17u; ++f) {
        ref57_wave_fill_lut(check_lut, f);
        uint32_t c_bw = check_lut[0x0f] & 3u, c_wb = check_lut[0xf0] & 3u;
        if (f == 16u) {
            for (unsigned i = 0; i < 256u; ++i) CHECK((check_lut[i] & 3u) == 0u);
        }
        if (c_bw == 1u) ++bw_b; else if (c_bw == 2u) ++bw_w;
        if (c_wb == 1u) ++wb_b;
    }
    CHECK(bw_b == 2 && bw_w == 14 && wb_b == 12 && wb_b + bw_b - bw_w == 0);

    /* B->W via A2_ULTRA runs bipolar 3B + 7W + 1 HOLD = 11 phases (net -4 == -(4B)) and records polish. */
    if (!fast_erased_mask) CHECK(epd_display_prepare_init());
    request(0, 15, EPD_DRAW_MODE_A2);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == EPD_WAVE_A2_ULTRA);
    CHECK(panel_stats.frame_count == 11 && panel_stats.skipped_frames == 0);
    CHECK(fast_polish_pending && mixed[at(0)] == 0xff);
    ref57_wave_fill_lut(check_lut, 10u);
    for (unsigned i = 0; i < 256u; ++i) CHECK((check_lut[i] & 3u) == 0u);

    /* Subsequent pure settle frame promotes to GL16 (zero full-screen flash) and runs
     * vendor-calibrated strict zero-DC bipolar polish (+18B/-18W + 1 HOLD = 37 phases @ 28C). */
    unsigned before_completed = panel_stats.completed;
    request(0, 15, EPD_DRAW_MODE_AUTO);
    CHECK(mixed[at(0)] == 0x0f && polish_slot == 0x0f && !fast_polish_pending);
    int pol_dc = 0;
    unsigned pol_b = 0, pol_w = 0;
    uint32_t pol_total = ref57_wave_get_frames();
    for (uint32_t f = 0; f < pol_total; ++f) {
        epd_wave_table_fill_lut(check_lut, f);
        apply_polish_lut_override(check_lut, f);
        uint32_t c = check_lut[polish_slot] & 3u;
        if (c == 1u) { ++pol_b; ++pol_dc; } else if (c == 2u) { ++pol_w; --pol_dc; }
    }
    CHECK(pol_b == 18 && pol_w == 18 && pol_dc == 0); /* Strict Sigma-DC == 0 vendor 18B/18W polish! */
    drain();
    CHECK(frame_succeeded && panel_stats.completed == before_completed + 1 &&
          ref57_wave_get_selected_mode() == 5 &&
          panel_stats.frame_count == 37 && mixed[at(0)] == 0xff && polish_slot == 0);

    /* Mixed settle (real pixel change + fast-erased polish) picks a free polish slot (0xEF)
     * without disturbing real transitions or flashing untouched covered black pixels. */
    request(1, 0, EPD_DRAW_MODE_A2); drain();
    request(1, 15, EPD_DRAW_MODE_A2); drain();
    CHECK(fast_polish_pending && mixed[at(1)] == 0xff);
    mixed[at(3)] = 0x00u;
    epd_gray_cover_span(frame_coverage, &coverage_dirty, at(3), 1u);
    request(2, 0, EPD_DRAW_MODE_AUTO); /* Real W->B on pixel 2 + polish on pixel 1! */
    CHECK(polish_slot == 0xef && mixed[at(1)] == 0xef && mixed[at(2)] == 0xf0 &&
          epd_wave_gray_repaint_indices() == NULL && mixed[at(3)] == 0x00u);
    for (uint32_t f = 0; f < ref57_wave_get_frames(); ++f) {
        epd_wave_table_fill_lut(check_lut, f);
        apply_polish_lut_override(check_lut, f);
        CHECK((check_lut[0x00u] & 3u) == 0u);
    }
    drain();
    CHECK(frame_succeeded && mixed[at(1)] == 0xff && mixed[at(2)] == 0x00 &&
          mixed[at(3)] == 0x00u && polish_slot == 0);

    /* Cold (<10 C) auto-fallback from A2_ULTRA to vendor DU (Mode 1). */
    epd_wave_set_temperature(5);
    request(0, 0, EPD_DRAW_MODE_A2);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == 1);
    CHECK(panel_stats.frame_count + panel_stats.skipped_frames == 58);

    /* Warm (>=36 C) scaling keeps strict zero-DC: 4B vs 2B+6W -> 2+6+1=9 phases. */
    epd_wave_set_temperature(38);
    request(0, 15, EPD_DRAW_MODE_A2);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == EPD_WAVE_A2_ULTRA);
    CHECK(panel_stats.frame_count == 9 && ref57_wave_polish_half_phases() == 12);
    epd_wave_set_temperature(28);
    CHECK(ref57_wave_polish_half_phases() == 18);
    clear_fast_polish();

    /* Cumulative depolarization guard: reaching threshold promotes next calm settle to GC16. */
    fast_depol_budget = 0;
    fast_depol_threshold = 3;
    request(0, 0, EPD_DRAW_MODE_A2); drain();
    request(0, 15, EPD_DRAW_MODE_A2); drain();
    request(0, 0, EPD_DRAW_MODE_A2); drain();
    CHECK(fast_depol_budget == 3);
    request(0, 15, EPD_DRAW_MODE_AUTO);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == 0 && fast_depol_budget == 0);
    fast_depol_threshold = EPD_DEPOL_THRESHOLD_DEFAULT;

    /* 3. ACTIVE_VCOM short keepalive + STANDBY_HOT + epd_panel_sleep(). */
    reset();
    epd_display_set_rail_keepalive_ms(1250);
    epd_display_set_vcom_keepalive_ms(150);
    request(0, 0, EPD_DRAW_MODE_A2);
    drain();
    CHECK(frame_succeeded && powered && vcom_active && rail_idle_timer->armed && rail_idle_timer->period == 150);
    request(1, 0, EPD_DRAW_MODE_A2);
    CHECK(vcom_resumes == 0 && power_ons == 1 && power_good_waits == 1);
    drain();
    /* First timer expiry drops VCOM and re-arms remaining rail keepalive (1100 ms). */
    expire_rail_timer();
    CHECK(vcom_timeout_req && powered && vcom_active);
    pump_finish();
    CHECK(powered && !vcom_active && rail_idle_timer->armed && rail_idle_timer->period == 1100);
    /* Second timer expiry enters STANDBY_HOT (rails off, WAKEUP stays high). */
    expire_rail_timer();
    CHECK(idle_poweroff_req && powered);
    pump_finish();
    CHECK(!powered && epd_panel_idle() && standby_offs == 1 && mock_tps_standby);
    /* Deep sleep hook drops STANDBY_HOT to COLD_SLEEP immediately. */
    epd_panel_sleep();
    CHECK(!mock_tps_standby && standby_drops == 1);
    puts("PASS: P0.5 GL16_FAST preshake default, asymmetric DU_FAST/A2_ULTRA, automatic settle polish, ACTIVE_VCOM and STANDBY_HOT");

    /* 4. 85.4 Hz Pipelined Ring-LUT engine (30-42+ Hz animation):
     * verify 240-state bijection, diagonal 16-gray preservation, overlapping
     * multi-epoch drives, mid-flight reversal, wraparound retirement, and polish. */
    reset();
    if (!fast_erased_mask) CHECK(epd_display_prepare_init());
    /* Verify bijection: every non-diagonal index 0..239 produces a unique non-diagonal byte. */
    uint8_t seen[256] = {0};
    for (uint32_t i = 0; i < 240u; ++i) {
        uint8_t code = pipe_encode_idx(i);
        CHECK((code >> 4) != (code & 15u));
        CHECK(!seen[code]);
        seen[code] = 1;
    }
    /* Set up screen: white everywhere, mid-gray 0x55 at (2, 0) untouched, black at (1, 0). */
    memset(mixed, 0xff, sizeof(mixed));
    mixed[0] = 0xff; /* landscape (0,0) white */
    mixed[1] = 0x00; /* landscape (1,0) black */
    mixed[2] = 0x55; /* landscape (2,0) untouched mid-gray */
    epd_display_set_rail_keepalive_ms(1250);
    epd_display_set_vcom_keepalive_ms(150);
    CHECK(epd_display_pipe_begin(4, 7, 0));
    CHECK(epd_display_pipe_active() && pipe_subframe == 0);
    /* Inject pixel (0,0) -> BLACK at birth_sf=1 (landscape). */
    uint8_t black_px = 0x00, white_px = 0xff;
    epd_display_pipe_l8_landscape(&black_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    CHECK(mixed[0] == pipe_encode_b(1) && (lut[mixed[0]] & 3u) == 0u); /* HOLD during sf=0! */
    /* Advance to sf=1 -> pixel (0,0) starts BLACK drive (age 0 < 4). */
    eof(); CHECK(pipe_subframe == 1 && (lut[mixed[0]] & 3u) == 1u);
    /* Advance to sf=2 -> inject pixel (1,0) -> WHITE at birth_sf=3 while (0,0) is STILL driving BLACK! */
    eof(); CHECK(pipe_subframe == 2 && (lut[mixed[0]] & 3u) == 1u);
    epd_display_pipe_l8_landscape(&white_px, 1, 1, 0, 1, 0);
    epd_display_pipe_commit();
    CHECK(mixed[1] == pipe_encode_w(3) && fast_polish_pending);
    /* sf=3: BOTH pixels active simultaneously! (0,0) is BLACK (age 2), (1,0) is WHITE (age 0), (2,0) is HOLD! */
    eof(); CHECK(pipe_subframe == 3 && (lut[mixed[0]] & 3u) == 1u &&
                 (lut[mixed[1]] & 3u) == 2u && (lut[mixed[2]] & 3u) == 0u);
    /* Mid-flight rail-convergent reversal on (0,0): after 3 +B pulses (sf=1,2,3),
     * S-curve reversal (2*3+2 = 8 >= qw=7) immediately launches full 7 -W pulses! */
    epd_display_pipe_l8_landscape(&white_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    CHECK(mixed[0] == pipe_encode_w(4u));
    eof(); CHECK(pipe_subframe == 4 && (lut[mixed[0]] & 3u) == 2u && (lut[mixed[1]] & 3u) == 2u);
    /* Request clean stop and drain tail cleanly. */
    epd_display_pipe_request_stop(true);
    unsigned guard = 0;
    while (epd_display_pipe_active()) {
        CHECK(++guard < 40);
        if (!finishing) eof();
        else pump_finish();
    }
    CHECK(frame_succeeded && !pipe_active && mixed[0] == 0xff && mixed[1] == 0xff && mixed[2] == 0x55);
    CHECK(fast_polish_pending && panel_stats.last_mode == EPD_STATS_PIPE);
    /* Next GL16_FAST settle frame automatically polishes the erased pixels (0,0) & (1,0)
     * with strict zero-DC bipolar +6B/-6W (0xEF slot, leaving (2,0) = 0x55)! */
    request(3, 15, EPD_DRAW_MODE_AUTO);
    CHECK(polish_slot == 0x0f && mixed[0] == 0x0f && mixed[1] == 0x0f && mixed[2] == 0x55 && !fast_polish_pending);
    drain();
    CHECK(frame_succeeded && ref57_wave_get_selected_mode() == 5 && panel_stats.frame_count == 37 &&
          mixed[0] == 0xff && mixed[1] == 0xff && mixed[2] == 0x55);
    /* Verify strict zero-DC default pipeline (4B vs 3B+7W -> Sigma-DC == 0), instant
     * Coulomb-balanced mid-flight W->B->W reversal (+2B immediately reverses with -2W -> 0 DC!),
     * eager wrap-proof retirement across > 2*PIPE_EPOCHS (140 subframes) with zero wraparound
     * re-fire, and auto-idle watchdog! */
    memset(mixed, 0xff, sizeof(mixed));
    CHECK(epd_display_pipe_begin(0, 0, 0));
    CHECK(pipe_drive_b == 4 && pipe_drive_w == 7 && pipe_pre_b == 3 &&
          (int)pipe_drive_b + (int)pipe_pre_b - (int)pipe_drive_w == 0);
    epd_display_pipe_l8_landscape(&black_px, 1, 0, 0, 0, 0); /* birth=1 */
    epd_display_pipe_commit();
    unsigned tot_b = 0, tot_w = 0;
    eof(); CHECK(pipe_subframe == 1 && (lut[mixed[0]] & 3u) == 1u); ++tot_b; /* +1B */
    eof(); CHECK(pipe_subframe == 2 && (lut[mixed[0]] & 3u) == 1u); ++tot_b; /* +2B */
    /* Reverse to WHITE at sf=2: S-curve rail-convergent reversal launches W_END for
     * 2*2 + 2 = 6 -W pulses from birth_e=3 (sf=3..8) straight into the 0xFF white stop! */
    epd_display_pipe_l8_landscape(&white_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    CHECK(mixed[0] == pipe_encode_w_end((3u + 6u) % PIPE_EPOCHS));
    for (unsigned s = 3; s <= 12; ++s) {
        eof();
        epd_display_pipe_commit();
        uint32_t c = lut[mixed[0]] & 3u;
        if (c == 1u) ++tot_b; else if (c == 2u) ++tot_w;
    }
    CHECK(tot_b == 2u && tot_w == 6u && mixed[0] == 0xffu);
    /* Continue committing well past 2 * PIPE_EPOCHS (140 subframes): pixel (0,0) must stay
     * cleanly retired at 0xff and NEVER wrap around to re-fire! */
    epd_display_pipe_l8_landscape(&black_px, 1, 1, 0, 1, 0);
    epd_display_pipe_commit();
    for (unsigned s = 13; s <= 140; ++s) {
        eof();
        if ((s % 10u) == 0u) {
            uint8_t toggle = ((s / 10u) & 1u) ? 0x00u : 0xffu;
            epd_display_pipe_l8_landscape(&toggle, 1, 2, 0, 2, 0);
            epd_display_pipe_commit();
        }
        CHECK(mixed[0] == 0xffu && (lut[mixed[0]] & 3u) == 0u);
    }
    /* Do NOT call pipe_request_stop: verify auto-idle watchdog shuts pipeline down cleanly (< PIPE_EPOCHS)! */
    uint32_t last_commit = pipe_last_commit_sf;
    unsigned idle_guard = 0;
    while (epd_display_pipe_active()) {
        CHECK(++idle_guard < 140);
        if (!finishing) eof();
        else pump_finish();
    }
    CHECK(frame_succeeded && !pipe_active && pipe_subframe <= last_commit + PIPE_IDLE_SUBFRAMES + 4u);
    /* Verify 1-bpp portrait shadow XOR fast-path (unaligned + multi-word + skip + flip). */
    memset(mixed, 0xff, sizeof(mixed));
    CHECK(epd_display_pipe_begin(4, 7, 0));
    uint8_t prow[70];
    memset(prow, 0xff, sizeof(prow));
    prow[0] = 0x00; prow[33] = 0x00; prow[69] = 0x00;
    epd_display_pipe_l8_portrait(prow, 70, 5, 10, 74, 10);
    epd_display_pipe_commit();
    CHECK(mixed[(PANEL_HEIGHT - 1u - 5u) * PANEL_WIDTH + 10u] == pipe_encode_b(1));
    CHECK(mixed[(PANEL_HEIGHT - 1u - 38u) * PANEL_WIDTH + 10u] == pipe_encode_b(1));
    CHECK(mixed[(PANEL_HEIGHT - 1u - 74u) * PANEL_WIDTH + 10u] == pipe_encode_b(1));
    CHECK(mixed[(PANEL_HEIGHT - 1u - 6u) * PANEL_WIDTH + 10u] == 0xff);
    eof();
    /* Flip x=38 back to white at sf=1 (after 1 +B pulse) -> pre==0 emits full W_END (7W)
     * from birth_e=2 (zero partial-gray ghosting), then flipping back to black restores B_END! */
    prow[33] = 0xff;
    epd_display_pipe_l8_portrait(prow, 70, 5, 10, 74, 10);
    epd_display_pipe_commit();
    uint32_t idx38 = (PANEL_HEIGHT - 1u - 38u) * PANEL_WIDTH + 10u;
    CHECK(mixed[(PANEL_HEIGHT - 1u - 5u) * PANEL_WIDTH + 10u] == pipe_encode_b(1));
    CHECK(mixed[idx38] == pipe_encode_w(2));
    /* Flipping x=38 back to black restores B_END into the 0x00 black stop! */
    prow[33] = 0x00;
    epd_display_pipe_l8_portrait(prow, 70, 5, 10, 74, 10);
    epd_display_pipe_commit();
    CHECK(mixed[idx38] == pipe_encode_b(2));
    epd_display_pipe_request_stop(false);
    guard = 0;
    while (epd_display_pipe_active()) {
        CHECK(++guard < 40);
        if (!finishing) eof();
        else pump_finish();
    }
    CHECK(frame_succeeded && mixed[(PANEL_HEIGHT - 1u - 5u) * PANEL_WIDTH + 10u] == 0x00 &&
          mixed[(PANEL_HEIGHT - 1u - 38u) * PANEL_WIDTH + 10u] == 0x00 &&
          mixed[(PANEL_HEIGHT - 1u - 74u) * PANEL_WIDTH + 10u] == 0x00);
    /* Verify pipe_request_stop(false) preserves fast_polish_pending for later GL16 settle! */
    clear_fast_polish();
    mixed[0] = 0x00u;
    CHECK(epd_display_pipe_begin(0, 0, 0));
    epd_display_pipe_l8_landscape(&white_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    epd_display_pipe_request_stop(false);
    guard = 0;
    while (epd_display_pipe_active()) {
        CHECK(++guard < 40);
        if (!finishing) eof();
        else pump_finish();
    }
    CHECK(frame_succeeded && fast_polish_pending);
    if (!prepared_pixels) CHECK(epd_display_prepare_init());
    /* Non-white gray target (#EEEEEE -> gray 14) on a fast-erased pixel must
     * re-seed source to 0 (0x0e full W->B->gray reset), not stay 0xfe! */
    fast_depol_budget = 0u;
    uint8_t surface_low = 0xeeu;
    epd_display_prepare_l8_landscape(&surface_low, 1, 0, 0, 0, 0);
    prepared_mode = EPD_DRAW_MODE_AUTO;
    prepared_busy = prepared_in_flight = true;
    LCD_WriteMultiplePixels(&lcd, (const uint8_t *)&prepared_token, 0, 0, 0, 0);
    CHECK(mixed[0] == 0x0eu && !fast_polish_pending);
    drain();
    CHECK(prepared_complete(prepared_lcd, &prepared_token) == RT_EOK);
    CHECK(frame_succeeded && mixed[0] == 0xeeu);
    /* Mid-flight W->B reversal during pre_b must launch full black drive (not retire to 0x00). */
    memset(mixed, 0xff, sizeof(mixed));
    CHECK(epd_display_pipe_begin(12, 14, 2));
    CHECK(pipe_drive_b == 12 && pipe_drive_w == 14 && pipe_pre_b == 2);
    epd_display_pipe_l8_landscape(&black_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    eof(); /* sf=1: 1 subframe of +B */
    epd_display_pipe_l8_landscape(&white_px, 1, 0, 0, 0, 0); /* birth=2 */
    epd_display_pipe_commit();
    eof(); /* sf=2: inside pre_b */
    eof(); /* sf=3: elapsed=1 < pre_b=2 */
    epd_display_pipe_l8_landscape(&black_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    CHECK(mixed[0] != 0x00u && (mixed[0] >> 4) != (mixed[0] & 15u));
    CHECK(!epd_display_can_prepare() && !epd_display_can_direct());
    epd_display_pipe_abort();
    /* Aborting pipe allows overlapping next-screen preparation into prepared_pixels
     * while direct_ready stays false until pipe_active clears. */
    CHECK(epd_display_can_prepare() && !epd_display_can_direct());
    uint8_t prep_px = 0x00u;
    epd_display_prepare_l8_landscape(&prep_px, 1, 2, 0, 2, 0);
    while (epd_display_pipe_active()) {
        if (!finishing) eof();
        else pump_finish();
    }
    CHECK(frame_succeeded && mixed[0] == 0x88u);
    prepared_mode = EPD_DRAW_MODE_FAST;
    prepared_busy = prepared_in_flight = true;
    LCD_WriteMultiplePixels(&lcd, (const uint8_t *)&prepared_token, 0, 0, 0, 0);
    drain();
    CHECK(prepared_complete(prepared_lcd, &prepared_token) == RT_EOK);
    CHECK(frame_succeeded && mixed[2] == 0x00u);
    clear_fast_polish();
    /* Verify P0-2 (can_prepare/panel_idle false while pipe_active) and P0-3 (cross-thread
     * ingest barrier waits for pipe_ingest_busy==0 before retiring mixed[] or freeing pipe_tiles). */
    if (!prepared_pixels) CHECK(epd_display_prepare_init());
    CHECK(epd_display_can_prepare());
    memset(mixed, 0xff, sizeof(mixed));
    CHECK(epd_display_pipe_begin(0, 0, 0));
    CHECK(!epd_display_can_prepare() && !epd_display_can_direct() && !epd_panel_idle());
    CHECK(pipe_tiles != NULL && !pipe_closing && pipe_ingest_busy == 0u);
    epd_display_pipe_l8_landscape(&black_px, 1, 1, 0, 1, 0);
    epd_display_pipe_commit();
    ingest_barrier_idx = 1u;
    CHECK(mixed[ingest_barrier_idx] != 0x00u);
    epd_display_pipe_request_stop(false);
    while (!finishing) eof();
    ingest_barrier_spins = 0u;
    pipe_ingest_busy = 1u;
    delay_hook = complete_inflight_ingest;
    pump_finish();
    CHECK(!delay_hook && ingest_barrier_spins == 2u && !pipe_active && !pipe_closing &&
          pipe_tiles == NULL && pipe_ingest_busy == 0u && mixed[ingest_barrier_idx] == 0x00u);
    CHECK(epd_display_can_prepare());
    /* Verify epd_display_clear_fast_polish() suppresses drag-trail black polish on
     * the upcoming GL16_FAST settle frame without breaking subsequent pipe polish. */
    fast_depol_budget = 0u;
    memset(mixed, 0x00, sizeof(mixed));
    mixed[0] = 0x00u; mixed[at(1)] = 0xffu;
    CHECK(epd_display_pipe_begin(0, 0, 0));
    epd_display_pipe_l8_landscape(&white_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    epd_display_pipe_request_stop(true);
    while (epd_display_pipe_active()) {
        if (!finishing) eof();
        else pump_finish();
    }
    CHECK(frame_succeeded && fast_polish_pending && mixed[0] == 0xffu);
    epd_display_clear_fast_polish();
    request(1, 0, EPD_DRAW_MODE_AUTO);
    CHECK(ref57_wave_get_selected_mode() == EPD_WAVE_GL16_FAST &&
          polish_slot == 0u && !fast_polish_pending && !clear_polish_req);
    drain();
    CHECK(frame_succeeded && mixed[at(1)] == 0x00u);
    /* Verify clear_polish_req does not leak into a subsequent pipe animation session. */
    mixed[0] = 0x00u;
    epd_display_clear_fast_polish();
    CHECK(epd_display_pipe_begin(0, 0, 0));
    CHECK(!clear_polish_req && !fast_polish_pending);
    epd_display_pipe_l8_landscape(&white_px, 1, 0, 0, 0, 0);
    epd_display_pipe_commit();
    epd_display_pipe_request_stop(true);
    while (epd_display_pipe_active()) {
        if (!finishing) eof();
        else pump_finish();
    }
    CHECK(frame_succeeded && fast_polish_pending && mixed[0] == 0xffu);
    clear_fast_polish();

    /* Verify 8x8 Bayer ordered dithering (portrait + landscape) and direct capsule stroke:
     * 1) pure white (255) & pure black (0) preserve uniform tiles;
     * 2) mid-gray (128) dithers to ~50% black / 50% white in an 8x8 tile;
     * 3) changing a 32x32 tile from gray=160 to gray=210 is NOT skipped by pipe_tiles;
     * 4) direct capsule stroke draws exact rounded segment without corrupting neighboring pixels. */
    {
        uint8_t tile_gray[32 * 32];
        memset(mixed, 0xff, sizeof(mixed));
        CHECK(epd_display_pipe_begin(0, 0, 0)); /* A2_ULTRA Turbo default: 4B/7W+3pre */
        CHECK(pipe_drive_b == 4u && pipe_drive_w == 7u && pipe_pre_b == 3u);
        epd_display_pipe_set_dither(true);
        memset(tile_gray, 128u, sizeof(tile_gray));
        epd_display_pipe_l8_portrait(tile_gray, 32u, 0, 0, 31, 31);
        epd_display_pipe_commit();
        /* Count black-launching vs white pixels in the 32x32 portrait tile (1024 px -> exactly 512 black). */
        unsigned black_128 = 0u;
        for (unsigned x = 0; x < 32; ++x)
            for (unsigned y = 0; y < 32; ++y)
                if (mixed[(PANEL_HEIGHT - 1u - x) * PANEL_WIDTH + y] != 0xffu) ++black_128;
        CHECK(black_128 == 512u);
        /* Raise gray to 208 (>128, both >128 in MSB!) — dither tile cache MUST detect change and lighten pixels. */
        memset(tile_gray, 208u, sizeof(tile_gray));
        epd_display_pipe_l8_portrait(tile_gray, 32u, 0, 0, 31, 31);
        epd_display_pipe_commit();
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) eof();
            else pump_finish();
        }
        unsigned black_208 = 0u;
        for (unsigned x = 0; x < 32; ++x)
            for (unsigned y = 0; y < 32; ++y)
                if (mixed[(PANEL_HEIGHT - 1u - x) * PANEL_WIDTH + y] == 0x00u) ++black_208;
        /* For 208: thresholds > 208 in 2..254 step 4 are 210,214,...,254 -> 12/64 black -> 192/1024 black. */
        CHECK(black_208 == 192u);
        /* Direct capsule stroke in portrait mode: horizontal segment (40,40)->(60,40), radius=3. */
        memset(mixed, 0xff, sizeof(mixed));
        CHECK(epd_display_pipe_begin(0, 0, 0));
        epd_display_pipe_stroke_portrait(40, 40, 60, 40, 3, false, 0, 0, PANEL_HEIGHT - 1, PANEL_WIDTH - 1);
        epd_display_pipe_commit();
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) eof();
            else pump_finish();
        }
        CHECK(mixed[(PANEL_HEIGHT - 1u - 50u) * PANEL_WIDTH + 40u] == 0x00u);
        CHECK(mixed[(PANEL_HEIGHT - 1u - 50u) * PANEL_WIDTH + 43u] == 0x00u);
        CHECK(mixed[(PANEL_HEIGHT - 1u - 50u) * PANEL_WIDTH + 44u] == 0xffu);
        CHECK(mixed[(PANEL_HEIGHT - 1u - 37u) * PANEL_WIDTH + 40u] == 0x00u);
        CHECK(mixed[(PANEL_HEIGHT - 1u - 36u) * PANEL_WIDTH + 40u] == 0xffu);
        clear_fast_polish();

        /* Full-rail vendor Mode 6 pipeline (18B / 18W / 0pre): 0 ms pre-flash on
         * erase, strictly zero-DC, and saturates white rail without dirtying fast_polish_pending. */
        memset(mixed, 0x00, sizeof(mixed));
        mixed[1] = 0xffu;
        CHECK(epd_display_pipe_begin(18, 18, 0));
        CHECK(pipe_drive_b == 18u && pipe_drive_w == 18u && pipe_pre_b == 0u);
        uint8_t px_wb[2] = {0xffu, 0x00u};
        epd_display_pipe_l8_landscape(px_wb, 2, 0, 0, 1, 0);
        epd_display_pipe_commit();
        epd_display_pipe_request_stop(false);
        unsigned w_drives = 0u, b_drives = 0u;
        while (epd_display_pipe_active()) {
            if (!finishing) {
                uint32_t c0 = lut[mixed[0]] & 3u;
                uint32_t c1 = lut[mixed[1]] & 3u;
                CHECK(c0 != 1u); /* Zero black pre-pulse on B->W erase! */
                CHECK(c1 != 2u); /* Zero white pre-pulse on W->B draw! */
                if (c0 == 2u) ++w_drives;
                if (c1 == 1u) ++b_drives;
                eof();
            } else {
                pump_finish();
            }
        }
        CHECK(frame_succeeded && w_drives == 18u && b_drives == 18u &&
              mixed[0] == 0xffu && mixed[1] == 0x00u && !fast_polish_pending);

        /* 4-Band Rail-Convergent End-Epoch Production Profile (18B draw, 4B+22W erase):
         * 1) Proportional W_END (6W from birth_e, 0 pre) on light antialiased gray (0xCC -> W)
         * 2) 0-overdrive settle on near-black (0x11 -> B)
         * 3) Full W_PRE (4B+22W) on dark gray (0x55 -> W)
         * 4) Moving 2 px border (W -> +2B -> -6W = 70 ms into 0xFF white stop, ZERO scratches!)
         * 5) Overlapping/wiggled Page B text (0x00 -> W_PRE -> B):
         *    - Interrupted during pre_b (age=2, age_at_birth=3 <= 4) -> settles 0x00 in 0 ms!
         *    - Interrupted early in -W (age=6, w_fired=3) -> 8 +B pulses (93 ms, NOT 0!)
         *    - Interrupted deep in -W (age=11, w_fired=8) -> full 18 +B pulses!
         * 6) Async hardware DMA delta=2 check: B_END(20) reversed at cur_e=1 (birth_e=3) emits
         *    4 -W pulses (NEVER cancels to 0xFF while PSRAM fires +1B on sf=2!)
         * 7) Zero-flash post-pipe rail-clamp settle: pure -10W on white (0 +B flash!) & pure
         *    +10B on black (0 -W blink!) inside GL16_FAST with polish_slot == 0! */
        memset(mixed, 0xff, sizeof(mixed));
        mixed[0] = 0xccu; /* light gray -> W: proportional W_END (6W, 0 pre) */
        mixed[1] = 0x11u; /* near-black -> B: settle 0x00 directly (0 overdrive) */
        mixed[2] = 0x55u; /* dark gray  -> W: full W_PRE (4B+22W) */
        mixed[3] = 0xffu; /* moving 2 px border: W -> +2B -> -6W into 0xFF stop! */
        mixed[4] = 0x00u; /* text hit during pre_b -> 0x00 in 0 ms! */
        mixed[5] = 0x00u; /* text hit at age=6 (w_fired=3) -> +8B into 0x00 stop! */
        mixed[6] = 0x00u; /* text hit at age=11 (w_fired=8) -> full +18B! */
        CHECK(epd_display_pipe_begin(18, 22, 4));
        CHECK(pipe_drive_b == 18u && pipe_drive_w == 22u && pipe_pre_b == 4u &&
              pipe_shadow_b == 3u && pipe_shadow_w == 9u && !pipe_needs_polish());
        /* Direct regression test for hardware delta=2 D-cache race (Frame 0 birth=2 -> Frame 1 cur=1, birth=3). */
        pipe_build_trans_lut(1u, 3u, 0u);
        CHECK(pipe_to_w[pipe_encode_b_end(20u)] == pipe_encode_w_end(7u));
        CHECK(pipe_to_w[pipe_encode_b_end(21u)] == pipe_encode_w_end(5u));
        uint8_t row7[7] = {0xffu, 0x00u, 0xffu, 0x00u, 0xffu, 0xffu, 0xffu};
        epd_display_pipe_l8_landscape(row7, 7, 0, 0, 6, 0);
        epd_display_pipe_commit();
        CHECK(mixed[0] == pipe_encode_w_end((1u + 6u) % PIPE_EPOCHS) &&
              mixed[1] == 0x00u &&
              mixed[2] == pipe_encode_w(1) &&
              mixed[3] == pipe_encode_b(1) &&
              mixed[4] == pipe_encode_w(1) &&
              mixed[5] == pipe_encode_w(1) &&
              mixed[6] == pipe_encode_w(1));
        unsigned b0 = 0, w0 = 0, b1 = 0, w1 = 0, b2 = 0, w2 = 0;
        unsigned b3 = 0, w3 = 0, b4 = 0, w4 = 0, b5 = 0, w5 = 0, b6 = 0, w6 = 0;
        for (unsigned s = 1; s <= 35; ++s) {
            eof();
            uint32_t c0 = lut[mixed[0]] & 3u, c1 = lut[mixed[1]] & 3u;
            uint32_t c2 = lut[mixed[2]] & 3u, c3 = lut[mixed[3]] & 3u;
            uint32_t c4 = lut[mixed[4]] & 3u, c5 = lut[mixed[5]] & 3u, c6 = lut[mixed[6]] & 3u;
            if (c0 == 1u) ++b0; else if (c0 == 2u) ++w0;
            if (c1 == 1u) ++b1; else if (c1 == 2u) ++w1;
            if (c2 == 1u) ++b2; else if (c2 == 2u) ++w2;
            if (c3 == 1u) ++b3; else if (c3 == 2u) ++w3;
            if (c4 == 1u) ++b4; else if (c4 == 2u) ++w4;
            if (c5 == 1u) ++b5; else if (c5 == 2u) ++w5;
            if (c6 == 1u) ++b6; else if (c6 == 2u) ++w6;
            if (s == 2) {
                /* Border leaves pixel 3 after 2 +B pulses -> 6 -W rail-convergent reversal! */
                epd_display_pipe_l8_landscape(&white_px, 1, 3, 0, 3, 0);
                epd_display_pipe_commit();
                CHECK(mixed[3] == pipe_encode_w_end((3u + 6u) % PIPE_EPOCHS));
            }
            if (s == 3) {
                /* Page B text hits pixel 4 during pre_b (age=2) -> instant 0x00 in 0 ms! */
                epd_display_pipe_l8_landscape(&black_px, 1, 4, 0, 4, 0);
                epd_display_pipe_commit();
                CHECK(mixed[4] == 0x00u);
            }
            if (s == 7) {
                /* Page B text hits pixel 5 at age=6 (3 -W fired after clamped +4B) -> 8 +B recovery! */
                epd_display_pipe_l8_landscape(&black_px, 1, 5, 0, 5, 0);
                epd_display_pipe_commit();
                CHECK(mixed[5] == pipe_encode_b_end((8u + 8u) % PIPE_EPOCHS));
            }
            if (s == 12) {
                /* Page B text hits pixel 6 at age=11 (8 -W fired) -> full 18 +B black saturation! */
                epd_display_pipe_l8_landscape(&black_px, 1, 6, 0, 6, 0);
                epd_display_pipe_commit();
                CHECK(mixed[6] == pipe_encode_b(13u));
            }
            if ((s & 1u) == 0u) epd_display_pipe_commit();
        }
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) eof();
            else pump_finish();
        }
        CHECK(frame_succeeded && !fast_polish_pending && pipe_clamp_pending);
        CHECK(b0 == 0u  && w0 == 6u  && mixed[0] == 0xffu);
        CHECK(b1 == 0u  && w1 == 0u  && mixed[1] == 0x00u);
        CHECK(b2 == 4u  && w2 == 22u && mixed[2] == 0xffu);
        CHECK(b3 == 2u  && w3 == 6u  && mixed[3] == 0xffu); /* Border trail gone in 70 ms, 3x white stop! */
        CHECK(b4 == 3u  && w4 == 0u  && mixed[4] == 0x00u); /* Pre-shake text hit -> 0 ms settle! */
        CHECK(b5 == 12u && w5 == 3u  && mixed[5] == 0x00u); /* Early -W text hit -> 8B black stop! */
        CHECK(b6 == 22u && w6 == 8u  && mixed[6] == 0x00u); /* Deep -W text hit -> full 18B black stop! */

        /* Verify zero-flash post-pipe rail-clamp settle inside GL16_FAST (0 +B flash on white,
         * 0 -W blink on black, polish_slot == 0, exact 0xFF / 0x00 settlement!). */
        epd_display_clear_fast_polish();
        request(0, 15, EPD_DRAW_MODE_AUTO);
        CHECK(ref57_wave_get_selected_mode() == EPD_WAVE_GL16_FAST &&
              polish_slot == 0u && pipe_clamp_w_slot != 0u && pipe_clamp_b_slot != 0u);
        unsigned cw_b = 0, cw_w = 0, cb_b = 0, cb_w = 0;
        while (drawing) {
            if (!finishing) {
                uint32_t cw = lut[pipe_clamp_w_slot] & 3u;
                uint32_t cb = lut[pipe_clamp_b_slot] & 3u;
                if (cw == 1u) ++cw_b; else if (cw == 2u) ++cw_w;
                if (cb == 1u) ++cb_b; else if (cb == 2u) ++cb_w;
                eof();
            } else {
                pump_finish();
            }
        }
        CHECK(frame_succeeded && cw_b == 0u && cw_w == PIPE_CLAMP_PHASES &&
              cb_w == 0u && cb_b == PIPE_CLAMP_PHASES &&
              mixed[0] == 0xffu && mixed[1] == 0x00u && !pipe_clamp_pending);

        /* Persistent 1-bit page lift (no self-erasing SHADOW band) + production dithered
         * motion profile 12B/12W/0pre with a short 3-sf erase-first stagger:
         * - Erasing old black text (ink_idx) launches W_END (12W, 0 pre-black!) IMMEDIATELY at sf=1!
         * - Drawing new black text (new_idx) launches B_END (12B) 3 sf LATER (sf=4)
         * - Untouched white paper outside the cast shadow (pap_idx) stays idle 0xFF. */
        memset(mixed, 0xff, sizeof(mixed));
        /* Put old black ink at portrait (x=20, y=10), idle white paper at (20, 11), new black ink at (20, 12). */
        uint32_t ink_idx = (PANEL_HEIGHT - 1u - 20u) * PANEL_WIDTH + 10u;
        uint32_t pap_idx = (PANEL_HEIGHT - 1u - 20u) * PANEL_WIDTH + 11u;
        uint32_t new_idx = (PANEL_HEIGHT - 1u - 20u) * PANEL_WIDTH + 12u;
        mixed[ink_idx] = 0x00u;
        mixed[pap_idx] = 0xffu;
        mixed[new_idx] = 0xffu;
        CHECK(epd_display_pipe_begin(12, 12, 0));
        static uint8_t pg_top[32 * 32], pg_bot[32 * 32];
        memset(pg_top, 0xff, sizeof(pg_top));
        memset(pg_bot, 0xff, sizeof(pg_bot));
        pg_top[10 * 32 + 20] = 0x00u; /* old black dot on top page at (20, 10) -> erased! */
        pg_bot[12 * 32 + 20] = 0x00u; /* new black dot on bot page at (20, 12) -> staggered +3 sf! */
        epd_display_curl_page_t tp = { pg_top, 32, 32, 32, 0, 0, NULL, 0 };
        epd_display_curl_page_t bp = { pg_bot, 32, 32, 32, 0, 0, NULL, 0 };
        epd_display_curl_geom_t cg;
        memset(&cg, 0, sizeof(cg));
        cg.width = 32; cg.height = 32;
        cg.nx_fp = 1 << 14; cg.ny_fp = 0; cg.d0_fp = 18 << 14; /* s(x=20) = +2 px -> inside shadow_back! */
        cg.shadow_back = 16; cg.shadow_flap = 8;
        memset(cg.shadow_back_lut, 255u, sizeof(cg.shadow_back_lut)); /* no shadow -> exact page content */
        cg.negative = false;
        CHECK(epd_display_pipe_curl_frame(false, 0, 0, &cg, NULL, 1, &tp, &bp) > 0u);
        epd_display_pipe_commit();
        CHECK(mixed[ink_idx] == pipe_encode_w(1));      /* Old text -> immediate 12W (0 pre-black!) */
        CHECK(mixed[pap_idx] == 0xffu);                 /* Idle white paper untouched */
        CHECK(mixed[new_idx] == pipe_encode_b(4));      /* New text -> staggered +3 sf (starts sf=4!) */
        unsigned ib = 0, iw = 0, sb = 0, sw = 0, nb = 0, nw = 0;
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) {
                uint32_t ci = lut[mixed[ink_idx]] & 3u, cs = lut[mixed[pap_idx]] & 3u;
                uint32_t cn = lut[mixed[new_idx]] & 3u;
                if (pipe_subframe >= 1u && pipe_subframe <= 3u)
                    CHECK(ci == 2u && cn == 0u); /* Old text erasing while new text holds 3 sf! */
                if (ci == 1u) ++ib; else if (ci == 2u) ++iw;
                if (cs == 1u) ++sb; else if (cs == 2u) ++sw;
                if (cn == 1u) ++nb; else if (cn == 2u) ++nw;
                eof();
            } else {
                pump_finish();
            }
        }
        CHECK(frame_succeeded && ib == 0u && iw == 12u && mixed[ink_idx] == 0xffu);
        CHECK(sb == 0u && sw == 0u && mixed[pap_idx] == 0xffu);
        CHECK(nb == 12u && nw == 0u && mixed[new_idx] == 0x00u);

        /* Dense cast shadow is a PERSISTENT dithered black (never a self-erasing SHADOW pulse):
         * shadowed white paper drives B_END and stays 0x00 after the pipe stops. */
        memset(mixed, 0xff, sizeof(mixed));
        CHECK(epd_display_pipe_begin(12, 12, 0));
        memset(cg.shadow_back_lut, 0u, sizeof(cg.shadow_back_lut));
        CHECK(epd_display_pipe_curl_frame(false, 0, 0, &cg, NULL, 1, &tp, &bp) > 0u);
        epd_display_pipe_commit();
        CHECK(mixed[pap_idx] == pipe_encode_b(4));
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) eof();
            else pump_finish();
        }
        CHECK(frame_succeeded && mixed[pap_idx] == 0x00u);
        clear_fast_polish(); /* 12W motion profile records polish; NO_POLISH callers clear it. */

        /* Production dithered motion profile 26B/26W/0pre (~93% of 55 Hz GC16/DU white rail):
         * - Zero-PSRAM-heap aliasing of pipe_curl_bp inside prepared_pixels (!pipe_curl_bp_owned)
         * - Old ink gets FULL 26 -W pulses even after a slow-drag shadow/crease B_END reversal!
         * - No post-pipe pipe_clamp needed (!pipe_clamp_pending), strict 0 DC, !fast_polish_pending! */
        memset(mixed, 0xff, sizeof(mixed));
        mixed[ink_idx] = 0x00u;
        CHECK(epd_display_pipe_begin(26, 26, 0));
        CHECK(pipe_drive_b == 26u && pipe_drive_w == 26u && pipe_pre_b == 0u && !pipe_needs_polish());
        memset(cg.shadow_back_lut, 255u, sizeof(cg.shadow_back_lut));
        CHECK(epd_display_pipe_curl_frame(false, 0, 0, &cg, NULL, 1, &tp, &bp) > 0u);
        CHECK(pipe_curl_bp == (pipe_curl_bp_t *)prepared_pixels && !pipe_curl_bp_owned);
        epd_display_pipe_commit();
        CHECK(!pipe_clamp_pending);
        CHECK(mixed[new_idx] == pipe_encode_b(4));
        /* Verify slow-drag reversal regression: B_END interrupted after 2 +B pulses at pre==0
         * MUST emit full 26W (w_full) instead of truncating to 6W and freezing gray ghosting! */
        pipe_build_trans_lut(3u, 5u, 3u);
        CHECK(pipe_to_w[pipe_encode_b_end((3u + 26u) % PIPE_EPOCHS)] == pipe_encode_w(5u));
        unsigned w26 = 0, b26i = 0, b26 = 0, w26n = 0;
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) {
                uint32_t ci = lut[mixed[ink_idx]] & 3u, cn = lut[mixed[new_idx]] & 3u;
                if (ci == 2u) ++w26; else if (ci == 1u) ++b26i;
                if (cn == 1u) ++b26; else if (cn == 2u) ++w26n;
                eof();
            } else {
                pump_finish();
            }
        }
        CHECK(frame_succeeded && w26 == 26u && b26i == 0u && mixed[ink_idx] == 0xffu);
        CHECK(b26 == 26u && w26n == 0u && mixed[new_idx] == 0x00u && !fast_polish_pending && !pipe_clamp_pending);

        /* Regression test for rapid Pinyin candidate overlap (20B/20W/0pre keyboard pipe):
         * 1) For b_stagger == 0 & pre == 0, ALL 60 Band-0 B_END epochs (including past=25..37
         *    where rem_at_birth >= qb+2) MUST emit w_full erase, NEVER 0xFF zero-pulse cancel!
         * 2) An unretired left-side portrait pixel (high row = candidate slots 0..2) overwritten
         *    with white at past=27 MUST receive all 20 -W erase pulses (0 leftover solid black!).
         * 3) When b_stagger == 3 (26B/26W page lift), ONLY the narrow future stagger window
         *    (qb+2 <= rem_at_birth <= qb+3) cancels to 0xFF; past=25..28 still emits w_full! */
        memset(mixed, 0xff, sizeof(mixed));
        CHECK(epd_display_pipe_begin(20, 20, 0));
        CHECK(pipe_drive_b == 20u && pipe_drive_w == 20u && pipe_pre_b == 0u && pipe_max_b_stagger == 0u);
        uint8_t blk_tile = 0x00u, wht_tile = 0xffu;
        uint32_t slot0_idx = (PANEL_HEIGHT - 1u - 10u) * PANEL_WIDTH + 100u;
        epd_display_pipe_l8_portrait(&blk_tile, 1, 10, 100, 10, 100);
        epd_display_pipe_commit();
        /* Verify LUT directly for async HW delta=2 across ALL 60 Band-0 epochs. */
        pipe_build_trans_lut(10u, 12u, 0u);
        for (uint32_t ep = 0u; ep < PIPE_EPOCHS; ++ep)
            CHECK(pipe_to_w[pipe_encode_b_end(ep)] == pipe_encode_w(12u));
        /* Advance 48 subframes (birth=1, end=21 -> past=27 at sf=48) without pumping commit():
         * pipe_open_batch() must retire stale blocks and/or emit full 20 -W pulses on overwrite! */
        for (unsigned s = 1; s <= 48; ++s) eof();
        epd_display_pipe_l8_portrait(&wht_tile, 1, 10, 100, 10, 100);
        epd_display_pipe_commit();
        CHECK(mixed[slot0_idx] != 0xffu); /* Must be actively erasing via W_END, NOT 0xFF! */
        unsigned kb_w = 0u, kb_b = 0u;
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) {
                uint32_t c = lut[mixed[slot0_idx]] & 3u;
                if (c == 2u) ++kb_w; else if (c == 1u) ++kb_b;
                eof();
            } else {
                pump_finish();
            }
        }
        CHECK(frame_succeeded && kb_b == 0u && kb_w == 20u && mixed[slot0_idx] == 0xffu);

        /* Verify bounded stagger cancel on 26B/26W/0pre (b_stagger == 3, delta == 2):
         * - Future staggered B_END at rem=30 (rem_at_birth=28) & rem=31 (rem_at_birth=29) -> 0xFF cancel.
         * - Expired unretired B_END at past=25..28 (rem=35..32, rem_at_birth=33..30) -> w_full! */
        CHECK(epd_display_pipe_begin(26, 26, 0));
        pipe_build_trans_lut(10u, 12u, 3u);
        CHECK(pipe_max_b_stagger == 3u);
        CHECK(pipe_to_w[pipe_encode_b_end((10u + 30u) % PIPE_EPOCHS)] == 0xffu);
        CHECK(pipe_to_w[pipe_encode_b_end((10u + 31u) % PIPE_EPOCHS)] == 0xffu);
        for (uint32_t past = 1u; past <= 28u; ++past)
            CHECK(pipe_to_w[pipe_encode_b_end((10u + PIPE_EPOCHS - past) % PIPE_EPOCHS)] == pipe_encode_w(12u));
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) eof();
            else pump_finish();
        }
        CHECK(frame_succeeded);

        /* Full-Screen 12,996-Block Wrap-Around Torture Test (> 3 * PIPE_EPOCHS = 200 subframes):
         * Flip ALL 831,744 pixels to white, then pump commit() every 4 subframes (48 ms cadence)
         * for 200 subframes -> EVERY block must retire before age 48 with ZERO double-firing! */
        memset(mixed, 0x00, sizeof(mixed));
        CHECK(epd_display_pipe_begin(18, 22, 4));
        static uint8_t white_row[PANEL_WIDTH];
        memset(white_row, 0xff, sizeof(white_row));
        for (uint16_t y = 0; y < PANEL_HEIGHT; ++y)
            epd_display_pipe_l8_landscape(white_row, PANEL_WIDTH, 0, y, PANEL_WIDTH - 1, y);
        epd_display_pipe_commit();
        uint8_t dummy_px = 0x00u;
        for (unsigned s = 1; s <= 200; ++s) {
            eof();
            if ((s % 4u) == 0u) epd_display_pipe_commit();
            if ((s % 25u) == 0u) {
                /* Keep pipeline alive across > 3 epoch wraps using a corner pixel */
                dummy_px ^= 0xffu;
                epd_display_pipe_l8_landscape(&dummy_px, 1, 0, 0, 0, 0);
                epd_display_pipe_commit();
            }
            if (s >= 48u) {
                /* Spot-check pixels across first, middle and last blocks: MUST be retired 0xff & HOLD! */
                CHECK(mixed[128] == 0xffu && (lut[mixed[128]] & 3u) == 0u);
                CHECK(mixed[sizeof(mixed) / 2u] == 0xffu && (lut[mixed[sizeof(mixed) / 2u]] & 3u) == 0u);
                CHECK(mixed[sizeof(mixed) - 1u] == 0xffu && (lut[mixed[sizeof(mixed) - 1u]] & 3u) == 0u);
            }
        }
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) eof();
            else pump_finish();
        }
        CHECK(frame_succeeded && mixed[sizeof(mixed) - 1u] == 0xffu && !fast_polish_pending);

        /* One-shot 1-bit landing quantization (page-lift settle): AA grays snap to the
         * pipe's 1-bit ink (L8 >= 128 -> 15) in prepared nibbles and auto-clear on discard. */
        if (!prepared_pixels) CHECK(epd_display_prepare_init());
        epd_display_set_prepare_binary(true);
        uint8_t aa_row[5] = {0x60u, 0x90u, 0xffu, 0x7fu, 0x80u};
        epd_display_prepare_l8_landscape(aa_row, 5, 11, 5, 15, 5);
        static const uint8_t want_nib[5] = {0u, 15u, 15u, 0u, 15u};
        for (unsigned k = 0; k < 5u; ++k) {
            uint32_t o = 5u * PANEL_WIDTH + 11u + k;
            CHECK(((prepared_pixels[o >> 1] >> ((o & 1u) * 4u)) & 15u) == want_nib[k]);
        }
        epd_display_discard_prepared();
        CHECK(!prepare_binary);

        /* 85.4 Hz 1-bit Ring-Buffer Vertical Scroll (epd_display_pipe_vscroll_portrait):
         * - Unaligned vy=100, vw=64, vh=160, ring_words=32 (2048 px wraparound)
         * - Pixels outside [vx,vx+vw)x[vy,vy+vh) stay strictly untouched (0x77 sentinel)
         * - Same scroll_y returns 0 dirty words (1-cycle glass[] skip)
         * - Scrolling across ring boundary (scroll_y=2020) matches exact bit-shifted pattern */
        memset(mixed, 0x77, sizeof(mixed));
        shadow_known = true;
        {
            enum { VS_VX = 32, VS_VY = 100, VS_VW = 64, VS_VH = 160, VS_RW = 32 };
            static uint64_t vs_ring[VS_VW * VS_RW];
            memset(vs_ring, 0xff, sizeof(vs_ring));
            for (uint32_t lx = 0; lx < VS_VW; ++lx) {
                uint64_t *col = vs_ring + (size_t)lx * VS_RW;
                for (uint32_t ry = 0; ry < VS_RW * 64u; ++ry) {
                    bool black = ((ry % 29u) < 7u) && (((lx + ry) & 3u) == 0u);
                    if (black) col[ry >> 6] &= ~(1ull << (ry & 63u));
                }
            }
            CHECK(epd_display_pipe_begin(20, 20, 0));
            const int32_t scrolls[] = { 0, 75, 2020 };
            for (unsigned si = 0; si < 3u; ++si) {
                int32_t sy = scrolls[si];
                uint32_t dw = epd_display_pipe_vscroll_portrait(
                    VS_VX, VS_VY, VS_VW, VS_VH, vs_ring, VS_VW, VS_RW, sy);
                CHECK(dw > 0u);
                epd_display_pipe_commit();
                uint32_t dw_same = epd_display_pipe_vscroll_portrait(
                    VS_VX, VS_VY, VS_VW, VS_VH, vs_ring, VS_VW, VS_RW, sy);
                CHECK(dw_same == 0u);
                for (unsigned f = 0; f < 4u; ++f) eof();
            }
            epd_display_pipe_request_stop(false);
            while (epd_display_pipe_active()) {
                if (!finishing) eof();
                else pump_finish();
            }
            CHECK(frame_succeeded && !fast_polish_pending);
            for (uint32_t lx = 0; lx < VS_VW; ++lx) {
                uint32_t sx = VS_VX + lx;
                uint32_t row_base = (PANEL_HEIGHT - 1u - sx) * PANEL_WIDTH;
                CHECK(mixed[row_base + (VS_VY - 1u)] == 0x77u);
                CHECK(mixed[row_base + (VS_VY + VS_VH)] == 0x77u);
                for (uint32_t ly = 0; ly < VS_VH; ++ly) {
                    uint32_t ry = (uint32_t)(2020 + (int32_t)ly) & (VS_RW * 64u - 1u);
                    bool black = ((ry % 29u) < 7u) && (((lx + ry) & 3u) == 0u);
                    uint8_t want = black ? 0x00u : 0xffu;
                    CHECK(mixed[row_base + VS_VY + ly] == want);
                }
            }
            CHECK(mixed[(PANEL_HEIGHT - 1u - (VS_VX - 1u)) * PANEL_WIDTH + VS_VY + 10u] == 0x77u);
            CHECK(mixed[(PANEL_HEIGHT - 1u - (VS_VX + VS_VW)) * PANEL_WIDTH + VS_VY + 10u] == 0x77u);
        }

        /* Full-width 11B/26W/0pre L1-hot inline retirement torture test across
         * 180 subframes (3 full PIPE_EPOCHS ring wraps): every pixel must retire
         * cleanly via the inline cyclic slice with zero wraparound re-fire! */
        memset(mixed, 0xff, sizeof(mixed));
        shadow_known = true;
        {
            enum { FW_RW = 32, FW_VY = 56, FW_VH = 1106 };
            uint64_t *fw_ring = (uint64_t *)malloc((size_t)PANEL_HEIGHT * FW_RW * sizeof(uint64_t));
            CHECK(fw_ring != NULL);
            memset(fw_ring, 0xff, (size_t)PANEL_HEIGHT * FW_RW * sizeof(uint64_t));
            for (uint32_t lx = 24u; lx < PANEL_HEIGHT - 24u; ++lx) {
                uint64_t *col = fw_ring + (size_t)lx * FW_RW;
                for (uint32_t ry = 0u; ry < FW_RW * 64u; ++ry) {
                    if (((ry % 48u) < 20u) && (((lx + ry) % 5u) == 0u))
                        col[ry >> 6] &= ~(1ull << (ry & 63u));
                }
            }
            CHECK(epd_display_pipe_begin(11, 26, 0));
            /* Touch a pixel at row 0, y=60 on sf=0, then scroll for 180 sf (3x PIPE_EPOCHS)
             * with pixel (x=0, y=60) staying white throughout: it must stay 0xff and
             * never wrap around or produce any non-HOLD drive after its 26W erase! */
            int32_t sy = 0;
            for (unsigned step = 0u; step < 90u; ++step) {
                sy += 13;
                uint32_t dw = epd_display_pipe_vscroll_portrait(
                    0u, FW_VY, PANEL_HEIGHT, FW_VH, fw_ring, PANEL_HEIGHT, FW_RW, sy);
                CHECK(dw > 0u);
                epd_display_pipe_commit();
                eof();
                eof();
                /* Margin pixel (lx=0, ly=0) is always pure white paper -> must stay 0xFF! */
                CHECK(mixed[(PANEL_HEIGHT - 1u) * PANEL_WIDTH + FW_VY] == 0xffu);
            }
            /* Verify inline retirement kept pipe_min_end_sf within urgent limit! */
            CHECK(pipe_subframe >= 180u);
            CHECK(pipe_subframe <= pipe_min_end_sf + pipe_urgent_age_limit());
            epd_display_pipe_request_stop(false);
            while (epd_display_pipe_active()) {
                if (!finishing) eof();
                else pump_finish();
            }
            CHECK(frame_succeeded && !fast_polish_pending);
            /* Spot-check final glass state across top, middle, and bottom panel rows! */
            for (uint32_t lx = 0u; lx < PANEL_HEIGHT; lx += 37u) {
                uint32_t row_base = (PANEL_HEIGHT - 1u - lx) * PANEL_WIDTH;
                for (uint32_t ly = 0u; ly < FW_VH; ly += 19u) {
                    uint32_t ry = (uint32_t)(sy + (int32_t)ly) & (FW_RW * 64u - 1u);
                    bool white = ((fw_ring[(size_t)lx * FW_RW + (ry >> 6)] >> (ry & 63u)) & 1ull) != 0ull;
                    CHECK(mixed[row_base + FW_VY + ly] == (white ? 0xffu : 0x00u));
                }
            }
            free(fw_ring);
        }

        /* Shallow-well scroll profile 11B/26W/0pre + aligned interior tile cache hit regression:
         * 1) Settled GL16 mid-grays 0x66/0x88/0xCC MUST get full 26W (w_full).
         * 2) Active B_END after 3 +B sf MUST erase in 12W (b_fired+9); finished B_END -> 20W.
         * 3) Interrupted W_END after 2 -W sf MUST recover with 7B (qb/2+2).
         * 4) Non-32-aligned x0=24 repeated portrait blits hit tile cache continue without hang! */
        memset(mixed, 0xff, sizeof(mixed));
        CHECK(epd_display_pipe_begin(11, 26, 0));
        CHECK(pipe_drive_b == 11u && pipe_drive_w == 26u && pipe_pre_b == 0u && !pipe_needs_polish());
        pipe_build_trans_lut(10u, 12u, 0u);
        CHECK(pipe_to_w[0x66u] == pipe_encode_w(12u));
        CHECK(pipe_to_w[0x88u] == pipe_encode_w(12u));
        CHECK(pipe_to_w[0xccu] == pipe_encode_w(12u));
        CHECK(pipe_to_w[pipe_encode_b_end((10u + 10u) % PIPE_EPOCHS)] == pipe_encode_w_end((12u + 12u) % PIPE_EPOCHS));
        CHECK(pipe_to_w[pipe_encode_b_end(9u)] == pipe_encode_w_end((12u + 20u) % PIPE_EPOCHS));
        CHECK(pipe_to_b[pipe_encode_w_end((10u + 26u) % PIPE_EPOCHS)] == pipe_encode_b_end((12u + 7u) % PIPE_EPOCHS));
        CHECK(pipe_to_b[pipe_encode_w_end((10u + 18u) % PIPE_EPOCHS)] == pipe_encode_b(12u));
        static uint8_t l8_box[96 * 64];
        memset(l8_box, 0xff, sizeof(l8_box));
        l8_box[10 * 96 + 40] = 0x00u; /* x=64, y=42 inside aligned interior tile */
        epd_display_pipe_l8_portrait(l8_box, 96, 24, 32, 119, 95);
        epd_display_pipe_commit();
        /* Second identical blit hits tile-cache continue on every aligned 32x32 interior tile! */
        epd_display_pipe_l8_portrait(l8_box, 96, 24, 32, 119, 95);
        epd_display_pipe_commit();
        mixed[200] = 0x00u;
        uint8_t wpx = 0xffu, bpx = 0x00u;
        epd_display_pipe_l8_landscape(&wpx, 1, 200, 0, 200, 0);
        epd_display_pipe_commit();
        for (unsigned s = 1; s <= 200; ++s) {
            eof();
            if ((s % 5u) == 0u) epd_display_pipe_commit();
            if ((s % 25u) == 0u) {
                bpx ^= 0xffu;
                epd_display_pipe_l8_landscape(&bpx, 1, 0, 0, 0, 0);
                epd_display_pipe_commit();
            }
            if (s >= 48u) CHECK(mixed[200] == 0xffu && (lut[mixed[200]] & 3u) == 0u);
        }
        epd_display_pipe_request_stop(false);
        while (epd_display_pipe_active()) {
            if (!finishing) eof();
            else pump_finish();
        }
        CHECK(frame_succeeded && mixed[200] == 0xffu && !fast_polish_pending &&
              mixed[(PANEL_HEIGHT - 1u - 64u) * PANEL_WIDTH + 42u] == 0x00u);

        /* Hardware 1-bit glass vertical blit-shift (epd_display_pipe_vshift_portrait)
         * + live bp->glass sync across epd_display_pipe_l8_portrait exposed-strip fills:
         * 1) Mid-gray 0x44 (<8 -> black) vs 0xCC (>=8 -> white) threshold polarity preserved.
         * 2) Shift UP (-20 px, crossing 64-px word boundary), paint newly exposed bottom strip
         *    via epd_display_pipe_l8_portrait (bp->glass_valid stays true!), then shift UP
         *    again (-16 px) verifying the newly painted strip shifted cleanly!
         * 3) Shift DOWN (+70 px, crossing >1 full 64-px word!) with exact pixel verification
         *    and zero bleed outside [vx..vx+vw) x [vy..vy+vh). */
        {
            enum { SH_VX = 24u, SH_VY = 100u, SH_VW = 96u, SH_VH = 220u };
            memset(mixed, 0x77, sizeof(mixed));
            uint8_t expect[SH_VW][SH_VH];
            for (uint32_t lx = 0; lx < SH_VW; ++lx) {
                uint32_t sx = SH_VX + lx;
                uint32_t row_base = (PANEL_HEIGHT - 1u - sx) * PANEL_WIDTH;
                for (uint32_t ly = 0; ly < SH_VH; ++ly) {
                    uint8_t src_v;
                    if (ly == 40u) src_v = 0x44u;       /* dark mid-gray -> black (0x00) */
                    else if (ly == 41u) src_v = 0xccu;  /* light mid-gray -> white (0xFF) */
                    else if (((lx + ly) % 19u) < 4u) src_v = 0x00u;
                    else src_v = 0xffu;
                    mixed[row_base + SH_VY + ly] = src_v;
                    expect[lx][ly] = (src_v >= 0x80u) ? 0xffu : 0x00u;
                }
            }
            CHECK(epd_display_pipe_begin(11, 26, 0));
            CHECK(epd_display_pipe_vshift_portrait(SH_VX, SH_VY, SH_VW, SH_VH, -20));
            CHECK(pipe_curl_bp && pipe_curl_bp->glass_valid);
            for (uint32_t lx = 0; lx < SH_VW; ++lx)
                memmove(&expect[lx][0], &expect[lx][20], SH_VH - 20u);
            /* Paint newly exposed 20-px bottom strip [SH_VY+200 .. SH_VY+219] via L8 portrait. */
            static uint8_t strip_l8[20 * SH_VW];
            for (uint32_t ly = 0; ly < 20u; ++ly) {
                for (uint32_t lx = 0; lx < SH_VW; ++lx) {
                    bool dark = ((lx ^ ly) & 7u) == 0u;
                    strip_l8[ly * SH_VW + lx] = dark ? 0x10u : 0xf0u;
                    expect[lx][SH_VH - 20u + ly] = dark ? 0x00u : 0xffu;
                }
            }
            epd_display_pipe_l8_portrait(strip_l8, SH_VW, SH_VX, SH_VY + SH_VH - 20u,
                                         SH_VX + SH_VW - 1u, SH_VY + SH_VH - 1u);
            /* bp->glass MUST stay live (zero cold re-sync!) after L8 exposed-strip paint. */
            CHECK(pipe_curl_bp && pipe_curl_bp->glass_valid);
            epd_display_pipe_commit();
            for (unsigned f = 0; f < 4u; ++f) eof();

            /* Second shift UP (-16 px): proves newly painted strip moved cleanly from live bp->glass! */
            CHECK(epd_display_pipe_vshift_portrait(SH_VX, SH_VY, SH_VW, SH_VH, -16));
            for (uint32_t lx = 0; lx < SH_VW; ++lx)
                memmove(&expect[lx][0], &expect[lx][16], SH_VH - 16u);
            static uint8_t strip2_l8[16 * SH_VW];
            memset(strip2_l8, 0xff, sizeof(strip2_l8));
            for (uint32_t lx = 0; lx < SH_VW; ++lx) {
                strip2_l8[5 * SH_VW + lx] = (lx & 1u) ? 0x00u : 0xffu;
                for (uint32_t ly = 0; ly < 16u; ++ly)
                    expect[lx][SH_VH - 16u + ly] = (ly == 5u && (lx & 1u)) ? 0x00u : 0xffu;
            }
            epd_display_pipe_l8_portrait(strip2_l8, SH_VW, SH_VX, SH_VY + SH_VH - 16u,
                                         SH_VX + SH_VW - 1u, SH_VY + SH_VH - 1u);
            epd_display_pipe_commit();
            for (unsigned f = 0; f < 4u; ++f) eof();

            /* Third shift DOWN (+70 px, > 1 full 64-px word!) + exposed top 70 px paint. */
            CHECK(epd_display_pipe_vshift_portrait(SH_VX, SH_VY, SH_VW, SH_VH, +70));
            for (uint32_t lx = 0; lx < SH_VW; ++lx)
                memmove(&expect[lx][70], &expect[lx][0], SH_VH - 70u);
            static uint8_t top_l8[70 * SH_VW];
            for (uint32_t ly = 0; ly < 70u; ++ly) {
                for (uint32_t lx = 0; lx < SH_VW; ++lx) {
                    bool dark = (ly == 12u || ly == 63u) && ((lx % 5u) == 0u);
                    top_l8[ly * SH_VW + lx] = dark ? 0x20u : 0xffu;
                    expect[lx][ly] = dark ? 0x00u : 0xffu;
                }
            }
            epd_display_pipe_l8_portrait(top_l8, SH_VW, SH_VX, SH_VY,
                                         SH_VX + SH_VW - 1u, SH_VY + 69u);
            epd_display_pipe_commit();
            epd_display_pipe_request_stop(false);
            while (epd_display_pipe_active()) {
                if (!finishing) eof();
                else pump_finish();
            }
            CHECK(frame_succeeded && !fast_polish_pending);
            for (uint32_t lx = 0; lx < SH_VW; ++lx) {
                uint32_t sx = SH_VX + lx;
                uint32_t row_base = (PANEL_HEIGHT - 1u - sx) * PANEL_WIDTH;
                CHECK(mixed[row_base + (SH_VY - 1u)] == 0x77u);
                CHECK(mixed[row_base + (SH_VY + SH_VH)] == 0x77u);
                for (uint32_t ly = 0; ly < SH_VH; ++ly)
                    CHECK(mixed[row_base + SH_VY + ly] == expect[lx][ly]);
            }
            CHECK(mixed[(PANEL_HEIGHT - 1u - (SH_VX - 1u)) * PANEL_WIDTH + SH_VY + 50u] == 0x77u);
            CHECK(mixed[(PANEL_HEIGHT - 1u - (SH_VX + SH_VW)) * PANEL_WIDTH + SH_VY + 50u] == 0x77u);
        }

        /* Strict subframe-level Coulomb conservation proof for pipe_dc_balanced (26B/26W):
         * Drive pixel 0 (dark bg 0x00) and pixel 1 (light bg 0xFF) through 300 rapid
         * irregular mid-flight reversals (dwell 1..14 subframes, well under 26) then
         * return both to their starting rails. Cumulative net charge MUST equal 0! */
        {
            reset();
            memset(mixed, 0x00, sizeof(mixed));
            mixed[0] = 0x00u; /* dark bg */
            mixed[1] = 0xffu; /* light bg */
            CHECK(epd_display_pipe_begin(26, 26, 0));
            epd_display_pipe_set_continuous(true);
            epd_display_pipe_set_dc_balanced(true);
            int32_t net_q0 = 0, net_q1 = 0;
            uint32_t pulses0 = 0, pulses1 = 0;
            uint32_t rng = 0x12345678u;
            uint8_t tgt0 = 0x00u, tgt1 = 0xffu;
            uint32_t next_flip0 = 1u, next_flip1 = 1u;
            for (uint32_t step = 0; step < 2200u; ++step) {
                bool chg = false;
                if (step < 2100u) {
                    if (step == next_flip0) {
                        rng = rng * 1664525u + 1013904223u;
                        tgt0 = (tgt0 == 0x00u) ? 0xffu : 0x00u;
                        next_flip0 = step + 1u + ((rng >> 24) % 14u);
                        chg = true;
                    }
                    if (step == next_flip1) {
                        rng = rng * 1664525u + 1013904223u;
                        tgt1 = (tgt1 == 0x00u) ? 0xffu : 0x00u;
                        next_flip1 = step + 1u + ((rng >> 24) % 14u);
                        chg = true;
                    }
                } else if (step == 2100u) {
                    tgt0 = 0x00u;
                    tgt1 = 0xffu;
                    chg = true;
                }
                if (chg) {
                    uint8_t pair[2] = { tgt0, tgt1 };
                    epd_display_pipe_l8_landscape(pair, 2, 0, 0, 1, 0);
                    epd_display_pipe_commit();
                } else if ((step & 3u) == 0u) {
                    /* Match epd_refresh handoff_timer_cb periodic background retire. */
                    epd_display_pipe_commit();
                }
                eof();
                uint32_t c0 = lut[mixed[0]] & 3u;
                uint32_t c1 = lut[mixed[1]] & 3u;
                if (c0 == 1u) { ++net_q0; ++pulses0; }
                else if (c0 == 2u) { --net_q0; ++pulses0; }
                if (c1 == 1u) { ++net_q1; ++pulses1; }
                else if (c1 == 2u) { --net_q1; ++pulses1; }
                /* At EVERY instant, net charge stays strictly bounded in [-26, +26]! */
                CHECK(net_q0 >= -26 && net_q0 <= 26);
                CHECK(net_q1 >= -26 && net_q1 <= 26);
            }
            epd_display_pipe_request_stop(false);
            while (epd_display_pipe_active()) {
                if (!finishing) {
                    eof();
                    uint32_t c0 = lut[mixed[0]] & 3u;
                    uint32_t c1 = lut[mixed[1]] & 3u;
                    if (c0 == 1u) { ++net_q0; ++pulses0; }
                    else if (c0 == 2u) { --net_q0; ++pulses0; }
                    if (c1 == 1u) { ++net_q1; ++pulses1; }
                    else if (c1 == 2u) { --net_q1; ++pulses1; }
                } else pump_finish();
            }
            CHECK(frame_succeeded && mixed[0] == 0x00u && mixed[1] == 0xffu);
            CHECK(pulses0 > 500u && pulses1 > 500u);
            CHECK(net_q0 == 0 && net_q1 == 0);
            printf("PASS: strict zero-DC Coulomb conservation (dark pulses=%lu net_q=%ld, light pulses=%lu net_q=%ld)\n",
                   (unsigned long)pulses0, (long)net_q0, (unsigned long)pulses1, (long)net_q1);
        }
    }
    puts("PASS: 85.4 Hz 4-band Coulomb-balanced End-Epoch Ring-LUT pipeline, SHADOW/W_END/W_PRE, wrap-proof retirement, Bayer dither, direct stroke, vscroll, vshift and ingest barrier");
}
static void driver_rail_checks(void)
{
    reset();
    epd_display_set_rail_keepalive_ms(250);
    request(0, 0, EPD_DRAW_MODE_AUTO);
    drain();
    CHECK(frame_succeeded && powered && !epd_panel_idle());
    CHECK(power_ons == 1 && power_good_waits == 1 && power_offs == 0 && rail_idle_timer->armed);

    request(1, 0, EPD_DRAW_MODE_AUTO);
    CHECK(power_ons == 1 && power_good_waits == 1 && vcom_resumes == 1);
    drain();
    expire_rail_timer();
    CHECK(idle_poweroff_req && powered && !epd_panel_idle());
    pump_finish();
    CHECK(!powered && epd_panel_idle() && power_offs == 1);

    request(2, 0, EPD_DRAW_MODE_AUTO);
    drain();
    expire_rail_timer();
    /* Model the finish thread sleeping during PMIC discharge. The SDK LCD
     * worker can request a new scan while the old rails still read powered. */
    CHECK(finished.count == 1);
    --finished.count;
    idle_poweroff_req = false;
    powering_off = true;
    delay_hook = complete_peer_powerdown;
    request(3, 0, EPD_DRAW_MODE_AUTO);
    CHECK(!delay_hook && !powering_off && power_ons == 3 && power_good_waits == 3 && vcom_resumes == 1);
    drain();
    CHECK(frame_succeeded && callbacks == 4);
    puts("PASS: delayed rail shutdown, warm scan and power-good after waiting on power-down");
}
static void drive_to_finish(void){unsigned guard=0;while(!finishing){CHECK(++guard<100);eof();}}
#include "driver_stats_checks.inc"
#include "driver_gray_checks.inc"
int main(int argc,char**argv){
 CHECK(argc==2);FILE*f=fopen(argv[1],"rb");CHECK(f);bin_size=fread(bin,1,sizeof(bin),f);fclose(f);
 reset();request(0,0,EPD_DRAW_MODE_AUTO);CHECK(mixed[at(0)]==0x70&&!frame_succeeded);drain();CHECK(mixed[at(0)]==0&&shadow_known&&frame_succeeded&&callbacks==1&&sends+request_skipped==29);
 // An untouched panel keeps its old gray and retries pending targets outside the next dirty rectangle.
 reset();fail_power=true;request(0,0,EPD_DRAW_MODE_AUTO);drain();CHECK(!frame_succeeded&&shadow_known&&mixed[at(0)]==0x70&&callbacks==1&&!sends);
 fail_power=false;request(1,15,EPD_DRAW_MODE_INPUT);CHECK(mixed[at(0)]==0x70&&mixed[at(1)]==0x7f);drain();CHECK(frame_succeeded&&shadow_known&&mixed[at(0)]==0&&mixed[at(1)]==0xff&&callbacks==2&&sends+request_skipped==62&&modes_seen[0]==0);
 // Any attempted scan may have moved ink. INIT must finish before claiming a white source.
 reset();fail_complete_at=1;request(0,0,EPD_DRAW_MODE_AUTO);drain();CHECK(!frame_succeeded&&!shadow_known&&mixed[at(0)]==0x70&&callbacks==1);
 fail_complete_at=0;unsigned first=sends;request(1,15,EPD_DRAW_MODE_INPUT);CHECK(recovery_init&&modes_seen[first]==3&&mixed[at(0)]==0x70);
 drive_to_finish();CHECK(!shadow_known&&callbacks==1);--finished.count;finish_request();CHECK(shadow_known&&!recovery_init&&drawing&&mixed[at(0)]==0xf0&&mixed[at(1)]==0xff&&callbacks==1);
 drain();CHECK(frame_succeeded&&shadow_known&&mixed[at(0)]==0&&mixed[at(1)]==0xff&&mixed[at(2)]==0x77&&callbacks==2&&modes_seen[sends-1]==0);
 // Failure inside recovery INIT never creates a trustworthy white state.
 reset();fail_send_at=1;request(0,0,EPD_DRAW_MODE_AUTO);drain();CHECK(!shadow_known);fail_send_at=sends+1;request(1,15,EPD_DRAW_MODE_AUTO);drain();CHECK(!shadow_known&&!frame_succeeded&&mixed[at(0)]==0x70&&callbacks==2);
 fail_send_at=0;request(2,3,EPD_DRAW_MODE_AUTO);CHECK(recovery_init);drain();CHECK(frame_succeeded&&mixed[at(0)]==0&&mixed[at(1)]==0xff&&mixed[at(2)]==0x33&&callbacks==3);
 // If power-good is lost between a successful INIT and GC16, retain white
 // as the physical source and retry the desired pixels without another INIT.
 reset();fail_send_at=1;request(0,0,EPD_DRAW_MODE_AUTO);drain();fail_send_at=0;request(1,15,EPD_DRAW_MODE_AUTO);drive_to_finish();fail_power=true;--finished.count;finish_request();drain();CHECK(shadow_known&&!frame_succeeded&&mixed[at(0)]==0xf0&&mixed[at(2)]==0xf7);
 fail_power=false;first=sends;request(2,3,EPD_DRAW_MODE_AUTO);CHECK(!recovery_init&&modes_seen[first]==0);drain();CHECK(frame_succeeded&&mixed[at(0)]==0&&mixed[at(2)]==0x33);
 // Failure during the reconstruction scan returns to unknown, even after a good INIT.
 reset();fail_send_at=1;request(0,0,EPD_DRAW_MODE_AUTO);drain();fail_send_at=0;request(1,15,EPD_DRAW_MODE_AUTO);drive_to_finish();fail_send_at=sends+1;--finished.count;finish_request();drain();CHECK(!shadow_known&&!frame_succeeded);fail_send_at=0;request(2,3,EPD_DRAW_MODE_AUTO);CHECK(recovery_init);drain();CHECK(frame_succeeded&&callbacks==3);
 // Initial hardware state and explicit INIT both establish a real baseline.
 reset();shadow_known=false;request(0,0,EPD_DRAW_MODE_INPUT);CHECK(recovery_init);drain();CHECK(frame_succeeded&&shadow_known&&mixed[at(0)]==0);
 reset();epd_wave_set_mode(3);request(0,0,EPD_DRAW_MODE_AUTO);drain();CHECK(frame_succeeded&&shadow_known&&mixed[at(0)]==0xff&&mixed[at(1)]==0xff);
 // Overflow at either boundary must not commit even with valid PTM completion.
 for(unsigned last=0;last<=1;++last){
  reset();request(0,0,EPD_DRAW_MODE_AUTO);unsigned end=last?request_frames:1;overflow_complete_at=end;drain();
  CHECK(!frame_succeeded&&!shadow_known&&mixed[at(0)]==0x70&&callbacks==1&&sends==end);
  CHECK(lcd.ErrorCode==HAL_LCDC_ERROR_OVERFLOW);
  overflow_complete_at=0;first=sends;request(1,15,EPD_DRAW_MODE_INPUT);
  CHECK(lcd.ErrorCode==HAL_LCDC_ERROR_NONE&&recovery_init&&modes_seen[first]==3);
  drain();CHECK(frame_succeeded&&shadow_known&&callbacks==2&&sends+request_skipped==first+41+62);
  CHECK(mixed[at(0)]==0&&mixed[at(1)]==0xff&&mixed[at(2)]==0x77);
 }
 // An overflow in INIT or its following GC16 leaves recovery uncommitted.
 for(unsigned end=1;end<=42;end+=41){
  reset();shadow_known=false;overflow_complete_at=end;request(0,0,EPD_DRAW_MODE_AUTO);drain();
  CHECK(!frame_succeeded&&!shadow_known&&callbacks==1&&sends==end);
  CHECK((mixed[at(0)]&15)==0&&(mixed[at(0)]>>4)==(end==1?7:15));
  overflow_complete_at=0;first=sends;request(1,15,EPD_DRAW_MODE_INPUT);
  CHECK(recovery_init&&lcd.ErrorCode==HAL_LCDC_ERROR_NONE);drain();
  CHECK(frame_succeeded&&callbacks==2&&sends+request_skipped==first+41+62&&mixed[at(0)]==0);
 }
 driver_stats_checks();
 driver_gray_checks();
 driver_rail_checks();
 driver_p0_checks();
 puts("PASS: production driver commit, pre-scan/scan/INIT/reconstruction failures, overflow at first/final EOF and both recovery stages, sticky ErrorCode reset, retained targets and single completion");return 0;
}
