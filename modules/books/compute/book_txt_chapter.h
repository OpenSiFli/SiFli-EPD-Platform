/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BOOK_TXT_CHAPTER_H
#define BOOK_TXT_CHAPTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "gbk_table.h"

#define BOOK_TXT_TITLE_MAX 112u
#define BOOK_TXT_LINE_CAPTURE 160u

typedef enum {
    BOOK_TXT_UTF8 = 0,
    BOOK_TXT_GBK = 1,
    BOOK_TXT_UTF16LE = 2,
    BOOK_TXT_UTF16BE = 3
} book_txt_encoding_t;

typedef struct {
    char title[BOOK_TXT_TITLE_MAX];
    bool is_volume;
} book_txt_chapter_t;

typedef int (*book_txt_line_cb_t)(void *user, uint64_t line_start,
                                  const char *utf8_line, size_t utf8_len);

typedef struct {
    book_txt_encoding_t encoding;
    uint64_t file_offset;
    uint64_t line_start;
    uint8_t carry[4];
    uint8_t carry_len;
    uint16_t pending_unit;
    bool has_pending_unit;
    bool last_cr;
    bool line_overflow;
    uint16_t line_len;
    char line_utf8[BOOK_TXT_LINE_CAPTURE];
} book_txt_scanner_t;

static inline int book_txt_utf8_len(unsigned c)
{
    return c < 0x80u ? 1 : c >= 0xc2u && c <= 0xdfu ? 2 :
        c >= 0xe0u && c <= 0xefu ? 3 : c >= 0xf0u && c <= 0xf4u ? 4 : 0;
}

static inline int book_txt_valid_utf8(const unsigned char *p, size_t n)
{
    size_t i = 0;
    while (i < n)
    {
        unsigned c = p[i++], cp;
        int k = book_txt_utf8_len(c), j;
        if (!k) return 0;
        if (k == 1) continue;
        if ((size_t)(k - 1) > n - i) break;
        cp = c & (0x7fu >> k);
        for (j = 1; j < k; ++j)
        {
            if ((p[i] & 0xc0u) != 0x80u) return 0;
            cp = (cp << 6) | (p[i++] & 63u);
        }
        if (cp < (k == 2 ? 0x80u : k == 3 ? 0x800u : 0x10000u) ||
            cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) return 0;
    }
    return 1;
}

static inline size_t book_txt_encode_utf8(unsigned cp, char out[4])
{
    if (!cp || cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) cp = 0xfffdu;
    if (cp < 0x80u) { out[0] = (char)cp; return 1; }
    if (cp < 0x800u)
    {
        out[0] = (char)(0xc0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 63u));
        return 2;
    }
    if (cp < 0x10000u)
    {
        out[0] = (char)(0xe0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 63u));
        out[2] = (char)(0x80u | (cp & 63u));
        return 3;
    }
    out[0] = (char)(0xf0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 63u));
    out[2] = (char)(0x80u | ((cp >> 6) & 63u));
    out[3] = (char)(0x80u | (cp & 63u));
    return 4;
}

static inline size_t book_txt_decode_utf8(const unsigned char *p, size_t n, unsigned *cp)
{
    if (!n) return 0;
    unsigned c = p[0];
    int k = book_txt_utf8_len(c);
    if (!k) { *cp = 0xfffdu; return 1; }
    if (k == 1) { *cp = c; return 1; }
    if ((size_t)k > n) { *cp = 0xfffdu; return 1; }
    unsigned v = c & (0x7fu >> k);
    for (int j = 1; j < k; ++j)
    {
        if ((p[j] & 0xc0u) != 0x80u) { *cp = 0xfffdu; return 1; }
        v = (v << 6) | (p[j] & 63u);
    }
    if (v < (k == 2 ? 0x80u : k == 3 ? 0x800u : 0x10000u) ||
        v > 0x10ffffu || (v >= 0xd800u && v <= 0xdfffu))
    {
        *cp = 0xfffdu;
        return 1;
    }
    *cp = v;
    return (size_t)k;
}

static inline unsigned book_txt_gbk_unicode(unsigned char lead, unsigned char trail)
{
    if (lead < 0x81u || lead > 0xfeu || trail < 0x40u || trail > 0xfeu || trail == 0x7fu)
        return 0xfffdu;
    unsigned cp = book_gbk_unicode[(size_t)(lead - 0x81u) * 190u +
                                   (size_t)(trail - 0x40u) - (size_t)(trail > 0x7fu)];
    return cp ? cp : 0xfffdu;
}

static inline book_txt_encoding_t book_txt_detect_encoding(const unsigned char *sample,
                                                           size_t n, size_t *bom_skip)
{
    size_t skip = 0;
    book_txt_encoding_t enc = BOOK_TXT_UTF8;
    if (n >= 3 && sample[0] == 0xefu && sample[1] == 0xbbu && sample[2] == 0xbfu)
    {
        enc = BOOK_TXT_UTF8;
        skip = 3;
    }
    else if (n >= 2 && sample[0] == 0xffu && sample[1] == 0xfeu)
    {
        enc = BOOK_TXT_UTF16LE;
        skip = 2;
    }
    else if (n >= 2 && sample[0] == 0xfeu && sample[1] == 0xffu)
    {
        enc = BOOK_TXT_UTF16BE;
        skip = 2;
    }
    else
    {
        size_t even = 0, odd = 0;
        for (size_t i = 0; i + 1 < n; i += 2)
        {
            even += sample[i] == 0;
            odd += sample[i + 1] == 0;
        }
        if (n >= 4 && odd > n / 4 && even < n / 8) enc = BOOK_TXT_UTF16LE;
        else if (n >= 4 && even > n / 4 && odd < n / 8) enc = BOOK_TXT_UTF16BE;
        else enc = book_txt_valid_utf8(sample, n) ? BOOK_TXT_UTF8 : BOOK_TXT_GBK;
    }
    if (bom_skip) *bom_skip = skip;
    return enc;
}

/* ==================== Chapter Heading Matcher ==================== */

static inline bool book_txt_is_space_cp(unsigned cp)
{
    return cp == ' ' || cp == '\t' || cp == '\v' || cp == '\f' ||
           cp == '\r' || cp == '\n' || cp == 0x00a0u || cp == 0x3000u || cp == 0xfeffu;
}

