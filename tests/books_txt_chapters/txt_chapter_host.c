/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "formats.h"
#include "book_compute.h"
#include "book_compute_internal.h"
#include "book_txt_chapter.h"

/* Minimal allocator & book_fs/book_internal shims for direct book_compute_txt.c testing */
#include "book_fs.h"
static size_t live_allocs;
void *bf_alloc(size_t n) { void *p = malloc(n ? n : 1); if (p) ++live_allocs; return p; }
void *bf_realloc(void *p, size_t n)
{
    if (!p) return bf_alloc(n);
    if (!n) { if (p) { assert(live_allocs); --live_allocs; free(p); } return NULL; }
    return realloc(p, n);
}
void bf_free(void *p) { if (p) { assert(live_allocs); --live_allocs; free(p); } }
bf_FILE *bf_fopen(const char *path, const char *mode) { return (bf_FILE *)fopen(path, mode); }
size_t bf_fread(void *buffer, size_t size, size_t count, bf_FILE *file) { return fread(buffer, size, count, (FILE *)file); }
int bf_fseek(bf_FILE *file, long offset, int origin) { return fseek((FILE *)file, offset, origin); }
int bf_fclose(bf_FILE *file) { return fclose((FILE *)file); }
int bf_ferror(bf_FILE *file) { return ferror((FILE *)file); }
int bf_fgetc(bf_FILE *file) { return fgetc((FILE *)file); }
int bf_ungetc(int c, bf_FILE *file) { return ungetc(c, (FILE *)file); }
int bf_stat(const char *path, struct stat *st) { return stat(path, st); }
int bf_cancel(const book_sink_t *s) { return s && s->cancelled && s->cancelled(s->user) ? BOOK_CANCELLED : BOOK_OK; }
int bf_text(const book_sink_t *s, const char *p, size_t n, unsigned style)
{ return s && s->text ? s->text(s->user, p, n, style) : BOOK_OK; }
int bf_para(const book_sink_t *s) { return s && s->paragraph ? s->paragraph(s->user) : BOOK_OK; }
int bf_anchor(const book_sink_t *s, const char *id, const char *title, unsigned level)
{ return s && s->anchor ? s->anchor(s->user, id, title, level) : BOOK_OK; }

typedef struct {
    uint64_t offset;
    char title[BOOK_TXT_TITLE_MAX];
    bool is_volume;
} scanned_item_t;

typedef struct {
    scanned_item_t items[64];
    size_t count;
} scan_list_t;

static int collect_line(void *user, uint64_t line_start, const char *utf8_line, size_t utf8_len)
{
    scan_list_t *list = (scan_list_t *)user;
    book_txt_chapter_t chap;
    if (!book_txt_chapter_match(utf8_line, utf8_len, &chap)) return 0;
    assert(list->count < 64);
    list->items[list->count].offset = line_start;
    snprintf(list->items[list->count].title, sizeof(list->items[list->count].title), "%s", chap.title);
    list->items[list->count].is_volume = chap.is_volume;
    ++list->count;
    return 0;
}

static void assert_match(const char *line, const char *expected_title, bool expected_vol)
{
    book_txt_chapter_t chap;
    bool ok = book_txt_chapter_match(line, strlen(line), &chap);
    if (!ok)
    {
        fprintf(stderr, "EXPECTED MATCH FAILED: [%s]\n", line);
        assert(ok);
    }
    if (strcmp(chap.title, expected_title) != 0 || chap.is_volume != expected_vol)
    {
        fprintf(stderr, "MISMATCH for [%s]: got title=[%s] vol=%d, want title=[%s] vol=%d\n",
                line, chap.title, (int)chap.is_volume, expected_title, (int)expected_vol);
        assert(0);
    }
}

static void assert_reject(const char *line)
{
    book_txt_chapter_t chap;
    if (book_txt_chapter_match(line, strlen(line), &chap))
    {
        fprintf(stderr, "EXPECTED REJECT FAILED: [%s] matched as [%s] (vol=%d)\n",
                line, chap.title, (int)chap.is_volume);
        assert(0);
    }
}

