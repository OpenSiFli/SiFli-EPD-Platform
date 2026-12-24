/* SPDX-License-Identifier: Apache-2.0 */
#include "activity_fixture.h"
#include "epd_reader_render.h"
#include "hcpu_host.h"
#include <direct.h>
#include <assert.h>
typedef int32_t rt_int32_t;
static bool storage_try_lock(void) { storage_lock(); return true; }
#undef assert
#define assert(e) do { if (!(e)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #e); exit(1); } } while (0)

static char host_root[512];
static unsigned txt_source_opens;
static char last_toc_cache_path[512];

static const char *map_virtual_path(const char *path, char *buf, size_t cap)
{
    if (!strncmp(path, STORAGE_FLASH_ROOT "/", sizeof(STORAGE_FLASH_ROOT)))
    {
        snprintf(buf, cap, "%s/%s", host_root, path + sizeof(STORAGE_FLASH_ROOT));
        return buf;
    }
    return path;
}

static int txt_test_open(const char *path, int flags, ...)
{
    char mapped[600];
    const char *real = map_virtual_path(path, mapped, sizeof(mapped));
    if (strstr(path, ".txt")) ++txt_source_opens;
    return host_open(real, flags);
}
static int txt_test_stat(const char *path, struct stat *st)
{
    char mapped[600];
    return stat(map_virtual_path(path, mapped, sizeof(mapped)), st);
}
static bool txt_test_mkdirs(const char *path)
{
    char mapped[600];
    const char *real = map_virtual_path(path, mapped, sizeof(mapped));
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s", real);
    for (char *p = tmp + 1; *p; ++p)
    {
        if (*p == '/' || *p == '\\')
        {
            char saved = *p; *p = 0;
            _mkdir(tmp);
            *p = saved;
        }
    }
    _mkdir(tmp);
    return true;
}
static bool txt_test_replace_session(const char *path, const void *data, size_t n, uint32_t session)
{
    (void)session;
    char mapped[600];
    const char *real = map_virtual_path(path, mapped, sizeof(mapped));
    if (strstr(real, ".toc")) snprintf(last_toc_cache_path, sizeof(last_toc_cache_path), "%s", real);
    return storage_file_replace(real, data, n);
}
static bool txt_test_app_path(char *out, size_t cap, const char *app, int kind, const char *rel)
{
    (void)kind;
    int n = snprintf(out, cap, "%s/_cache/%s/%s", host_root, app, rel);
    return n > 0 && (size_t)n < cap;
}

#define storage_app_path txt_test_app_path
#define STORAGE_APP_CACHE 1
#undef open
#define open txt_test_open
#define stat(p, s) txt_test_stat(p, s)
#define storage_mkdirs txt_test_mkdirs
#define storage_file_replace_session txt_test_replace_session

#include "../../modules/books/document/document.c"

static unsigned pipe_opens, pipe_closes, observers, observe_begins, observe_ends;
static document_save_t *borrowed_save;
static epd_service_t service;
static int cache_token;
static char spool_path[600], idx_path[600];
static bool spool_committed, spool_hit_enabled;
static uint32_t spool_committed_end;
static uint8_t *wire_data;
static size_t wire_bytes;
static document_t *current_document;
bool epd_reader_suspended(void) { return false; }
size_t document_cache_memory_bytes(void) { return 0; }
size_t document_cache_memory_reclaim(size_t n) { (void)n; return 0; }

struct epd_compute_pipe_host {
    epd_compute_pipe_message_t message;
    size_t at;
    bool cancelled;
    uint8_t data[EPD_COMPUTE_PIPE_BYTES];
};

