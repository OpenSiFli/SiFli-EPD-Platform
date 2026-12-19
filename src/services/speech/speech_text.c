/* SPDX-License-Identifier: Apache-2.0 */
#include "speech_text.h"
#include <stdint.h>
#include <string.h>

/* 0: incomplete; -1: malformed. Excludes overlong encodings and surrogates. */
static int decode(const char *text, size_t len, uint32_t *value)
{
    const unsigned char *s = (const unsigned char *)text;
    if (!len) return 0;
    unsigned n = s[0] < 0x80 ? 1 : s[0] >= 0xc2 && s[0] <= 0xdf ? 2 :
                 s[0] >= 0xe0 && s[0] <= 0xef ? 3 : s[0] >= 0xf0 && s[0] <= 0xf4 ? 4 : 0;
    if (!n || s[0] == 0) return -1;
    uint32_t c = s[0] & (n == 1 ? 0x7f : (0x7f >> n));
    for (unsigned i = 1; i < n && i < len; ++i) {
        if ((s[i] & 0xc0) != 0x80) return -1;
        if (i == 1 && ((s[0] == 0xe0 && s[i] < 0xa0) || (s[0] == 0xed && s[i] >= 0xa0) ||
            (s[0] == 0xf0 && s[i] < 0x90) || (s[0] == 0xf4 && s[i] >= 0x90))) return -1;
        c = (c << 6) | (s[i] & 0x3f);
    }
    if (len < n) return 0;
    if ((n == 2 && c < 0x80) || (n == 3 && c < 0x800) ||
        (n == 4 && c < 0x10000) || (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) return -1;
    *value = c;
    return (int)n;
}

bool speech_text_prefix(const char *text, size_t len, size_t capacity, size_t *accepted)
{
    if (!accepted || (!text && len)) return false;
    *accepted = 0;
    for (size_t i = 0; i < len;) {
        uint32_t c;
        int n = decode(text + i, len - i, &c);
        if (n < 0) return false;
        if (!n) break;
        i += (size_t)n;
        if (i <= capacity) *accepted = i;
    }
    return true;
}

static bool closer(uint32_t c)
{
    return c == '"' || c == '\'' || c == ')' || c == ']' || c == '}' ||
           c == 0x2019 || c == 0x201d || c == 0x3009 || c == 0x300b ||
           c == 0x300d || c == 0x300f || c == 0xff09 || c == 0x3011;
}

static bool punctuation(uint32_t c)
{ return c == '.' || c == '!' || c == '?' || c == 0x3002 || c == 0xff01 || c == 0xff1f; }

static bool abbreviation(const char *word, size_t len)
{
    static const char *const names[] = {"dr", "mr", "mrs", "ms", "prof", "sr", "jr", "st", "vs", "etc"};
    char lower[8];
    if (len < sizeof(lower)) {
        for (size_t i = 0; i < len; ++i) lower[i] = word[i] >= 'A' && word[i] <= 'Z' ? word[i] + 'a' - 'A' : word[i];
        lower[len] = 0;
        for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); ++i) if (!strcmp(lower, names[i])) return true;
    }
    /* Initials such as U.S.A. and e.g. */
    unsigned part = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = word[i];
        if (c == '.') { if (part != 1) return false; part = 0; }
        else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) { if (++part > 1) return false; }
        else return false;
    }
    return len && part == 1;
}

static bool url_token(const char *text, size_t begin, size_t end)
{
    if (end - begin >= 4 && !memcmp(text + begin, "www.", 4)) return true;
    for (size_t i = begin; i < end; ++i) {
        if (text[i] == '@') return true;
        if (i + 2 < end && text[i] == ':' && text[i+1] == '/' && text[i+2] == '/') return true;
    }
    return false;
}

