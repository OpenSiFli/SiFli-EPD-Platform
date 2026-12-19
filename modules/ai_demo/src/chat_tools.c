#include "chat_tools.h"
#include "platform/epd_memory.h"
#include "platform/epd_calendar.h"
#include "platform/epd_reminder.h"
#include "platform/epd_sound.h"
#include "platform/epd_system.h"
#include "platform/epd_widget.h"
#include "services/cloud/epd_cloud.h"
#include "services/net/network.h"
#include "storage.h"
#include "storage_file.h"
#include "system_time.h"
#include <cJSON.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _MSC_VER
#include <direct.h>
#include <io.h>
#define chat_mkdir(p) _mkdir(p)
#else
#include <dirent.h>
#include <unistd.h>
#define chat_mkdir(p) mkdir((p), 0)
#endif
#ifndef AI_DEMO_HOST_TEST
#include "platform/epd_locale.h"
#include "../../weather/weather_retry.h"
#endif

static bool chat_tools_is_en(const chat_tool_ctx_t *ctx)
{
    if (ctx && ctx->read_ui_state) {
        chat_ui_device_state_t ui = {0};
        if (ctx->read_ui_state(ctx->user, &ui) && ui.locale[0])
            return !strcmp(ui.locale, "en_us");
    }
#ifndef AI_DEMO_HOST_TEST
    return !strcmp(epd_locale_get(), "en_us");
#else
    return false;
#endif
}

#ifndef NOTES_ROOT_DIR
#define NOTES_ROOT_DIR "/sdcard/Notes"
#endif
#ifndef BOOKS_SD_DIR
#define BOOKS_SD_DIR "/sdcard/book"
#endif
#ifndef BOOKS_FLASH_DIR
#define BOOKS_FLASH_DIR "/flash"
#endif

#define AI_REM_MAGIC 0x314D5241u /* "ARM1" */
#define AI_REM_VERSION 1u
#define AI_REM_MAX_ITEMS 64u

#define NOT1_MAGIC 0x31544F4Eu /* "NOT1" */
#define NOT1_TEXT_LIMIT (256u * 1024u)
#define NOT1_MAX_BLOCKS 256u
#define NOT1_TITLE_MAX 160u
#define NOT1_NOTEBOOK_MAX 96u

enum {
    NOT1_KIND_TEXT = 0,
    NOT1_KIND_HEADING = 1,
    NOT1_KIND_QUOTE = 2,
    NOT1_KIND_RULE = 3,
    NOT1_KIND_TASK = 4
};

typedef struct {
    uint32_t id;
    int32_t lead_minutes;
    epd_calendar_rule_t rule;
    char title[96];
} ai_rem_item_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t next_id;
    uint32_t count;
    ai_rem_item_t items[AI_REM_MAX_ITEMS];
} ai_rem_store_t;

#ifndef AI_DEMO_HOST_TEST
#define WEATHER_CACHE_MAGIC 0x57584932u
#define WEATHER_CACHE_VERSION 4u
typedef struct {
    uint32_t host_crc, key_crc;
    int64_t saved_utc;
    rt_tick_t period_elapsed;
    weather_retry_t states[WEATHER_RETRY_COUNT];
} ai_weather_retry_record_t;
typedef struct {
    uint32_t config_crc;
    weather_info_t info;
    ai_weather_retry_record_t retry;
} ai_weather_cache_t;
#endif

static const char *const k_weekdays_en[7] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
};
static const char *const k_weekdays_zh[7] = {
    "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"
};
static const char *const k_repeat_names[5] = {
    "none", "daily", "weekly", "monthly", "yearly"
};
static const char *const k_frontlight_modes[3] = {
    "mixed", "cool", "warm"
};

/* ---------- UTF-8 & String Helpers ---------- */

static size_t utf8_char_len(const unsigned char *s, size_t left)
{
    if (!left) return 0;
    unsigned char c = s[0];
    if (c < 0x80u) return 1;
    if ((c & 0xE0u) == 0xC0u) {
        if (left >= 2 && (s[1] & 0xC0u) == 0x80u && c >= 0xC2u) return 2;
        return 0;
    }
    if ((c & 0xF0u) == 0xE0u) {
        if (left >= 3 && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u &&
            !(c == 0xE0u && s[1] < 0xA0u) && !(c == 0xEDu && s[1] >= 0xA0u))
            return 3;
        return 0;
    }
    if ((c & 0xF8u) == 0xF0u) {
        if (left >= 4 && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u &&
            (s[3] & 0xC0u) == 0x80u && !(c == 0xF0u && s[1] < 0x90u) &&
            !(c == 0xF4u && s[1] >= 0x90u) && c <= 0xF4u)
            return 4;
        return 0;
    }
    return 0;
}

static size_t utf8_prefix_len(const char *s, size_t len, size_t cap)
{
    if (!s || !cap) return 0;
    size_t limit = len < cap ? len : cap;
    size_t pos = 0;
    while (pos < limit) {
        size_t w = utf8_char_len((const unsigned char *)s + pos, limit - pos);
        if (!w) break;
        pos += w;
    }
    return pos;
}

static void copy_utf8_clean(char *dst, size_t cap, const char *src, size_t src_len)
{
    if (!dst || !cap) return;
    size_t out = 0;
    size_t pos = 0;
    while (src && pos < src_len && out + 1 < cap) {
        size_t w = utf8_char_len((const unsigned char *)src + pos, src_len - pos);
        if (!w) {
            ++pos;
            continue;
        }
        if (out + w >= cap) break;
        memcpy(dst + out, src + pos, w);
        out += w;
        pos += w;
    }
    dst[out] = 0;
}

static bool contains_icase(const char *haystack, const char *needle)
{
    if (!needle || !*needle) return true;
    if (!haystack || !*haystack) return false;
    size_t nlen = strlen(needle);
    for (const char *h = haystack; *h; ++h) {
        size_t i = 0;
        while (i < nlen && h[i]) {
            unsigned char a = (unsigned char)h[i];
            unsigned char b = (unsigned char)needle[i];
            if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
            if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
            if (a != b) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool parse_date_ymd(const char *s, epd_date_t *out)
{
    int y = 0, m = 0, d = 0;
    char extra = 0;
    if (!s || !out || sscanf(s, "%d-%d-%d%c", &y, &m, &d, &extra) != 3) return false;
    if (y < 1901 || y > 2099 || m < 1 || m > 12 || d < 1 || d > 31) return false;
    epd_date_t dt = {(int16_t)y, (uint8_t)m, (uint8_t)d};
    if (!epd_date_valid(dt)) return false;
    *out = dt;
    return true;
}

static bool parse_time_hm(const char *s, int *hour, int *minute)
{
    int h = -1, m = -1, sec = 0;
    char extra = 0;
    if (!s || !hour || !minute) return false;
    int n = sscanf(s, "%d:%d:%d%c", &h, &m, &sec, &extra);
    if (n != 2 && n != 3) return false;
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return false;
    *hour = h;
    *minute = m;
    return true;
}

static void format_tz(int16_t tz_minutes, char *out, size_t cap)
{
    char sign = tz_minutes >= 0 ? '+' : '-';
    int abs_m = tz_minutes >= 0 ? tz_minutes : -tz_minutes;
    snprintf(out, cap, "UTC%c%02d:%02d", sign, abs_m / 60, abs_m % 60);
}

static bool json_str_field(const cJSON *obj, const char *key, const char **out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(v) || !v->valuestring) return false;
    *out = v->valuestring;
    return true;
}

static bool json_int_field(const cJSON *obj, const char *key, int *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(v)) return false;
    double d = v->valuedouble;
    if (d < (double)INT_MIN || d > (double)INT_MAX) return false;
    *out = (int)d;
    return true;
}

static bool json_bool_field(const cJSON *obj, const char *key, bool *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsBool(v)) return false;
    *out = cJSON_IsTrue(v) != 0;
    return true;
}

/* ---------- Bounded UTF-8-Safe JSON Writer ---------- */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
    bool need_comma[8];
    unsigned depth;
} jw_t;

static void jw_init(jw_t *w, char *buf, size_t cap)
{
    memset(w, 0, sizeof(*w));
    w->buf = buf;
    w->cap = cap;
    if (buf && cap) buf[0] = 0;
}

static void jw_raw_n(jw_t *w, const char *s, size_t n)
{
    if (w->overflow || !w->buf || !w->cap) return;
    if (n >= w->cap - w->len) {
        w->overflow = true;
        return;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = 0;
}

static void jw_raw(jw_t *w, const char *s)
{
    jw_raw_n(w, s, strlen(s));
}

static void jw_comma(jw_t *w)
{
    if (w->depth < 8 && w->need_comma[w->depth]) jw_raw_n(w, ",", 1);
    if (w->depth < 8) w->need_comma[w->depth] = true;
}

static void jw_open_obj(jw_t *w)
{
    jw_comma(w);
    jw_raw_n(w, "{", 1);
    if (w->depth + 1 < 8) {
        ++w->depth;
        w->need_comma[w->depth] = false;
    }
}

static void jw_close_obj(jw_t *w)
{
    if (w->depth > 0) --w->depth;
    jw_raw_n(w, "}", 1);
}

static void jw_open_arr(jw_t *w)
{
    jw_comma(w);
    jw_raw_n(w, "[", 1);
    if (w->depth + 1 < 8) {
        ++w->depth;
        w->need_comma[w->depth] = false;
    }
}

static void jw_close_arr(jw_t *w)
{
    if (w->depth > 0) --w->depth;
    jw_raw_n(w, "]", 1);
}

static void jw_quoted_n(jw_t *w, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    jw_raw_n(w, "\"", 1);
    size_t pos = 0;
    while (s && pos < n && !w->overflow) {
        unsigned char c = (unsigned char)s[pos];
        if (c == '"') { jw_raw_n(w, "\\\"", 2); ++pos; }
        else if (c == '\\') { jw_raw_n(w, "\\\\", 2); ++pos; }
        else if (c == '\b') { jw_raw_n(w, "\\b", 2); ++pos; }
        else if (c == '\f') { jw_raw_n(w, "\\f", 2); ++pos; }
        else if (c == '\n') { jw_raw_n(w, "\\n", 2); ++pos; }
        else if (c == '\r') { jw_raw_n(w, "\\r", 2); ++pos; }
        else if (c == '\t') { jw_raw_n(w, "\\t", 2); ++pos; }
        else if (c < 0x20u) {
            char esc[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15u]};
            jw_raw_n(w, esc, 6);
            ++pos;
        } else if (c < 0x80u) {
            jw_raw_n(w, s + pos, 1);
            ++pos;
        } else {
            size_t clen = utf8_char_len((const unsigned char *)s + pos, n - pos);
            if (clen) {
                jw_raw_n(w, s + pos, clen);
                pos += clen;
            } else {
                ++pos; /* Skip invalid UTF-8 byte so encoder never fails */
            }
        }
    }
    jw_raw_n(w, "\"", 1);
}

static void jw_key(jw_t *w, const char *key)
{
    jw_comma(w);
    jw_quoted_n(w, key, strlen(key));
    jw_raw_n(w, ":", 1);
    if (w->depth < 8) w->need_comma[w->depth] = false;
}

static void jw_str_n(jw_t *w, const char *s, size_t n)
{
    jw_comma(w);
    jw_quoted_n(w, s ? s : "", s ? n : 0);
}

static void jw_str(jw_t *w, const char *s)
{
    jw_str_n(w, s, s ? strlen(s) : 0);
}

static void jw_int(jw_t *w, int64_t v)
{
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    jw_comma(w);
    if (n > 0) jw_raw_n(w, tmp, (size_t)n);
}

static void jw_bool(jw_t *w, bool v)
{
    jw_comma(w);
    jw_raw(w, v ? "true" : "false");
}

static void jw_kv_str(jw_t *w, const char *k, const char *v)
{
    jw_key(w, k);
    jw_str(w, v);
}

static void jw_kv_int(jw_t *w, const char *k, int64_t v)
{
    jw_key(w, k);
    jw_int(w, v);
}

static void jw_kv_bool(jw_t *w, const char *k, bool v)
{
    jw_key(w, k);
    jw_bool(w, v);
}

static void write_error_json(char *out, size_t cap, const char *code, const char *message)
{
    jw_t w;
    jw_init(&w, out, cap);
    jw_open_obj(&w);
    jw_kv_bool(&w, "ok", false);
    jw_kv_str(&w, "error", code ? code : "error");
    if (message && *message) jw_kv_str(&w, "message", message);
    jw_close_obj(&w);
}

