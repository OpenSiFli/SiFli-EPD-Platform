/* SPDX-License-Identifier: Apache-2.0 */
#include "../formats/book_internal.h"
#include "book_compute_internal.h"
#include "book_txt_chapter.h"

typedef struct txt_input {
    FILE *file;
    uint64_t offset;
    book_txt_encoding_t encoding;
    int pending;
} txt_input;

static int take(txt_input *in)
{
    int c = fgetc(in->file);
    if (c != EOF) ++in->offset;
    return c;
}
static void put_back(txt_input *in, int c)
{
    if (c != EOF && ungetc(c, in->file) != EOF) --in->offset;
}
static int unit(txt_input *in)
{
    int a, b;
    if (in->pending >= 0) { a = in->pending; in->pending = -1; return a; }
    a = take(in); if (a == EOF) return EOF;
    b = take(in); if (b == EOF) return 0xfffd;
    return in->encoding == BOOK_TXT_UTF16LE ? a | (b << 8) : (a << 8) | b;
}
static int codepoint(txt_input *in)
{
    int c, b, k, j;
    unsigned cp;
    if (in->encoding >= BOOK_TXT_UTF16LE)
    {
        c = unit(in);
        if (c >= 0xd800 && c <= 0xdbff)
        {
            b = unit(in);
            if (b >= 0xdc00 && b <= 0xdfff) return 0x10000 + ((c - 0xd800) << 10) + b - 0xdc00;
            in->pending = b;
            return 0xfffd;
        }
        return c >= 0xdc00 && c <= 0xdfff ? 0xfffd : c;
    }
    c = take(in);
    if (c == EOF || c < 0x80) return c;
    if (in->encoding == BOOK_TXT_GBK)
    {
        if (c == 0x80) return 0x20ac;
        if (c < 0x81 || c > 0xfe) return 0xfffd;
        b = take(in);
        if (b < 0x40 || b > 0xfe || b == 0x7f) { put_back(in, b); return 0xfffd; }
        return (int)book_txt_gbk_unicode((unsigned char)c, (unsigned char)b);
    }
    k = book_txt_utf8_len((unsigned)c);
    if (!k) return 0xfffd;
    cp = (unsigned)c & (0x7fu >> k);
    for (j = 1; j < k; ++j)
    {
        b = take(in);
        if (b == EOF || (b & 0xc0) != 0x80) { put_back(in, b); return 0xfffd; }
        cp = (cp << 6) | (unsigned)(b & 63);
    }
    return cp < (k == 2 ? 0x80u : k == 3 ? 0x800u : 0x10000u) ||
        cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu) ? 0xfffd : (int)cp;
}
static int txt_location(const book_compute_observer_t *o, const book_compute_selection_t *q,
                        uint32_t actual, unsigned flags)
{
    char id[48];
    if (!q || !o || !o->location) return BOOK_OK;
    snprintf(id, sizeof(id), "txt-byte-%u", (unsigned)actual);
    return o->location(o->user, BOOK_COMPUTE_NO_SPINE, actual, q->anchor_byte,
                       BOOK_SOURCE_FILE_BYTE | flags, id);
}
static int slice_start(txt_input *in, const book_compute_selection_t *q, uint64_t skip,
                       uint64_t target, uint64_t *start, unsigned *flags)
{
    uint64_t low = target > BOOK_COMPUTE_TXT_BACKSCAN ? target - BOOK_COMPUTE_TXT_BACKSCAN : skip;
    uint64_t wanted = target;
    size_t n, available, i;
    unsigned char *scan;
    int found = 0;
    if (low < skip) low = skip;
    if (q->flags & BOOK_COMPUTE_CONTEXT)
    {
        uint32_t context = q->context_bytes ? q->context_bytes : BOOK_COMPUTE_DEFAULT_CONTEXT;
        wanted = target > context ? target - context : skip;
        if (wanted < low) wanted = low;
    }
    if (in->encoding >= BOOK_TXT_UTF16LE && ((low - skip) & 1)) ++low;
    n = (size_t)(target - low);
    scan = bf_alloc(n + 4);
    if (!scan) return BOOK_NO_MEMORY;
    if (fseek(in->file, (long)low, SEEK_SET))
    { bf_free(scan); return BOOK_IO_ERROR; }
    available = fread(scan, 1, n + 4, in->file);
    if (available < n || ferror(in->file)) { bf_free(scan); return BOOK_IO_ERROR; }
    *start = low;
    for (i = 0; i < n;)
    {
        size_t step = in->encoding >= BOOK_TXT_UTF16LE ? 2 : 1;
        unsigned c;
        if (step > n - i) break;
        c = step == 1 ? scan[i] : in->encoding == BOOK_TXT_UTF16LE ?
            scan[i] | ((unsigned)scan[i + 1] << 8) : ((unsigned)scan[i] << 8) | scan[i + 1];
        i += step;
        if (c == '\r' && i + step <= available)
        {
            unsigned next = step == 1 ? scan[i] : in->encoding == BOOK_TXT_UTF16LE ?
                scan[i] | ((unsigned)scan[i + 1] << 8) : ((unsigned)scan[i] << 8) | scan[i + 1];
            if (next == '\n') i += step;
        }
        if ((c == '\n' || c == '\r') && low + i <= wanted)
        { *start = low + i; found = 1; }
    }
    if (!found && low != skip)
    {
        *flags |= BOOK_SOURCE_FRAGMENT;
        if (in->encoding == BOOK_TXT_UTF8)
            while (*start - low < n && (scan[*start - low] & 0xc0) == 0x80) ++*start;
        else if (in->encoding >= BOOK_TXT_UTF16LE && n >= 2)
        {
            unsigned c = in->encoding == BOOK_TXT_UTF16LE ?
                scan[0] | ((unsigned)scan[1] << 8) : ((unsigned)scan[0] << 8) | scan[1];
            if (c >= 0xdc00 && c <= 0xdfff) *start += 2;
        }
        else if (in->encoding == BOOK_TXT_GBK)
        {
            /* A GBK trail can look like a lead or printable ASCII. Synchronize
             * only at an unambiguous one-byte character inside the window. */
            for (i = 0; i < n && low + i < wanted; ++i)
                if (scan[i] < 0x40 || scan[i] == 0x7f) { *start = low + i + 1; found = 1; }
            if (!found) { bf_free(scan); return BOOK_UNSUPPORTED; }
        }
    }
    bf_free(scan);
    return BOOK_OK;
}
static uint64_t input_position(const txt_input *in)
{ return in->offset - (in->pending >= 0 ? 2u : 0u); }
static int find_target(txt_input *in, const book_sink_t *sink, const book_compute_selection_t *q,
                       uint64_t bom, uint64_t size, uint64_t *target, unsigned *flags)
{
    book_compute_selection_t scan = *q;
    uint64_t start;
    uint32_t remaining = q->skip_utf8;
    int rc;
    scan.flags = 0;
    if ((rc = slice_start(in, &scan, bom, *target, &start, flags)) < 0) return rc;
    if (fseek(in->file, (long)start, SEEK_SET)) return BOOK_IO_ERROR;
    in->offset = start; in->pending = -1;
    for (;;)
    {
        uint64_t at = input_position(in);
        char encoded[4]; size_t bytes; int c;
        if ((rc = bf_cancel(sink)) < 0) return rc;
        c = codepoint(in);
        if (c == EOF)
        {
            if (ferror(in->file)) return BOOK_IO_ERROR;
            *target = size;
            if (remaining) *flags |= BOOK_SOURCE_CLAMPED;
            return BOOK_OK;
        }
        if (input_position(in) <= *target) continue;
        bytes = c == '\r' || c == '\n' ? 0 : book_txt_encode_utf8((unsigned)c, encoded);
        if (!remaining || (bytes && remaining < bytes)) { *target = at; return BOOK_OK; }
        remaining -= (uint32_t)bytes;
    }
}
static int txt_emit(const book_sink_t *sink, const book_compute_observer_t *observer,
                    const book_compute_selection_t *q, uint32_t start,
                    const char *out, size_t used, unsigned style)
{
    int rc;
    if (!used) return BOOK_OK;
    if ((rc = txt_location(observer, q, start, 0)) < 0) return rc;
    return bf_text(sink, out, used, style);
}