static inline bool book_txt_is_ascii_lower(unsigned cp)
{
    return cp >= 'a' && cp <= 'z';
}

static inline bool book_txt_is_ascii_upper(unsigned cp)
{
    return cp >= 'A' && cp <= 'Z';
}

static inline bool book_txt_is_ascii_alpha(unsigned cp)
{
    return book_txt_is_ascii_lower(cp) || book_txt_is_ascii_upper(cp);
}

static inline bool book_txt_is_ascii_digit(unsigned cp)
{
    return cp >= '0' && cp <= '9';
}

static inline unsigned book_txt_ascii_tolower(unsigned cp)
{
    return book_txt_is_ascii_upper(cp) ? cp + ('a' - 'A') : cp;
}

static bool book_txt_bsearch_u16(const uint16_t *arr, size_t count, unsigned cp)
{
    if (cp > 0xffffu) return false;
    size_t lo = 0, hi = count;
    while (lo < hi)
    {
        size_t mid = lo + ((hi - lo) >> 1);
        if (arr[mid] == cp) return true;
        if (arr[mid] < cp) lo = mid + 1u;
        else hi = mid;
    }
    return false;
}

static bool book_txt_is_cn_numeral(unsigned cp)
{
    static const uint16_t tbl[] = {
        0x25cbu, 0x3007u, 0x4e00u, 0x4e03u, 0x4e07u, 0x4e09u, 0x4e24u, 0x4e5du, 0x4e8cu, 0x4e94u,
        0x4edfu, 0x4f0du, 0x4f70u, 0x5169u, 0x516bu, 0x516du, 0x5341u, 0x5343u, 0x53c1u, 0x53c3u,
        0x56dbu, 0x58f9u, 0x62feu, 0x634cu, 0x67d2u, 0x7396u, 0x767eu, 0x8086u, 0x842cu, 0x8cb3u,
        0x8d30u, 0x9646u, 0x9678u, 0x96f6u
    };
    return book_txt_is_ascii_digit(cp) || (cp >= 0xff10u && cp <= 0xff19u) ||
           book_txt_bsearch_u16(tbl, sizeof(tbl) / sizeof(tbl[0]), cp);
}

static bool book_txt_is_cn_part_word(unsigned cp)
{
    static const uint16_t tbl[] = {
        0x4e0au, 0x4e0bu, 0x4e2du, 0x5225u, 0x522bu, 0x524du, 0x540eu, 0x5916u, 0x5f8cu, 0x672bu,
        0x7d42u, 0x7ec8u, 0x9996u
    };
    return book_txt_bsearch_u16(tbl, sizeof(tbl) / sizeof(tbl[0]), cp);
}

static bool book_txt_is_cn_volume_kind(unsigned cp)
{
    static const uint16_t tbl[] = {
        0x518au, 0x518cu, 0x5377u, 0x7bc7u, 0x8f2fu, 0x8f91u, 0x90e8u
    };
    return book_txt_bsearch_u16(tbl, sizeof(tbl) / sizeof(tbl[0]), cp);
}

static bool book_txt_is_cn_chapter_kind(unsigned cp)
{
    static const uint16_t tbl[] = {
        0x56deu, 0x573au, 0x5834u, 0x5e55u, 0x6298u, 0x7ae0u, 0x7bc0u, 0x8282u, 0x8a71u, 0x8bddu,
        0x96c6u
    };
    return book_txt_bsearch_u16(tbl, sizeof(tbl) / sizeof(tbl[0]), cp);
}

static bool book_txt_is_heading_delim(unsigned cp)
{
    switch (cp)
    {
    case ' ': case ':': case 0xff1au: /* ： */ case 0x3001u: /* 、 */
    case '.': case 0x00b7u: /* · */ case 0x30fbu: /* ・ */ case 0x2022u: /* • */
    case '-': case 0x2014u: /* — */ case 0x2013u: /* – */ case '_': case '/':
        return true;
    default:
        return false;
    }
}

static bool book_txt_is_forbidden_punct(unsigned cp)
{
    static const uint16_t tbl[] = {
        0x0022u, 0x003bu, 0x2018u, 0x2019u, 0x201cu, 0x201du, 0x3002u, 0x300au, 0x300bu, 0x300cu,
        0x300du, 0x300eu, 0x300fu, 0x3010u, 0x3011u, 0xff1bu
    };
    return book_txt_bsearch_u16(tbl, sizeof(tbl) / sizeof(tbl[0]), cp);
}

static bool book_txt_is_prose_starter(unsigned cp)
{
    /* Genuine Chinese grammatical particles/postpositions that indicate narrative
     * prose immediately after an unspaced 章/卷/回 (e.g. "第一章里说", "第一章的时候"). */
    static const uint16_t tbl[] = {
        0x4e2du, /* 中 */ 0x4e5fu, /* 也 */ 0x4e86u, /* 了 */ 0x5185u, /* 内 */
        0x5199u, /* 写 */ 0x5417u, /* 吗 */ 0x5427u, /* 吧 */ 0x5462u, /* 呢 */
        0x554au, /* 啊 */ 0x5728u, /* 在 */ 0x5bebu, /* 寫 */ 0x5c31u, /* 就 */
        0x5df2u, /* 已 */ 0x628au, /* 把 */ 0x63d0u, /* 提 */ 0x662fu, /* 是 */
        0x66feu, /* 曾 */ 0x7684u, /* 的 */ 0x7740u, /* 着 */ 0x88abu, /* 被 */
        0x88e1u, /* 裡 */ 0x8aaau, /* 說 */ 0x8bb2u, /* 讲 */ 0x8bf4u, /* 说 */
        0x8fc7u, /* 过 */ 0x8fd8u, /* 还 */ 0x9084u, /* 還 */ 0x90fdu, /* 都 */
        0x91ccu  /* 里 */
    };
    return book_txt_is_ascii_digit(cp) || (cp >= 0xff10u && cp <= 0xff19u) ||
           book_txt_bsearch_u16(tbl, sizeof(tbl) / sizeof(tbl[0]), cp);
}