/* ---------- Native NOT1 Note Codec (Notes App Compatible) ---------- */

typedef struct {
    unsigned char *data;
    size_t size;
    size_t cap;
    bool failed;
} not1_buf_t;

static void not1_buf_free(not1_buf_t *b)
{
    epd_app_free(b->data);
    memset(b, 0, sizeof(*b));
}

static bool not1_buf_append(not1_buf_t *b, const void *src, size_t n)
{
    if (b->failed) return false;
    if (!n) return true;
    if (b->size + n > 300u * 1024u) { b->failed = true; return false; }
    if (b->size + n > b->cap) {
        size_t next = b->cap ? b->cap * 2u : 1024u;
        while (next < b->size + n) next *= 2u;
        unsigned char *p = epd_app_alloc(next, EPD_APP_PSRAM);
        if (!p) { b->failed = true; return false; }
        if (b->size) memcpy(p, b->data, b->size);
        epd_app_free(b->data);
        b->data = p;
        b->cap = next;
    }
    memcpy(b->data + b->size, src, n);
    b->size += n;
    return true;
}

static void not1_put_u32(not1_buf_t *b, uint32_t v)
{
    unsigned char bytes[4] = {
        (unsigned char)(v & 0xFFu), (unsigned char)((v >> 8) & 0xFFu),
        (unsigned char)((v >> 16) & 0xFFu), (unsigned char)((v >> 24) & 0xFFu)
    };
    not1_buf_append(b, bytes, 4);
}

static void not1_put_str_n(not1_buf_t *b, const char *s, size_t n)
{
    not1_put_u32(b, (uint32_t)n);
    if (n && s) not1_buf_append(b, s, n);
}

static void not1_put_str(not1_buf_t *b, const char *s)
{
    not1_put_str_n(b, s, s ? strlen(s) : 0);
}

static uint32_t rd_u32_le(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

typedef struct {
    uint32_t kind;
    uint32_t checked;
    const char *text;
    size_t len;
} parsed_block_t;

/* Strip balanced inline Markdown **bold** and `code` markers for plain-text NOT1 blocks. */
static size_t strip_inline_markdown(char *dst, size_t cap, const char *src, size_t len)
{
    if (!dst || !cap) return 0;
    size_t out = 0;
    size_t i = 0;
    while (i < len && out + 1 < cap) {
        if (i + 3 < len && src[i] == '*' && src[i + 1] == '*') {
            size_t close = i + 2;
            bool found = false;
            while (close + 1 < len && src[close] != '\n' && src[close] != '\r') {
                if (src[close] == '*' && src[close + 1] == '*' && close > i + 2) {
                    found = true;
                    break;
                }
                ++close;
            }
            if (found) {
                for (size_t k = i + 2; k < close && out + 1 < cap; ++k) dst[out++] = src[k];
                i = close + 2;
                continue;
            }
        }
        if (i + 2 < len && src[i] == '`') {
            size_t close = i + 1;
            bool found = false;
            while (close < len && src[close] != '\n' && src[close] != '\r') {
                if (src[close] == '`' && close > i + 1) { found = true; break; }
                ++close;
            }
            if (found) {
                for (size_t k = i + 1; k < close && out + 1 < cap; ++k) dst[out++] = src[k];
                i = close + 1;
                continue;
            }
        }
        dst[out++] = src[i++];
    }
    dst[out] = 0;
    return out;
}

static bool encode_not1_file(uint32_t id, uint32_t now_utc, const char *title,
                             const char *notebook, const parsed_block_t *blocks,
                             size_t count, uint32_t block0_source,
                             not1_buf_t *out)
{
    not1_put_u32(out, NOT1_MAGIC);
    not1_put_u32(out, id);
    not1_put_u32(out, 1u);                        /* revision */
    not1_put_u32(out, (uint32_t)(count + 1u));    /* next_block */
    not1_put_u32(out, now_utc);                   /* created */
    not1_put_u32(out, now_utc);                   /* updated */
    not1_put_u32(out, 0u);                        /* flags: not pinned, not deleted */
    not1_put_str(out, title);
    not1_put_str(out, notebook);
    not1_put_u32(out, (uint32_t)count);
    for (size_t i = 0; i < count; ++i) {
        not1_put_u32(out, (uint32_t)(i + 1u));    /* block id */
        not1_put_u32(out, blocks[i].kind);
        not1_put_u32(out, blocks[i].checked ? 1u : 0u);
        not1_put_u32(out, i == 0 ? block0_source : 0u); /* source / cached task count */
        not1_put_u32(out, 0u);                    /* milliseconds */
        if (blocks[i].len > 0 && blocks[i].text) {
            char *plain = epd_app_alloc(blocks[i].len + 1u, EPD_APP_PSRAM);
            if (plain) {
                size_t plen = strip_inline_markdown(plain, blocks[i].len + 1u, blocks[i].text, blocks[i].len);
                not1_put_str_n(out, plain, plen);
                epd_app_free(plain);
            } else {
                not1_put_str_n(out, blocks[i].text, blocks[i].len);
            }
        } else {
            not1_put_str_n(out, "", 0);
        }
        not1_put_str_n(out, "", 0);               /* original */
        not1_put_str_n(out, "", 0);               /* attachment */
        not1_put_u32(out, 0u);                    /* span_count */
        not1_put_u32(out, 0u);                    /* mark_count */
    }
    if (out->failed) return false;
    uint32_t crc = storage_crc32(out->data, out->size);
    not1_put_u32(out, crc);
    return !out->failed;
}

static bool hex8_to_id(const char *name, uint32_t *out)
{
    if (!name || strlen(name) != 8) return false;
    uint32_t v = 0;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned c = (unsigned char)name[i];
        if (c >= '0' && c <= '9') c -= '0';
        else if (c >= 'a' && c <= 'f') c = c - 'a' + 10u;
        else if (c >= 'A' && c <= 'F') c = c - 'A' + 10u;
        else return false;
        v = (v << 4) | c;
    }
    if (!v) return false;
    *out = v;
    return true;
}

bool chat_notes_create(const char *title, const char *content, const char *notebook,
                       char *out_id, size_t out_id_cap,
                       size_t *out_blocks, char *out_err, size_t out_err_cap)
{
    if (out_id && out_id_cap) out_id[0] = 0;
    if (out_blocks) *out_blocks = 0;
    if (out_err && out_err_cap) out_err[0] = 0;

    if (!content || !*content) {
        if (out_err) snprintf(out_err, out_err_cap, "empty_content");
        return false;
    }
    if (!storage_available(STORAGE_SD)) {
        if (out_err) snprintf(out_err, out_err_cap, "sd_unavailable");
        return false;
    }
    uint32_t session = storage_card_session();
    if (!session || !storage_session_valid(STORAGE_SD, session)) {
        if (out_err) snprintf(out_err, out_err_cap, "sd_unavailable");
        return false;
    }

    size_t content_len = strlen(content);
    if (content_len > NOT1_TEXT_LIMIT - 512u)
        content_len = utf8_prefix_len(content, content_len, NOT1_TEXT_LIMIT - 512u);

    /* Sanitize UTF-8 copy of content so block slices are guaranteed valid UTF-8. */
    char *clean = epd_app_alloc(content_len + 1u, EPD_APP_PSRAM);
    parsed_block_t *blocks = epd_app_alloc(sizeof(*blocks) * NOT1_MAX_BLOCKS, EPD_APP_PSRAM);
    if (!clean || !blocks) {
        epd_app_free(clean);
        epd_app_free(blocks);
        if (out_err) snprintf(out_err, out_err_cap, "no_memory");
        return false;
    }
    copy_utf8_clean(clean, content_len + 1u, content, content_len);

    char clean_title[NOT1_TITLE_MAX];
    char clean_notebook[NOT1_NOTEBOOK_MAX];
    bool en = chat_tools_is_en(NULL);
    const char *raw_title = (title && *title) ? title : (en ? "AI Note" : "AI 笔记");
    const char *raw_notebook = (notebook && *notebook) ? notebook : (en ? "AI Chat" : "AI 对话");
    copy_utf8_clean(clean_title, sizeof(clean_title), raw_title, strlen(raw_title));
    copy_utf8_clean(clean_notebook, sizeof(clean_notebook), raw_notebook, strlen(raw_notebook));
    for (char *p = clean_title; *p; ++p) if (*p == '\r' || *p == '\n') *p = ' ';
    for (char *p = clean_notebook; *p; ++p) if (*p == '\r' || *p == '\n') *p = ' ';

    /* Split content into native Notes blocks (headings, tasks, quotes, rules, text). */
    size_t bcount = 0;
    uint32_t unchecked_tasks = 0;
    bool prev_was_blank = true;
    const char *cur = clean;
    while (*cur && bcount < NOT1_MAX_BLOCKS) {
        const char *eol = cur;
        while (*eol && *eol != '\r' && *eol != '\n') ++eol;
        size_t llen = (size_t)(eol - cur);
        while (llen && (cur[llen - 1] == ' ' || cur[llen - 1] == '\t')) --llen;
        const char *trim = cur;
        while (llen && (*trim == ' ' || *trim == '\t')) { ++trim; --llen; }

        if (!llen) {
            prev_was_blank = true;
            cur = *eol == '\r' && eol[1] == '\n' ? eol + 2 : (*eol ? eol + 1 : eol);
            continue;
        }

        const char *t = trim;
        size_t tlen = llen;
        uint32_t kind = NOT1_KIND_TEXT;
        uint32_t checked = 0;

        if (tlen >= 2 && t[0] == '#') {
            size_t h = 0;
            while (h < tlen && h < 6 && t[h] == '#') ++h;
            if (h < tlen && t[h] == ' ') {
                kind = NOT1_KIND_HEADING;
                t += h + 1;
                tlen -= h + 1;
            }
        } else if (tlen >= 5 && tlen <= 96 && t[0] == '*' && t[1] == '*' &&
                   t[tlen - 2] == '*' && t[tlen - 1] == '*') {
            bool inner_stars = false;
            for (size_t k = 2; k + 2 < tlen; ++k) {
                if (t[k] == '*' && t[k + 1] == '*') { inner_stars = true; break; }
            }
            if (!inner_stars) {
                kind = NOT1_KIND_HEADING;
                t += 2;
                tlen -= 4;
            }
        } else if (tlen >= 6 && (t[0] == '-' || t[0] == '*') && t[1] == ' ' &&
                   t[2] == '[' && (t[3] == ' ' || t[3] == 'x' || t[3] == 'X') &&
                   t[4] == ']' && t[5] == ' ') {
            kind = NOT1_KIND_TASK;
            checked = (t[3] == 'x' || t[3] == 'X') ? 1u : 0u;
            if (!checked) ++unchecked_tasks;
            t += 6;
            tlen -= 6;
        } else if (tlen >= 2 && t[0] == '>' && t[1] == ' ') {
            kind = NOT1_KIND_QUOTE;
            t += 2;
            tlen -= 2;
        } else if (tlen >= 3 && ((t[0] == '-' && t[1] == '-' && t[2] == '-') ||
                                 (t[0] == '*' && t[1] == '*' && t[2] == '*'))) {
            bool all_same = true;
            for (size_t k = 0; k < tlen; ++k) if (t[k] != t[0]) { all_same = false; break; }
            if (all_same) {
                kind = NOT1_KIND_RULE;
                t = "";
                tlen = 0;
            }
        }

        if (kind == NOT1_KIND_TEXT && !prev_was_blank && bcount > 0 &&
            blocks[bcount - 1].kind == NOT1_KIND_TEXT) {
            const char *prev_start = blocks[bcount - 1].text;
            blocks[bcount - 1].len = (size_t)(eol - prev_start);
        } else {
            blocks[bcount].kind = kind;
            blocks[bcount].checked = checked;
            blocks[bcount].text = t;
            blocks[bcount].len = tlen;
            ++bcount;
        }
        prev_was_blank = false;
        cur = *eol == '\r' && eol[1] == '\n' ? eol + 2 : (*eol ? eol + 1 : eol);
    }
    if (!bcount) {
        blocks[0].kind = NOT1_KIND_TEXT;
        blocks[0].checked = 0;
        blocks[0].text = clean;
        blocks[0].len = strlen(clean);
        bcount = 1;
    }

    int64_t utc64 = system_time_get_utc();
    uint32_t now_utc = system_time_utc_valid(utc64) && utc64 > 0 ? (uint32_t)utc64 : 0u;

    /* Allocate unique 8-hex note directory under /sdcard/Notes. */
    uint32_t id = (uint32_t)rt_tick_get() ^ now_utc;
    if (!id) id = 1u;
    char dir_path[160];
    char att_path[180];
    char note_path[180];
    char sum_path[180];
    bool created = false;

    storage_lock();
    bool ok = storage_session_valid(STORAGE_SD, session) && storage_mkdirs(NOTES_ROOT_DIR);
    if (ok) {
        for (unsigned attempt = 0; attempt < 4096 && storage_session_valid(STORAGE_SD, session); ++attempt) {
            snprintf(dir_path, sizeof(dir_path), "%s/%08lx", NOTES_ROOT_DIR, (unsigned long)id);
            struct stat st;
            if (stat(dir_path, &st) != 0) {
                if (chat_mkdir(dir_path) == 0) {
                    created = true;
                    break;
                }
                break;
            }
            if (++id == 0) id = 1u;
        }
        if (created) {
            snprintf(att_path, sizeof(att_path), "%s/%08lx/attachments", NOTES_ROOT_DIR, (unsigned long)id);
            ok = storage_mkdirs(att_path);
        } else {
            ok = false;
        }
    }
    storage_unlock();

    if (!ok) {
        epd_app_free(clean);
        epd_app_free(blocks);
        if (out_err) snprintf(out_err, out_err_cap, "io_error");
        return false;
    }

    not1_buf_t note_bin = {0};
    not1_buf_t sum_bin = {0};
    ok = encode_not1_file(id, now_utc, clean_title, clean_notebook, blocks, bcount, 0u, &note_bin);

    /* Build summary.bin (single text block <= 191 bytes, source = unchecked_tasks). */
    char summary_text[192];
    summary_text[0] = 0;
    for (size_t i = 0; i < bcount; ++i) {
        if (blocks[i].len > 0) {
            copy_utf8_clean(summary_text, sizeof(summary_text), blocks[i].text, blocks[i].len);
            break;
        }
    }
    parsed_block_t sum_block = {NOT1_KIND_TEXT, 0, summary_text, strlen(summary_text)};
    bool sum_ok = ok && encode_not1_file(id, now_utc, clean_title, clean_notebook,
                                         &sum_block, 1u, unchecked_tasks, &sum_bin);

    if (ok) {
        snprintf(note_path, sizeof(note_path), "%s/%08lx/note.bin", NOTES_ROOT_DIR, (unsigned long)id);
        snprintf(sum_path, sizeof(sum_path), "%s/%08lx/summary.bin", NOTES_ROOT_DIR, (unsigned long)id);
        storage_lock();
        ok = storage_session_valid(STORAGE_SD, session) &&
             storage_file_replace(note_path, note_bin.data, note_bin.size);
        if (ok && sum_ok) (void)storage_file_replace(sum_path, sum_bin.data, sum_bin.size);
        storage_unlock();
    }

    not1_buf_free(&note_bin);
    not1_buf_free(&sum_bin);
    epd_app_free(clean);
    epd_app_free(blocks);

    if (!ok) {
        if (out_err) snprintf(out_err, out_err_cap, "save_failed");
        return false;
    }
    if (out_id && out_id_cap) snprintf(out_id, out_id_cap, "%08lx", (unsigned long)id);
    if (out_blocks) *out_blocks = bcount;
    return true;
}

