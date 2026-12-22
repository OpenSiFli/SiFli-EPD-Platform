/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "reading_font_validate.h"
#include "platform/epd_locale.h"
#include "storage_file.h"
#include "epd_memory.h"
#include <dfs_posix.h>

#ifdef _WIN32
#include <windows.h>
int test_open(const char *path, int flags, int mode)
{
    (void)mode;
    /* Support UTF-8 paths and fall back to active code page for Windows argv. */
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    UINT cp = CP_UTF8;
    if (wlen <= 0)
    {
        cp = CP_ACP;
        wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, NULL, 0);
    }
    if (wlen > 0)
    {
        wchar_t *wpath = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
        if (wpath)
        {
            MultiByteToWideChar(cp, 0, path, -1, wpath, wlen);
            int fd = _wopen(wpath, flags | _O_BINARY, 0);
            free(wpath);
            return fd;
        }
    }
    return _open(path, flags | _O_BINARY, 0);
}
int test_read(int fd, void *buf, unsigned int n) { return _read(fd, buf, n); }
test_off_t test_lseek(int fd, test_off_t offset, int whence) { return _lseeki64(fd, offset, whence); }
int test_close(int fd) { return _close(fd); }
int test_fstat(int fd, struct _stat64 *st) { return _fstat64(fd, st); }
#endif

static bool verbose_logs;

rt_tick_t rt_tick_get(void)
{
    return (rt_tick_t)((uint64_t)clock() * RT_TICK_PER_SECOND / CLOCKS_PER_SEC);
}

void rt_kprintf(const char *fmt, ...)
{
    if (!verbose_logs) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
}

void *epd_app_alloc(size_t size, epd_app_memory_t region)
{
    (void)region;
    return malloc(size);
}

void epd_app_free(void *memory) { free(memory); }

const char *epd_locale_get(void) { return "zh_cn"; }
const char *storage_path_root(const char *path) { (void)path; return STORAGE_FLASH_ROOT; }
void storage_lock(void) {}
void storage_unlock(void) {}
uint32_t storage_card_session(void) { return 1u; }
bool storage_session_valid(storage_volume_t volume, uint32_t session) { (void)volume; (void)session; return true; }
uint32_t storage_volume_revision(storage_volume_t volume) { (void)volume; return 1u; }
uint32_t storage_path_revision(const char *path) { (void)path; return 1u; }
uint32_t storage_file_writers(const char *path) { (void)path; return 0u; }

/* ---- Minimal TrueType builder for synthetic regression tests ---- */

typedef struct
{
    uint8_t *data;
    size_t len, cap;
} buf_t;

static void buf_reserve(buf_t *b, size_t add)
{
    if (b->len + add <= b->cap) return;
    size_t ncap = b->cap ? b->cap : 4096u;
    while (ncap < b->len + add) ncap *= 2u;
    uint8_t *p = (uint8_t *)realloc(b->data, ncap);
    assert(p != NULL);
    b->data = p;
    b->cap = ncap;
}