static bool whitespace(uint32_t c)
{
    return (c >= 0x09 && c <= 0x0d) || c == 0x20 || c == 0x85 || c == 0xa0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 ||
           c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

static bool first_unit_break(const char *text, size_t bytes, size_t at, uint32_t c,
                             size_t chars, bool finished, bool url)
{
    if (c == 0xff1a || c == 0xff1b || (c == ';' && !url)) return chars >= 16u;
    if (c == 0xff0c) return chars >= 36u;
    if (c == ',' && !url && chars >= 36u) {
        /* Avoid splitting inside grouped numbers such as 1,000,000. */
        bool prev_digit = at > 0 && text[at - 1] >= '0' && text[at - 1] <= '9';
        bool next_digit = at + 1 < bytes && text[at + 1] >= '0' && text[at + 1] <= '9';
        if (prev_digit && (next_digit || (at + 1 == bytes && !finished))) return false;
        return true;
    }
    return false;
}

speech_text_result_t speech_text_unit_ex(const char *text, size_t bytes, bool finished,
                                         bool first_unit, size_t *consumed)
{
    if (!consumed || (!text && bytes)) return SPEECH_TEXT_INVALID;
    *consumed = 0;
    const size_t min_merge = first_unit ? 16u : 80u;
    const size_t soft_cap = first_unit ? 80u : 160u;
    const size_t hard_cap = 512u; /* EPD_SPEECH_UNIT_CHARACTERS */
    size_t at = 0, chars = 0, boundary = 0, word = 0;
    /* Paragraph separators can arrive after the preceding unit was submitted.
     * Consume them even before finish, without billing an empty utterance. */
    while (at < bytes) {
        uint32_t c;
        int n = decode(text + at, bytes - at, &c);
        if (n <= 0) return SPEECH_TEXT_INVALID;
        if (!whitespace(c)) break;
        at += (size_t)n;
    }
    if (at) { *consumed = at; return SPEECH_TEXT_SKIP; }
    bool pending = false, pending_cjk = false;
    while (at < bytes) {
        uint32_t c;
        int n = decode(text + at, bytes - at, &c);
        if (n <= 0) return SPEECH_TEXT_INVALID;
        /* Include closing punctuation in the same utterance. */
        if (pending && !closer(c) && !punctuation(c)) {
            boundary = at;
            if (chars >= min_merge) { *consumed = boundary; return SPEECH_TEXT_READY; }
            pending = false;
            pending_cjk = false;
        }
        ++chars;
        if (chars > hard_cap) {
            if (boundary) { *consumed = boundary; return SPEECH_TEXT_READY; }
            return SPEECH_TEXT_LONG;
        }
        bool url = url_token(text, word, at);
        bool cjk_stop = c == 0x3002 || c == 0xff01 || c == 0xff1f;
        bool stop = cjk_stop || c == '!' || c == '?';
        if (url && c < 128) stop = false;
        if (c == '.') {
            /* A dot inside a number, host, email or abbreviation is not a
             * sentence end. A trailing dot needs one lookahead or finish. */
            size_t look = at + (size_t)n;
            while (look < bytes) {
                uint32_t next;
                int width = decode(text + look, bytes - look, &next);
                if (width <= 0 || !closer(next)) break;
                look += (size_t)width;
            }
            bool next_space = look < bytes && (text[look] == ' ' || text[look] == '\n' || text[look] == '\r');
            bool last = look == bytes && finished;
            size_t word_len = at - word;
            stop = (next_space || last) && !url && !abbreviation(text + word, word_len);
        }
        bool confirm = c == '\n' ||
                       (first_unit && first_unit_break(text, bytes, at, c, chars, finished, url));
        at += (size_t)n;
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') word = at;
        if (confirm) {
            boundary = at;
            pending = false;
            pending_cjk = false;
            if (chars >= min_merge) { *consumed = boundary; return SPEECH_TEXT_READY; }
        } else if (stop) {
            pending = true;
            pending_cjk = cjk_stop;
        }
        if (pending && closer(c)) continue;
        if (chars >= soft_cap && boundary) { *consumed = boundary; return SPEECH_TEXT_READY; }
    }
    if (finished) { *consumed = bytes; return bytes ? SPEECH_TEXT_READY : SPEECH_TEXT_WAIT; }
    if (boundary) { *consumed = boundary; return SPEECH_TEXT_READY; }
    if (pending && pending_cjk) { *consumed = bytes; return SPEECH_TEXT_READY; }
    return SPEECH_TEXT_WAIT;
}

speech_text_result_t speech_text_unit(const char *text, size_t bytes, bool finished, size_t *consumed)
{
    return speech_text_unit_ex(text, bytes, finished, false, consumed);
}