static void test_chapter_rules(void)
{
    /* Chinese 第 headings */
    assert_match("第一章 开端", "第一章 开端", false);
    assert_match("  \t第一章：风起云涌  ", "第一章：风起云涌", false);
    assert_match("　　第1章、开始", "第1章、开始", false);
    assert_match("第100回.终局", "第100回.终局", false);
    assert_match("第十二卷 潜龙在渊", "第十二卷 潜龙在渊", true);
    assert_match("第 3 章 空格测试", "第 3 章 空格测试", false);
    assert_match("第12.5章 特别篇", "第12.5章 特别篇", false);
    assert_match("第一回　张天师祈禳瘟疫　洪太尉误走妖魔", "第一回 张天师祈禳瘟疫 洪太尉误走妖魔", false);
    assert_match("第一百二十回 宋公明神聚蓼儿洼 徽宗帝梦游梁山泊",
                 "第一百二十回 宋公明神聚蓼儿洼 徽宗帝梦游梁山泊", false);
    assert_match("第一章初入江湖", "第一章初入江湖", false);
    assert_match("第三章 决战（上）", "第三章 决战（上）", false);
    assert_match("第10章 真的吗？", "第10章 真的吗？", false);
    assert_match("第一章 标题 [1]", "第一章 标题", false);
    assert_match("第二章 标题 【注】", "第二章 标题", false);
    assert_match("第二章 标题 【注2】", "第二章 标题", false);
    assert_match("第一章", "第一章", false);
    assert_match("第一部 序曲", "第一部 序曲", true);
    assert_match("第一部分认知革命", "第一部分认知革命", true);
    assert_match("第二章二十五具死尸", "第二章二十五具死尸", false);
    assert_match("第七十四回惑奸谗抄检大观园　矢孤介杜绝宁国府",
                 "第七十四回惑奸谗抄检大观园 矢孤介杜绝宁国府", false);
    assert_match("第一篇 总论", "第一篇 总论", true);
    assert_match("第5话 决意", "第5话 决意", false);
    assert_match("第8集 归来", "第8集 归来", false);

    /* Volume prefixes */
    assert_match("卷一 初出茅庐", "卷一 初出茅庐", true);
    assert_match("卷上", "卷上", true);
    assert_match("下卷：终篇", "下卷：终篇", true);

    /* Chinese standalone front/back matter */
    assert_match("楔子", "楔子", false);
    assert_match("引首", "引首", false);
    assert_match("引子", "引子", false);
    assert_match("序章", "序章", false);
    assert_match("序言", "序言", false);
    assert_match("前言", "前言", false);
    assert_match("内容简介", "内容简介", false);
    assert_match("尾声", "尾声", false);
    assert_match("后记", "后记", false);
    assert_match("终章", "终章", false);
    assert_match("大结局", "大结局", false);
    assert_match("番外一：后日谈", "番外一：后日谈", false);
    assert_match("番外 归途", "番外 归途", false);
    assert_match("序：作者自述", "序：作者自述", false);

    /* English headings */
    assert_match("Chapter 1", "Chapter 1", false);
    assert_match("Chapter 1: The Beginning", "Chapter 1: The Beginning", false);
    assert_match("CHAPTER IV - The Return", "CHAPTER IV - The Return", false);
    assert_match("Chapter One — Down the Rabbit-Hole", "Chapter One — Down the Rabbit-Hole", false);
    assert_match("Chapter 1 The Boy Who Lived", "Chapter 1 The Boy Who Lived", false);
    assert_match("Chapter 12.5: Bonus", "Chapter 12.5: Bonus", false);
    assert_match("Part 2: Dark Waters", "Part 2: Dark Waters", true);
    assert_match("Book III", "Book III", true);
    assert_match("Vol. 4 - Reckoning", "Vol. 4 - Reckoning", true);
    assert_match("Section 3.2 Overview", "Section 3.2 Overview", false);
    assert_match("Prologue", "Prologue", false);
    assert_match("Epilogue: Years Later", "Epilogue: Years Later", false);
    assert_match("Appendix A: Notes", "Appendix A: Notes", false);
    assert_match("Interlude II", "Interlude II", false);

    /* Anti-prose rejections */
    assert_reject("");
    assert_reject("   \t　  ");
    assert_reject("第一行🙂");
    assert_reject("第一章里说他走了");
    assert_reject("第一章的时候下起了雨");
    assert_reject("第一章开始下雨了");
    assert_reject("第一章中提到过");
    assert_reject("第一回合他败了");
    assert_reject("第一节课很无聊");
    assert_reject("第一章，他说：“你好。”");
    assert_reject("第一章 结束了。");
    assert_reject("（第一章）");
    assert_reject("《第一章》");
    assert_reject("【系统提示】第一章");
    assert_reject("第一章 很长很长的正文句子超过了最大长度限制所以绝不应该被当作目录章节标题识别出来哦哦哦");
    assert_reject("Chapter 1 was a very long day.");
    assert_reject("Chapter in the book was missing.");
    assert_reject("序 他其实并不想这么做");
    assert_reject("卷起千堆雪");
    assert_reject("第 一 卷１１");
    assert_reject("第 十 卷７３４");
    assert_reject("第四回中既将薛家母子在荣府内寄居等事略已表明，此回则暂不能写矣．");
    assert_reject("1. 这是一个普通列表项");
    assert_reject("一、普通段落");
    printf("PASS rule matching & anti-prose guards\n");
}