static size_t build_txt_wire(uint32_t begin_byte, uint32_t target_byte, uint32_t end_byte,
                             const char *text, uint8_t *out, size_t cap)
{
    size_t at = 0;
    /* 1. SOURCE_BEGIN */
    {
        book_document_event_t e = {0};
        e.type = BOOK_DOCUMENT_SOURCE_ANCHOR;
        e.a = UINT32_MAX; e.b = begin_byte;
        e.d = BOOK_DOCUMENT_SOURCE_FILE_BYTE | BOOK_DOCUMENT_SOURCE_BEGIN;
        e.bytes = (uint32_t)sizeof(e);
        assert(at + e.bytes <= cap);
        memcpy(out + at, &e, sizeof(e)); at += e.bytes;
    }
    /* 2. SOURCE_TARGET */
    {
        book_document_event_t e = {0};
        e.type = BOOK_DOCUMENT_SOURCE_ANCHOR;
        e.a = UINT32_MAX; e.b = target_byte;
        e.d = BOOK_DOCUMENT_SOURCE_FILE_BYTE | BOOK_DOCUMENT_SOURCE_TARGET;
        e.bytes = (uint32_t)sizeof(e);
        assert(at + e.bytes <= cap);
        memcpy(out + at, &e, sizeof(e)); at += e.bytes;
    }
    /* 3. TEXT at target_byte */
    {
        size_t tlen = strlen(text);
        epd_paragraph_style_t ps = {0};
        book_document_event_t e = {0};
        e.type = BOOK_DOCUMENT_TEXT;
        e.length1 = (uint32_t)tlen;
        e.length2 = (uint32_t)sizeof(ps);
        e.bytes = (uint32_t)((sizeof(e) + tlen + sizeof(ps) + 3u) & ~3u);
        assert(at + e.bytes <= cap);
        memset(out + at, 0, e.bytes);
        memcpy(out + at, &e, sizeof(e));
        memcpy(out + at + sizeof(e), text, tlen);
        memcpy(out + at + sizeof(e) + tlen, &ps, sizeof(ps));
        at += e.bytes;
    }
    /* 4. SOURCE_END */
    {
        book_document_event_t e = {0};
        e.type = BOOK_DOCUMENT_SOURCE_ANCHOR;
        e.a = UINT32_MAX; e.b = end_byte;
        e.d = BOOK_DOCUMENT_SOURCE_FILE_BYTE | BOOK_DOCUMENT_SOURCE_END;
        e.bytes = (uint32_t)sizeof(e);
        assert(at + e.bytes <= cap);
        memcpy(out + at, &e, sizeof(e)); at += e.bytes;
    }
    return at;
}

int epd_compute_pipe_open(const char *name, uint32_t version, epd_compute_purpose_t purpose,
    const epd_compute_pipe_message_t *initial, const void *data, size_t length, epd_compute_pipe_host_t *out)
{
    (void)name; (void)version; (void)purpose; (void)data; (void)length;
    *out = (epd_compute_pipe_host_t)calloc(1, sizeof(**out)); assert(*out);
    (*out)->message = *initial;
    ++pipe_opens;
    return EPD_COMPUTE_OK;
}
int epd_compute_pipe_step(epd_compute_pipe_host_t p, epd_compute_pipe_service_t callback, void *user)
{
    if (p->cancelled) return EPD_COMPUTE_CANCELLED;
    if (p->at < wire_bytes)
    {
        size_t chunk = wire_bytes - p->at;
        memcpy(p->data, wire_data + p->at, chunk);
        p->at = wire_bytes;
        p->message.operation = EPD_PIPE_OUTPUT;
        p->message.length = (uint32_t)chunk;
        int rc = callback(user, &p->message, p->data);
        if (rc < 0) return EPD_COMPUTE_COMPONENT_ERROR;
        return EPD_COMPUTE_MORE;
    }
    p->message.operation = EPD_PIPE_DONE;
    p->message.status = BOOK_OK;
    p->message.values[0] = BOOK_DOCUMENT_WIRE_VERSION;
    p->message.values[7] = p->message.values[5] + 64u;
    p->message.length = 0;
    return EPD_COMPUTE_OK;
}
const epd_compute_pipe_message_t *epd_compute_pipe_result(epd_compute_pipe_host_t p) { return &p->message; }
const uint8_t *epd_compute_pipe_payload(epd_compute_pipe_host_t p) { return p->data; }
void epd_compute_pipe_cancel(epd_compute_pipe_host_t p) { p->cancelled = true; }
int epd_compute_pipe_purpose(epd_compute_pipe_host_t p, epd_compute_purpose_t purpose) { (void)p; (void)purpose; return EPD_COMPUTE_OK; }
void epd_compute_pipe_close(epd_compute_pipe_host_t p) { ++pipe_closes; free(p); }