/* ---------- Lightweight NOT1 Reader (for search_notes tool) ---------- */

typedef struct {
    uint32_t id, revision, created, updated, tasks;
    bool pinned, deleted;
    char title[NOT1_TITLE_MAX];
    char notebook[NOT1_NOTEBOOK_MAX];
    char summary[192];
} note_meta_t;

static unsigned char *read_sd_file(const char *path, uint32_t session, size_t max_bytes, size_t *out_size)
{
    *out_size = 0;
    storage_lock();
    if (!storage_session_valid(STORAGE_SD, session) || !storage_file_recover(path)) {
        storage_unlock();
        return NULL;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 44 || (size_t)st.st_size > max_bytes) {
        storage_unlock();
        return NULL;
    }
    size_t fsize = (size_t)st.st_size;
    unsigned char *buf = epd_app_alloc(fsize, EPD_APP_PSRAM);
    if (!buf) {
        storage_unlock();
        return NULL;
    }
    int fd = open(path, O_RDONLY, 0);
    size_t got = 0;
    bool ok = fd >= 0;
    while (ok && got < fsize) {
        int n = read(fd, buf + got, fsize - got);
        if (n <= 0) { ok = false; break; }
        got += (size_t)n;
    }
    if (fd >= 0) close(fd);
    storage_unlock();
    if (!ok || got != fsize) {
        epd_app_free(buf);
        return NULL;
    }
    uint32_t crc = rd_u32_le(buf + fsize - 4);
    if (crc != storage_crc32(buf, fsize - 4)) {
        epd_app_free(buf);
        return NULL;
    }
    *out_size = fsize - 4;
    return buf;
}

typedef struct {
    const unsigned char *p;
    size_t left;
    bool err;
} dec_t;

static uint32_t dec_u32(dec_t *d)
{
    if (d->err || d->left < 4) { d->err = true; return 0; }
    uint32_t v = rd_u32_le(d->p);
    d->p += 4;
    d->left -= 4;
    return v;
}

static bool dec_str_slice(dec_t *d, const char **ptr, size_t *len, size_t max_len)
{
    uint32_t n = dec_u32(d);
    if (d->err || n > max_len || n > d->left) { d->err = true; return false; }
    if (ptr) *ptr = (const char *)d->p;
    if (len) *len = n;
    d->p += n;
    d->left -= n;
    return true;
}

static bool decode_not1_meta_and_body(const unsigned char *data, size_t size, uint32_t expected_id,
                                      bool is_summary, note_meta_t *meta,
                                      char *body_out, size_t body_cap, bool *body_truncated)
{
    if (body_out && body_cap) body_out[0] = 0;
    if (body_truncated) *body_truncated = false;
    dec_t d = {data, size, false};
    if (dec_u32(&d) != NOT1_MAGIC) return false;
    memset(meta, 0, sizeof(*meta));
    meta->id = dec_u32(&d);
    meta->revision = dec_u32(&d);
    uint32_t next_block = dec_u32(&d);
    meta->created = dec_u32(&d);
    meta->updated = dec_u32(&d);
    uint32_t flags = dec_u32(&d);
    meta->pinned = (flags & 1u) != 0;
    meta->deleted = (flags & 2u) != 0;
    const char *sptr = NULL;
    size_t slen = 0;
    if (!dec_str_slice(&d, &sptr, &slen, NOT1_TITLE_MAX - 1u)) return false;
    copy_utf8_clean(meta->title, sizeof(meta->title), sptr, slen);
    if (!dec_str_slice(&d, &sptr, &slen, NOT1_NOTEBOOK_MAX - 1u)) return false;
    copy_utf8_clean(meta->notebook, sizeof(meta->notebook), sptr, slen);
    uint32_t count = dec_u32(&d);
    if (d.err || !meta->id || (expected_id && meta->id != expected_id) ||
        !meta->revision || !next_block || flags > 3u || count > 1024u)
        return false;

    size_t body_used = 0;
    for (uint32_t i = 0; i < count && !d.err; ++i) {
        (void)dec_u32(&d); /* block id */
        uint32_t kind = dec_u32(&d);
        uint32_t checked = dec_u32(&d);
        uint32_t source = dec_u32(&d);
        (void)dec_u32(&d); /* milliseconds */
        const char *btext = NULL;
        size_t blen = 0;
        if (!dec_str_slice(&d, &btext, &blen, NOT1_TEXT_LIMIT)) return false;
        if (!dec_str_slice(&d, NULL, NULL, NOT1_TEXT_LIMIT)) return false; /* original */
        if (!dec_str_slice(&d, NULL, NULL, 95u)) return false;             /* attachment */
        uint32_t spans = dec_u32(&d);
        if (d.err || spans > 2048u || (size_t)spans * 12u > d.left) return false;
        d.p += (size_t)spans * 12u;
        d.left -= (size_t)spans * 12u;
        uint32_t marks = dec_u32(&d);
        if (d.err || marks > 256u) return false;
        for (uint32_t m = 0; m < marks && !d.err; ++m) {
            (void)dec_u32(&d);
            if (!dec_str_slice(&d, NULL, NULL, 95u)) return false;
        }
        if (d.err) return false;

        if (is_summary && i == 0) {
            meta->tasks = source;
        } else if (!is_summary && kind == NOT1_KIND_TASK && !checked) {
            ++meta->tasks;
        }
        if (!meta->summary[0] && blen > 0) {
            copy_utf8_clean(meta->summary, sizeof(meta->summary), btext, blen);
        }
        if (body_out && body_cap > 1u) {
            const char *prefix = "";
            if (kind == NOT1_KIND_HEADING) prefix = "# ";
            else if (kind == NOT1_KIND_TASK) prefix = checked ? "[x] " : "[ ] ";
            else if (kind == NOT1_KIND_QUOTE) prefix = "> ";
            else if (kind == NOT1_KIND_RULE) prefix = "---";

            if (blen > 0 || kind == NOT1_KIND_RULE) {
                size_t need_nl = body_used > 0 ? 1u : 0u;
                size_t plen = strlen(prefix);
                if (body_used + need_nl + plen + 1u >= body_cap) {
                    if (body_truncated) *body_truncated = true;
                } else {
                    if (need_nl) body_out[body_used++] = '\n';
                    if (plen) { memcpy(body_out + body_used, prefix, plen); body_used += plen; }
                    size_t avail = body_cap - 1u - body_used;
                    if (blen > avail) {
                        size_t take = utf8_prefix_len(btext, blen, avail);
                        copy_utf8_clean(body_out + body_used, avail + 1u, btext, take);
                        body_used += strlen(body_out + body_used);
                        if (body_truncated) *body_truncated = true;
                    } else if (blen > 0) {
                        copy_utf8_clean(body_out + body_used, avail + 1u, btext, blen);
                        body_used += strlen(body_out + body_used);
                    }
                    body_out[body_used] = 0;
                }
            }
        }
    }
    return !d.err;
}

static bool load_note_meta(uint32_t id, uint32_t session, note_meta_t *meta)
{
    char path[180];
    size_t sz = 0;
    snprintf(path, sizeof(path), "%s/%08lx/summary.bin", NOTES_ROOT_DIR, (unsigned long)id);
    unsigned char *buf = read_sd_file(path, session, 16u * 1024u, &sz);
    if (buf) {
        bool ok = decode_not1_meta_and_body(buf, sz, id, true, meta, NULL, 0, NULL);
        epd_app_free(buf);
        if (ok) return true;
    }
    snprintf(path, sizeof(path), "%s/%08lx/note.bin", NOTES_ROOT_DIR, (unsigned long)id);
    buf = read_sd_file(path, session, 256u * 1024u, &sz);
    if (!buf) return false;
    bool ok = decode_not1_meta_and_body(buf, sz, id, false, meta, NULL, 0, NULL);
    epd_app_free(buf);
    return ok;
}

/* ---------- Tool Implementations ---------- */

