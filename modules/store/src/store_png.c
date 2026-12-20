/* SPDX-License-Identifier: Apache-2.0 */
#include "store_png.h"
#include "epd_memory.h"
#include "platform/epd_app.h"
#include "src/draw/lv_image_decoder_private.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "storage.h"
#include <dfs_posix.h>
#include <miniz.h>
#include <rtthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ICON_LRU_SLOTS         32u
#define RAW_PNG_SLOTS          32u
#define RAW_PNG_TOTAL_LIMIT    (192u * 1024u)
#define MAX_PNG_FILE           (64u * 1024u)
#define MAX_PNG_DIM            256u

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint8_t paeth_pred(uint8_t a, uint8_t b, uint8_t c)
{
    int p = (int)a + (int)b - (int)c;
    int pa = abs(p - (int)a);
    int pb = abs(p - (int)b);
    int pc = abs(p - (int)c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static bool unfilter_rows(uint8_t *raw, unsigned h, size_t stride, unsigned bpp)
{
    for (unsigned y = 0; y < h; ++y)
    {
        uint8_t *row = raw + (size_t)y * (stride + 1u);
        uint8_t filter = row[0];
        uint8_t *cur = row + 1u;
        const uint8_t *prev = y > 0 ? (raw + (size_t)(y - 1u) * (stride + 1u) + 1u) : NULL;
        if (filter == 0) continue;
        for (size_t x = 0; x < stride; ++x)
        {
            uint8_t a = x >= bpp ? cur[x - bpp] : 0;
            uint8_t b = prev ? prev[x] : 0;
            uint8_t c = (prev && x >= bpp) ? prev[x - bpp] : 0;
            if (filter == 1) cur[x] = (uint8_t)(cur[x] + a);
            else if (filter == 2) cur[x] = (uint8_t)(cur[x] + b);
            else if (filter == 3) cur[x] = (uint8_t)(cur[x] + (((unsigned)a + (unsigned)b) >> 1));
            else if (filter == 4) cur[x] = (uint8_t)(cur[x] + paeth_pred(a, b, c));
            else return false;
        }
    }
    return true;
}

bool store_png_decode_to_l8(const uint8_t *png_data, size_t png_len,
                            uint8_t *out_l8, unsigned target_w, unsigned target_h)
{
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (!png_data || png_len < 33 || !out_l8 || !target_w || !target_h) return false;
    if (memcmp(png_data, sig, 8) != 0) return false;

    unsigned w = 0, h = 0, depth = 0, ctype = 0;
    bool have_ihdr = false, have_plte = false;
    uint8_t pal_l8[256];
    uint8_t pal_a[256];
    memset(pal_l8, 255, sizeof(pal_l8));
    memset(pal_a, 255, sizeof(pal_a));
    unsigned pal_count = 0;

    /* First pass: collect IHDR, PLTE, tRNS, and total IDAT size */
    size_t pos = 8;
    size_t idat_total = 0;
    while (pos + 12 <= png_len)
    {
        uint32_t clen = read_be32(png_data + pos);
        const uint8_t *tag = png_data + pos + 4;
        const uint8_t *cdata = png_data + pos + 8;
        if (pos + 12u + clen > png_len) return false;

        if (memcmp(tag, "IHDR", 4) == 0 && clen == 13)
        {
            w = read_be32(cdata);
            h = read_be32(cdata + 4);
            depth = cdata[8];
            ctype = cdata[9];
            if (cdata[10] != 0 || cdata[11] != 0 || cdata[12] != 0) return false; /* no interlace */
            if (w == 0 || h == 0 || w > MAX_PNG_DIM || h > MAX_PNG_DIM) return false;
            if (depth != 1 && depth != 2 && depth != 4 && depth != 8) return false;
            if (ctype != 0 && ctype != 2 && ctype != 3 && ctype != 4 && ctype != 6) return false;
            if (ctype != 0 && ctype != 3 && depth != 8) return false;
            have_ihdr = true;
        }
        else if (memcmp(tag, "PLTE", 4) == 0 && (clen % 3u) == 0)
        {
            pal_count = clen / 3u;
            if (pal_count > 256u) pal_count = 256u;
            for (unsigned i = 0; i < pal_count; ++i)
            {
                unsigned r = cdata[i * 3u];
                unsigned g = cdata[i * 3u + 1u];
                unsigned b = cdata[i * 3u + 2u];
                pal_l8[i] = (uint8_t)((77u * r + 150u * g + 29u * b + 128u) >> 8);
            }
            have_plte = true;
        }
        else if (memcmp(tag, "tRNS", 4) == 0 && ctype == 3)
        {
            unsigned n = clen > 256u ? 256u : clen;
            for (unsigned i = 0; i < n; ++i) pal_a[i] = cdata[i];
        }
        else if (memcmp(tag, "IDAT", 4) == 0)
        {
            idat_total += clen;
        }
        else if (memcmp(tag, "IEND", 4) == 0)
        {
            break;
        }
        pos += 12u + clen;
    }

    if (!have_ihdr || idat_total == 0 || idat_total > MAX_PNG_FILE) return false;
    if (ctype == 3 && !have_plte) return false;

    /* Apply palette alpha compositing onto pure white paper */
    if (ctype == 3)
    {
        for (unsigned i = 0; i < pal_count; ++i)
        {
            unsigned a = pal_a[i];
            pal_l8[i] = (uint8_t)((pal_l8[i] * a + 255u * (255u - a) + 127u) / 255u);
        }
    }

    unsigned channels = (ctype == 0 || ctype == 3) ? 1u :
                        (ctype == 2) ? 3u : (ctype == 4) ? 2u : 4u;
    size_t bits_per_row = (size_t)w * channels * depth;
    size_t stride = (bits_per_row + 7u) / 8u;
    unsigned bpp = (channels * depth + 7u) / 8u;
    size_t raw_size = (size_t)h * (stride + 1u);

    uint8_t *idat = epd_app_alloc(idat_total, EPD_APP_PSRAM);
    uint8_t *raw = epd_app_alloc(raw_size, EPD_APP_PSRAM);
    uint8_t *src_l8 = epd_app_alloc((size_t)w * (size_t)h, EPD_APP_PSRAM);
    tinfl_decompressor *decomp = tinfl_decompressor_alloc();
    bool ok = false;

    if (!idat || !raw || !src_l8 || !decomp) goto cleanup;

    /* Second pass: copy IDAT payload */
    pos = 8;
    size_t off = 0;
    while (pos + 12 <= png_len)
    {
        uint32_t clen = read_be32(png_data + pos);
        const uint8_t *tag = png_data + pos + 4;
        if (memcmp(tag, "IDAT", 4) == 0)
        {
            memcpy(idat + off, png_data + pos + 8, clen);
            off += clen;
        }
        else if (memcmp(tag, "IEND", 4) == 0) break;
        pos += 12u + clen;
    }

    tinfl_init(decomp);
    size_t in_bytes = idat_total;
    size_t out_bytes = raw_size;
    tinfl_status st = tinfl_decompress(
        decomp, idat, &in_bytes, raw, raw, &out_bytes,
        TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (st != TINFL_STATUS_DONE || out_bytes != raw_size) goto cleanup;
    if (!unfilter_rows(raw, h, stride, bpp)) goto cleanup;

    /* Convert unfiltered rows to source w*h L8 */
    for (unsigned y = 0; y < h; ++y)
    {
        const uint8_t *cur = raw + (size_t)y * (stride + 1u) + 1u;
        uint8_t *dst = src_l8 + (size_t)y * w;
        for (unsigned x = 0; x < w; ++x)
        {
            uint8_t lum = 255;
            if (ctype == 3)
            {
                unsigned idx = 0;
                if (depth == 8) idx = cur[x];
                else if (depth == 4) idx = (cur[x >> 1] >> ((1u - (x & 1u)) * 4u)) & 0x0Fu;
                else if (depth == 2) idx = (cur[x >> 2] >> ((3u - (x & 3u)) * 2u)) & 0x03u;
                else idx = (cur[x >> 3] >> (7u - (x & 7u))) & 0x01u;
                lum = pal_l8[idx & 0xFFu];
            }
            else if (ctype == 0)
            {
                if (depth == 8) lum = cur[x];
                else if (depth == 4) lum = (uint8_t)(((cur[x >> 1] >> ((1u - (x & 1u)) * 4u)) & 0x0Fu) * 17u);
                else if (depth == 2) lum = (uint8_t)(((cur[x >> 2] >> ((3u - (x & 3u)) * 2u)) & 0x03u) * 85u);
                else lum = ((cur[x >> 3] >> (7u - (x & 7u))) & 1u) ? 255u : 0u;
            }
            else if (ctype == 2)
            {
                const uint8_t *px = cur + (size_t)x * 3u;
                lum = (uint8_t)((77u * px[0] + 150u * px[1] + 29u * px[2] + 128u) >> 8);
            }
            else if (ctype == 4)
            {
                unsigned g = cur[x * 2u], a = cur[x * 2u + 1u];
                lum = (uint8_t)((g * a + 255u * (255u - a) + 127u) / 255u);
            }
            else if (ctype == 6)
            {
                const uint8_t *px = cur + (size_t)x * 4u;
                unsigned g = (77u * px[0] + 150u * px[1] + 29u * px[2] + 128u) >> 8;
                unsigned a = px[3];
                lum = (uint8_t)((g * a + 255u * (255u - a) + 127u) / 255u);
            }
            dst[x] = lum;
        }
    }

    /* Resize into target_w * target_h with simple bilinear/box sampling */
    if (w == target_w && h == target_h)
    {
        memcpy(out_l8, src_l8, (size_t)w * (size_t)h);
    }
    else
    {
        for (unsigned ty = 0; ty < target_h; ++ty)
        {
            unsigned sy0 = (ty * h) / target_h;
            unsigned sy1 = ((ty + 1u) * h) / target_h;
            if (sy1 <= sy0) sy1 = sy0 + 1u;
            if (sy1 > h) sy1 = h;
            for (unsigned tx = 0; tx < target_w; ++tx)
            {
                unsigned sx0 = (tx * w) / target_w;
                unsigned sx1 = ((tx + 1u) * w) / target_w;
                if (sx1 <= sx0) sx1 = sx0 + 1u;
                if (sx1 > w) sx1 = w;
                unsigned sum = 0, cnt = 0;
                for (unsigned sy = sy0; sy < sy1; ++sy)
                    for (unsigned sx = sx0; sx < sx1; ++sx)
                    {
                        sum += src_l8[sy * w + sx];
                        ++cnt;
                    }
                out_l8[ty * target_w + tx] = (uint8_t)(cnt ? (sum + cnt / 2u) / cnt : 255u);
            }
        }
    }
    ok = true;

cleanup:
    if (decomp) tinfl_decompressor_free(decomp);
    epd_app_free(src_l8);
    epd_app_free(raw);
    epd_app_free(idat);
    return ok;
}

void store_png_placeholder_l8(const char *app_id, uint8_t *out_l8, unsigned w, unsigned h)
{
    if (!out_l8 || !w || !h) return;
    memset(out_l8, 255, (size_t)w * (size_t)h);
    /* Crisp 2px outer ink border */
    for (unsigned y = 0; y < h; ++y)
    {
        for (unsigned x = 0; x < w; ++x)
        {
            if (x < 2 || x >= w - 2 || y < 2 || y >= h - 2)
                out_l8[y * w + x] = 32;
        }
    }
    /* Minimal inner emblem */
    unsigned seed = 0;
    if (app_id) for (const char *p = app_id; *p; ++p) seed += (unsigned char)*p;
    unsigned pad = w / 4u;
    for (unsigned y = pad; y < h - pad; ++y)
    {
        for (unsigned x = pad; x < w - pad; ++x)
        {
            bool border = (x < pad + 2 || x >= w - pad - 2 || y < pad + 2 || y >= h - pad - 2);
            bool cross = (seed % 2u == 0) && (abs((int)x - (int)(w / 2u)) <= 1 || abs((int)y - (int)(h / 2u)) <= 1);
            if (border || cross) out_l8[y * w + x] = 48;
        }
    }
}

/* ---------- Thread-Safe In-Memory Raw PNG Cache (PSRAM) ---------- */

typedef struct
{
    bool used;
    uint32_t last_use;
    char key[40]; /* "<app_id>_<sha16>" */
    uint8_t *data;
    size_t len;
} raw_png_slot_t;

static rt_mutex_t raw_lock;
static raw_png_slot_t raw_slots[RAW_PNG_SLOTS];
static uint32_t raw_lru_clock;
static size_t raw_total_bytes;

static void raw_make_key(const char *app_id, const char *sha_prefix, char *out, size_t cap)
{
    snprintf(out, cap, "%s_%.16s", app_id ? app_id : "", sha_prefix ? sha_prefix : "");
}

static void raw_release_slot_locked(raw_png_slot_t *s)
{
    if (s->data)
    {
        epd_app_free(s->data);
        s->data = NULL;
    }
    if (raw_total_bytes >= s->len) raw_total_bytes -= s->len;
    else raw_total_bytes = 0;
    s->len = 0;
    s->used = false;
    s->key[0] = '\0';
}

void store_icon_raw_put(const char *app_id, const char *sha_prefix,
                        const uint8_t *png, size_t len)
{
    if (!raw_lock || !app_id || !*app_id || !png || len <= 32u || len > MAX_PNG_FILE) return;
    char key[40];
    raw_make_key(app_id, sha_prefix, key, sizeof(key));

    uint8_t *copy = epd_app_alloc(len, EPD_APP_PSRAM);
    if (!copy) return;
    memcpy(copy, png, len);

    if (rt_mutex_take(raw_lock, RT_WAITING_FOREVER) != RT_EOK)
    {
        epd_app_free(copy);
        return;
    }

    raw_png_slot_t *target = NULL;
    for (unsigned i = 0; i < RAW_PNG_SLOTS; ++i)
    {
        if (raw_slots[i].used && strcmp(raw_slots[i].key, key) == 0)
        {
            target = &raw_slots[i];
            break;
        }
    }
    if (target)
        raw_release_slot_locked(target);

    while (raw_total_bytes + len > RAW_PNG_TOTAL_LIMIT)
    {
        raw_png_slot_t *victim = NULL;
        for (unsigned i = 0; i < RAW_PNG_SLOTS; ++i)
        {
            if (!raw_slots[i].used) continue;
            if (!victim || raw_slots[i].last_use < victim->last_use) victim = &raw_slots[i];
        }
        if (!victim) break;
        raw_release_slot_locked(victim);
    }

    if (!target)
    {
        for (unsigned i = 0; i < RAW_PNG_SLOTS; ++i)
        {
            if (!raw_slots[i].used) { target = &raw_slots[i]; break; }
            if (!target || raw_slots[i].last_use < target->last_use) target = &raw_slots[i];
        }
        if (target && target->used) raw_release_slot_locked(target);
    }

    if (target)
    {
        target->used = true;
        target->last_use = ++raw_lru_clock;
        snprintf(target->key, sizeof(target->key), "%s", key);
        target->data = copy;
        target->len = len;
        raw_total_bytes += len;
        copy = NULL;
    }

    rt_mutex_release(raw_lock);
    epd_app_free(copy);
}

bool store_icon_raw_has(const char *app_id, const char *sha_prefix)
{
    if (!raw_lock || !app_id || !*app_id) return false;
    char key[40];
    raw_make_key(app_id, sha_prefix, key, sizeof(key));
    bool found = false;
    if (rt_mutex_take(raw_lock, RT_WAITING_FOREVER) == RT_EOK)
    {
        for (unsigned i = 0; i < RAW_PNG_SLOTS; ++i)
        {
            if (raw_slots[i].used && strcmp(raw_slots[i].key, key) == 0)
            {
                raw_slots[i].last_use = ++raw_lru_clock;
                found = true;
                break;
            }
        }
        rt_mutex_release(raw_lock);
    }
    return found;
}

static bool store_icon_raw_copy(const char *app_id, const char *sha_prefix,
                                uint8_t **out_buf, size_t *out_len)
{
    if (!raw_lock || !app_id || !*app_id || !out_buf || !out_len) return false;
    *out_buf = NULL;
    *out_len = 0;
    char key[40];
    raw_make_key(app_id, sha_prefix, key, sizeof(key));

    if (rt_mutex_take(raw_lock, RT_WAITING_FOREVER) != RT_EOK) return false;
    for (unsigned i = 0; i < RAW_PNG_SLOTS; ++i)
    {
        if (raw_slots[i].used && strcmp(raw_slots[i].key, key) == 0 &&
            raw_slots[i].data && raw_slots[i].len > 32u)
        {
            uint8_t *buf = epd_app_alloc(raw_slots[i].len, EPD_APP_PSRAM);
            if (buf)
            {
                memcpy(buf, raw_slots[i].data, raw_slots[i].len);
                *out_buf = buf;
                *out_len = raw_slots[i].len;
                raw_slots[i].last_use = ++raw_lru_clock;
            }
            break;
        }
    }
    rt_mutex_release(raw_lock);
    return *out_buf != NULL;
}

void store_icon_raw_clear(void)
{
    if (!raw_lock) return;
    if (rt_mutex_take(raw_lock, RT_WAITING_FOREVER) == RT_EOK)
    {
        for (unsigned i = 0; i < RAW_PNG_SLOTS; ++i)
            raw_release_slot_locked(&raw_slots[i]);
        raw_total_bytes = 0;
        raw_lru_clock = 0;
        rt_mutex_release(raw_lock);
    }
}

/* ---------- UI-Thread L8 Icon LRU Cache ---------- */

typedef struct
{
    bool used;
    bool real_icon;
    uint32_t last_use;
    uint32_t checked_rev;
    unsigned size_px;
    char key[48]; /* "<app_id>_<sha12>_<px>" */
    uint8_t *raw_alloc;
    uint8_t *pixels;
    lv_image_dsc_t dsc;
} icon_slot_t;

static icon_slot_t icon_slots[ICON_LRU_SLOTS];
static uint32_t icon_lru_clock;

void store_icon_cache_init(void)
{
    memset(icon_slots, 0, sizeof(icon_slots));
    icon_lru_clock = 0;
    memset(raw_slots, 0, sizeof(raw_slots));
    raw_lru_clock = 0;
    raw_total_bytes = 0;
    if (!raw_lock)
        raw_lock = rt_mutex_create("sticon", RT_IPC_FLAG_PRIO);
}

static void release_slot(icon_slot_t *slot)
{
    if (slot->used || slot->dsc.data || slot->raw_alloc)
    {
        lv_draw_wait_for_finish();
        lv_image_cache_drop(&slot->dsc);
        lv_image_header_cache_drop(&slot->dsc);
        slot->dsc.data = NULL;
        slot->dsc.data_size = 0;
    }
    if (slot->raw_alloc)
    {
        epd_app_free(slot->raw_alloc);
        slot->raw_alloc = NULL;
    }
    slot->pixels = NULL;
    slot->used = false;
    slot->real_icon = false;
    slot->checked_rev = 0;
    slot->key[0] = '\0';
}

void store_icon_cache_clear(void)
{
    lv_draw_wait_for_finish();
    for (unsigned i = 0; i < ICON_LRU_SLOTS; ++i)
        release_slot(&icon_slots[i]);
    store_icon_raw_clear();
}

void store_icon_cache_deinit(void)
{
    store_icon_cache_clear();
    if (raw_lock)
    {
        rt_mutex_delete(raw_lock);
        raw_lock = NULL;
    }
}

const lv_image_dsc_t *store_icon_cache_get(const char *app_id, const char *png_path,
                                           const char *sha_prefix, unsigned size_px,
                                           uint32_t icon_rev, bool *out_changed)
{
    if (out_changed) *out_changed = false;
    if (!app_id || !size_px) return NULL;
    char key[48];
    snprintf(key, sizeof(key), "%s_%.12s_%u", app_id, sha_prefix ? sha_prefix : "", size_px);

    /* 1. Check decoded L8 LRU cache hit */
    icon_slot_t *hit = NULL;
    for (unsigned i = 0; i < ICON_LRU_SLOTS; ++i)
    {
        if (icon_slots[i].used && strcmp(icon_slots[i].key, key) == 0)
        {
            hit = &icon_slots[i];
            break;
        }
    }
    if (hit && (hit->real_icon || hit->checked_rev == icon_rev))
    {
        hit->last_use = ++icon_lru_clock;
        return &hit->dsc;
    }

    /* 2. Prefer in-memory raw PNG cache (zero SD I/O; works without TF card!) */
    uint8_t *png_buf = NULL;
    size_t png_len = 0;
    (void)store_icon_raw_copy(app_id, sha_prefix, &png_buf, &png_len);

    /* 3. Fallback to TF disk cache when not in raw PSRAM cache */
    if (!png_buf && png_path && *png_path && storage_card_io_available())
    {
        struct stat st;
        storage_lock();
        if (stat(png_path, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size > 32 && st.st_size <= (off_t)MAX_PNG_FILE)
        {
            png_buf = epd_app_alloc((size_t)st.st_size, EPD_APP_PSRAM);
            if (png_buf)
            {
                int fd = open(png_path, O_RDONLY, 0);
                if (fd >= 0)
                {
                    int got = read(fd, png_buf, (size_t)st.st_size);
                    close(fd);
                    if (got == (int)st.st_size) png_len = (size_t)got;
                }
            }
        }
        storage_unlock();
    }

    /* If we already had a placeholder and still no PNG, stamp checked_rev and return */
    if (hit && !png_len)
    {
        epd_app_free(png_buf);
        hit->checked_rev = icon_rev;
        hit->last_use = ++icon_lru_clock;
        return &hit->dsc;
    }

    /* 4. Pick slot (reuse hit or evict LRU) */
    icon_slot_t *slot = hit;
    if (!slot)
    {
        for (unsigned i = 0; i < ICON_LRU_SLOTS; ++i)
        {
            if (!icon_slots[i].used) { slot = &icon_slots[i]; break; }
            if (!slot || icon_slots[i].last_use < slot->last_use) slot = &icon_slots[i];
        }
    }

    size_t l8_bytes = (size_t)size_px * (size_t)size_px;
    uint8_t *raw_alloc = epd_app_alloc(l8_bytes + 64u, EPD_APP_PSRAM);
    if (!raw_alloc)
    {
        epd_app_free(png_buf);
        return hit ? &hit->dsc : NULL;
    }
    uint8_t *pixels = (uint8_t *)(((uintptr_t)raw_alloc + 63u) & ~(uintptr_t)63u);

    bool decoded = false;
    if (png_buf && png_len > 0)
        decoded = store_png_decode_to_l8(png_buf, png_len, pixels, size_px, size_px);
    epd_app_free(png_buf);

    if (!decoded)
        store_png_placeholder_l8(app_id, pixels, size_px, size_px);

    {
        lv_draw_buf_t clean_buf = {.data = pixels, .data_size = (uint32_t)l8_bytes};
        epd_app_clean_draw_buffer(&clean_buf);
    }

    if (slot->used)
        release_slot(slot);

    slot->used = true;
    slot->real_icon = decoded;
    slot->checked_rev = icon_rev;
    slot->size_px = size_px;
    slot->last_use = ++icon_lru_clock;
    snprintf(slot->key, sizeof(slot->key), "%s", key);
    slot->raw_alloc = raw_alloc;
    slot->pixels = pixels;
    memset(&slot->dsc, 0, sizeof(slot->dsc));
    slot->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    slot->dsc.header.cf = LV_COLOR_FORMAT_L8;
    slot->dsc.header.w = (uint32_t)size_px;
    slot->dsc.header.h = (uint32_t)size_px;
    slot->dsc.header.stride = (uint32_t)size_px;
    slot->dsc.data_size = (uint32_t)l8_bytes;
    slot->dsc.data = pixels;
    if (out_changed) *out_changed = true;
    return &slot->dsc;
}