static void buf_u8(buf_t *b, uint8_t v) { buf_reserve(b, 1); b->data[b->len++] = v; }
static void buf_u16(buf_t *b, uint16_t v)
{
    buf_reserve(b, 2);
    b->data[b->len++] = (uint8_t)(v >> 8);
    b->data[b->len++] = (uint8_t)(v & 0xff);
}
static void buf_u32(buf_t *b, uint32_t v)
{
    buf_reserve(b, 4);
    b->data[b->len++] = (uint8_t)(v >> 24);
    b->data[b->len++] = (uint8_t)((v >> 16) & 0xff);
    b->data[b->len++] = (uint8_t)((v >> 8) & 0xff);
    b->data[b->len++] = (uint8_t)(v & 0xff);
}
static void buf_bytes(buf_t *b, const void *src, size_t n)
{
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}
static void buf_zeros(buf_t *b, size_t n)
{
    if (!n) return;
    buf_reserve(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}
static void buf_pad4(buf_t *b)
{
    while (b->len & 3u) buf_u8(b, 0);
}

typedef struct
{
    char tag[4];
    const uint8_t *data;
    size_t len;
} ttf_table_t;

static void write_ttf_file(const char *path, uint16_t num_glyphs,
                           const uint8_t *glyf_data, size_t glyf_len,
                           const uint32_t *loca_offsets, const char *family_ascii)
{
    /* head (54 bytes), loca format = 1 (long offsets) */
    buf_t head = {0};
    buf_u32(&head, 0x00010000u);
    buf_u32(&head, 0x00010000u);
    buf_u32(&head, 0);
    buf_u32(&head, 0x5f0f3cf5u);
    buf_u16(&head, 0);
    buf_u16(&head, 1000); /* unitsPerEm */
    buf_zeros(&head, 16);
    buf_u16(&head, 0); buf_u16(&head, 0); buf_u16(&head, 500); buf_u16(&head, 500);
    buf_u16(&head, 0); buf_u16(&head, 8); buf_u16(&head, 2);
    buf_u16(&head, 1); /* indexToLocFormat = 1 */
    buf_u16(&head, 0);
    assert(head.len == 54);

    /* hhea (36 bytes) */
    buf_t hhea = {0};
    buf_u32(&hhea, 0x00010000u);
    buf_u16(&hhea, 800); /* ascent */
    buf_u16(&hhea, (uint16_t)-200); /* descent */
    buf_u16(&hhea, 0); /* lineGap */
    buf_zeros(&hhea, 22);
    buf_u16(&hhea, 0); /* metricDataFormat */
    buf_u16(&hhea, 1); /* numberOfHMetrics */
    assert(hhea.len == 36);

    /* hmtx */
    buf_t hmtx = {0};
    buf_u16(&hmtx, 500); buf_u16(&hmtx, 0);
    buf_zeros(&hmtx, ((size_t)num_glyphs - 1u) * 2u);

    /* maxp (32 bytes) */
    buf_t maxp = {0};
    buf_u32(&maxp, 0x00010000u);
    buf_u16(&maxp, num_glyphs);
    buf_zeros(&maxp, 26);
    assert(maxp.len == 32);

    /* cmap: single format 4 subtable mapping 0xFFFF -> 0 */
    buf_t cmap = {0};
    buf_u16(&cmap, 0); buf_u16(&cmap, 1);
    buf_u16(&cmap, 3); buf_u16(&cmap, 1); buf_u32(&cmap, 12);
    buf_u16(&cmap, 4); buf_u16(&cmap, 24); buf_u16(&cmap, 0);
    buf_u16(&cmap, 2); buf_u16(&cmap, 2); buf_u16(&cmap, 0); buf_u16(&cmap, 0);
    buf_u16(&cmap, 0xffff); buf_u16(&cmap, 0);
    buf_u16(&cmap, 0xffff); buf_u16(&cmap, 1); buf_u16(&cmap, 0);

    /* loca */
    buf_t loca = {0};
    for (unsigned i = 0; i <= num_glyphs; ++i) buf_u32(&loca, loca_offsets[i]);

    /* name: UTF-16BE platform 3, encoding 1, lang 0x409, id 1 */
    buf_t name = {0};
    size_t flen = strlen(family_ascii);
    buf_u16(&name, 0); buf_u16(&name, 1); buf_u16(&name, 18);
    buf_u16(&name, 3); buf_u16(&name, 1); buf_u16(&name, 0x409);
    buf_u16(&name, 1); buf_u16(&name, (uint16_t)(flen * 2u)); buf_u16(&name, 0);
    for (size_t i = 0; i < flen; ++i) buf_u16(&name, (uint16_t)(uint8_t)family_ascii[i]);

    ttf_table_t tables[8] = {
        {"cmap", cmap.data, cmap.len},
        {"glyf", glyf_data, glyf_len},
        {"head", head.data, head.len},
        {"hhea", hhea.data, hhea.len},
        {"hmtx", hmtx.data, hmtx.len},
        {"loca", loca.data, loca.len},
        {"maxp", maxp.data, maxp.len},
        {"name", name.data, name.len},
    };

    buf_t out = {0};
    buf_u32(&out, 0x00010000u);
    buf_u16(&out, 8); buf_u16(&out, 128); buf_u16(&out, 3); buf_u16(&out, 0);
    uint32_t offset = 12u + 8u * 16u;
    for (unsigned i = 0; i < 8; ++i)
    {
        buf_bytes(&out, tables[i].tag, 4);
        buf_u32(&out, 0);
        buf_u32(&out, offset);
        buf_u32(&out, (uint32_t)tables[i].len);
        offset += (uint32_t)((tables[i].len + 3u) & ~3u);
    }
    for (unsigned i = 0; i < 8; ++i)
    {
        buf_bytes(&out, tables[i].data, tables[i].len);
        buf_pad4(&out);
    }

    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(out.data, 1, out.len, fp) == out.len);
    fclose(fp);

    free(head.data); free(hhea.data); free(hmtx.data); free(maxp.data);
    free(cmap.data); free(loca.data); free(name.data); free(out.data);
}