book_format_t book_format_detect(const char *p, bool dir) { (void)p; (void)dir; return BOOK_FORMAT_TXT; }
const char *book_format_name(book_format_t f) { (void)f; return "TXT"; }
bool document_cache_directory(const bookshelf_item_t *f, const char *app, char *out, size_t n)
{ (void)f; (void)app; snprintf(out, n, "%s", host_root); return true; }
document_cache_t *document_cache_create(const bookshelf_item_t *f) { (void)f; return (document_cache_t *)&cache_token; }
document_cache_t *document_cache_create_source(const bookshelf_item_t *f, const char *a, const char *d, const char *i)
{ (void)f; (void)a; (void)d; (void)i; return (document_cache_t *)&cache_token; }
bool document_cache_temporary_number(const char *d, const char *e, uint32_t *n, bool (*s)(void *), void *u)
{ (void)d; (void)e; (void)n; (void)s; (void)u; return false; }
const char *document_cache_bucket(const document_cache_t *c) { (void)c; return host_root; }
const char *document_cache_binary(const document_cache_t *c) { (void)c; return spool_path; }
const char *document_cache_index(const document_cache_t *c) { (void)c; return idx_path; }
uint32_t document_cache_identity(const document_cache_t *c) { (void)c; return spool_committed ? 1234 : 0; }
bool document_cache_lookup(document_cache_t *c, char *title, size_t n, uint32_t *end)
{
    (void)c; (void)title; (void)n;
    if (spool_hit_enabled && spool_committed && spool_committed_end)
    {
        if (end) *end = spool_committed_end;
        return true;
    }
    return false;
}
bool document_cache_prepare(document_cache_t *c) { (void)c; _unlink(spool_path); return true; }
bool document_cache_invalidate(document_cache_t *c) { (void)c; spool_committed = false; spool_committed_end = 0; return true; }
bool document_cache_observe_begin(document_cache_t *c) { (void)c; return true; }
void document_cache_observe_end(document_cache_t *c) { (void)c; }
void document_cache_observe_resource(document_cache_t *c, const char *p, int e) { (void)c; (void)p; (void)e; }
bool document_cache_commit(document_cache_t *c, const char *t, uint32_t e)
{ (void)c; (void)t; spool_committed = true; spool_committed_end = e; return true; }
bool document_cache_touch(document_cache_t *c) { (void)c; return true; }
bool document_cache_has_space(const document_cache_t *c, size_t n) { (void)c; (void)n; return true; }
bool document_cache_reclaim(document_cache_t *c) { (void)c; return false; }
void document_cache_destroy(document_cache_t *c) { (void)c; }
void document_cache_release_memory(void) {}
bool document_cache_cleanup_pending(void) { return false; }
void document_cache_cancel(document_cache_t *c) { (void)c; }
bool document_cache_file_signature(const char *p, uint32_t *s) { (void)p; (void)s; return false; }

#include "hcpu_compute_stubs.h"
#include "cache_bridge.h"

static void pump(void)
{
    for (unsigned i = 0; i < 4000; ++i)
    {
        bool work = document_worker_step(&service);
        document_service_process();
        if (!work) return;
    }
    assert(false);
}

static bookshelf_item_t make_item(const char *rel_name, uint32_t mtime)
{
    bookshelf_item_t item;
    memset(&item, 0, sizeof(item));
    snprintf(item.path, sizeof(item.path), STORAGE_FLASH_ROOT "/%s", rel_name);
    snprintf(item.name, sizeof(item.name), "%s", rel_name);
    item.format = BOOK_FORMAT_TXT;
    char mapped[600];
    struct stat st;
    assert(stat(map_virtual_path(item.path, mapped, sizeof(mapped)), &st) == 0);
    item.size = (uint32_t)st.st_size;
    item.modified = mtime;
    return item;
}