static bool book_txt_is_hui_compound(unsigned cp)
{
    /* Reject common words formed with 回 (e.g. "第一回合", "第一回家", "第一回来"). */
    static const uint16_t tbl[] = {
        0x4e0au, /* 上 */ 0x4e0bu, /* 下 */ 0x5230u, /* 到 */ 0x53bbu, /* 去 */
        0x5408u, /* 合 */ 0x560eu, /* 嘎 */ 0x590du, /* 复 */ 0x5934u, /* 头 */
        0x5bb6u, /* 家 */ 0x5e94u, /* 应 */ 0x5fc6u, /* 忆 */ 0x60f3u, /* 想 */
        0x6765u, /* 来 */ 0x671bu, /* 望 */ 0x7738u, /* 眸 */ 0x7b54u, /* 答 */
        0x8f6cu, /* 转 */ 0x8eabu, /* 身 */ 0x987eu, /* 顾 */ 0x9996u  /* 首 */
    };
    return book_txt_bsearch_u16(tbl, sizeof(tbl) / sizeof(tbl[0]), cp);
}

static inline size_t book_txt_strip_trailing_note(const char *s, size_t len)
{
    for (;;)
    {
        size_t orig = len;
        while (len > 0 && (unsigned char)s[len - 1] <= ' ') --len;
        if (len >= 3 && (unsigned char)s[len - 3] == 0xe3u &&
            (unsigned char)s[len - 2] == 0x80u && (unsigned char)s[len - 1] == 0x80u)
        {
            len -= 3;
            continue;
        }
        /* Strip trailing [digits] e.g. [1], [23] */
        if (len >= 3 && s[len - 1] == ']')
        {
            size_t j = len - 1;
            while (j > 0 && book_txt_is_ascii_digit((unsigned char)s[j - 1])) --j;
            if (j < len - 1 && j > 0 && s[j - 1] == '[')
            {
                len = j - 1;
                continue;
            }
        }
        /* Strip trailing 【注】 or 【注1】 */
        if (len >= 9 &&
            (unsigned char)s[len - 3] == 0xe3u &&
            (unsigned char)s[len - 2] == 0x80u &&
            (unsigned char)s[len - 1] == 0x91u)
        {
            size_t j = len - 3;
            while (j > 0 && book_txt_is_ascii_digit((unsigned char)s[j - 1])) --j;
            if (j >= 6 &&
                (unsigned char)s[j - 6] == 0xe3u && (unsigned char)s[j - 5] == 0x80u &&
                (unsigned char)s[j - 4] == 0x90u &&
                (unsigned char)s[j - 3] == 0xe6u && (unsigned char)s[j - 2] == 0xb3u &&
                (unsigned char)s[j - 1] == 0xa8u)
            {
                len = j - 6;
                continue;
            }
        }
        if (len == orig) break;
    }
    return len;
}

static inline bool book_txt_eq_ci(const char *s, size_t len, const char *lit)
{
    size_t i = 0;
    while (lit[i])
    {
        if (i >= len) return false;
        if (book_txt_ascii_tolower((unsigned char)s[i]) != (unsigned char)lit[i]) return false;
        ++i;
    }
    return i == len;
}

static inline bool book_txt_starts_ci(const char *s, size_t len, const char *lit, size_t *lit_len)
{
    size_t i = 0;
    while (lit[i])
    {
        if (i >= len) return false;
        if (book_txt_ascii_tolower((unsigned char)s[i]) != (unsigned char)lit[i]) return false;
        ++i;
    }
    if (lit_len) *lit_len = i;
    return true;
}

static bool book_txt_is_strict_roman(const char *s, size_t len)
{
    /* Strict Roman numerals I..MMMCMXCIX; uppercase required if len > 1 unless i..xx. */
    if (!len || len > 15) return false;
    bool all_upper = true, all_lower = true;
    for (size_t i = 0; i < len; ++i)
    {
        unsigned char c = (unsigned char)s[i];
        if (!book_txt_is_ascii_upper(c)) all_upper = false;
        if (!book_txt_is_ascii_lower(c)) all_lower = false;
    }
    if (!all_upper && !all_lower) return false;
    unsigned total = 0;
    size_t i = 0;
    static const struct { const char *sym; unsigned val; } table[] = {
        {"m", 1000}, {"cm", 900}, {"d", 500}, {"cd", 400},
        {"c", 100},  {"xc", 90},  {"l", 50},  {"xl", 40},
        {"x", 10},   {"ix", 9},   {"v", 5},   {"iv", 4}, {"i", 1}
    };
    for (size_t t = 0; t < sizeof(table) / sizeof(table[0]); ++t)
    {
        size_t slen = strlen(table[t].sym);
        unsigned max_rep = (table[t].val == 1000 || table[t].val == 100 ||
                            table[t].val == 10 || table[t].val == 1) ? 3u : 1u;
        unsigned rep = 0;
        while (i + slen <= len && book_txt_eq_ci(s + i, slen, table[t].sym))
        {
            if (++rep > max_rep) return false;
            total += table[t].val;
            i += slen;
        }
    }
    if (i != len || !total || total > 3999u) return false;
    if (all_lower && total > 20u) return false;
    return true;
}

static bool book_txt_is_en_number_word(const char *s, size_t len)
{
    static const char *const words[] = {
        "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "ten",
        "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen",
        "eighteen", "nineteen", "twenty", "thirty", "forty", "fifty", "sixty",
        "seventy", "eighty", "ninety", "hundred", "zero",
        "first", "second", "third", "fourth", "fifth", "sixth", "seventh", "eighth",
        "ninth", "tenth"
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i)
        if (book_txt_eq_ci(s, len, words[i])) return true;
    /* Support hyphenated compounds like twenty-one, thirty-two */
    for (size_t h = 0; h < len; ++h)
    {
        if (s[h] == '-' && h > 0 && h + 1 < len)
            return book_txt_is_en_number_word(s, h) &&
                   book_txt_is_en_number_word(s + h + 1, len - h - 1);
    }
    return false;
}

static bool book_txt_is_en_prose_word(const char *s, size_t len)
{
    static const char *const verbs[] = {
        "is", "was", "were", "are", "be", "been", "has", "had", "have",
        "will", "would", "can", "could", "should", "may", "might", "must",
        "did", "does", "do", "begins", "began", "ends", "ended", "starts",
        "started", "tells", "told", "shows", "showed", "explains", "describes",
        "contains", "covers", "opens", "closes", "continues", "follows"
    };
    for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); ++i)
        if (book_txt_eq_ci(s, len, verbs[i])) return true;
    return false;
}