/* Build a valid simple glyph with arbitrary instructions, points, and delta modes. */
static void append_simple_glyph(buf_t *glyf, uint16_t points, uint16_t instructions,
                                bool use_short_deltas, bool use_rle)
{
    assert(points >= 1u && points <= 4096u);
    buf_u16(glyf, 1); /* numberOfContours = 1 */
    buf_u16(glyf, 0); buf_u16(glyf, 0); buf_u16(glyf, 500); buf_u16(glyf, 500);
    buf_u16(glyf, (uint16_t)(points - 1u)); /* endPtsOfContours[0] */
    buf_u16(glyf, instructions);
    buf_zeros(glyf, instructions);

    /* Flags:
     * short_deltas -> x-short (0x02) + x-pos (0x10) + y-short (0x04) + y-pos (0x20) = 0x36
     * !short_deltas -> 16-bit deltas for both axes = 0x00 (or same-xy 0x30 when rle) */
    uint8_t base_flag = use_short_deltas ? 0x36u : (use_rle ? 0x30u : 0x00u);
    if (use_rle)
    {
        unsigned rem = points;
        while (rem > 0)
        {
            unsigned run = rem > 256u ? 256u : rem;
            if (run == 1u)
            {
                buf_u8(glyf, base_flag);
            }
            else
            {
                buf_u8(glyf, (uint8_t)(base_flag | 0x08u));
                buf_u8(glyf, (uint8_t)(run - 1u));
            }
            rem -= run;
        }
    }
    else
    {
        for (unsigned i = 0; i < points; ++i) buf_u8(glyf, base_flag);
    }

    if (use_short_deltas)
    {
        for (unsigned axis = 0; axis < 2; ++axis)
            for (unsigned i = 0; i < points; ++i)
                buf_u8(glyf, (uint8_t)(i & 1u)); /* stays within [0, 2048] */
    }
    else if (!use_rle)
    {
        for (unsigned axis = 0; axis < 2; ++axis)
            for (unsigned i = 0; i < points; ++i)
                buf_u16(glyf, (uint16_t)((i & 1u) ? 1 : (uint16_t)-1));
    }
}