static void verify_hcpu_txt_book(const char *rel_name, bool expect_volume, unsigned expect_count)
{
    bookshelf_item_t file = make_item(rel_name, 1700000100u);
    uint8_t wire_buf[2048];
    wire_bytes = build_txt_wire(0, 0, file.size, "hello", wire_buf, sizeof(wire_buf));
    wire_data = wire_buf;
    last_toc_cache_path[0] = 0;

    char err[96] = {0};
    txt_source_opens = 0;
    document_t *d = document_open(&file, err, sizeof(err));
    assert(d != NULL);
    /* Mirror real TOC drawer behavior: prefetch disabled while nav_requested=1! */
    document_prefetch_enable(d, false);
    assert(document_navigation_request(d) == 0);
    pump();

    assert(document_navigation_ready(d));
    assert(document_navigation_request(d) == 1);
    assert(document_toc_count(d) == expect_count);
    assert(txt_source_opens >= 1);
    /* Re-enabling prefetch after closing TOC drawer flushes queued TOC cache to disk. */
    document_prefetch_enable(d, true);
    pump();

    uint32_t offsets[16] = {0};
    for (unsigned i = 0; i < expect_count; ++i)
    {
        char title[128] = {0}, target[64] = {0};
        unsigned level = 99;
        assert(document_toc_entry(d, i, title, sizeof(title), target, sizeof(target), &level));
        assert(!strncmp(target, "txt-byte-", 9));
        offsets[i] = (uint32_t)strtoul(target + 9, NULL, 10);
        if (expect_count == 6)
        {
            if (i == 0) assert(!strcmp(title, "楔子") && level == 0);
            else if (i == 1) assert(!strcmp(title, "第一卷 潜龙在渊") && level == 0);
            else if (i == 2) assert(!strcmp(title, "第一回 张天师祈禳瘟疫 洪太尉误走妖魔") && level == (expect_volume ? 1u : 0u));
            else if (i == 3) assert(!strcmp(title, "第二章：风起云涌") && level == (expect_volume ? 1u : 0u));
            else if (i == 4) assert(!strcmp(title, "Chapter IV - The Return") && level == (expect_volume ? 1u : 0u));
            else if (i == 5) assert(!strcmp(title, "尾声") && level == (expect_volume ? 1u : 0u));
        }
    }

    /* Cross-slice header title & chapter jump & prev/next chapter verification */
    if (expect_count == 6)
    {
        /* Jump via document_toc_open to chapter 3 ("第二章：风起云涌") */
        wire_bytes = build_txt_wire(offsets[3] > 64u ? offsets[3] - 64u : 0u,
                                    offsets[3], file.size, "chapter3-body", wire_buf, sizeof(wire_buf));
        document_t *c3 = document_toc_open(d, 3, err, sizeof(err));
        assert(c3 != NULL && c3 != d);
        assert(c3->toc_context == d->toc_context); /* Shared TOC context! */
        assert(c3->full_source == false);          /* No duplicate full-source cache bloat! */
        assert(c3->requested.offset == offsets[3]);
        pump();

        uint32_t rec = 0, byte = 0;
        assert(document_target_cursor(c3, &rec, &byte) == 1);
        char cur_title[128] = {0};
        unsigned cur_idx = 99;
        assert(document_current_title(c3, rec, cur_title, sizeof(cur_title), &cur_idx));
        assert(cur_idx == 3 && !strcmp(cur_title, "第二章：风起云涌"));

        /* Next / Prev chapter via document_toc_adjacent */
        unsigned next_idx = 0, prev_idx = 0;
        assert(document_toc_adjacent(c3, rec, 1, &next_idx) == 1 && next_idx == 4);
        assert(document_toc_adjacent(c3, rec, -1, &prev_idx) == 1 && prev_idx == 2);

        /* Direct byte seek via document_byte_open to middle of chapter 4 */
        uint32_t mid_c4 = offsets[4] + 10u;
        wire_bytes = build_txt_wire(offsets[4], mid_c4, file.size, "mid-c4", wire_buf, sizeof(wire_buf));
        document_t *c4 = document_byte_open(c3, mid_c4, err, sizeof(err));
        assert(c4 != NULL && c4->requested.offset == mid_c4);
        pump();
        assert(document_target_cursor(c4, &rec, &byte) == 1);
        assert(document_current_title(c4, rec, cur_title, sizeof(cur_title), &cur_idx));
        assert(cur_idx == 4 && !strcmp(cur_title, "Chapter IV - The Return"));

        /* Boundary clamping on last chapter (index 5) */
        wire_bytes = build_txt_wire(offsets[5], offsets[5], file.size, "end-ch", wire_buf, sizeof(wire_buf));
        document_t *c5 = document_toc_open(c4, 5, err, sizeof(err));
        assert(c5 != NULL);
        pump();
        assert(document_target_cursor(c5, &rec, &byte) == 1);
        assert(document_toc_adjacent(c5, rec, 1, &next_idx) == -1);
        assert(document_toc_adjacent(c5, rec, -1, &prev_idx) == 1 && prev_idx == 4);

        document_close(c5);
        document_close(c4);
        document_close(c3);
    }

    document_close(d);
    pump();

    /* Warm reopen: MUST hit disk TOC cache with ZERO opens of the .txt source file! */
    assert(last_toc_cache_path[0] != 0);
    wire_bytes = build_txt_wire(0, 0, file.size, "hello", wire_buf, sizeof(wire_buf));
    txt_source_opens = 0;
    document_t *warm = document_open(&file, err, sizeof(err));
    assert(warm != NULL);
    assert(document_navigation_request(warm) == 0);
    pump();
    assert(document_navigation_ready(warm));
    assert(document_toc_count(warm) == expect_count);
    assert(txt_source_opens == 0); /* Instant cache hit: never even opened .txt! */
    document_close(warm);
    pump();

    /* Tamper 1 byte in disk TOC cache -> checksum rejects and cleanly rescans .txt */
    {
        FILE *cf = fopen(last_toc_cache_path, "r+b");
        assert(cf);
        assert(fseek(cf, -1, SEEK_END) == 0);
        int b = fgetc(cf);
        assert(b != EOF);
        assert(fseek(cf, -1, SEEK_END) == 0);
        fputc(b ^ 0x5a, cf);
        fclose(cf);
    }
    txt_source_opens = 0;
    document_t *tampered = document_open(&file, err, sizeof(err));
    assert(tampered != NULL);
    assert(document_navigation_request(tampered) == 0);
    pump();
    assert(document_navigation_ready(tampered));
    assert(document_toc_count(tampered) == expect_count);
    assert(txt_source_opens >= 1); /* Corrupted cache rejected & healed! */
    document_close(tampered);
    pump();

    /* Change file mtime -> cache invalidates cleanly and rescans .txt */
    file.modified += 10u;
    txt_source_opens = 0;
    document_t *stale = document_open(&file, err, sizeof(err));
    assert(stale != NULL);
    assert(document_navigation_request(stale) == 0);
    pump();
    assert(document_navigation_ready(stale));
    assert(document_toc_count(stale) == expect_count);
    assert(txt_source_opens >= 1);
    document_close(stale);
    pump();

    printf("PASS HCPU document.c TXT TOC + disk cache: %s (count=%u)\n", rel_name, expect_count);
}