static bool book_txt_match_cn_standalone(const unsigned *cps, size_t count,
                                         bool has_comma, bool has_excl_q,
                                         bool *is_volume)
{
    /* Match Chinese standalone front/back matter & extra headings (compact uint16 table). */
    static const struct { uint16_t cps[4]; uint8_t len, flags; } kws[] = {
        {{0x5185u, 0x5bb9u, 0x7b80u, 0x4ecbu}, 4, 0}, /* 内容简介 */
        {{0x4f5cu, 0x54c1u, 0x7b80u, 0x4ecbu}, 4, 0}, /* 作品简介 */
        {{0x5185u, 0x5bb9u, 0x63d0u, 0x8981u}, 4, 0}, /* 内容提要 */
        {{0x4ebau, 0x7269u, 0x7b80u, 0x4ecbu}, 4, 0}, /* 人物简介 */
        {{0x5b8cu, 0x672cu, 0x611fu, 0x8a00u}, 4, 0}, /* 完本感言 */
        {{0x5927u, 0x7ed3u, 0x5c40u, 0}, 3, 0},       /* 大结局 */
        {{0x5927u, 0x7d50u, 0x5c40u, 0}, 3, 0},       /* 大結局 */
        {{0x756au, 0x5916u, 0x7bc7u, 0}, 3, 1},       /* 番外篇 */
        {{0x4ebau, 0x7269u, 0x8868u, 0}, 3, 0},       /* 人物表 */
        {{0x6954u, 0x5b50u, 0, 0}, 2, 0},             /* 楔子 */
        {{0x5f15u, 0x5b50u, 0, 0}, 2, 0},             /* 引子 */
        {{0x5f15u, 0x9996u, 0, 0}, 2, 0},             /* 引首 */
        {{0x5e8fu, 0x7ae0u, 0, 0}, 2, 1},             /* 序章 */
        {{0x5e8fu, 0x8a00u, 0, 0}, 2, 0},             /* 序言 */
        {{0x5e8fu, 0x5e55u, 0, 0}, 2, 0},             /* 序幕 */
        {{0x81eau, 0x5e8fu, 0, 0}, 2, 0},             /* 自序 */
        {{0x524du, 0x8a00u, 0, 0}, 2, 0},             /* 前言 */
        {{0x5c3eu, 0x58f0u, 0, 0}, 2, 0},             /* 尾声 */
        {{0x5c3eu, 0x8072u, 0, 0}, 2, 0},             /* 尾聲 */
        {{0x540eu, 0x8bb0u, 0, 0}, 2, 0},             /* 后记 */
        {{0x5f8cu, 0x8a18u, 0, 0}, 2, 0},             /* 後記 */
        {{0x7ec8u, 0x7ae0u, 0, 0}, 2, 0},             /* 终章 */
        {{0x7d42u, 0x7ae0u, 0, 0}, 2, 0},             /* 終章 */
        {{0x756au, 0x5916u, 0, 0}, 2, 1},             /* 番外 */
        {{0x5916u, 0x4f20u, 0, 0}, 2, 1},             /* 外传 */
        {{0x5916u, 0x50b3u, 0, 0}, 2, 1},             /* 外傳 */
        {{0x9644u, 0x7ae0u, 0, 0}, 2, 1},             /* 附章 */
        {{0x9644u, 0x5f55u, 0, 0}, 2, 1},             /* 附录 */
        {{0x9644u, 0x9304u, 0, 0}, 2, 1},             /* 附錄 */
        {{0x5e8fu, 0, 0, 0},       1, 3}              /* 序 (bit0=allow_num, bit1=bare_strict) */
    };
    if (has_comma || has_excl_q || count > 28u) return false;
    for (size_t k = 0; k < sizeof(kws) / sizeof(kws[0]); ++k)
    {
        size_t n = kws[k].len;
        if (count < n) continue;
        bool eq = true;
        for (size_t j = 0; j < n; ++j)
            if (cps[j] != kws[k].cps[j]) { eq = false; break; }
        if (!eq) continue;
        size_t pos = n;
        if (pos == count) { *is_volume = false; return true; }
        if ((kws[k].flags & 1u) && book_txt_is_cn_numeral(cps[pos]))
        {
            size_t num_start = pos;
            while (pos < count && pos - num_start < 4u && book_txt_is_cn_numeral(cps[pos])) ++pos;
            if (pos == count) { *is_volume = false; return true; }
            if (book_txt_is_heading_delim(cps[pos]))
            {
                while (pos < count && book_txt_is_heading_delim(cps[pos])) ++pos;
                if (count - pos <= 24u) { *is_volume = false; return true; }
            }
            return false;
        }
        if (book_txt_is_heading_delim(cps[pos]))
        {
            if ((kws[k].flags & 2u) && cps[pos] == ' ') return false;
            while (pos < count && book_txt_is_heading_delim(cps[pos])) ++pos;
            if (count - pos <= 24u) { *is_volume = false; return true; }
        }
        return false;
    }
    return false;
}