static void tool_get_time_and_calendar(const cJSON *args, char *out, size_t cap, bool *is_error)
{
    const char *action = "now";
    (void)json_str_field(args, "action", &action);

    system_time_settings_t st;
    system_time_get_settings(&st);
    char tz_str[16];
    format_tz(st.timezone_minutes, tz_str, sizeof(tz_str));

    bool clock_ok = system_time_valid();
    struct tm now_tm = {0};
    epd_date_t today = {0};
    if (clock_ok && system_time_get_local(&now_tm)) {
        today.year = (int16_t)(now_tm.tm_year + 1900);
        today.month = (uint8_t)(now_tm.tm_mon + 1);
        today.day = (uint8_t)now_tm.tm_mday;
    } else {
        clock_ok = false;
    }

    jw_t w;
    jw_init(&w, out, cap);

    if (!strcmp(action, "now")) {
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_bool(&w, "clock_valid", clock_ok);
        jw_kv_str(&w, "timezone", tz_str);
        jw_kv_int(&w, "timezone_minutes", st.timezone_minutes);
        if (clock_ok) {
            char dstr[16], tstr[16], lunar[48];
            snprintf(dstr, sizeof(dstr), "%04d-%02u-%02u", today.year, today.month, today.day);
            snprintf(tstr, sizeof(tstr), "%02d:%02d:%02d", now_tm.tm_hour, now_tm.tm_min, now_tm.tm_sec);
            int wd = now_tm.tm_wday >= 0 && now_tm.tm_wday < 7 ? now_tm.tm_wday : 0;
            jw_kv_str(&w, "date", dstr);
            jw_kv_str(&w, "time", tstr);
            jw_kv_str(&w, "weekday_en", k_weekdays_en[wd]);
            jw_kv_str(&w, "weekday_zh", k_weekdays_zh[wd]);
            jw_kv_int(&w, "utc_timestamp", system_time_get_utc());
            if (epd_date_lunar_text(today, lunar, sizeof(lunar)) && lunar[0])
                jw_kv_str(&w, "lunar", lunar);
            const char *fest = epd_date_label(today, true, false);
            if (fest && *fest) jw_kv_str(&w, "festival_or_term", fest);
        } else {
            jw_kv_str(&w, "note", "System clock is not synchronized yet.");
        }
        jw_close_obj(&w);
        *is_error = false;
        return;
    }

    if (!strcmp(action, "gregorian_to_lunar")) {
        const char *d_in = NULL;
        epd_date_t d = today;
        if (json_str_field(args, "date", &d_in)) {
            if (!parse_date_ymd(d_in, &d)) {
                *is_error = true;
                write_error_json(out, cap, "invalid_date", "Expected YYYY-MM-DD in 1901-2099.");
                return;
            }
        } else if (!clock_ok) {
            *is_error = true;
            write_error_json(out, cap, "missing_date", "Clock invalid and no date supplied.");
            return;
        }
        epd_lunar_t l = {0};
        if (!epd_date_to_lunar(d, &l)) {
            *is_error = true;
            write_error_json(out, cap, "out_of_range", "Lunar conversion supports 1901-2099.");
            return;
        }
        char dstr[16], lunar[48];
        snprintf(dstr, sizeof(dstr), "%04d-%02u-%02u", d.year, d.month, d.day);
        epd_date_lunar_text(d, lunar, sizeof(lunar));
        int wd = epd_date_weekday(epd_date_day(d));
        const char *fest = epd_date_label(d, true, false);
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_str(&w, "gregorian", dstr);
        jw_kv_str(&w, "weekday_en", k_weekdays_en[wd]);
        jw_kv_str(&w, "weekday_zh", k_weekdays_zh[wd]);
        jw_kv_int(&w, "lunar_year", l.date.year);
        jw_kv_int(&w, "lunar_month", l.date.month);
        jw_kv_int(&w, "lunar_day", l.date.day);
        jw_kv_bool(&w, "lunar_leap", l.leap);
        jw_kv_str(&w, "lunar_text", lunar);
        if (fest && *fest) jw_kv_str(&w, "festival_or_term", fest);
        jw_close_obj(&w);
        *is_error = false;
        return;
    }

    if (!strcmp(action, "lunar_to_gregorian")) {
        int y = 0, m = 0, day = 0;
        bool leap = false;
        if (!json_int_field(args, "year", &y) || !json_int_field(args, "month", &m) ||
            !json_int_field(args, "day", &day)) {
            *is_error = true;
            write_error_json(out, cap, "missing_fields", "year, month, and day are required.");
            return;
        }
        (void)json_bool_field(args, "leap", &leap);
        epd_lunar_t l = {{(int16_t)y, (uint8_t)m, (uint8_t)day}, leap};
        epd_date_t d = {0};
        if (!epd_date_from_lunar(l, true, &d)) {
            *is_error = true;
            write_error_json(out, cap, "invalid_lunar_date", "Invalid lunar date or out of 1901-2099.");
            return;
        }
        char dstr[16], lunar[48];
        snprintf(dstr, sizeof(dstr), "%04d-%02u-%02u", d.year, d.month, d.day);
        epd_date_lunar_text(d, lunar, sizeof(lunar));
        int wd = epd_date_weekday(epd_date_day(d));
        const char *fest = epd_date_label(d, true, false);
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_str(&w, "gregorian", dstr);
        jw_kv_str(&w, "weekday_en", k_weekdays_en[wd]);
        jw_kv_str(&w, "weekday_zh", k_weekdays_zh[wd]);
        jw_kv_str(&w, "lunar_text", lunar);
        if (fest && *fest) jw_kv_str(&w, "festival_or_term", fest);
        jw_close_obj(&w);
        *is_error = false;
        return;
    }

    if (!strcmp(action, "date_diff")) {
        const char *s1 = NULL, *s2 = NULL;
        epd_date_t d1 = {0}, d2 = {0};
        bool has1 = json_str_field(args, "date", &s1);
        bool has2 = json_str_field(args, "target_date", &s2);
        if (has1 && has2) {
            if (!parse_date_ymd(s1, &d1) || !parse_date_ymd(s2, &d2)) {
                *is_error = true;
                write_error_json(out, cap, "invalid_date", "Expected YYYY-MM-DD dates.");
                return;
            }
        } else if ((has1 || has2) && clock_ok) {
            d1 = today;
            if (!parse_date_ymd(has2 ? s2 : s1, &d2)) {
                *is_error = true;
                write_error_json(out, cap, "invalid_date", "Expected YYYY-MM-DD date.");
                return;
            }
        } else {
            *is_error = true;
            write_error_json(out, cap, "missing_date", "Provide date and target_date.");
            return;
        }
        int32_t day1 = epd_date_day(d1), day2 = epd_date_day(d2);
        char b1[16], b2[16];
        snprintf(b1, sizeof(b1), "%04d-%02u-%02u", d1.year, d1.month, d1.day);
        snprintf(b2, sizeof(b2), "%04d-%02u-%02u", d2.year, d2.month, d2.day);
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_str(&w, "from_date", b1);
        jw_kv_str(&w, "to_date", b2);
        jw_kv_int(&w, "days", (int64_t)day2 - (int64_t)day1);
        jw_close_obj(&w);
        *is_error = false;
        return;
    }

    *is_error = true;
    write_error_json(out, cap, "invalid_action", "Use now, gregorian_to_lunar, lunar_to_gregorian, or date_diff.");
}

static void tool_get_device_status(const chat_tool_ctx_t *ctx, char *out, size_t cap, bool *is_error)
{
    chat_ui_device_state_t ui = {0};
    ui.battery_percent = -1;
    if (ctx && ctx->read_ui_state) (void)ctx->read_ui_state(ctx->user, &ui);

    epd_sound_snapshot_t snd = {0};
    bool snd_ok = epd_sound_read(&snd);

    network_snapshot_t net = {0};
    network_snapshot(&net);

    storage_info_t flash = {0}, sd = {0};
    (void)storage_info(STORAGE_FLASH, &flash);
    (void)storage_info(STORAGE_SD, &sd);

    epd_cloud_geo_t geo = {0};
    bool has_geo = epd_cloud_get_cached_geo(&geo) && geo.valid;

    epd_media_t media = {0};
    bool has_media = epd_media_read(&media, NULL) && media.app_id[0];

    jw_t w;
    jw_init(&w, out, cap);
    jw_open_obj(&w);
    jw_kv_bool(&w, "ok", true);

    if (ui.valid && ui.battery_percent >= 0)
        jw_kv_int(&w, "battery_percent", ui.battery_percent);
    else
        jw_kv_str(&w, "battery_percent", "unknown");

    jw_key(&w, "frontlight");
    jw_open_obj(&w);
    jw_kv_bool(&w, "available", ui.valid && ui.frontlight_available);
    if (ui.valid && ui.frontlight_available) {
        jw_kv_int(&w, "brightness", ui.frontlight_percent);
        if (ui.frontlight_mode_available && ui.frontlight_mode < 3)
            jw_kv_str(&w, "mode", k_frontlight_modes[ui.frontlight_mode]);
    }
    jw_close_obj(&w);

    jw_key(&w, "sound");
    jw_open_obj(&w);
    jw_kv_bool(&w, "available", snd_ok && snd.available);
    if (snd_ok) {
        jw_kv_bool(&w, "muted", snd.muted);
        jw_kv_int(&w, "master_volume", snd.volume[EPD_SOUND_MASTER]);
        jw_kv_int(&w, "media_volume", snd.volume[EPD_SOUND_MEDIA]);
        jw_kv_int(&w, "notification_volume", snd.volume[EPD_SOUND_NOTIFICATION]);
        jw_kv_int(&w, "touch_volume", snd.volume[EPD_SOUND_TOUCH]);
    }
    jw_close_obj(&w);

    jw_key(&w, "network");
    jw_open_obj(&w);
    jw_kv_bool(&w, "ready", net.ready);
    const char *src = net.source == NETWORK_WIFI ? "wifi" :
                      net.source == NETWORK_PAN ? "bluetooth_pan" :
                      net.source == NETWORK_WIFI_AP ? "wifi_ap" : "none";
    jw_kv_str(&w, "source", net.ready ? src : "none");
    if (net.ready && net.address) {
        char ip[24];
        uint32_t a = net.address;
        snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
                 (unsigned)(a & 0xFFu), (unsigned)((a >> 8) & 0xFFu),
                 (unsigned)((a >> 16) & 0xFFu), (unsigned)((a >> 24) & 0xFFu));
        jw_kv_str(&w, "ip", ip);
    }
    jw_close_obj(&w);

    jw_key(&w, "storage");
    jw_open_obj(&w);
    jw_key(&w, "flash");
    jw_open_obj(&w);
    jw_kv_bool(&w, "mounted", flash.mounted);
    if (flash.mounted) {
        uint64_t free_b = flash.total > flash.used ? flash.total - flash.used : 0;
        jw_kv_int(&w, "total_mb", (int64_t)(flash.total / (1024u * 1024u)));
        jw_kv_int(&w, "free_mb", (int64_t)(free_b / (1024u * 1024u)));
    }
    jw_close_obj(&w);
    jw_key(&w, "sd_card");
    jw_open_obj(&w);
    jw_kv_bool(&w, "mounted", sd.mounted);
    if (sd.mounted) {
        uint64_t free_b = sd.total > sd.used ? sd.total - sd.used : 0;
        jw_kv_int(&w, "total_mb", (int64_t)(sd.total / (1024u * 1024u)));
        jw_kv_int(&w, "free_mb", (int64_t)(free_b / (1024u * 1024u)));
    }
    jw_close_obj(&w);
    jw_close_obj(&w);

    if (has_geo && (geo.city[0] || geo.adm1[0])) {
        jw_key(&w, "location");
        jw_open_obj(&w);
        if (geo.adm1[0]) jw_kv_str(&w, "region", geo.adm1);
        if (geo.city[0]) jw_kv_str(&w, "city", geo.city);
        if (geo.country[0]) jw_kv_str(&w, "country", geo.country);
        jw_close_obj(&w);
    }

    if (has_media) {
        jw_key(&w, "media");
        jw_open_obj(&w);
        jw_kv_str(&w, "app", media.app_id);
        jw_kv_bool(&w, "playing", media.playing);
        if (media.title[0]) jw_kv_str(&w, "title", media.title);
        if (media.artist[0]) jw_kv_str(&w, "artist", media.artist);
        jw_close_obj(&w);
    }

    jw_close_obj(&w);
    *is_error = false;
}

