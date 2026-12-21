/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_AUDIO_MP3_GUARD_H
#define EPD_AUDIO_MP3_GUARD_H

#include <stdbool.h>
#include <stdint.h>

#define EPD_AUDIO_MIN_SAMPLERATE    8000u
#define EPD_AUDIO_MAX_SAMPLERATE    48000u
#define EPD_AUDIO_MAX_MP3_SAMPLES   (2 * 2 * 576) /* MAX_NCHAN * MAX_NGRAN * MAX_NSAMP */
#define EPD_AUDIO_MP3_RESAMPLED_CAP (220u * 1024u)

static inline bool epd_mp3_samplerate_valid(uint32_t rate)
{
    return rate >= EPD_AUDIO_MIN_SAMPLERATE && rate <= EPD_AUDIO_MAX_SAMPLERATE;
}

static inline bool epd_mp3_channels_valid(uint32_t channels)
{
    return channels == 1u || channels == 2u;
}

static inline bool epd_mp3_frame_params_valid(int layer, int samplerate, int channels, int output_samps)
{
    return layer == 3 &&
           samplerate > 0 && epd_mp3_samplerate_valid((uint32_t)samplerate) &&
           channels > 0 && epd_mp3_channels_valid((uint32_t)channels) &&
           output_samps > 0 && output_samps <= EPD_AUDIO_MAX_MP3_SAMPLES &&
           (output_samps % channels) == 0;
}

/* Compute MP3 TX ring cache size (~500 ms) bounded so SOFTWARE_TX_MIX_ENABLE's
 * 96000/samplerate scaling never overflows int32_t or exhausts PSRAM at 8-22 kHz. */
static inline uint32_t epd_mp3_tx_cache_size(uint32_t samplerate, uint8_t channels,
                                             uint32_t min_bytes, uint32_t max_bytes)
{
    if (!epd_mp3_samplerate_valid(samplerate) || !epd_mp3_channels_valid(channels))
        return 0u;
    if (max_bytes < min_bytes) max_bytes = min_bytes;

    /* ~500 ms of 16-bit PCM = samplerate * channels bytes */
    uint32_t target = samplerate * (uint32_t)channels;
    uint32_t rate_cap = (uint32_t)(((uint64_t)EPD_AUDIO_MP3_RESAMPLED_CAP * (uint64_t)samplerate) / 96000u);
    if (rate_cap < min_bytes) rate_cap = min_bytes;
    if (max_bytes > rate_cap) max_bytes = rate_cap;
    if (target < min_bytes) target = min_bytes;
    if (target > max_bytes) target = max_bytes;
    return target;
}

static inline uint32_t epd_mp3_duration_seconds(uint32_t data_len, uint32_t tag_len, int bitrate)
{
    if (bitrate <= 0 || data_len <= tag_len) return 0u;
    return (uint32_t)(((uint64_t)(data_len - tag_len) * 8u) / (uint64_t)(uint32_t)bitrate);
}

#endif