static void test_stream_boundaries_and_rle(void)
{
    buf_t glyf = {0};
    uint32_t loca[5] = {0};

    /* Glyph 0: empty */
    loca[0] = 0;
    loca[1] = 0;

    /* Glyph 1: 300-byte instructions (crosses 256B stream buffer) + 200 16-bit delta points
     * with odd-aligned start so vf_stream_u16 straddles the 256-byte buffer refill boundary! */
    loca[1] = (uint32_t)glyf.len;
    append_simple_glyph(&glyf, 200, 301, false, false);
    loca[2] = (uint32_t)glyf.len;

    /* Glyph 2: 500 points using RLE + short deltas (crosses multiple 256B chunks) */
    append_simple_glyph(&glyf, 500, 17, true, true);
    loca[3] = (uint32_t)glyf.len;

    /* Glyph 3: composite glyph referencing Glyph 1 and Glyph 2 */
    buf_u16(&glyf, (uint16_t)-1);
    buf_u16(&glyf, 0); buf_u16(&glyf, 0); buf_u16(&glyf, 500); buf_u16(&glyf, 500);
    buf_u16(&glyf, 0x0022u); buf_u16(&glyf, 1); buf_u8(&glyf, 0); buf_u8(&glyf, 0);
    buf_u16(&glyf, 0x0002u); buf_u16(&glyf, 2); buf_u8(&glyf, 10); buf_u8(&glyf, 0);
    loca[4] = (uint32_t)glyf.len;

    const char *path = "stream_boundary.ttf";
    write_ttf_file(path, 4, glyf.data, glyf.len, loca, "StreamTest");

    reading_font_info_t info;
    memset(&info, 0, sizeof(info));
    uint32_t proof = 0;
    rt_err_t rc = reading_font_validate_install(path, &info, NULL, &proof, NULL, NULL);
    assert(rc == RT_EOK);
    assert(strcmp(info.name, "StreamTest") == 0);
    assert(proof != 0);
    assert(reading_font_probe_installed(path, &info, proof, NULL, NULL) == RT_EOK);
    assert(reading_font_probe_installed(path, &info, proof ^ 1u, NULL, NULL) == -RT_EINVAL);

    free(glyf.data);
    remove(path);
}

static void test_large_cjk_work_budget(void)
{
    /* Verify both dense CJK point counts (exceeding the old 16M per-byte cap)
     * and files above the old 32 MiB ceiling (up to READING_FONT_FILE_MAX = 64 MiB):
     * 40,000 simple glyphs * 300 short-delta points = 12M points (~36.6 MiB). */
    _Static_assert(READING_FONT_FILE_MAX == 64u * 1024u * 1024u, "expected 64 MiB font ceiling");
    const unsigned nglyphs = 40000u;
    const uint16_t pts = 300u;

    buf_t proto = {0};
    append_simple_glyph(&proto, pts, 0, true, false);
    assert(proto.len > 900u);

    buf_t glyf = {0};
    buf_reserve(&glyf, proto.len * nglyphs);
    uint32_t *loca = (uint32_t *)malloc((nglyphs + 1u) * sizeof(uint32_t));
    assert(loca != NULL);
    for (unsigned g = 0; g < nglyphs; ++g)
    {
        loca[g] = (uint32_t)glyf.len;
        buf_bytes(&glyf, proto.data, proto.len);
    }
    loca[nglyphs] = (uint32_t)glyf.len;

    const char *path = "large_cjk_kai.ttf";
    write_ttf_file(path, (uint16_t)nglyphs, glyf.data, glyf.len, loca, "LargeCJK");

    reading_font_info_t info;
    memset(&info, 0, sizeof(info));
    uint32_t proof = 0;
    rt_err_t rc = reading_font_validate_install(path, &info, NULL, &proof, NULL, NULL);
    assert(rc == RT_EOK);
    assert(strcmp(info.name, "LargeCJK") == 0);
    assert(info.size > 32u * 1024u * 1024u && info.size <= READING_FONT_FILE_MAX);

    free(proto.data);
    free(glyf.data);
    free(loca);
    remove(path);
}