static void tool_set_device_settings(const chat_tool_ctx_t *ctx, const cJSON *args,
                                     char *out, size_t cap, bool *is_error)
{
    int brightness = -1;
    bool has_brightness = json_int_field(args, "brightness", &brightness);
    const char *mode_str = NULL;
    bool has_mode = json_str_field(args, "frontlight_mode", &mode_str);
    int volume = -1;
    bool has_volume = json_int_field(args, "volume", &volume);
    const char *chan_str = "master";
    (void)json_str_field(args, "volume_channel", &chan_str);
    bool muted = false;
    bool has_muted = json_bool_field(args, "muted", &muted);
    const char *media_act = NULL;
    bool has_media = json_str_field(args, "media_action", &media_act);

    if (!has_brightness && !has_mode && !has_volume && !has_muted && !has_media) {
        *is_error = true;
        write_error_json(out, cap, "no_settings", "Specify at least one setting to change.");
        return;
    }

    int mode_val = -1;
    if (has_mode) {
        if (!strcmp(mode_str, "mixed")) mode_val = 0;
        else if (!strcmp(mode_str, "cool")) mode_val = 1;
        else if (!strcmp(mode_str, "warm")) mode_val = 2;
        else {
            *is_error = true;
            write_error_json(out, cap, "invalid_mode", "frontlight_mode must be mixed, cool, or warm.");
            return;
        }
    }
    if (has_brightness && (brightness < 0 || brightness > 100)) {
        *is_error = true;
        write_error_json(out, cap, "invalid_brightness", "brightness must be 0..100.");
        return;
    }
    if (has_volume && (volume < 0 || volume > 100)) {
        *is_error = true;
        write_error_json(out, cap, "invalid_volume", "volume must be 0..100.");
        return;
    }
    epd_sound_channel_t chan = EPD_SOUND_MASTER;
    if (!strcmp(chan_str, "media")) chan = EPD_SOUND_MEDIA;
    else if (!strcmp(chan_str, "notification")) chan = EPD_SOUND_NOTIFICATION;
    else if (!strcmp(chan_str, "touch")) chan = EPD_SOUND_TOUCH;
    else if (strcmp(chan_str, "master")) {
        *is_error = true;
        write_error_json(out, cap, "invalid_channel", "volume_channel must be master, media, notification, or touch.");
        return;
    }

    bool any_ok = false, any_fail = false;
    chat_ui_device_state_t ui = {0};
    bool fl_ok = true;
    if (has_brightness || has_mode) {
        fl_ok = ctx && ctx->set_frontlight &&
                ctx->set_frontlight(ctx->user, has_brightness ? brightness : -1, mode_val, &ui);
        if (fl_ok) any_ok = true; else any_fail = true;
    }

    bool vol_ok = true, mute_ok = true;
    if (has_volume) {
        vol_ok = epd_sound_set_volume(chan, (unsigned)volume);
        if (vol_ok) any_ok = true; else any_fail = true;
    }
    if (has_muted) {
        mute_ok = epd_sound_set_muted(muted);
        if (mute_ok) any_ok = true; else any_fail = true;
    }

    bool media_ok = true;
    const char *media_msg = NULL;
    if (has_media) {
        epd_media_command_t cmd = 0;
        if (!strcmp(media_act, "play")) cmd = EPD_MEDIA_PLAY;
        else if (!strcmp(media_act, "pause")) cmd = EPD_MEDIA_PAUSE;
        else if (!strcmp(media_act, "next")) cmd = EPD_MEDIA_NEXT;
        else if (!strcmp(media_act, "previous")) cmd = EPD_MEDIA_PREVIOUS;
        else if (!strcmp(media_act, "stop")) cmd = EPD_MEDIA_STOP;
        if (!cmd) {
            media_ok = false;
            media_msg = "invalid_media_action";
        } else {
            epd_media_t m = {0};
            if (!epd_media_read(&m, NULL) || !m.app_id[0]) {
                media_ok = false;
                media_msg = "no_active_media";
            } else {
                media_ok = epd_media_send(m.app_id, cmd);
                if (!media_ok) media_msg = "media_command_rejected";
            }
        }
        if (media_ok) any_ok = true; else any_fail = true;
    }

    jw_t w;
    jw_init(&w, out, cap);
    jw_open_obj(&w);
    jw_kv_bool(&w, "ok", any_ok && !any_fail);
    if (has_brightness || has_mode) {
        jw_key(&w, "frontlight");
        jw_open_obj(&w);
        jw_kv_bool(&w, "applied", fl_ok);
        if (ui.valid && ui.frontlight_available) {
            jw_kv_int(&w, "brightness", ui.frontlight_percent);
            if (ui.frontlight_mode_available && ui.frontlight_mode < 3)
                jw_kv_str(&w, "mode", k_frontlight_modes[ui.frontlight_mode]);
        }
        jw_close_obj(&w);
    }
    if (has_volume || has_muted) {
        epd_sound_snapshot_t snd = {0};
        bool snd_ok = epd_sound_read(&snd);
        jw_key(&w, "sound");
        jw_open_obj(&w);
        if (has_volume) jw_kv_bool(&w, "volume_applied", vol_ok);
        if (has_muted) jw_kv_bool(&w, "muted_applied", mute_ok);
        if (snd_ok) {
            jw_kv_bool(&w, "muted", snd.muted);
            jw_kv_int(&w, "volume", snd.volume[chan]);
            jw_kv_str(&w, "channel", chan_str);
        }
        jw_close_obj(&w);
    }
    if (has_media) {
        jw_key(&w, "media");
        jw_open_obj(&w);
        jw_kv_bool(&w, "applied", media_ok);
        jw_kv_str(&w, "action", media_act);
        if (media_msg) jw_kv_str(&w, "error", media_msg);
        jw_close_obj(&w);
    }
    jw_close_obj(&w);
    *is_error = !any_ok;
}

static bool load_ai_reminders(epd_service_t *service, ai_rem_store_t *store)
{
    memset(store, 0, sizeof(*store));
    store->magic = AI_REM_MAGIC;
    store->version = AI_REM_VERSION;
    store->next_id = 1u;
    void *blob = NULL;
    size_t sz = 0;
    epd_reminder_result_t r = epd_reminder_load(service, &blob, &sz);
    if (r == EPD_REMINDER_EMPTY) return true;
    if (r != EPD_REMINDER_OK) return false;
    bool ok = false;
    if (blob && sz >= offsetof(ai_rem_store_t, items)) {
        uint32_t magic = 0, ver = 0, next_id = 0, count = 0;
        memcpy(&magic, blob, 4);
        memcpy(&ver, (const char *)blob + 4, 4);
        memcpy(&next_id, (const char *)blob + 8, 4);
        memcpy(&count, (const char *)blob + 12, 4);
        size_t expected = offsetof(ai_rem_store_t, items) + (size_t)count * sizeof(ai_rem_item_t);
        if (magic == AI_REM_MAGIC && ver == AI_REM_VERSION &&
            count <= AI_REM_MAX_ITEMS && sz == expected && next_id >= 1u) {
            memcpy(store, blob, expected);
            ok = true;
        }
    }
    epd_app_free(blob);
    if (!ok) {
        memset(store, 0, sizeof(*store));
        store->magic = AI_REM_MAGIC;
        store->version = AI_REM_VERSION;
        store->next_id = 1u;
    }
    return true;
}

static bool save_ai_reminders(epd_service_t *service, const ai_rem_store_t *store)
{
    epd_reminder_t *rules = epd_app_alloc(sizeof(*rules) * (store->count ? store->count : 1u), EPD_APP_PSRAM);
    if (!rules) return false;
    size_t rcount = 0;
    for (uint32_t i = 0; i < store->count && i < AI_REM_MAX_ITEMS; ++i) {
        const ai_rem_item_t *it = &store->items[i];
        if (!it->id || !epd_calendar_rule_valid(&it->rule)) continue;
        memset(&rules[rcount], 0, sizeof(rules[rcount]));
        rules[rcount].id = it->id;
        rules[rcount].lead_minutes = it->lead_minutes;
        rules[rcount].date_only = false;
        rules[rcount].rule = it->rule;
        copy_utf8_clean(rules[rcount].title, sizeof(rules[rcount].title), it->title, strlen(it->title));
        ++rcount;
    }
    size_t blob_sz = offsetof(ai_rem_store_t, items) + (size_t)store->count * sizeof(ai_rem_item_t);
    epd_reminder_result_t res = epd_reminder_commit(service, store, blob_sz, rules, rcount);
    epd_app_free(rules);
    return res == EPD_REMINDER_OK;
}