static size_t append_wire_source(uint8_t *out, size_t cap, size_t at, uint32_t offset, uint32_t flags)
{
    book_document_event_t e = {0};
    e.type = BOOK_DOCUMENT_SOURCE_ANCHOR;
    e.a = UINT32_MAX; e.b = offset;
    e.d = BOOK_DOCUMENT_SOURCE_FILE_BYTE | flags;
    e.bytes = (uint32_t)sizeof(e);
    assert(at + e.bytes <= cap);
    memcpy(out + at, &e, sizeof(e));
    return at + e.bytes;
}

static size_t append_wire_anchor(uint8_t *out, size_t cap, size_t at, const char *id, const char *title, uint32_t level)
{
    size_t l1 = strlen(id), l2 = title ? strlen(title) : 0;
    book_document_event_t e = {0};
    e.type = BOOK_DOCUMENT_ANCHOR;
    e.a = level;
    e.b = title ? 1u : 0u;
    e.length1 = (uint32_t)l1;
    e.length2 = (uint32_t)l2;
    e.bytes = (uint32_t)((sizeof(e) + l1 + l2 + 3u) & ~3u);
    assert(at + e.bytes <= cap);
    memset(out + at, 0, e.bytes);
    memcpy(out + at, &e, sizeof(e));
    memcpy(out + at + sizeof(e), id, l1);
    if (l2) memcpy(out + at + sizeof(e) + l1, title, l2);
    return at + e.bytes;
}