typedef struct {
    const book_sink_t *sink;
    const book_compute_observer_t *observer;
    const book_compute_selection_t *q;
    unsigned location_flags;
    char *out;
    size_t used;
    uint32_t text_start;
    uint64_t line_at;
    int line_buffering;
    int line_target_hit;
    size_t line_target_split;
    uint64_t line_target_at;
    int target_sent;
    int prev_was_heading;
} txt_emit_state_t;

static int flush_non_heading(txt_emit_state_t *st)
{
    int rc = BOOK_OK;
    if (st->line_target_hit && !st->target_sent)
    {
        if (st->line_target_split > 0)
            rc = txt_emit(st->sink, st->observer, st->q, st->text_start,
                          st->out, st->line_target_split, 0);
        if (rc == BOOK_OK)
        {
            st->target_sent = 1;
            rc = txt_location(st->observer, st->q, (uint32_t)st->line_target_at,
                              BOOK_SOURCE_TARGET | st->location_flags);
        }
        if (rc == BOOK_OK && st->used > st->line_target_split)
            rc = txt_emit(st->sink, st->observer, st->q, (uint32_t)st->line_target_at,
                          st->out + st->line_target_split,
                          st->used - st->line_target_split, 0);
    }
    else if (st->used > 0)
    {
        rc = txt_emit(st->sink, st->observer, st->q, st->text_start, st->out, st->used, 0);
    }
    if (st->used > 0)
    {
        /* Only clear prev_was_heading on non-whitespace body lines so blank
         * lines between Volume and Chapter keep them together on one page. */
        for (size_t i = 0; i < st->used; ++i)
        {
            if ((unsigned char)st->out[i] > ' ') { st->prev_was_heading = 0; break; }
        }
    }
    st->used = 0;
    st->line_buffering = 0;
    st->line_target_hit = 0;
    return rc;
}