static void tool_manage_reminders(const chat_tool_ctx_t *ctx, const cJSON *args,
                                  char *out, size_t cap, bool *is_error)
{
    const char *action = NULL;
    if (!json_str_field(args, "action", &action)) {
        *is_error = true;
        write_error_json(out, cap, "missing_action", "action must be list, create, or delete.");
        return;
    }
    if (!ctx || !ctx->service || !epd_reminder_available()) {
        *is_error = true;
        write_error_json(out, cap, "reminder_unavailable", "System reminder service is unavailable.");
        return;
    }

    ai_rem_store_t *store = epd_app_alloc(sizeof(*store), EPD_APP_PSRAM);
    if (!store) {
        *is_error = true;
        write_error_json(out, cap, "no_memory", "Out of memory.");
        return;
    }
    if (!load_ai_reminders(ctx->service, store)) {
        epd_app_free(store);
        *is_error = true;
        write_error_json(out, cap, "load_failed", "Failed to load reminders.");
        return;
    }

    int64_t now_utc = system_time_get_utc();
    bool clock_ok = system_time_utc_valid(now_utc);
    system_time_settings_t st;
    system_time_get_settings(&st);

    jw_t w;
    jw_init(&w, out, cap);

    if (!strcmp(action, "list")) {
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_key(&w, "reminders");
        jw_open_arr(&w);
        size_t active_count = 0;
        for (uint32_t i = 0; i < store->count && i < AI_REM_MAX_ITEMS; ++i) {
            const ai_rem_item_t *it = &store->items[i];
            int64_t next_utc = 0;
            int32_t next_day = 0;
            bool upcoming = clock_ok && epd_calendar_next(&it->rule, now_utc, &next_utc, &next_day);
            epd_date_t d = upcoming ? epd_date_from_day(next_day) : epd_date_from_day(it->rule.start_day);
            char dt[24];
            snprintf(dt, sizeof(dt), "%04d-%02u-%02u %02u:%02u",
                     d.year, d.month, d.day,
                     (unsigned)(it->rule.minute / 60u), (unsigned)(it->rule.minute % 60u));
            jw_open_obj(&w);
            jw_kv_int(&w, "id", it->id);
            jw_kv_str(&w, "title", it->title);
            jw_kv_str(&w, "scheduled_time", dt);
            jw_kv_str(&w, "repeat", it->rule.repeat < 5 ? k_repeat_names[it->rule.repeat] : "none");
            jw_kv_bool(&w, "upcoming", upcoming);
            jw_close_obj(&w);
            if (upcoming) ++active_count;
            if (w.len + 256u >= cap) break;
        }
        jw_close_arr(&w);
        jw_kv_int(&w, "total_count", store->count);
        jw_kv_int(&w, "upcoming_count", (int64_t)active_count);

        epd_widget_snapshot_t cal = {0};
        if (epd_widget_read("calendr", "today", &cal) && cal.title[0]) {
            jw_key(&w, "calendar_today");
            jw_open_obj(&w);
            jw_kv_str(&w, "date", cal.title);
            if (cal.badge[0]) jw_kv_str(&w, "summary", cal.badge);
            jw_key(&w, "events");
            jw_open_arr(&w);
            for (unsigned i = 0; i < cal.item_count && i < EPD_WIDGET_ITEM_COUNT; ++i) {
                jw_open_obj(&w);
                jw_kv_str(&w, "title", cal.items[i]);
                if (cal.item_tags[i][0]) jw_kv_str(&w, "time", cal.item_tags[i]);
                jw_close_obj(&w);
            }
            jw_close_arr(&w);
            jw_close_obj(&w);
        }
        jw_close_obj(&w);
        epd_app_free(store);
        *is_error = false;
        return;
    }

    if (!strcmp(action, "create")) {
        if (!clock_ok) {
            epd_app_free(store);
            *is_error = true;
            write_error_json(out, cap, "clock_invalid", "Device clock is not synchronized; cannot schedule reminder.");
            return;
        }
        const char *title = NULL;
        if (!json_str_field(args, "title", &title) || !*title) {
            epd_app_free(store);
            *is_error = true;
            write_error_json(out, cap, "missing_title", "title is required.");
            return;
        }
        int in_minutes = 0;
        bool has_rel = json_int_field(args, "in_minutes", &in_minutes);
        const char *date_s = NULL, *time_s = NULL;
        bool has_date = json_str_field(args, "date", &date_s);
        bool has_time = json_str_field(args, "time", &time_s);

        epd_date_t target_date = {0};
        int hour = 9, minute = 0;
        if (has_rel) {
            if (in_minutes < 1 || in_minutes > 525600) {
                epd_app_free(store);
                *is_error = true;
                write_error_json(out, cap, "invalid_minutes", "in_minutes must be 1..525600.");
                return;
            }
            int64_t target_utc = now_utc + (int64_t)in_minutes * 60;
            int64_t rem = target_utc % 60;
            if (rem < 0) rem += 60;
            if (rem != 0) target_utc += 60 - rem;
            struct tm tm = {0};
            if (!system_time_local_from_utc(target_utc, &tm)) {
                epd_app_free(store);
                *is_error = true;
                write_error_json(out, cap, "time_error", "Failed to compute target time.");
                return;
            }
            target_date.year = (int16_t)(tm.tm_year + 1900);
            target_date.month = (uint8_t)(tm.tm_mon + 1);
            target_date.day = (uint8_t)tm.tm_mday;
            hour = tm.tm_hour;
            minute = tm.tm_min;
        } else {
            if (has_date) {
                if (!parse_date_ymd(date_s, &target_date)) {
                    epd_app_free(store);
                    *is_error = true;
                    write_error_json(out, cap, "invalid_date", "date must be YYYY-MM-DD.");
                    return;
                }
            } else {
                struct tm tm = {0};
                system_time_local_from_utc(now_utc, &tm);
                target_date.year = (int16_t)(tm.tm_year + 1900);
                target_date.month = (uint8_t)(tm.tm_mon + 1);
                target_date.day = (uint8_t)tm.tm_mday;
            }
            if (!has_time || !parse_time_hm(time_s, &hour, &minute)) {
                epd_app_free(store);
                *is_error = true;
                write_error_json(out, cap, "invalid_time", "Provide in_minutes or time (HH:MM).");
                return;
            }
        }

        uint8_t repeat = EPD_REPEAT_NONE;
        const char *rep_s = NULL;
        if (json_str_field(args, "repeat", &rep_s)) {
            if (!strcmp(rep_s, "none")) repeat = EPD_REPEAT_NONE;
            else if (!strcmp(rep_s, "daily")) repeat = EPD_REPEAT_DAILY;
            else if (!strcmp(rep_s, "weekly")) repeat = EPD_REPEAT_WEEKLY;
            else if (!strcmp(rep_s, "monthly")) repeat = EPD_REPEAT_MONTHLY;
            else if (!strcmp(rep_s, "yearly")) repeat = EPD_REPEAT_YEARLY;
            else {
                epd_app_free(store);
                *is_error = true;
                write_error_json(out, cap, "invalid_repeat", "repeat must be none/daily/weekly/monthly/yearly.");
                return;
            }
        }
        int lead = 0;
        if (json_int_field(args, "lead_minutes", &lead) && (lead < 0 || lead > 1440)) {
            epd_app_free(store);
            *is_error = true;
            write_error_json(out, cap, "invalid_lead", "lead_minutes must be 0..1440.");
            return;
        }

        int32_t start_day = epd_date_day(target_date);
        epd_calendar_rule_t rule = {0};
        rule.start_day = start_day;
        rule.until_day = (repeat == EPD_REPEAT_NONE) ? start_day : epd_date_day((epd_date_t){2099, 12, 31});
        rule.timezone_minutes = st.timezone_minutes;
        rule.minute = (uint16_t)(hour * 60 + minute);
        rule.repeat = repeat;
        if (repeat == EPD_REPEAT_WEEKLY)
            rule.weekdays = (uint8_t)(1u << epd_date_weekday(start_day));
        if (repeat == EPD_REPEAT_MONTHLY || repeat == EPD_REPEAT_YEARLY)
            rule.month_end = true;

        int64_t next_utc = 0;
        if (!epd_calendar_rule_valid(&rule) || !epd_calendar_next(&rule, now_utc, &next_utc, NULL)) {
            epd_app_free(store);
            *is_error = true;
            write_error_json(out, cap, "past_time", "Reminder time is already in the past.");
            return;
        }

        /* Prune expired one-shot reminders if full. */
        if (store->count >= AI_REM_MAX_ITEMS) {
            uint32_t dst = 0;
            for (uint32_t i = 0; i < store->count; ++i) {
                int64_t t = 0;
                if (store->items[i].rule.repeat != EPD_REPEAT_NONE ||
                    epd_calendar_next(&store->items[i].rule, now_utc, &t, NULL)) {
                    if (dst != i) store->items[dst] = store->items[i];
                    ++dst;
                }
            }
            store->count = dst;
        }
        if (store->count >= AI_REM_MAX_ITEMS) {
            epd_app_free(store);
            *is_error = true;
            write_error_json(out, cap, "limit_reached", "Maximum 64 active reminders reached.");
            return;
        }

        ai_rem_item_t *it = &store->items[store->count++];
        memset(it, 0, sizeof(*it));
        it->id = store->next_id++;
        if (!it->id) it->id = store->next_id++;
        it->lead_minutes = lead;
        it->rule = rule;
        copy_utf8_clean(it->title, sizeof(it->title), title, strlen(title));
        for (char *p = it->title; *p; ++p) if (*p == '\r' || *p == '\n') *p = ' ';

        bool saved = save_ai_reminders(ctx->service, store);
        uint32_t new_id = it->id;
        char saved_title[96];
        strcpy(saved_title, it->title);
        epd_app_free(store);
        if (!saved) {
            *is_error = true;
            write_error_json(out, cap, "save_failed", "Failed to commit reminder to RTC service.");
            return;
        }
        char dt[24];
        snprintf(dt, sizeof(dt), "%04d-%02u-%02u %02d:%02d",
                 target_date.year, target_date.month, target_date.day, hour, minute);
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_int(&w, "id", new_id);
        jw_kv_str(&w, "title", saved_title);
        jw_kv_str(&w, "scheduled_time", dt);
        jw_kv_str(&w, "repeat", k_repeat_names[repeat]);
        jw_kv_int(&w, "lead_minutes", lead);
        jw_close_obj(&w);
        *is_error = false;
        return;
    }

    if (!strcmp(action, "delete")) {
        int del_id = 0;
        if (!json_int_field(args, "id", &del_id) || del_id <= 0) {
            epd_app_free(store);
            *is_error = true;
            write_error_json(out, cap, "missing_id", "Positive integer id is required.");
            return;
        }
        int found = -1;
        for (uint32_t i = 0; i < store->count; ++i) {
            if (store->items[i].id == (uint32_t)del_id) { found = (int)i; break; }
        }
        if (found < 0) {
            epd_app_free(store);
            *is_error = true;
            write_error_json(out, cap, "not_found", "Reminder ID not found.");
            return;
        }
        char old_title[96];
        strcpy(old_title, store->items[found].title);
        memmove(&store->items[found], &store->items[found + 1],
                (store->count - (uint32_t)found - 1u) * sizeof(store->items[0]));
        --store->count;
        bool saved = save_ai_reminders(ctx->service, store);
        epd_app_free(store);
        if (!saved) {
            *is_error = true;
            write_error_json(out, cap, "save_failed", "Failed to save reminder deletion.");
            return;
        }
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_int(&w, "deleted_id", del_id);
        jw_kv_str(&w, "title", old_title);
        jw_close_obj(&w);
        *is_error = false;
        return;
    }

    epd_app_free(store);
    *is_error = true;
    write_error_json(out, cap, "invalid_action", "action must be list, create, or delete.");
}

static void tool_create_note(const chat_tool_ctx_t *ctx, const cJSON *args,
                             char *out, size_t cap, bool *is_error)
{
    const char *title = NULL, *content = NULL, *notebook = NULL;
    if (!json_str_field(args, "title", &title) || !*title ||
        !json_str_field(args, "content", &content) || !*content) {
        *is_error = true;
        write_error_json(out, cap, "missing_fields", "title and content are required.");
        return;
    }
    (void)json_str_field(args, "notebook", &notebook);
    const char *effective_notebook = (notebook && *notebook)
        ? notebook
        : (chat_tools_is_en(ctx) ? "AI Chat" : "AI 对话");
    char id_str[CHAT_NOTE_ID_SIZE] = {0};
    char err_str[32] = {0};
    size_t blocks = 0;
    if (!chat_notes_create(title, content, effective_notebook, id_str, sizeof(id_str),
                           &blocks, err_str, sizeof(err_str))) {
        *is_error = true;
        write_error_json(out, cap, err_str[0] ? err_str : "save_failed",
                         !strcmp(err_str, "sd_unavailable") ?
                         "SD card is not inserted; Notes are stored on SD card." :
                         "Failed to create note.");
        return;
    }
    jw_t w;
    jw_init(&w, out, cap);
    jw_open_obj(&w);
    jw_kv_bool(&w, "ok", true);
    jw_kv_str(&w, "note_id", id_str);
    jw_kv_str(&w, "title", title);
    jw_kv_str(&w, "notebook", effective_notebook);
    jw_kv_int(&w, "blocks", (int64_t)blocks);
    jw_close_obj(&w);
    *is_error = false;
}

static void tool_search_notes(const chat_tool_ctx_t *ctx, const cJSON *args,
                              char *out, size_t cap, bool *is_error)
{
    const char *action = NULL;
    if (!json_str_field(args, "action", &action)) {
        *is_error = true;
        write_error_json(out, cap, "missing_action", "action must be list, search, or read.");
        return;
    }
    if (!storage_available(STORAGE_SD)) {
        *is_error = true;
        write_error_json(out, cap, "sd_unavailable", "SD card is not inserted; Notes live on SD card.");
        return;
    }
    uint32_t session = storage_card_session();
    if (!session || !storage_session_valid(STORAGE_SD, session)) {
        *is_error = true;
        write_error_json(out, cap, "sd_unavailable", "SD card unavailable.");
        return;
    }

    jw_t w;
    jw_init(&w, out, cap);

    if (!strcmp(action, "read")) {
        const char *id_str = NULL;
        uint32_t id = 0;
        if (!json_str_field(args, "note_id", &id_str) || !hex8_to_id(id_str, &id)) {
            *is_error = true;
            write_error_json(out, cap, "invalid_note_id", "Provide an 8-character hex note_id.");
            return;
        }
        char path[180];
        snprintf(path, sizeof(path), "%s/%08lx/note.bin", NOTES_ROOT_DIR, (unsigned long)id);
        size_t sz = 0;
        unsigned char *raw = read_sd_file(path, session, 256u * 1024u, &sz);
        if (!raw) {
            *is_error = true;
            write_error_json(out, cap, "not_found", "Note not found or unreadable.");
            return;
        }
        note_meta_t *meta = epd_app_alloc(sizeof(*meta), EPD_APP_PSRAM);
        char *body = epd_app_alloc(1800u, EPD_APP_PSRAM);
        bool truncated = false;
        bool ok = meta && body &&
                  decode_not1_meta_and_body(raw, sz, id, false, meta, body, 1800u, &truncated);
        epd_app_free(raw);
        if (!ok || meta->deleted) {
            epd_app_free(meta);
            epd_app_free(body);
            *is_error = true;
            write_error_json(out, cap, "not_found", "Note is deleted or invalid.");
            return;
        }
        char id_hex[CHAT_NOTE_ID_SIZE];
        snprintf(id_hex, sizeof(id_hex), "%08lx", (unsigned long)meta->id);
        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_str(&w, "note_id", id_hex);
        jw_kv_str(&w, "title", meta->title);
        jw_kv_str(&w, "notebook", meta->notebook);
        jw_kv_bool(&w, "pinned", meta->pinned);
        jw_kv_int(&w, "updated_utc", meta->updated);
        jw_kv_str(&w, "content", body);
        jw_kv_bool(&w, "truncated", truncated);
        jw_close_obj(&w);
        epd_app_free(meta);
        epd_app_free(body);
        *is_error = false;
        return;
    }

    if (strcmp(action, "list") && strcmp(action, "search")) {
        *is_error = true;
        write_error_json(out, cap, "invalid_action", "action must be list, search, or read.");
        return;
    }

    const char *query = NULL;
    bool searching = !strcmp(action, "search");
    if (searching && (!json_str_field(args, "query", &query) || !*query)) {
        *is_error = true;
        write_error_json(out, cap, "missing_query", "query is required for search.");
        return;
    }
    int limit = 10;
    if (json_int_field(args, "limit", &limit)) {
        if (limit < 1) limit = 1;
        if (limit > 20) limit = 20;
    }

    /* Collect note IDs under storage_lock, then read metadata cleanly. */
    uint32_t *ids = epd_app_alloc(sizeof(uint32_t) * 128u, EPD_APP_PSRAM);
    note_meta_t *results = epd_app_alloc(sizeof(*results) * (size_t)limit, EPD_APP_PSRAM);
    note_meta_t *tmp = epd_app_alloc(sizeof(*tmp), EPD_APP_PSRAM);
    if (!ids || !results || !tmp) {
        epd_app_free(ids); epd_app_free(results); epd_app_free(tmp);
        *is_error = true;
        write_error_json(out, cap, "no_memory", "Out of memory.");
        return;
    }

    size_t id_count = 0;
#ifndef _MSC_VER
    storage_lock();
    DIR *dir = storage_session_valid(STORAGE_SD, session) ? opendir(NOTES_ROOT_DIR) : NULL;
    if (dir) {
        struct dirent *ent;
        while (id_count < 128u && (ent = readdir(dir)) != NULL) {
            uint32_t nid = 0;
            if (hex8_to_id(ent->d_name, &nid)) ids[id_count++] = nid;
        }
        closedir(dir);
    }
    storage_unlock();
#endif

    size_t matched = 0, total_matched = 0;
    for (size_t i = 0; i < id_count; ++i) {
        if (ctx && ctx->cancelled && ctx->cancelled(ctx->user)) break;
        if (!load_note_meta(ids[i], session, tmp) || tmp->deleted) continue;
        if (searching) {
            bool hit = contains_icase(tmp->title, query) ||
                       contains_icase(tmp->notebook, query) ||
                       contains_icase(tmp->summary, query);
            if (!hit) continue;
        }
        ++total_matched;
        /* Keep top-N by pinned desc, updated desc. */
        size_t pos = matched;
        while (pos > 0) {
            const note_meta_t *prev = &results[pos - 1];
            bool better = (tmp->pinned && !prev->pinned) ||
                          (tmp->pinned == prev->pinned && tmp->updated > prev->updated);
            if (!better) break;
            if (pos < (size_t)limit) results[pos] = results[pos - 1];
            --pos;
        }
        if (pos < (size_t)limit) {
            results[pos] = *tmp;
            if (matched < (size_t)limit) ++matched;
        }
    }

    jw_open_obj(&w);
    jw_kv_bool(&w, "ok", true);
    jw_kv_int(&w, "total_matched", (int64_t)total_matched);
    jw_key(&w, "notes");
    jw_open_arr(&w);
    for (size_t i = 0; i < matched; ++i) {
        char id_hex[CHAT_NOTE_ID_SIZE];
        snprintf(id_hex, sizeof(id_hex), "%08lx", (unsigned long)results[i].id);
        jw_open_obj(&w);
        jw_kv_str(&w, "note_id", id_hex);
        jw_kv_str(&w, "title", results[i].title);
        if (results[i].notebook[0]) jw_kv_str(&w, "notebook", results[i].notebook);
        if (results[i].pinned) jw_kv_bool(&w, "pinned", true);
        if (results[i].tasks) jw_kv_int(&w, "open_tasks", results[i].tasks);
        if (results[i].summary[0]) jw_kv_str(&w, "summary", results[i].summary);
        jw_close_obj(&w);
        if (w.len + 280u >= cap) break;
    }
    jw_close_arr(&w);
    jw_close_obj(&w);

    epd_app_free(ids);
    epd_app_free(results);
    epd_app_free(tmp);
    *is_error = false;
}