typedef struct {
    char id[64];
    char title[BOOK_TXT_TITLE_MAX];
    unsigned level;
    int has_title;
} anchor_event_t;

typedef struct {
    anchor_event_t anchors[64];
    size_t anchor_count;
    unsigned heading_styles[64];
    size_t heading_count;
    char text_buf[65536];
    size_t text_used;
    int target_seen;
    uint32_t target_actual;
    size_t target_text_pos;
} capture_sink_t;

static int cap_text(void *u, const char *p, size_t n, unsigned style)
{
    capture_sink_t *c = (capture_sink_t *)u;
    if (style & BOOK_STYLE_HEADING)
    {
        assert(c->heading_count < 64);
        c->heading_styles[c->heading_count++] = style;
    }
    assert(c->text_used + n < sizeof(c->text_buf));
    memcpy(c->text_buf + c->text_used, p, n);
    c->text_used += n;
    c->text_buf[c->text_used] = '\0';
    return BOOK_OK;
}
static int cap_para(void *u)
{
    capture_sink_t *c = (capture_sink_t *)u;
    assert(c->text_used + 1 < sizeof(c->text_buf));
    c->text_buf[c->text_used++] = '\n';
    c->text_buf[c->text_used] = '\0';
    return BOOK_OK;
}
static int cap_anchor(void *u, const char *id, const char *title, unsigned level)
{
    capture_sink_t *c = (capture_sink_t *)u;
    assert(c->anchor_count < 64);
    anchor_event_t *a = &c->anchors[c->anchor_count++];
    snprintf(a->id, sizeof(a->id), "%s", id ? id : "");
    snprintf(a->title, sizeof(a->title), "%s", title ? title : "");
    a->level = level;
    a->has_title = title != NULL;
    return BOOK_OK;
}
static int cap_location(void *u, uint32_t spine, uint32_t actual, uint32_t req,
                        unsigned flags, const char *id)
{
    (void)spine; (void)req; (void)id;
    capture_sink_t *c = (capture_sink_t *)u;
    if (flags & BOOK_SOURCE_TARGET)
    {
        c->target_seen = 1;
        c->target_actual = actual;
        c->target_text_pos = c->text_used;
    }
    return BOOK_OK;
}