static void test_rle_work_bomb_rejected(void)
{
    /* Compact ~1.8 MiB file whose 45,000 glyphs expand via RLE to 157,500,000 points
     * (> VF_WORK = 128M). Must still be rejected by vf_charge() with -RT_EINVAL. */
    const unsigned nglyphs = 45000u;
    const uint16_t pts = 3500u;

    buf_t proto = {0};
    append_simple_glyph(&proto, pts, 0, false, true);
    assert(proto.len < 64u);

    buf_t glyf = {0};
    buf_reserve(&glyf, proto.len * nglyphs);
    uint32_t *loca = (uint32_t *)malloc((nglyphs + 1u) * sizeof(uint32_t));
    assert(loca != NULL);
    for (unsigned g = 0; g < nglyphs; ++g)
    {
        loca[g] = (uint32_t)glyf.len;
        buf_bytes(&glyf, proto.data, proto.len);
    }
    loca[nglyphs] = (uint32_t)glyf.len;

    const char *path = "rle_bomb.ttf";
    write_ttf_file(path, (uint16_t)nglyphs, glyf.data, glyf.len, loca, "Bomb");

    reading_font_info_t info;
    memset(&info, 0, sizeof(info));
    rt_err_t rc = reading_font_validate(path, &info, NULL, NULL);
    assert(rc == -RT_EINVAL);

    free(proto.data);
    free(glyf.data);
    free(loca);
    remove(path);
}

static void test_malformed_simple_glyphs(void)
{
    const char *path = "malformed.ttf";
    reading_font_info_t info;

    /* Case 1: reserved flag bit 0x80 set */
    {
        buf_t glyf = {0};
        buf_u16(&glyf, 1); buf_u16(&glyf, 0); buf_u16(&glyf, 0); buf_u16(&glyf, 10); buf_u16(&glyf, 10);
        buf_u16(&glyf, 0); /* 1 point */
        buf_u16(&glyf, 0); /* 0 instr */
        buf_u8(&glyf, 0xb0u); /* bit 7 set */
        uint32_t loca[2] = {0, (uint32_t)glyf.len};
        write_ttf_file(path, 1, glyf.data, glyf.len, loca, "BadFlag");
        memset(&info, 0, sizeof(info));
        assert(reading_font_validate(path, &info, NULL, NULL) == -RT_EINVAL);
        free(glyf.data);
    }

    /* Case 2: RLE repeat exceeds point count */
    {
        buf_t glyf = {0};
        buf_u16(&glyf, 1); buf_u16(&glyf, 0); buf_u16(&glyf, 0); buf_u16(&glyf, 10); buf_u16(&glyf, 10);
        buf_u16(&glyf, 2); /* 3 points */
        buf_u16(&glyf, 0);
        buf_u8(&glyf, 0x38u); buf_u8(&glyf, 5); /* 6 > 3 */
        uint32_t loca[2] = {0, (uint32_t)glyf.len};
        write_ttf_file(path, 1, glyf.data, glyf.len, loca, "BadRepeat");
        memset(&info, 0, sizeof(info));
        assert(reading_font_validate(path, &info, NULL, NULL) == -RT_EINVAL);
        free(glyf.data);
    }

    /* Case 3: truncated 16-bit coordinate delta */
    {
        buf_t glyf = {0};
        buf_u16(&glyf, 1); buf_u16(&glyf, 0); buf_u16(&glyf, 0); buf_u16(&glyf, 10); buf_u16(&glyf, 10);
        buf_u16(&glyf, 0); /* 1 point */
        buf_u16(&glyf, 0);
        buf_u8(&glyf, 0x00u); /* 16-bit X and 16-bit Y = 4 bytes needed */
        buf_u8(&glyf, 0); buf_u8(&glyf, 1); buf_u8(&glyf, 0); /* only 3 bytes */
        uint32_t loca[2] = {0, (uint32_t)glyf.len};
        write_ttf_file(path, 1, glyf.data, glyf.len, loca, "TruncCoord");
        memset(&info, 0, sizeof(info));
        assert(reading_font_validate(path, &info, NULL, NULL) == -RT_EINVAL);
        free(glyf.data);
    }

    /* Case 4: coordinate overflow (> 32767) */
    {
        buf_t glyf = {0};
        buf_u16(&glyf, 1); buf_u16(&glyf, 0); buf_u16(&glyf, 0); buf_u16(&glyf, 10); buf_u16(&glyf, 10);
        buf_u16(&glyf, 1); /* 2 points */
        buf_u16(&glyf, 0);
        buf_u8(&glyf, 0x20u); buf_u8(&glyf, 0x20u); /* 16-bit X, same Y */
        buf_u16(&glyf, 30000); buf_u16(&glyf, 3000); /* 33000 > 32767 */
        uint32_t loca[2] = {0, (uint32_t)glyf.len};
        write_ttf_file(path, 1, glyf.data, glyf.len, loca, "CoordOverflow");
        memset(&info, 0, sizeof(info));
        assert(reading_font_validate(path, &info, NULL, NULL) == -RT_EINVAL);
        free(glyf.data);
    }

    /* Case 5: instructions length past glyph end */
    {
        buf_t glyf = {0};
        buf_u16(&glyf, 1); buf_u16(&glyf, 0); buf_u16(&glyf, 0); buf_u16(&glyf, 10); buf_u16(&glyf, 10);
        buf_u16(&glyf, 0);
        buf_u16(&glyf, 500); /* 500 bytes of instructions, but 0 bytes follow */
        uint32_t loca[2] = {0, (uint32_t)glyf.len};
        write_ttf_file(path, 1, glyf.data, glyf.len, loca, "BadInstr");
        memset(&info, 0, sizeof(info));
        assert(reading_font_validate(path, &info, NULL, NULL) == -RT_EINVAL);
        free(glyf.data);
    }

    remove(path);
}