static bool book_txt_match_english(const char *norm, size_t norm_len,
                                   bool has_comma, bool has_excl_q,
                                   bool *is_volume)
{
    if (!norm_len || !book_txt_is_ascii_alpha((unsigned char)norm[0])) return false;

    /* 1. Numbered English headings: Chapter/Part/Book/Volume/Vol./Section/Act/Scene/Episode/Ep. */
    static const struct { const char *kw; bool volume; bool has_dot; } en_num[] = {
        {"chapter", false, false}, {"section", false, false}, {"episode", false, false},
        {"volume",  true,  false}, {"vol.",    true,  true},  {"vol",     true,  false},
        {"part",    true,  false}, {"book",    true,  false}, {"act",     true,  false},
        {"scene",   false, false}, {"ep.",     false, true},  {"ep",      false, false}
    };
    for (size_t k = 0; k < sizeof(en_num) / sizeof(en_num[0]); ++k)
    {
        size_t kw_len = 0;
        if (!book_txt_starts_ci(norm, norm_len, en_num[k].kw, &kw_len)) continue;
        if (kw_len == norm_len) continue;
        size_t pos = kw_len;
        if (en_num[k].has_dot)
        {
            while (pos < norm_len && norm[pos] == ' ') ++pos;
        }
        else
        {
            if (norm[pos] != ' ' && norm[pos] != '.' && norm[pos] != ':' && norm[pos] != '-')
                continue;
            while (pos < norm_len &&
                   (norm[pos] == ' ' || norm[pos] == '.' || norm[pos] == ':' || norm[pos] == '-'))
                ++pos;
        }
        if (pos >= norm_len) return false;
        /* Parse number token: Arabic digits (with optional .digits), Roman numeral, or number word. */
        size_t tok_start = pos;
        bool valid_num = false;
        if (book_txt_is_ascii_digit((unsigned char)norm[pos]))
        {
            while (pos < norm_len && book_txt_is_ascii_digit((unsigned char)norm[pos])) ++pos;
            if (pos + 1 < norm_len && norm[pos] == '.' &&
                book_txt_is_ascii_digit((unsigned char)norm[pos + 1]))
            {
                ++pos;
                while (pos < norm_len && book_txt_is_ascii_digit((unsigned char)norm[pos])) ++pos;
            }
            valid_num = (pos - tok_start) <= 8u;
        }
        else if (book_txt_is_ascii_alpha((unsigned char)norm[pos]))
        {
            while (pos < norm_len &&
                   (book_txt_is_ascii_alpha((unsigned char)norm[pos]) || norm[pos] == '-'))
                ++pos;
            /* Trim trailing '-' if it belongs to delimiter like "Chapter IV-Title" */
            while (pos > tok_start && norm[pos - 1] == '-') --pos;
            size_t tok_len = pos - tok_start;
            valid_num = book_txt_is_strict_roman(norm + tok_start, tok_len) ||
                        book_txt_is_en_number_word(norm + tok_start, tok_len);
        }
        if (!valid_num) return false;
        if (pos == norm_len)
        {
            *is_volume = en_num[k].volume;
            return true;
        }
        char delim = norm[pos];
        bool strong_delim = false;
        if (delim != ' ' && delim != ':' && delim != '-' && delim != '.' && delim != ',')
        {
            /* Allow UTF-8 em-dash — (E2 80 94) or en-dash – (E2 80 93) or fullwidth ： (EF BC 9A) */
            bool utf8_dash = (pos + 3 <= norm_len &&
                (((unsigned char)norm[pos] == 0xe2u && (unsigned char)norm[pos + 1] == 0x80u &&
                  ((unsigned char)norm[pos + 2] == 0x94u || (unsigned char)norm[pos + 2] == 0x93u)) ||
                 ((unsigned char)norm[pos] == 0xefu && (unsigned char)norm[pos + 1] == 0xbcu &&
                  (unsigned char)norm[pos + 2] == 0x9au)));
            if (!utf8_dash) return false;
            pos += 3;
            strong_delim = true;
        }
        else
        {
            while (pos < norm_len && (norm[pos] == ' ' || norm[pos] == ':' ||
                   norm[pos] == '-' || norm[pos] == '.' || norm[pos] == ','))
            {
                if (norm[pos] != ' ') strong_delim = true;
                ++pos;
            }
        }
        while (pos < norm_len && norm[pos] == ' ') ++pos;
        if (norm_len - pos > 72u) return false;
        if (pos < norm_len && !strong_delim)
        {
            /* Reject narrative prose sentences like "Chapter 1 was very long." */
            if (norm[norm_len - 1] == '.') return false;
            size_t wend = pos;
            while (wend < norm_len && book_txt_is_ascii_alpha((unsigned char)norm[wend])) ++wend;
            if (wend > pos && book_txt_is_en_prose_word(norm + pos, wend - pos)) return false;
        }
        /* Reject multi-sentence subtitles containing ". " */
        for (size_t j = pos; j + 1 < norm_len; ++j)
            if (norm[j] == '.' && norm[j + 1] == ' ') return false;
        *is_volume = en_num[k].volume;
        return true;
    }

    /* 2. Standalone English front/back matter keywords */
    static const char *const en_standalone[] = {
        "prologue", "epilogue", "preface", "foreword",
        "introduction", "afterword", "interlude", "appendix", "postscript"
    };
    if (has_comma || has_excl_q || norm[norm_len - 1] == '.') return false;
    for (size_t k = 0; k < sizeof(en_standalone) / sizeof(en_standalone[0]); ++k)
    {
        size_t kw_len = 0;
        if (!book_txt_starts_ci(norm, norm_len, en_standalone[k], &kw_len)) continue;
        if (kw_len == norm_len) { *is_volume = false; return true; }
        size_t pos = kw_len;
        if (norm[pos] == ':' || norm[pos] == '-')
        {
            while (pos < norm_len && (norm[pos] == ':' || norm[pos] == '-' || norm[pos] == ' ')) ++pos;
            if (norm_len - pos <= 48u) { *is_volume = false; return true; }
            return false;
        }
        if (norm[pos] == ' ')
        {
            ++pos;
            if (pos < norm_len && (norm[pos] == ':' || norm[pos] == '-'))
            {
                ++pos;
                while (pos < norm_len && norm[pos] == ' ') ++pos;
                if (norm_len - pos <= 48u) { *is_volume = false; return true; }
                return false;
            }
            /* Allow "Appendix A", "Interlude II", "Prologue 1: ..." */
            size_t tok_start = pos;
            while (pos < norm_len && (book_txt_is_ascii_alpha((unsigned char)norm[pos]) ||
                   book_txt_is_ascii_digit((unsigned char)norm[pos]))) ++pos;
            size_t tok_len = pos - tok_start;
            bool ok_num = false;
            if (tok_len == 1 && book_txt_is_ascii_upper((unsigned char)norm[tok_start])) ok_num = true;
            else if (tok_len >= 1 && tok_len <= 4 && book_txt_is_ascii_digit((unsigned char)norm[tok_start]))
            {
                ok_num = true;
                for (size_t j = tok_start; j < pos; ++j)
                    if (!book_txt_is_ascii_digit((unsigned char)norm[j])) { ok_num = false; break; }
            }
            else if (book_txt_is_strict_roman(norm + tok_start, tok_len)) ok_num = true;
            if (ok_num && (pos == norm_len ||
                ((norm[pos] == ':' || norm[pos] == '-' || norm[pos] == ' ') && norm_len - pos <= 48u)))
            {
                *is_volume = false;
                return true;
            }
        }
        return false;
    }
    return false;
}

