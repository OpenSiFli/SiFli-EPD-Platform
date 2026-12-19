/* SPDX-License-Identifier: Apache-2.0 */
#include "epd_memory.h"
#include "raster.h"
#include "raster_budget.h"
#include <string.h>

static void *extended_alloc(size_t size)
{
    return raster_reserve(EPD_MEMORY_REGION_HCPU_PSRAM, &size, 1) ?
        epd_app_alloc(size, EPD_APP_PSRAM) : NULL;
}

static void *extended_realloc(void *memory, size_t size)
{
    /* A move can hold the old allocation until the complete new block exists. */
    return !size || raster_reserve(EPD_MEMORY_REGION_HCPU_PSRAM, &size, 1) ?
        epd_app_realloc(memory, size, EPD_APP_PSRAM) : NULL;
}

/* Use the SDK decoder for JPEG scans unsupported by the streaming decoder. */
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_SIMD
#define STBI_NO_FAILURE_STRINGS
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 2048
#define STBI_MALLOC(n) extended_alloc(n)
#define STBI_REALLOC(p, n) extended_realloc((p), (n))
#define STBI_FREE(p) epd_app_free(p)
#define STBI_ASSERT(x) RT_ASSERT(x)
#include "stb_image.h"

bool raster_jpeg_extended(raster_decoder_t *decoder, uint8_t *prefix, size_t length)
{
    uint8_t *pixels = NULL;
    bool ok = false;
    if (decoder->file_size > RASTER_JPEG_INPUT_LIMIT)
    { strcpy(decoder->error, "extended JPEG exceeds 2 MB"); goto done; }
    if (!prefix)
    { strcpy(decoder->error, "out of image memory"); goto done; }
    if (length > decoder->file_size || decoder->position != length)
    { strcpy(decoder->error, "incomplete JPEG data"); goto done; }
    uint8_t *data = extended_realloc(prefix, decoder->file_size);
    if (!data) { strcpy(decoder->error, "out of image memory"); goto done; }
    prefix = data;
    if (!raster_read(decoder, prefix + length, decoder->file_size - length) ||
        raster_cancelled(decoder)) goto done;
    /* Require an end marker; stb_image may otherwise return partial pixels
     * for a truncated scan. JPEG permits bytes following the end marker. */
    size_t end = decoder->file_size;
    while (end > 1 && !(prefix[end - 2] == 0xff && prefix[end - 1] == 0xd9)) --end;
    if (end < 2) { strcpy(decoder->error, "incomplete JPEG data"); goto done; }
    int width, height, components;
    if (!stbi_info_from_memory(prefix, (int)end, &width, &height, &components))
    { strcpy(decoder->error, "unable to read JPEG header"); goto done; }
    if (width <= 0 || height <= 0 || (unsigned)width > 1048576u / (unsigned)height)
    { strcpy(decoder->error, "extended JPEG exceeds 1048576 pixels"); goto done; }
    pixels = stbi_load_from_memory(prefix, (int)end, &width, &height, &components, 1);
    if (!pixels) { strcpy(decoder->error, "JPEG decode failed or out of memory"); goto done; }
    epd_app_free(prefix);
    prefix = NULL;
    if (raster_cancelled(decoder)) goto done;
    ok = raster_sink_init(decoder, width, height, true);
    for (unsigned y = 0; ok && y < (unsigned)height; ++y)
    {
        if (raster_cancelled(decoder)) { ok = false; break; }
        raster_sink_row(decoder, 0, y, 1, pixels + (size_t)y * width, width, RASTER_GRAY8);
    }
done:
    stbi_image_free(pixels);
    epd_app_free(prefix);
    return ok;
}