static void verify_file(const char *path, book_txt_encoding_t expected_enc)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz > 0);
    rewind(f);
    uint8_t *raw = (uint8_t *)malloc((size_t)sz);
    assert(raw);
    assert(fread(raw, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    size_t sample_n = (size_t)sz < 4096u ? (size_t)sz : 4096u;
    size_t bom_skip = 0;
    book_txt_encoding_t enc = book_txt_detect_encoding(raw, sample_n, &bom_skip);
    assert(enc == expected_enc);

    /* Scan with 5 different chunk sizes to stress multibyte/CRLF boundary splitting */
    static const size_t chunks[] = {1, 3, 7, 17, 4096};
    scan_list_t ref = {0};
    for (size_t ci = 0; ci < sizeof(chunks) / sizeof(chunks[0]); ++ci)
    {
        book_txt_scanner_t sc;
        scan_list_t cur = {0};
        book_txt_scanner_init(&sc, enc, bom_skip);
        size_t pos = bom_skip;
        while (pos < (size_t)sz)
        {
            size_t step = (size_t)sz - pos;
            if (step > chunks[ci]) step = chunks[ci];
            assert(book_txt_scanner_feed(&sc, raw + pos, step, collect_line, &cur) == 0);
            pos += step;
        }
        assert(book_txt_scanner_finish(&sc, collect_line, &cur) == 0);
        if (ci == 0) ref = cur;
        else
        {
            assert(cur.count == ref.count);
            for (size_t j = 0; j < ref.count; ++j)
            {
                assert(cur.items[j].offset == ref.items[j].offset);
                assert(cur.items[j].is_volume == ref.items[j].is_volume);
                assert(strcmp(cur.items[j].title, ref.items[j].title) == 0);
            }
        }
    }

    /* Expected chapters from fixture:
     * 0: 楔子 (vol=0)
     * 1: 第一卷 潜龙在渊 (vol=1)
     * 2: 第一回 张天师祈禳瘟疫 洪太尉误走妖魔 (vol=0)
     * 3: 第二章：风起云涌 (vol=0)
     * 4: Chapter IV - The Return (vol=0)
     * 5: 尾声 (vol=0)
     */
    assert(ref.count == 6);
    assert(strcmp(ref.items[0].title, "楔子") == 0 && !ref.items[0].is_volume);
    assert(strcmp(ref.items[1].title, "第一卷 潜龙在渊") == 0 && ref.items[1].is_volume);
    assert(strcmp(ref.items[2].title, "第一回 张天师祈禳瘟疫 洪太尉误走妖魔") == 0 && !ref.items[2].is_volume);
    assert(strcmp(ref.items[3].title, "第二章：风起云涌") == 0 && !ref.items[3].is_volume);
    assert(strcmp(ref.items[4].title, "Chapter IV - The Return") == 0 && !ref.items[4].is_volume);
    assert(strcmp(ref.items[5].title, "尾声") == 0 && !ref.items[5].is_volume);

    /* Run real book_compute_txt_slice in FULL_SOURCE mode and verify exact 1:1 anchor parity */
    capture_sink_t *cap = (capture_sink_t *)calloc(1, sizeof(*cap));
    assert(cap);
    book_sink_t sink = {0};
    sink.user = cap;
    sink.text = cap_text;
    sink.paragraph = cap_para;
    sink.anchor = cap_anchor;
    book_compute_observer_t obs = {0};
    obs.user = cap;
    obs.location = cap_location;
    book_compute_selection_t sel = {0};
    sel.anchor_byte = (uint32_t)bom_skip;
    sel.flags = BOOK_COMPUTE_FULL_SOURCE;
    assert(book_compute_txt_slice(path, &sink, &sel, &obs) == BOOK_OK);

    /* Exactly 2 anchors per chapter (unnamed + named), ZERO anchors for body lines! */
    assert(cap->anchor_count == ref.count * 2u);
    assert(cap->heading_count == ref.count);
    for (size_t j = 0; j < ref.count; ++j)
    {
        char expected_id[48];
        snprintf(expected_id, sizeof(expected_id), "txt-byte-%llu", (unsigned long long)ref.items[j].offset);
        assert(strcmp(cap->anchors[j * 2u].id, expected_id) == 0);
        assert(!cap->anchors[j * 2u].has_title);
        assert(strcmp(cap->anchors[j * 2u + 1u].id, expected_id) == 0);
        assert(cap->anchors[j * 2u + 1u].has_title);
        assert(strcmp(cap->anchors[j * 2u + 1u].title, ref.items[j].title) == 0);
        assert((cap->heading_styles[j] & (BOOK_STYLE_HEADING | BOOK_STYLE_BOLD)) ==
               (BOOK_STYLE_HEADING | BOOK_STYLE_BOLD));
    }
    /* First volume + immediately following blank line + chapter 1: chapter 1 suppresses double page break! */
    assert((cap->heading_styles[1] & BOOK_STYLE_PAGE_START) != 0);
    assert((cap->heading_styles[2] & BOOK_STYLE_PAGE_START) == 0);
    /* Chapter 2 follows body text -> starts cleanly on a new page! */
    assert((cap->heading_styles[3] & BOOK_STYLE_PAGE_START) != 0);

    /* Test sliced jump directly to Chapter 2 offset with context */
    memset(cap, 0, sizeof(*cap));
    sel.anchor_byte = (uint32_t)ref.items[3].offset;
    sel.flags = BOOK_COMPUTE_CONTEXT;
    sel.context_bytes = 256;
    sel.slice_bytes = 2048;
    assert(book_compute_txt_slice(path, &sink, &sel, &obs) == BOOK_OK);
    assert(cap->target_seen == 1);
    assert(cap->target_actual == (uint32_t)ref.items[3].offset);
    /* Text right at target_text_pos MUST begin with "第二章：风起云涌" */
    assert(strncmp(cap->text_buf + cap->target_text_pos, "第二章：风起云涌", strlen("第二章：风起云涌")) == 0);

    /* Test sliced jump to mid-paragraph byte (inside a long >160B body line) */
    uint32_t mid = (uint32_t)(ref.items[2].offset + 200u);
    memset(cap, 0, sizeof(*cap));
    sel.anchor_byte = mid;
    sel.flags = BOOK_COMPUTE_CONTEXT;
    sel.context_bytes = 128;
    sel.slice_bytes = 2048;
    assert(book_compute_txt_slice(path, &sink, &sel, &obs) == BOOK_OK);
    assert(cap->target_seen == 1);
    assert(cap->target_actual <= mid + 4u);

    free(cap);
    free(raw);
    assert(live_allocs == 0);
    printf("PASS encoding=%d file=%s chapters=%zu\n", (int)enc, path, ref.count);
}

int main(int argc, char **argv)
{
    assert(argc == 6);
    test_chapter_rules();
    verify_file(argv[1], BOOK_TXT_UTF8);
    verify_file(argv[2], BOOK_TXT_UTF8);
    verify_file(argv[3], BOOK_TXT_GBK);
    verify_file(argv[4], BOOK_TXT_UTF16LE);
    verify_file(argv[5], BOOK_TXT_UTF16BE);
    printf("ALL TXT CHAPTER PARSER & CONVERTER TESTS PASSED\n");
    return 0;
}