static bool book_txt_chapter_match(const char *raw, size_t raw_len, book_txt_chapter_t *out)
{
    if (!raw || !raw_len || !out) return false;
    /* Strip trailing footnote markers and whitespace first */
    size_t len = book_txt_strip_trailing_note(raw, raw_len);
    size_t start = 0;
    /* Trim leading whitespace/BOM/U+3000/U+00A0 */
    while (start < len)
    {
        unsigned cp = 0;
        size_t adv = book_txt_decode_utf8((const unsigned char *)(raw + start), len - start, &cp);
        if (!adv || !book_txt_is_space_cp(cp)) break;
        start += adv;
    }
    if (start >= len) return false;

    /* Normalize whitespace into out->title & collect Unicode codepoints */
    unsigned cps[44];
    size_t cp_count = 0;
    size_t out_len = 0;
    bool prev_space = false;
    unsigned comma_count = 0;
    bool has_excl_q = false;
    bool has_paren = false;

    for (size_t i = start; i < len;)
    {
        unsigned cp = 0;
        size_t adv = book_txt_decode_utf8((const unsigned char *)(raw + i), len - i, &cp);
        if (!adv) break;
        i += adv;
        if (book_txt_is_space_cp(cp))
        {
            if (out_len > 0 && !prev_space)
            {
                if (out_len + 1u >= BOOK_TXT_TITLE_MAX || cp_count >= 40u) return false;
                out->title[out_len++] = ' ';
                cps[cp_count++] = ' ';
                prev_space = true;
            }
            continue;
        }
        prev_space = false;
        if (book_txt_is_forbidden_punct(cp)) return false;
        if (cp == ',' || cp == 0xff0cu /* ， */)
        {
            if (++comma_count > 2u) return false;
        }
        if (cp == '!' || cp == '?' || cp == 0xff01u /* ！ */ || cp == 0xff1fu /* ？ */)
            has_excl_q = true;
        if (cp == '(' || cp == ')' || cp == 0xff08u /* （ */ || cp == 0xff09u /* ） */)
            has_paren = true;
        if (cp_count >= 40u) return false;
        char enc[4];
        size_t enc_len = book_txt_encode_utf8(cp, enc);
        if (out_len + enc_len >= BOOK_TXT_TITLE_MAX) return false;
        memcpy(out->title + out_len, enc, enc_len);
        out_len += enc_len;
        cps[cp_count++] = cp;
    }
    while (out_len > 0 && out->title[out_len - 1] == ' ')
    {
        --out_len;
        if (cp_count > 0 && cps[cp_count - 1] == ' ') --cp_count;
    }
    if (!out_len || !cp_count) return false;
    out->title[out_len] = '\0';
    out->is_volume = false;

    /* Never match lines starting with punctuation or brackets */
    unsigned first = cps[0];
    if (first == '(' || first == 0xff08u || first == '[' || first == ',' ||
        first == 0xff0cu || first == '!' || first == 0xff01u ||
        first == '?' || first == 0xff1fu || first == '.' || first == ':')
        return false;

    /* Family 1: Chinese 第[ ]<numerals>[ ]<kind> */
    if (first == 0x7b2cu /* 第 */ && cp_count >= 3u)
    {
        size_t pos = 1u;
        if (pos < cp_count && cps[pos] == ' ') ++pos;
        size_t num_start = pos;
        bool dot_used = false;
        while (pos < cp_count && pos - num_start < 10u)
        {
            if (book_txt_is_cn_numeral(cps[pos])) { ++pos; continue; }
            if (!dot_used && (cps[pos] == '.' || cps[pos] == '-') &&
                pos > num_start && pos + 1u < cp_count &&
                book_txt_is_ascii_digit(cps[pos - 1u]) &&
                book_txt_is_ascii_digit(cps[pos + 1u]))
            {
                dot_used = true;
                ++pos;
                continue;
            }
            break;
        }
        size_t num_end = pos;
        if (pos < cp_count && cps[pos] == ' ') ++pos;
        if (num_end > num_start && pos < cp_count)
        {
            unsigned kind = cps[pos];
            bool is_vol = book_txt_is_cn_volume_kind(kind);
            bool is_chap = !is_vol && book_txt_is_cn_chapter_kind(kind);
            if (is_vol || is_chap)
            {
                ++pos;
                bool is_bufen = (kind == 0x90e8u /* 部 */ && pos < cp_count && cps[pos] == 0x5206u /* 分 */);
                if (is_bufen) ++pos;
                if (pos == cp_count)
                {
                    out->is_volume = is_vol;
                    return true;
                }
                if (book_txt_is_heading_delim(cps[pos]))
                {
                    while (pos < cp_count && book_txt_is_heading_delim(cps[pos])) ++pos;
                    size_t sub_cp = cp_count - pos;
                    if (sub_cp <= 32u && (!has_excl_q || cp_count <= 28u))
                    {
                        out->is_volume = is_vol;
                        return true;
                    }
                    return false;
                }
                /* Unspaced title allowed for 章/卷/部分/回 with strict anti-prose guards */
                bool allow_unspaced = (kind == 0x7ae0u /* 章 */ || kind == 0x5377u /* 卷 */ ||
                                       is_bufen || kind == 0x56deu /* 回 */);
                if (allow_unspaced && !comma_count && !has_excl_q && !has_paren)
                {
                    size_t sub_cp = cp_count - pos;
                    size_t min_cp = kind == 0x56deu ? 4u : 2u;
                    size_t max_cp = kind == 0x56deu ? 24u : 20u;
                    bool prose_bigram = (sub_cp >= 2u &&
                        ((cps[pos] == 0x5f00u /* 开 */ && cps[pos + 1u] == 0x59cbu /* 始 */) ||
                         (cps[pos] == 0x7ed3u /* 结 */ && cps[pos + 1u] == 0x675fu /* 束 */)));
                    if (sub_cp >= min_cp && sub_cp <= max_cp &&
                        !book_txt_is_prose_starter(cps[pos]) && !prose_bigram &&
                        (kind != 0x56deu || !book_txt_is_hui_compound(cps[pos])))
                    {
                        out->is_volume = is_vol;
                        return true;
                    }
                }
                return false;
            }
        }
    }

    /* Family 2: 卷<num/part> or <part>卷 */
    if (first == 0x5377u /* 卷 */ && cp_count >= 2u && !has_excl_q && comma_count <= 1u)
    {
        size_t pos = 1u;
        if (book_txt_is_cn_numeral(cps[pos]))
        {
            while (pos < cp_count && pos < 7u && book_txt_is_cn_numeral(cps[pos])) ++pos;
        }
        else if (book_txt_is_cn_part_word(cps[pos]))
        {
            ++pos;
        }
        if (pos > 1u)
        {
            if (pos == cp_count) { out->is_volume = true; return true; }
            if (book_txt_is_heading_delim(cps[pos]))
            {
                while (pos < cp_count && book_txt_is_heading_delim(cps[pos])) ++pos;
                if (cp_count - pos <= 28u) { out->is_volume = true; return true; }
            }
        }
        return false;
    }
    if (cp_count >= 2u && book_txt_is_cn_part_word(first) && cps[1] == 0x5377u /* 卷 */ &&
        !has_excl_q && comma_count <= 1u)
    {
        if (cp_count == 2u) { out->is_volume = true; return true; }
        if (book_txt_is_heading_delim(cps[2]))
        {
            size_t pos = 2u;
            while (pos < cp_count && book_txt_is_heading_delim(cps[pos])) ++pos;
            if (cp_count - pos <= 28u) { out->is_volume = true; return true; }
        }
        return false;
    }

    /* Family 3: Chinese standalone keywords (楔子/引子/引首/序章/序言/前言/尾声/后记/番外/终章/大结局...) */
    if (first >= 0x80u)
        return book_txt_match_cn_standalone(cps, cp_count, comma_count != 0, has_excl_q, &out->is_volume);

    /* Family 4 & 5: English numbered & standalone headings */
    return book_txt_match_english(out->title, out_len, comma_count != 0, has_excl_q, &out->is_volume);
}