static int flush_line_end(txt_emit_state_t *st, int allow_heading)
{
    book_txt_chapter_t chap;
    if (allow_heading && st->line_buffering && st->used > 0 &&
        book_txt_chapter_match(st->out, st->used, &chap))
    {
        char id[48];
        int rc = BOOK_OK;
        unsigned style = BOOK_STYLE_HEADING | BOOK_STYLE_BOLD |
            (st->prev_was_heading ? 0u : BOOK_STYLE_PAGE_START);
        if (st->line_target_hit && !st->target_sent)
        {
            st->target_sent = 1;
            rc = txt_location(st->observer, st->q, (uint32_t)st->line_at,
                              BOOK_SOURCE_TARGET | st->location_flags);
        }
        else
        {
            rc = txt_location(st->observer, st->q, (uint32_t)st->line_at, 0);
        }
        snprintf(id, sizeof(id), "txt-byte-%llu", (unsigned long long)st->line_at);
        if (rc == BOOK_OK) rc = bf_anchor(st->sink, id, NULL, 0);
        if (rc == BOOK_OK) rc = bf_anchor(st->sink, id, chap.title, chap.is_volume ? 0u : 1u);
        if (rc == BOOK_OK)
            rc = bf_text(st->sink, chap.title, strlen(chap.title), style);
        st->used = 0;
        st->line_buffering = 0;
        st->line_target_hit = 0;
        st->prev_was_heading = 1;
        return rc;
    }
    return flush_non_heading(st);
}