static size_t append_wire_text(uint8_t *out, size_t cap, size_t at, const char *text)
{
    size_t tlen = strlen(text);
    epd_paragraph_style_t ps = {0};
    book_document_event_t e = {0};
    e.type = BOOK_DOCUMENT_TEXT;
    e.length1 = (uint32_t)tlen;
    e.length2 = (uint32_t)sizeof(ps);
    e.bytes = (uint32_t)((sizeof(e) + tlen + sizeof(ps) + 3u) & ~3u);
    assert(at + e.bytes <= cap);
    memset(out + at, 0, e.bytes);
    memcpy(out + at, &e, sizeof(e));
    memcpy(out + at + sizeof(e), text, tlen);
    memcpy(out + at + sizeof(e) + tlen, &ps, sizeof(ps));
    return at + e.bytes;
}

static void verify_cached_txt_anchor_and_eof_restore(void)
{
    bookshelf_item_t file = make_item("novel_utf8.txt", 1700000200u);
    uint8_t wire_buf[4096];
    char err[96] = {0};

    /* 1. First discover real chapter offsets from TOC scan on novel_utf8.txt. */
    wire_bytes = build_txt_wire(0, 0, file.size, "hello", wire_buf, sizeof(wire_buf));
    wire_data = wire_buf;
    spool_hit_enabled = false;
    spool_committed = false;
    spool_committed_end = 0;

    document_t *probe = document_open(&file, err, sizeof(err));
    assert(probe != NULL);
    assert(document_navigation_request(probe) == 0);
    pump();
    assert(document_toc_count(probe) == 6);
    uint32_t off0 = 0, off1 = 0;
    char t0[64] = {0}, t1[64] = {0}, target0[64] = {0}, target1[64] = {0};
    assert(document_toc_entry(probe, 0, t0, sizeof(t0), target0, sizeof(target0), NULL));
    assert(document_toc_entry(probe, 1, t1, sizeof(t1), target1, sizeof(target1), NULL));
    off0 = (uint32_t)strtoul(target0 + 9, NULL, 10);
    off1 = (uint32_t)strtoul(target1 + 9, NULL, 10);
    assert(off0 > 0 && off1 > off0);
    document_close(probe);
    pump();

    /* 2. Build a realistic spool wire stream matching book_compute_txt.c:
     *    preface text at byte 0 -> non-target heading anchor 0 -> text ->
     *    non-target heading anchor 1 -> text -> SOURCE_END(file.size). */
    size_t at = 0;
    at = append_wire_source(wire_buf, sizeof(wire_buf), at, 0, BOOK_DOCUMENT_SOURCE_BEGIN);
    at = append_wire_source(wire_buf, sizeof(wire_buf), at, 0, BOOK_DOCUMENT_SOURCE_TARGET);
    at = append_wire_text(wire_buf, sizeof(wire_buf), at, "书名测试");
    at = append_wire_source(wire_buf, sizeof(wire_buf), at, off0, 0);
    at = append_wire_anchor(wire_buf, sizeof(wire_buf), at, target0, NULL, 0);
    at = append_wire_anchor(wire_buf, sizeof(wire_buf), at, target0, t0, 0);
    at = append_wire_text(wire_buf, sizeof(wire_buf), at, t0);
    at = append_wire_text(wire_buf, sizeof(wire_buf), at, "天地玄黄，宇宙洪荒。");
    at = append_wire_source(wire_buf, sizeof(wire_buf), at, off1, 0);
    at = append_wire_anchor(wire_buf, sizeof(wire_buf), at, target1, NULL, 0);
    at = append_wire_anchor(wire_buf, sizeof(wire_buf), at, target1, t1, 0);
    at = append_wire_text(wire_buf, sizeof(wire_buf), at, t1);
    at = append_wire_source(wire_buf, sizeof(wire_buf), at, file.size, BOOK_DOCUMENT_SOURCE_END);
    wire_bytes = at;

    /* Live conversion commits spool.bin to cache. */
    file.modified += 1u;
    spool_hit_enabled = false;
    spool_committed = false;
    spool_committed_end = 0;
    document_t *live = document_open(&file, err, sizeof(err));
    assert(live != NULL);
    pump();
    assert(spool_committed && spool_committed_end > 0);
    document_close(live);
    pump();

    /* 3. Reopen from persistent spool cache (hit=1) with prefetch disabled:
     *    - Regression for error=5: target_ready stops chapter_restore before SOURCE_END
     *      so source_next is initially 0; document_target_require(d, true) MUST drive
     *      chapter_restore to completion and restore source_next == file.size.
     *    - Regression for txt_chapter_jump_mismatch: chapter_restore_work MUST replay
     *      location_append for txt-byte-* anchors so jumping to chapter 0 or chapter 1
     *      resolves exact byte_offset (not preceding text record) and exact index 0 / 1. */
    spool_hit_enabled = true;
    document_t *cached = document_open(&file, err, sizeof(err));
    assert(cached != NULL);
    document_prefetch_enable(cached, false);
    /* Step just until cache hit + target_ready (before full restore if paused). */
    for (unsigned i = 0; i < 64 && !cached->target_ready; ++i)
    {
        document_worker_step(&service);
        document_service_process();
    }
    assert(cached->status.complete && cached->target_ready);
    assert(document_target_require(cached, true) >= 0);
    pump();
    assert(document_target_require(cached, true) == 1);
    document_target_require(cached, false);

    document_progress_t prog = {0};
    document_progress(cached, &prog);
    assert(prog.complete && prog.source_next == file.size && prog.source_total == file.size);
    assert(!document_adjacent_available(cached, 1));

    /* Load TOC (cache hit or scan) and verify chapter 0 & chapter 1 anchor resolution. */
    (void)document_navigation_request(cached);
    pump();
    assert(document_toc_count(cached) == 6);

    uint32_t rec0 = 0, rec1 = 0;
    assert(document_anchor_find(cached, target0, &rec0));
    assert(document_anchor_find(cached, target1, &rec1));

    document_anchor_t pos0 = {0}, pos1 = {0};
    assert(document_source_position(cached, rec0, 0, &pos0));
    assert(pos0.offset == off0 && pos0.skip_utf8 == 0);
    assert(document_source_position(cached, rec1, 0, &pos1));
    assert(pos1.offset == off1 && pos1.skip_utf8 == 0);

    char cur_title[128] = {0};
    unsigned cur_idx = UINT_MAX;
    assert(document_current_title(cached, rec0, cur_title, sizeof(cur_title), &cur_idx));
    assert(cur_idx == 0 && !strcmp(cur_title, t0));
    assert(document_current_title(cached, rec1, cur_title, sizeof(cur_title), &cur_idx));
    assert(cur_idx == 1 && !strcmp(cur_title, t1));

    document_close(cached);
    pump();
    spool_hit_enabled = false;
    printf("PASS cached TXT anchor location replay + EOF source_next restore\n");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    InitializeCriticalSection(&irq_lock);
    InitializeCriticalSection(&io_lock);
    snprintf(host_root, sizeof(host_root), "%s", argv[1]);
    snprintf(spool_path, sizeof(spool_path), "%s/spool.bin", host_root);
    snprintf(idx_path, sizeof(idx_path), "%s/spool.idx", host_root);
    replace_enabled = true;
    document_worker_bind(&service);

    verify_hcpu_txt_book("novel_utf8.txt", true, 6);
    verify_hcpu_txt_book("novel_utf8_bom.txt", true, 6);
    verify_hcpu_txt_book("novel_gbk.txt", true, 6);
    verify_hcpu_txt_book("novel_utf16le.txt", true, 6);
    verify_hcpu_txt_book("novel_utf16be.txt", true, 6);
    verify_hcpu_txt_book("flat_shuihu.txt", false, 3);
    verify_hcpu_txt_book("multichunk_gbk.txt", false, 4);
    verify_hcpu_txt_book("plain_no_chapters.txt", false, 0);
    verify_cached_txt_anchor_and_eof_restore();

    document_service_shutdown();
    document_worker_shutdown();
    document_service_process();
    assert(!documents && !allocated_bytes && pipe_opens == pipe_closes);
    DeleteCriticalSection(&io_lock);
    DeleteCriticalSection(&irq_lock);
    printf("ALL HCPU DOCUMENT.C TXT TOC & CACHE TESTS PASSED (bytes=%lld)\n", (long long)allocated_bytes);
    return 0;
}