static void tool_get_weather(char *out, size_t cap, bool *is_error)
{
    jw_t w;
    jw_init(&w, out, cap);
    bool found = false;

#ifndef AI_DEMO_HOST_TEST
    char cache_path[128];
    if (storage_app_path(cache_path, sizeof(cache_path), "weather", STORAGE_APP_CACHE, "current.bin")) {
        ai_weather_cache_t *cache = epd_app_alloc(sizeof(*cache), EPD_APP_PSRAM);
        if (cache) {
            memset(cache, 0, sizeof(*cache));
            if (storage_record_load(cache_path, WEATHER_CACHE_MAGIC, WEATHER_CACHE_VERSION,
                                    cache, sizeof(*cache)) && cache->info.valid) {
                const weather_info_t *info = &cache->info;
                jw_open_obj(&w);
                jw_kv_bool(&w, "ok", true);
                jw_kv_bool(&w, "cached", true);
                jw_kv_str(&w, "source", "weather_cache");
                if (info->city[0]) jw_kv_str(&w, "city", info->city);
                if (info->region[0]) jw_kv_str(&w, "region", info->region);
                if (info->text[0]) jw_kv_str(&w, "condition", info->text);
                if (info->temperature != WEATHER_MISSING) jw_kv_int(&w, "temp_c", info->temperature);
                if (info->feels_like != WEATHER_MISSING) jw_kv_int(&w, "feels_like_c", info->feels_like);
                if (info->high != WEATHER_MISSING) jw_kv_int(&w, "high_c", info->high);
                if (info->low != WEATHER_MISSING) jw_kv_int(&w, "low_c", info->low);
                if (info->humidity != WEATHER_MISSING) jw_kv_int(&w, "humidity_pct", info->humidity);
                if (info->wind_dir[0]) jw_kv_str(&w, "wind_dir", info->wind_dir);
                if (info->wind_scale_text[0]) jw_kv_str(&w, "wind_scale", info->wind_scale_text);
                if (info->aqi != WEATHER_MISSING) jw_kv_int(&w, "aqi", info->aqi);
                if (info->aqi_category[0]) jw_kv_str(&w, "aqi_category", info->aqi_category);
                if (info->sunrise[0]) jw_kv_str(&w, "sunrise", info->sunrise);
                if (info->sunset[0]) jw_kv_str(&w, "sunset", info->sunset);
                if (info->parts[WEATHER_NOW].update_time[0])
                    jw_kv_str(&w, "updated_at", info->parts[WEATHER_NOW].update_time);
                if (info->forecast_count > 0) {
                    jw_key(&w, "forecast");
                    jw_open_arr(&w);
                    for (int i = 0; i < info->forecast_count && i < WEATHER_FORECAST_MAX; ++i) {
                        const weather_forecast_t *f = &info->forecast[i];
                        jw_open_obj(&w);
                        jw_kv_str(&w, "date", f->date);
                        jw_kv_str(&w, "condition", f->text);
                        if (f->high != WEATHER_MISSING) jw_kv_int(&w, "high_c", f->high);
                        if (f->low != WEATHER_MISSING) jw_kv_int(&w, "low_c", f->low);
                        if (f->wind_dir[0]) jw_kv_str(&w, "wind_dir", f->wind_dir);
                        jw_close_obj(&w);
                    }
                    jw_close_arr(&w);
                }
                jw_close_obj(&w);
                found = true;
            }
            epd_app_free(cache);
        }
    }
#endif

    if (!found) {
        epd_widget_snapshot_t snap = {0};
        char summary[128] = {0};
        bool has_widget = epd_widget_read("weather", "current", &snap) && (snap.title[0] || snap.primary[0]);
        bool has_summary = epd_app_summary_read("weather", summary, sizeof(summary)) && summary[0];
        epd_cloud_geo_t geo = {0};
        bool has_geo = epd_cloud_get_cached_geo(&geo) && geo.valid;

        jw_open_obj(&w);
        jw_kv_bool(&w, "ok", true);
        jw_kv_bool(&w, "cached", has_widget || has_summary);
        if (has_widget) {
            jw_kv_str(&w, "source", "weather_widget");
            if (snap.title[0]) jw_kv_str(&w, "city", snap.title);
            if (snap.primary[0]) jw_kv_str(&w, "temperature", snap.primary);
            if (snap.secondary[0]) jw_kv_str(&w, "condition", snap.secondary);
            if (snap.badge[0]) jw_kv_str(&w, "range_or_aqi", snap.badge);
        }
        if (has_summary) jw_kv_str(&w, "summary", summary);
        if (has_geo && geo.city[0]) {
            jw_kv_str(&w, "geo_city", geo.city);
            if (geo.adm1[0]) jw_kv_str(&w, "geo_region", geo.adm1);
        }
        if (!has_widget && !has_summary)
            jw_kv_str(&w, "note", "No local cached weather yet. Open the Weather app or enable web search.");
        jw_close_obj(&w);
    }
    *is_error = false;
}

static const char *book_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return NULL;
    ++dot;
    static const char *const exts[] = {"epub", "txt", "md", "markdown", "mobi", "azw", "azw3"};
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
#ifdef _MSC_VER
        if (!_stricmp(dot, exts[i])) return exts[i];
#else
        if (!strcasecmp(dot, exts[i])) return exts[i];
#endif
    }
    return NULL;
}

static bool skip_flash_dir(const char *name)
{
    return !strcmp(name, ".") || !strcmp(name, "..") ||
           !strcmp(name, "apps") || !strcmp(name, "cache") ||
           !strcmp(name, "data") || !strcmp(name, "fonts") ||
           !strcmp(name, "system") || !strcmp(name, "update");
}

static void scan_book_dir(const char *dir_path, const char *storage_label,
                          storage_volume_t vol, const char *query,
                          int limit, int *emitted, int *total_found, jw_t *w, size_t cap)
{
#ifdef _MSC_VER
    (void)dir_path; (void)storage_label; (void)vol; (void)query;
    (void)limit; (void)emitted; (void)total_found; (void)w; (void)cap;
#else
    if (!storage_available(vol)) return;
    uint32_t session = vol == STORAGE_SD ? storage_card_session() : 0;
    storage_lock();
    DIR *dir = (vol == STORAGE_FLASH || storage_session_valid(STORAGE_SD, session))
                   ? opendir(dir_path) : NULL;
    if (!dir) {
        storage_unlock();
        return;
    }
    struct dirent *ent;
    char full[256];
    char probe[288];
    while ((ent = readdir(dir)) != NULL) {
        if (vol == STORAGE_SD && !storage_session_valid(STORAGE_SD, session)) break;
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        if (vol == STORAGE_FLASH && skip_flash_dir(name)) continue;
        if (query && *query && !contains_icase(name, query)) continue;

        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;

        const char *fmt = NULL;
        if (S_ISDIR(st.st_mode)) {
            int pn = snprintf(probe, sizeof(probe), "%s/basepackage.zip", full);
            struct stat pst;
            if (pn > 0 && (size_t)pn < sizeof(probe) && stat(probe, &pst) == 0)
                fmt = "epub";
        } else {
            fmt = book_extension(name);
        }
        if (!fmt) continue;

        ++(*total_found);
        if (*emitted < limit && w->len + 260u < cap) {
            jw_open_obj(w);
            jw_kv_str(w, "name", name);
            jw_kv_str(w, "format", fmt);
            if (!S_ISDIR(st.st_mode))
                jw_kv_int(w, "size_kb", (int64_t)((st.st_size + 1023) / 1024));
            jw_kv_str(w, "storage", storage_label);
            jw_close_obj(w);
            ++(*emitted);
        }
    }
    closedir(dir);
    storage_unlock();
#endif
}

static void tool_search_books(const cJSON *args, char *out, size_t cap, bool *is_error)
{
    const char *query = NULL;
    (void)json_str_field(args, "query", &query);
    int limit = 15;
    if (json_int_field(args, "limit", &limit)) {
        if (limit < 1) limit = 1;
        if (limit > 20) limit = 20;
    }

    epd_widget_snapshot_t cur = {0};
    bool has_cur = epd_widget_read("books", "now_reading", &cur) && cur.title[0];

    jw_t w;
    jw_init(&w, out, cap);
    jw_open_obj(&w);
    jw_kv_bool(&w, "ok", true);
    if (has_cur) {
        jw_key(&w, "now_reading");
        jw_open_obj(&w);
        jw_kv_str(&w, "title", cur.title);
        jw_kv_int(&w, "progress_percent", cur.progress);
        if (cur.secondary[0]) jw_kv_str(&w, "detail", cur.secondary);
        if (cur.action_arg[0]) jw_kv_str(&w, "path", cur.action_arg);
        jw_close_obj(&w);
    }

    int emitted = 0, total_found = 0;
    jw_key(&w, "books");
    jw_open_arr(&w);
    scan_book_dir(BOOKS_SD_DIR, "sdcard", STORAGE_SD, query, limit, &emitted, &total_found, &w, cap);
    scan_book_dir(BOOKS_FLASH_DIR, "flash", STORAGE_FLASH, query, limit, &emitted, &total_found, &w, cap);
    jw_close_arr(&w);
    jw_kv_int(&w, "total_found", total_found);
    jw_close_obj(&w);
    *is_error = false;
}