static int txt_convert(const char *path, const book_sink_t *sink,
                       const book_compute_selection_t *q, const book_compute_observer_t *observer)
{
    txt_input in = {0};
    unsigned char *sample;
    char *out;
    size_t n, bom_skip = 0;
    int rc = BOOK_OK, c, last_cr = 0, line_start = 1, hit_eof = 0;
    uint64_t target = 0, end = UINT64_MAX, output_start = 0;
    txt_emit_state_t st = {0};
    in.pending = -1;
    in.file = fopen(path, "rb");
    if (!in.file) return BOOK_IO_ERROR;
    sample = bf_alloc(4096);
    out = bf_alloc(BF_TEXT + 4);
    if (!sample || !out) { rc = BOOK_NO_MEMORY; goto done; }
    n = fread(sample, 1, 4096, in.file);
    if (ferror(in.file)) { rc = BOOK_IO_ERROR; goto done; }
    in.encoding = book_txt_detect_encoding(sample, n, &bom_skip);
    output_start = (uint64_t)bom_skip;
    st.sink = sink;
    st.observer = observer;
    st.q = q;
    st.out = out;
    if (q)
    {
        struct stat sb;
        if (stat(path, &sb) || sb.st_size < 0 || (uint64_t)sb.st_size > LONG_MAX) { rc = BOOK_IO_ERROR; goto done; }
        target = q->anchor_byte;
        if (target > (uint64_t)sb.st_size) { target = (uint64_t)sb.st_size; st.location_flags |= BOOK_SOURCE_CLAMPED; }
        if (target < (uint64_t)bom_skip) { target = (uint64_t)bom_skip; st.location_flags |= BOOK_SOURCE_CLAMPED; }
        if ((rc = find_target(&in, sink, q, (uint64_t)bom_skip, (uint64_t)sb.st_size, &target, &st.location_flags)) < 0) goto done;
        if (!(q->flags & BOOK_COMPUTE_FULL_SOURCE))
            end = target + (q->slice_bytes ? q->slice_bytes : BOOK_COMPUTE_DEFAULT_SLICE);
        if (end > (uint64_t)sb.st_size) end = (uint64_t)sb.st_size;
        if ((rc = slice_start(&in, q, (uint64_t)bom_skip, target, &output_start, &st.location_flags)) < 0) goto done;
        if ((rc = txt_location(observer, q, (uint32_t)output_start, BOOK_SOURCE_BEGIN | st.location_flags)) < 0) goto done;
    }
    if (fseek(in.file, (long)output_start, SEEK_SET)) { rc = BOOK_IO_ERROR; goto done; }
    in.offset = output_start; in.pending = -1;
    while ((rc = bf_cancel(sink)) == BOOK_OK)
    {
        uint64_t at = input_position(&in);
        if (at >= end) break;
        c = codepoint(&in);
        if (c == EOF) { hit_eof = 1; break; }
        if (input_position(&in) > end) { in.offset = at; in.pending = -1; break; }
        if (c == '\n' && last_cr)
        {
            if (q && !st.target_sent && input_position(&in) > target)
            {
                st.target_sent = 1;
                if ((rc = txt_location(observer, q, (uint32_t)at, BOOK_SOURCE_TARGET | st.location_flags)) < 0) break;
            }
            last_cr = 0;
            continue;
        }
        if (q && !st.target_sent && input_position(&in) > target)
        {
            if (st.line_buffering)
            {
                if (!st.line_target_hit)
                {
                    st.line_target_hit = 1;
                    st.line_target_split = st.used;
                    st.line_target_at = at;
                }
            }
            else if (line_start && c != '\r' && c != '\n')
            {
                st.line_at = at;
                st.text_start = (uint32_t)at;
                st.line_buffering = 1;
                st.line_target_hit = 1;
                st.line_target_split = 0;
                st.line_target_at = at;
                line_start = 0;
            }
            else
            {
                if ((rc = txt_emit(sink, observer, q, st.text_start, out, st.used, 0)) < 0) break;
                st.used = 0; st.target_sent = 1;
                if ((rc = txt_location(observer, q, (uint32_t)at, BOOK_SOURCE_TARGET | st.location_flags)) < 0) break;
            }
        }
        if (line_start)
        {
            st.line_at = at;
            st.text_start = (uint32_t)at;
            st.line_buffering = (c != '\r' && c != '\n');
            st.line_target_hit = 0;
            line_start = 0;
        }
        last_cr = c == '\r';
        if (c == '\r' || c == '\n')
        {
            if ((rc = flush_line_end(&st, 1)) < 0 || (rc = bf_para(sink)) < 0) break;
            line_start = 1;
        }
        else
        {
            char encoded[4];
            size_t bytes = book_txt_encode_utf8((unsigned)c, encoded);
            size_t limit = q ? BOOK_COMPUTE_SOURCE_TEXT_MAX : BF_TEXT;
            if (st.line_buffering && st.used + bytes > BOOK_TXT_LINE_CAPTURE)
            {
                /* Line exceeds max chapter length: flush prefix as normal text and stream. */
                if ((rc = flush_non_heading(&st)) < 0) break;
            }
            if (st.used + bytes > limit)
            {
                if ((rc = txt_emit(sink, observer, q, st.text_start, out, st.used, 0)) < 0) break;
                st.used = 0;
            }
            if (!st.used) st.text_start = (uint32_t)at;
            memcpy(out + st.used, encoded, bytes);
            st.used += bytes;
        }
    }
    if (rc == BOOK_OK && ferror(in.file)) rc = BOOK_IO_ERROR;
    if (rc == BOOK_OK)
    {
        int had_line = !line_start;
        rc = flush_line_end(&st, hit_eof);
        if (rc == BOOK_OK && had_line) rc = bf_para(sink);
    }
    if (rc == BOOK_OK && q && !st.target_sent)
        rc = txt_location(observer, q, (uint32_t)input_position(&in), BOOK_SOURCE_TARGET | st.location_flags);
    if (rc == BOOK_OK) rc = txt_location(observer, q, (uint32_t)input_position(&in), BOOK_SOURCE_END);
done:
    bf_free(sample); bf_free(out); fclose(in.file);
    return rc;
}
int book_compute_txt(const char *path, const book_sink_t *sink)
{ return txt_convert(path, sink, NULL, NULL); }
int book_compute_txt_slice(const char *path, const book_sink_t *sink,
    const book_compute_selection_t *selection, const book_compute_observer_t *observer)
{ return txt_convert(path, sink, selection, observer); }
