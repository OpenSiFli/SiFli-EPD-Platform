/* SPDX-License-Identifier: Apache-2.0 */
#include "bsp_board.h"

#ifdef AUDIO
#include <rtthread.h>
#include <string.h>
extern void BSP_GPIO_Set(int pin, int val, int is_porta);

#ifdef BSP_ENABLE_AUD_PRC
extern int8_t g_tel_max_vol;
extern int8_t g_tel_vol_level[16];
extern int8_t g_music_max_vol;
extern int8_t g_music_vol_level[16];

static void bsp_audio_configure_speaker_volume(void)
{
    /* SDK defaults cap level 15 at -4 dB (max_vol = -2 in 0.5 dB units).
     * With NS4150B input resistors R1/R2 (1 kOhm) + R59/R60 (43.2 kOhm),
     * raise levels 1..15 uniformly by +4 dB so 100% reaches 0 dB full-scale
     * without digital clipping. Runs in INIT_ENV before load_eq(), so an
     * optional /eq.bin still overrides these defaults. */
    static const int8_t music_levels[16] = {
        -55, -30, -28, -26, -24, -22, -20, -18,
        -16, -13, -10,  -7,  -6,  -4,  -2,   0,
    };
    static const int8_t tel_levels[16] = {
        -36, -30, -28, -26, -24, -22, -20, -18,
        -16, -13, -10,  -7,  -6,  -4,  -2,   0,
    };

    g_music_max_vol = 0;
    memcpy(g_music_vol_level, music_levels, sizeof(music_levels));
    g_tel_max_vol = 0;
    memcpy(g_tel_vol_level, tel_levels, sizeof(tel_levels));
}
#endif

void audio_hardware_pa_init(void)
{
    BSP_GPIO_Set(54, 0, 1);
#ifdef BSP_ENABLE_AUD_PRC
    bsp_audio_configure_speaker_volume();
#endif
}

void audio_hardware_pa_start(uint32_t samplerate, uint32_t reserved)
{
    (void)samplerate;
    (void)reserved;
    /* NS4150B CTRL: high enables the amplifier; typical startup is 120 ms. */
    BSP_GPIO_Set(54, 1, 1);
    rt_thread_mdelay(120);
}

void audio_hardware_pa_stop(void)
{
    /* Keep CTRL low for the NS4150B's specified minimum shutdown time. */
    BSP_GPIO_Set(54, 0, 1);
    rt_thread_mdelay(80);
}
#endif