/* ==================== Incremental Multi-Encoding Line Scanner ==================== */

static inline void book_txt_scanner_init(book_txt_scanner_t *s,
                                         book_txt_encoding_t encoding,
                                         uint64_t start_offset)
{
    memset(s, 0, sizeof(*s));
    s->encoding = encoding;
    s->file_offset = start_offset;
    s->line_start = start_offset;
}

static inline void book_txt_scanner_append_cp(book_txt_scanner_t *s, unsigned cp)
{
    if (s->line_overflow) return;
    char enc[4];
    size_t n = book_txt_encode_utf8(cp, enc);
    if ((size_t)s->line_len + n > BOOK_TXT_LINE_CAPTURE)
    {
        s->line_overflow = true;
        return;
    }
    memcpy(s->line_utf8 + s->line_len, enc, n);
    s->line_len = (uint16_t)(s->line_len + n);
}

static inline int book_txt_scanner_emit_line(book_txt_scanner_t *s, uint64_t next_start,
                                             book_txt_line_cb_t cb, void *user)
{
    int rc = 0;
    if (!s->line_overflow && s->line_len > 0 && cb)
        rc = cb(user, s->line_start, s->line_utf8, s->line_len);
    s->line_len = 0;
    s->line_overflow = false;
    s->line_start = next_start;
    return rc;
}

static inline int book_txt_scanner_feed_utf8(book_txt_scanner_t *s,
                                             const uint8_t *buf, size_t n,
                                             book_txt_line_cb_t cb, void *user)
{
    uint64_t base = s->file_offset;
    size_t i = 0;
    while (i < n)
    {
        if (s->line_overflow)
        {
            s->carry_len = 0;
            const uint8_t *cr = (const uint8_t *)memchr(buf + i, '\r', n - i);
            const uint8_t *lf = (const uint8_t *)memchr(buf + i, '\n', n - i);
            const uint8_t *hit = NULL;
            if (cr && lf) hit = cr < lf ? cr : lf;
            else hit = cr ? cr : lf;
            if (!hit) { i = n; break; }
            i = (size_t)(hit - buf);
            uint8_t b = buf[i++];
            if (b == '\n' && s->last_cr)
            {
                s->last_cr = false;
                s->line_start = base + i;
                continue;
            }
            s->last_cr = (b == '\r');
            s->line_overflow = false;
            s->line_len = 0;
            s->line_start = base + i;
            continue;
        }
        uint8_t b = buf[i];
        if (s->carry_len > 0)
        {
            if ((b & 0xc0u) == 0x80u)
            {
                s->carry[s->carry_len++] = b;
                ++i;
                int expected = book_txt_utf8_len(s->carry[0]);
                if (s->carry_len == (uint8_t)expected)
                {
                    unsigned cp = 0;
                    size_t adv = book_txt_decode_utf8(s->carry, s->carry_len, &cp);
                    if (adv == s->carry_len) book_txt_scanner_append_cp(s, cp);
                    else book_txt_scanner_append_cp(s, 0xfffdu);
                    s->carry_len = 0;
                }
                continue;
            }
            book_txt_scanner_append_cp(s, 0xfffdu);
            s->carry_len = 0;
            continue; /* reprocess current byte b */
        }
        ++i;
        if (b == '\n' && s->last_cr)
        {
            s->last_cr = false;
            s->line_start = base + i;
            continue;
        }
        if (b == '\r' || b == '\n')
        {
            s->last_cr = (b == '\r');
            int rc = book_txt_scanner_emit_line(s, base + i, cb, user);
            if (rc) { s->file_offset = base + i; return rc; }
            continue;
        }
        s->last_cr = false;
        if (b < 0x80u)
        {
            book_txt_scanner_append_cp(s, b ? (unsigned)b : 0xfffdu);
        }
        else
        {
            int k = book_txt_utf8_len(b);
            if (k >= 2)
            {
                s->carry[0] = b;
                s->carry_len = 1;
            }
            else
            {
                book_txt_scanner_append_cp(s, 0xfffdu);
            }
        }
    }
    s->file_offset = base + n;
    return 0;
}