static bool cancel_after_polls(void *ctx)
{
    unsigned *remaining = (unsigned *)ctx;
    if (*remaining > 0) { --(*remaining); return false; }
    return true;
}

static void test_cancellation(void)
{
    const unsigned nglyphs = 500u;
    buf_t proto = {0};
    append_simple_glyph(&proto, 300, 0, false, true);

    buf_t glyf = {0};
    uint32_t *loca = (uint32_t *)malloc((nglyphs + 1u) * sizeof(uint32_t));
    assert(loca != NULL);
    for (unsigned g = 0; g < nglyphs; ++g)
    {
        loca[g] = (uint32_t)glyf.len;
        buf_bytes(&glyf, proto.data, proto.len);
    }
    loca[nglyphs] = (uint32_t)glyf.len;

    const char *path = "cancel.ttf";
    write_ttf_file(path, (uint16_t)nglyphs, glyf.data, glyf.len, loca, "CancelTest");

    unsigned polls = 10u;
    reading_font_info_t info;
    memset(&info, 0, sizeof(info));
    rt_err_t rc = reading_font_validate(path, &info, cancel_after_polls, &polls);
    assert(rc == -RT_EINTR);
    assert(polls == 0u);

    free(proto.data);
    free(glyf.data);
    free(loca);
    remove(path);
}

int main(int argc, char **argv)
{
    if (argc > 1)
    {
        verbose_logs = true;
        for (int i = 1; i < argc; ++i)
        {
            reading_font_info_t info;
            memset(&info, 0, sizeof(info));
            uint32_t proof = 0;
            rt_err_t rc = reading_font_validate_install(argv[i], &info, NULL, &proof, NULL, NULL);
            printf("EXTERNAL %s -> rc=%d name=\"%s\" size=%lu sig=0x%08lx proof=0x%08lx\n",
                   argv[i], rc, info.name, (unsigned long)info.size,
                   (unsigned long)info.signature, (unsigned long)proof);
            if (rc != RT_EOK) return 1;
            rt_err_t probe_rc = reading_font_probe_installed(argv[i], &info, proof, NULL, NULL);
            if (probe_rc != RT_EOK)
            {
                printf("EXTERNAL PROBE FAILED %s -> rc=%d\n", argv[i], probe_rc);
                return 2;
            }
        }
        return 0;
    }

    test_stream_boundaries_and_rle();
    test_large_cjk_work_budget();
    test_rle_work_bomb_rejected();
    test_malformed_simple_glyphs();
    test_cancellation();
    printf("reading_font_validate: all 5 test groups passed.\n");
    return 0;
}