/* ---------- Tool Definitions, Instructions & Dispatch ---------- */

static const epd_ai_tool_t k_tools[CHAT_TOOL_COUNT] = {
    {
        .name = "get_time_and_calendar",
        .description = "Get exact local date, time, weekday, timezone, Chinese lunar date/festival, convert between Gregorian and lunar dates (1901-2099), or calculate day differences.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"action\":{\"type\":\"string\",\"enum\":[\"now\",\"gregorian_to_lunar\",\"lunar_to_gregorian\",\"date_diff\"]},"
            "\"date\":{\"type\":\"string\",\"description\":\"Gregorian YYYY-MM-DD\"},"
            "\"target_date\":{\"type\":\"string\",\"description\":\"Second Gregorian YYYY-MM-DD for date_diff\"},"
            "\"year\":{\"type\":\"integer\",\"description\":\"Lunar year 1901-2099\"},"
            "\"month\":{\"type\":\"integer\",\"description\":\"Lunar month 1-12\"},"
            "\"day\":{\"type\":\"integer\",\"description\":\"Lunar day 1-30\"},"
            "\"leap\":{\"type\":\"boolean\",\"description\":\"Leap lunar month\"}"
            "},\"required\":[]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    },
    {
        .name = "get_device_status",
        .description = "Read live e-ink reader status: battery percentage, frontlight brightness/mode, sound volumes/mute, WiFi/network IP, Flash and SD card storage, cached location, and active media.",
        .parameters_json = "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    },
    {
        .name = "set_device_settings",
        .description = "Adjust e-ink reader hardware settings: frontlight brightness (0-100), frontlight color mode (mixed/cool/warm), volume (0-100), mute toggle, or media playback control.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"brightness\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
            "\"frontlight_mode\":{\"type\":\"string\",\"enum\":[\"mixed\",\"cool\",\"warm\"]},"
            "\"volume\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
            "\"volume_channel\":{\"type\":\"string\",\"enum\":[\"master\",\"media\",\"notification\",\"touch\"]},"
            "\"muted\":{\"type\":\"boolean\"},"
            "\"media_action\":{\"type\":\"string\",\"enum\":[\"play\",\"pause\",\"next\",\"previous\",\"stop\"]}"
            "},\"required\":[]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    },
    {
        .name = "manage_reminders",
        .description = "List active reminders and today's calendar events, create a new RTC-alarm reminder (by in_minutes or date+time), or delete a reminder by id.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"action\":{\"type\":\"string\",\"enum\":[\"list\",\"create\",\"delete\"]},"
            "\"title\":{\"type\":\"string\"},"
            "\"in_minutes\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":525600},"
            "\"date\":{\"type\":\"string\",\"description\":\"YYYY-MM-DD, defaults to today\"},"
            "\"time\":{\"type\":\"string\",\"description\":\"24h HH:MM\"},"
            "\"repeat\":{\"type\":\"string\",\"enum\":[\"none\",\"daily\",\"weekly\",\"monthly\",\"yearly\"]},"
            "\"lead_minutes\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":1440},"
            "\"id\":{\"type\":\"integer\"}"
            "},\"required\":[\"action\"]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    },
    {
        .name = "create_note",
        .description = "Save a new note into the device Notes app on SD card. Supports plain text, # headings, - [ ] tasks, and > quotes.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"title\":{\"type\":\"string\"},"
            "\"content\":{\"type\":\"string\"},"
            "\"notebook\":{\"type\":\"string\"}"
            "},\"required\":[\"title\",\"content\"]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    },
    {
        .name = "search_notes",
        .description = "List recent notes, search notes by keyword, or read a specific note's full content by note_id from the device Notes app.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"action\":{\"type\":\"string\",\"enum\":[\"list\",\"search\",\"read\"]},"
            "\"query\":{\"type\":\"string\"},"
            "\"note_id\":{\"type\":\"string\"},"
            "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":20}"
            "},\"required\":[\"action\"]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    },
    {
        .name = "get_weather",
        .description = "Read the device's locally cached weather report (temperature, condition, humidity, AQI, sunrise/sunset, and 3-day forecast) and cached city.",
        .parameters_json = "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    },
    {
        .name = "search_books",
        .description = "Check the user's currently reading book/progress and list or search e-books stored on the device.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"query\":{\"type\":\"string\"},"
            "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":20}"
            "},\"required\":[]}",
        .max_result_encoded_bytes = CHAT_TOOL_ENCODED_BUDGET,
        .strict = false
    }
};

const epd_ai_tool_t *chat_tools_definitions(size_t *count)
{
    if (count) *count = CHAT_TOOL_COUNT;
    return k_tools;
}

size_t chat_tools_build_instructions(char *out, size_t capacity,
                                     const char *locale, bool with_tools, bool with_search)
{
    if (!out || capacity < 64u) return 0;
    bool en = locale && !strcmp(locale, "en_us");
    size_t used = 0;

    int n = snprintf(out + used, capacity - used,
        "You are the built-in AI assistant on a 4.7-inch monochrome e-ink reader. "
        "Keep replies concise, clear, and well-structured for e-ink reading: use short paragraphs and compact bullet lists; avoid wide multi-column tables and unnecessary filler. "
        "Reply in the user's language (default: %s).",
        en ? "English" : "Simplified Chinese");
    if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;

    if (system_time_valid()) {
        struct tm tm = {0};
        if (system_time_get_local(&tm)) {
            system_time_settings_t st;
            system_time_get_settings(&st);
            char tz[16], lunar[48] = {0};
            format_tz(st.timezone_minutes, tz, sizeof(tz));
            epd_date_t d = {(int16_t)(tm.tm_year + 1900), (uint8_t)(tm.tm_mon + 1), (uint8_t)tm.tm_mday};
            int wd = (tm.tm_wday >= 0 && tm.tm_wday < 7) ? tm.tm_wday : 0;
            (void)epd_date_lunar_text(d, lunar, sizeof(lunar));
            const char *fest = epd_date_label(d, true, false);
            n = snprintf(out + used, capacity - used,
                "\nCurrent local date/time: %04d-%02u-%02u (%s / %s) %02d:%02d %s",
                d.year, d.month, d.day, k_weekdays_en[wd], k_weekdays_zh[wd],
                tm.tm_hour, tm.tm_min, tz);
            if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;
            if (lunar[0]) {
                n = snprintf(out + used, capacity - used, "; Lunar: %s", lunar);
                if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;
            }
            if (fest && *fest) {
                n = snprintf(out + used, capacity - used, " (%s)", fest);
                if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;
            }
            if (used + 2 < capacity) { out[used++] = '.'; out[used] = 0; }
        }
    } else {
        n = snprintf(out + used, capacity - used,
            "\nDevice clock is not synchronized yet; do not guess today's date or time%s.",
            with_search ? " unless retrieved via web search" : "");
        if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;
    }

    /* Include cached city if available (from Weather widget or cloud GeoIP). */
    epd_widget_snapshot_t ws = {0};
    epd_cloud_geo_t geo = {0};
    if (epd_widget_read("weather", "current", &ws) && ws.title[0]) {
        n = snprintf(out + used, capacity - used, "\nUser weather city: %s.", ws.title);
        if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;
    } else if (epd_cloud_get_cached_geo(&geo) && geo.valid && (geo.city[0] || geo.adm1[0])) {
        n = snprintf(out + used, capacity - used, "\nApproximate location: %s%s%s.",
                     geo.adm1, (geo.adm1[0] && geo.city[0]) ? " " : "", geo.city);
        if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;
    }

    if (with_tools) {
        n = snprintf(out + used, capacity - used,
            "\nYou have on-device assistant tools for exact calendar/lunar conversion, live device status (battery/frontlight/volume/storage/network), hardware settings control, RTC reminders, Notes CRUD, local cached weather, and local e-books. "
            "Proactively call read-only tools (time/calendar, device status, weather, notes search, books, reminder list) instead of guessing device data. "
            "Only call state-changing tools (set_device_settings, manage_reminders create/delete, create_note) when the user explicitly asks to change settings, set/delete reminders, or save a note; report tool errors honestly without fabricating results.");
        if (n > 0 && (size_t)n < capacity - used) used += (size_t)n;
    }
    return used;
}

void chat_tools_status_text(const char *tool_name, const char *locale,
                            char *out, size_t capacity)
{
    if (!out || !capacity) return;
    bool en = locale && !strcmp(locale, "en_us");
    const char *zh = tool_name ? "正在执行本机工具…" : "正在整理结果…";
    const char *en_s = tool_name ? "Running device tool…" : "Analyzing results…";
    if (tool_name) {
        if (!strcmp(tool_name, "get_time_and_calendar")) {
            zh = "正在查询时间与日历…"; en_s = "Checking time & calendar…";
        } else if (!strcmp(tool_name, "get_device_status")) {
            zh = "正在读取设备状态…"; en_s = "Checking device status…";
        } else if (!strcmp(tool_name, "set_device_settings")) {
            zh = "正在调整设备设置…"; en_s = "Updating device settings…";
        } else if (!strcmp(tool_name, "manage_reminders")) {
            zh = "正在处理本机提醒…"; en_s = "Managing reminders…";
        } else if (!strcmp(tool_name, "create_note")) {
            zh = "正在保存到笔记…"; en_s = "Saving to Notes…";
        } else if (!strcmp(tool_name, "search_notes")) {
            zh = "正在查询笔记…"; en_s = "Searching Notes…";
        } else if (!strcmp(tool_name, "get_weather")) {
            zh = "正在读取本机天气…"; en_s = "Checking local weather…";
        } else if (!strcmp(tool_name, "search_books")) {
            zh = "正在查询本地书架…"; en_s = "Checking bookshelf…";
        }
    }
    snprintf(out, capacity, "%s", en ? en_s : zh);
}

bool chat_tools_execute(const chat_tool_ctx_t *ctx,
                        const char *name, const char *arguments, size_t arguments_size,
                        char *out, size_t out_capacity, bool *is_error)
{
    bool local_err = false;
    if (!is_error) is_error = &local_err;
    *is_error = false;
    if (!out || out_capacity < 64u) return false;
    size_t cap = out_capacity > CHAT_TOOL_OUTPUT_MAX ? CHAT_TOOL_OUTPUT_MAX : out_capacity;

    if (!name || !*name) {
        *is_error = true;
        write_error_json(out, cap, "missing_tool_name", "Empty tool name.");
        return true;
    }

    const char *arg_text = (arguments && arguments_size) ? arguments : "{}";
    size_t arg_len = (arguments && arguments_size) ? arguments_size : 2u;
    const char *parse_end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(arg_text, arg_len, &parse_end, 0);
    if (root && parse_end) {
        const char *end = arg_text + arg_len;
        while (parse_end < end && (*parse_end == ' ' || *parse_end == '\t' ||
                                   *parse_end == '\r' || *parse_end == '\n'))
            ++parse_end;
        if (parse_end != end) {
            cJSON_Delete(root);
            root = NULL;
        }
    }
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        *is_error = true;
        write_error_json(out, cap, "invalid_arguments", "Tool arguments must be a valid JSON object.");
        return true;
    }

    if (!strcmp(name, "get_time_and_calendar"))
        tool_get_time_and_calendar(root, out, cap, is_error);
    else if (!strcmp(name, "get_device_status"))
        tool_get_device_status(ctx, out, cap, is_error);
    else if (!strcmp(name, "set_device_settings"))
        tool_set_device_settings(ctx, root, out, cap, is_error);
    else if (!strcmp(name, "manage_reminders"))
        tool_manage_reminders(ctx, root, out, cap, is_error);
    else if (!strcmp(name, "create_note"))
        tool_create_note(ctx, root, out, cap, is_error);
    else if (!strcmp(name, "search_notes"))
        tool_search_notes(ctx, root, out, cap, is_error);
    else if (!strcmp(name, "get_weather"))
        tool_get_weather(out, cap, is_error);
    else if (!strcmp(name, "search_books"))
        tool_search_books(root, out, cap, is_error);
    else {
        *is_error = true;
        write_error_json(out, cap, "unknown_tool", "Requested tool is not available on this device.");
    }

    cJSON_Delete(root);
    size_t out_len = strlen(out);
    if (!out_len || out[0] != '{' || out[out_len - 1] != '}') {
        *is_error = true;
        write_error_json(out, cap, "output_overflow", "Tool output exceeded buffer limit.");
    }
    return true;
}