static inline int book_txt_scanner_feed_gbk(book_txt_scanner_t *s,
                                            const uint8_t *buf, size_t n,
                                            book_txt_line_cb_t cb, void *user)
{
    uint64_t base = s->file_offset;
    size_t i = 0;
    while (i < n)
    {
        if (s->line_overflow)
        {
            /* 0x0A and 0x0D never appear as GBK trail bytes (0x40..0xFE). */
            s->carry_len = 0;
            const uint8_t *cr = (const uint8_t *)memchr(buf + i, '\r', n - i);
            const uint8_t *lf = (const uint8_t *)memchr(buf + i, '\n', n - i);
            const uint8_t *hit = NULL;
            if (cr && lf) hit = cr < lf ? cr : lf;
            else hit = cr ? cr : lf;
            if (!hit) { i = n; break; }
            i = (size_t)(hit - buf);
            uint8_t b = buf[i++];
            if (b == '\n' && s->last_cr)
            {
                s->last_cr = false;
                s->line_start = base + i;
                continue;
            }
            s->last_cr = (b == '\r');
            s->line_overflow = false;
            s->line_len = 0;
            s->line_start = base + i;
            continue;
        }
        uint8_t b = buf[i];
        if (s->carry_len == 1)
        {
            if (b >= 0x40u && b <= 0xfeu && b != 0x7fu)
            {
                unsigned cp = book_txt_gbk_unicode(s->carry[0], b);
                s->carry_len = 0;
                ++i;
                book_txt_scanner_append_cp(s, cp);
                continue;
            }
            s->carry_len = 0;
            book_txt_scanner_append_cp(s, 0xfffdu);
            continue; /* reprocess b */
        }
        ++i;
        if (b == '\n' && s->last_cr)
        {
            s->last_cr = false;
            s->line_start = base + i;
            continue;
        }
        if (b == '\r' || b == '\n')
        {
            s->last_cr = (b == '\r');
            int rc = book_txt_scanner_emit_line(s, base + i, cb, user);
            if (rc) { s->file_offset = base + i; return rc; }
            continue;
        }
        s->last_cr = false;
        if (b < 0x80u) book_txt_scanner_append_cp(s, b ? (unsigned)b : 0xfffdu);
        else if (b == 0x80u) book_txt_scanner_append_cp(s, 0x20acu);
        else if (b >= 0x81u && b <= 0xfeu) { s->carry[0] = b; s->carry_len = 1; }
        else book_txt_scanner_append_cp(s, 0xfffdu);
    }
    s->file_offset = base + n;
    return 0;
}

static inline int book_txt_scanner_feed_utf16(book_txt_scanner_t *s,
                                              const uint8_t *buf, size_t n,
                                              book_txt_line_cb_t cb, void *user)
{
    uint64_t base = s->file_offset;
    bool le = (s->encoding == BOOK_TXT_UTF16LE);
    size_t i = 0;
    while (i < n)
    {
        uint8_t a, b;
        if (s->carry_len == 1)
        {
            a = s->carry[0];
            b = buf[i++];
            s->carry_len = 0;
        }
        else if (i + 1 < n)
        {
            a = buf[i];
            b = buf[i + 1];
            i += 2;
        }
        else
        {
            s->carry[0] = buf[i++];
            s->carry_len = 1;
            break;
        }
        uint16_t u = le ? (uint16_t)(a | ((unsigned)b << 8)) : (uint16_t)(((unsigned)a << 8) | b);
        if (s->has_pending_unit)
        {
            uint16_t hi = s->pending_unit;
            s->has_pending_unit = false;
            if (u >= 0xdc00u && u <= 0xdfffu)
            {
                unsigned cp = 0x10000u + (((unsigned)(hi - 0xd800u)) << 10) + (unsigned)(u - 0xdc00u);
                s->last_cr = false;
                book_txt_scanner_append_cp(s, cp);
                continue;
            }
            book_txt_scanner_append_cp(s, 0xfffdu);
            /* fall through to process u */
        }
        if (u == '\n' && s->last_cr)
        {
            s->last_cr = false;
            s->line_start = base + i;
            continue;
        }
        if (u == '\r' || u == '\n')
        {
            s->last_cr = (u == '\r');
            int rc = book_txt_scanner_emit_line(s, base + i, cb, user);
            if (rc) { s->file_offset = base + i; return rc; }
            continue;
        }
        s->last_cr = false;
        if (s->line_overflow) continue;
        if (u >= 0xd800u && u <= 0xdbffu)
        {
            s->pending_unit = u;
            s->has_pending_unit = true;
        }
        else if (u >= 0xdc00u && u <= 0xdfffu)
        {
            book_txt_scanner_append_cp(s, 0xfffdu);
        }
        else
        {
            book_txt_scanner_append_cp(s, u ? (unsigned)u : 0xfffdu);
        }
    }
    s->file_offset = base + n;
    return 0;
}

static inline int book_txt_scanner_feed(book_txt_scanner_t *s,
                                        const uint8_t *buf, size_t n,
                                        book_txt_line_cb_t cb, void *user)
{
    if (!s || !buf || !n) return 0;
    if (s->encoding == BOOK_TXT_UTF8) return book_txt_scanner_feed_utf8(s, buf, n, cb, user);
    if (s->encoding == BOOK_TXT_GBK) return book_txt_scanner_feed_gbk(s, buf, n, cb, user);
    return book_txt_scanner_feed_utf16(s, buf, n, cb, user);
}

static inline int book_txt_scanner_finish(book_txt_scanner_t *s,
                                          book_txt_line_cb_t cb, void *user)
{
    if (!s) return 0;
    if (s->carry_len > 0 || s->has_pending_unit)
    {
        s->carry_len = 0;
        s->has_pending_unit = false;
        book_txt_scanner_append_cp(s, 0xfffdu);
    }
    if (!s->line_overflow && s->line_len > 0 && cb)
    {
        int rc = cb(user, s->line_start, s->line_utf8, s->line_len);
        s->line_len = 0;
        return rc;
    }
    s->line_len = 0;
    return 0;
}

#endif /* BOOK_TXT_CHAPTER_H */
