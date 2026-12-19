#include "chat_speech.h"
#include "platform/epd_locale.h"
#include "platform/epd_memory.h"
#include <string.h>

static void *allocate(void *context, size_t bytes)
{ (void)context; return epd_app_alloc(bytes, EPD_APP_PSRAM); }
static void release(void *context, void *pointer)
{ (void)context; epd_app_free(pointer); }
static epd_speech_request_t request(void)
{
    epd_speech_request_t r = {0};
    r.struct_size = sizeof(r); r.version = EPD_SPEECH_VERSION;
    r.language = EPD_SPEECH_ZH_EN; r.background = true;
    const char *title = !strcmp(epd_locale_get(), "en_us") ? "AI Chat" : "AI 对话";
    size_t title_len = strlen(title);
    if (title_len >= sizeof(r.title)) title_len = sizeof(r.title) - 1u;
    memcpy(r.title, title, title_len);
    r.title[title_len] = '\0';
    return r;
}
void chat_speech_init(chat_speech_t *s, epd_service_t *owner, const chat_speech_hooks_t *hooks)
{
    memset(s, 0, sizeof(*s)); s->owner = owner; s->hooks = *hooks;
}
static void clear_document(chat_speech_t *s)
{
    md_document_free(&s->document);
    s->node = s->run = s->end = 0;
    s->open_node = 0;
    s->run_offset = 0;
    s->node_skip = s->node_emitted = s->open_limit = 0;
    s->document_blocks = 0;
    s->document_open_fed = 0;
    s->document_open_tail_len = 0;
    s->separator = false;
    s->has_open_node = false;
    s->document_finished = false;
    s->pending_size = s->pending_offset = 0;
}
void chat_speech_stop_reading(chat_speech_t *s)
{
    clear_document(s); s->finishing = true;
    if (s->view.output_active) {
        epd_speech_error_t e = epd_speech_stop(s->owner, s->view.output.session);
        if (e == EPD_SPEECH_OK) s->view.output.state = EPD_SPEECH_STOPPING;
        else if (e != EPD_SPEECH_NOT_FOUND) s->view.output_error = e;
    }
}
void chat_speech_read(chat_speech_t *s, uint32_t chat, uint32_t message, bool automatic)
{
    if (s->view.output_active) { s->view.output_error = EPD_SPEECH_BUSY; return; }
    epd_speech_request_t r = request();
    epd_speech_session_t session = 0;
    s->view.output_error = epd_speech_start(s->owner, EPD_SPEECH_TTS, &r, &session);
    if (s->view.output_error != EPD_SPEECH_OK) return;
    clear_document(s);
    memset(&s->view.output, 0, sizeof(s->view.output));
    s->view.output.session = session; s->view.output.kind = EPD_SPEECH_TTS;
    s->view.output.state = EPD_SPEECH_PREPARING;
    s->chat = chat; s->message = message; s->blocks = 0;
    s->open_fed = 0; s->open_tail_len = 0;
    s->source_seen = false; s->source_bytes = 0; s->source_finished = false;
    s->automatic = automatic; s->finishing = false; s->view.output_active = true;
    s->read_error = EPD_SPEECH_OK;
}
void chat_speech_pause_toggle(chat_speech_t *s)
{
    if (!s->view.output_active || s->view.output.state == EPD_SPEECH_STOPPING) return;
    bool paused = s->view.output.state == EPD_SPEECH_PAUSED || s->view.output.state == EPD_SPEECH_PAUSING;
    epd_speech_error_t e = paused ? epd_speech_resume(s->owner, s->view.output.session) :
                                   epd_speech_pause(s->owner, s->view.output.session);
    if (e == EPD_SPEECH_OK) {
        /* Resume acceptance does not confirm reacquisition of audio ownership. */
        if (!paused) {
            s->view.output.state = EPD_SPEECH_PAUSING;
            s->view.output_error = EPD_SPEECH_OK;
        }
    } else if (e != EPD_SPEECH_NOT_FOUND) s->view.output_error = e;
}
static bool output_terminal_pending(chat_speech_t *s)
{
    epd_speech_snapshot_t snapshot;
    if (epd_speech_snapshot(s->owner, s->view.output.session, &snapshot) == EPD_SPEECH_OK)
        s->view.output = snapshot;
    epd_speech_state_t state = s->view.output.state;
    if (state == EPD_SPEECH_STOPPING || state == EPD_SPEECH_COMPLETED ||
        state == EPD_SPEECH_STOPPED || state == EPD_SPEECH_FAILED) {
        clear_document(s); s->finishing = true; return true;
    }
    return false;
}
static bool text_node(md_node_kind_t kind)
{ return kind == MD_NODE_P || kind == MD_NODE_HEADING || kind == MD_NODE_TH || kind == MD_NODE_TD; }
static bool is_ascii_space(unsigned char c)
{ return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static bool is_ascii_alnum(unsigned char c)
{ return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static bool source_ends_newline(const char *src, size_t bytes)
{ return bytes > 0 && src[bytes - 1] == '\n'; }
static bool source_ends_blank_line(const char *src, size_t bytes)
{
    if (bytes < 2 || src[bytes - 1] != '\n') return false;
    size_t i = bytes - 1;
    if (i > 0 && src[i - 1] == '\r') --i;
    while (i > 0 && (src[i - 1] == ' ' || src[i - 1] == '\t')) --i;
    return i > 0 && src[i - 1] == '\n';
}
static void find_open_boundary(const md_doc_t *doc, bool finished, bool ends_nl, bool ends_blank,
                               uint32_t *closed_end_out, uint32_t *open_node_out)
{
    if (finished || doc->node_count <= 1) {
        *closed_end_out = doc->node_count;
        *open_node_out = MD_INDEX_NONE;
        return;
    }
    uint32_t cur = 0;
    while (doc->nodes[cur].first_child != MD_INDEX_NONE) {
        uint32_t last = doc->nodes[cur].first_child;
        while (doc->nodes[last].next_sibling != MD_INDEX_NONE)
            last = doc->nodes[last].next_sibling;
        const md_node_t *n = &doc->nodes[last];
        if (n->kind == MD_NODE_TABLE && !ends_nl) {
            uint32_t tc = n->first_child;
            bool has_tbody = false;
            while (tc != MD_INDEX_NONE) {
                if (doc->nodes[tc].kind == MD_NODE_TBODY) { has_tbody = true; break; }
                tc = doc->nodes[tc].next_sibling;
            }
            if (!has_tbody) {
                *closed_end_out = last;
                *open_node_out = MD_INDEX_NONE;
                return;
            }
        }
        if (n->kind == MD_NODE_TR && !ends_nl) {
            /* MD4C pads trailing empty TD cells in the active table row; wait for newline. */
            *closed_end_out = last;
            *open_node_out = MD_INDEX_NONE;
            return;
        }
        cur = last;
    }
    const md_node_t *leaf = &doc->nodes[cur];
    if (!text_node(leaf->kind)) {
        *closed_end_out = cur;
        *open_node_out = MD_INDEX_NONE;
        return;
    }
    if ((leaf->kind == MD_NODE_HEADING && ends_nl) ||
        (leaf->kind == MD_NODE_P && ends_blank) ||
        leaf->kind == MD_NODE_TH || leaf->kind == MD_NODE_TD) {
        *closed_end_out = doc->node_count;
        *open_node_out = MD_INDEX_NONE;
        return;
    }
    *closed_end_out = cur;
    *open_node_out = cur;
}
static size_t measure_node_text(const md_doc_t *doc, uint32_t node_idx, bool include_trailing)
{
    const md_node_t *n = &doc->nodes[node_idx];
    size_t total = 0;
    bool sep = false;
    for (uint32_t ri = 0; ri < n->run_count; ++ri) {
        const md_run_t *r = &doc->runs[n->first_run + ri];
        if (r->style & MD_STYLE_CODE) {
            if (sep) ++total;
        } else if (r->kind != MD_RUN_TEXT) {
            ++total;
        } else {
            total += r->text.length;
            if (r->text.length) sep = true;
        }
    }
    if (include_trailing && sep) ++total;
    return total;
}
static size_t extract_node_buffer(const md_doc_t *doc, uint32_t node_idx, bool include_trailing,
                                  char *out, size_t *first_break_out, uint32_t *break_count_out)
{
    const md_node_t *n = &doc->nodes[node_idx];
    size_t used = 0;
    bool sep = false;
    uint32_t breaks = 0;
    size_t first_break = 0;
    for (uint32_t ri = 0; ri < n->run_count; ++ri) {
        const md_run_t *r = &doc->runs[n->first_run + ri];
        if (r->style & MD_STYLE_CODE) {
            if (sep) out[used++] = ' ';
        } else if (r->kind != MD_RUN_TEXT) {
            if (!breaks) first_break = used;
            ++breaks;
            out[used++] = ' ';
        } else if (r->text.length) {
            memcpy(out + used, doc->text + r->text.offset, r->text.length);
            used += r->text.length;
            sep = true;
        }
    }
    if (include_trailing && sep)
        out[used++] = (n->kind == MD_NODE_TH || n->kind == MD_NODE_TD) ? ' ' : '\n';
    if (first_break_out) *first_break_out = first_break;
    if (break_count_out) *break_count_out = breaks;
    return used;
}
static bool may_become_table(const char *buf, size_t len, size_t first_break, uint32_t break_count)
{
    if (break_count == 0) return memchr(buf, '|', len) != NULL;
    if (break_count == 1 && memchr(buf, '|', first_break) != NULL) {
        for (size_t i = first_break + 1; i < len; ++i) {
            unsigned char c = (unsigned char)buf[i];
            if (c != ' ' && c != '\t' && c != '|' && c != '-' && c != ':') return false;
        }
        return true;
    }
    return false;
}
static size_t compute_open_safe_limit(const md_doc_t *doc, uint32_t node_idx,
                                      const char *buf, size_t len,
                                      size_t first_break, uint32_t break_count)
{
    const md_node_t *n = &doc->nodes[node_idx];
    if (!len) return 0;
    /* A 1-line paragraph with '|' (or line 2 still only table-delimiter chars) might become a GFM table. */
    if (n->kind == MD_NODE_P && may_become_table(buf, len, first_break, break_count)) return 0;

    size_t safe_limit = len;
    size_t pos = 0;
    bool sep = false;
    unsigned bracket_depth = 0;
    size_t bracket_start = 0;

    for (uint32_t ri = 0; ri < n->run_count && pos < safe_limit; ++ri) {
        const md_run_t *r = &doc->runs[n->first_run + ri];
        if (r->style & MD_STYLE_CODE) {
            if (sep) ++pos;
            continue;
        }
        if (r->kind != MD_RUN_TEXT) {
            ++pos;
            continue;
        }
        size_t rstart = pos;
        size_t rend = pos + r->text.length;
        if (r->text.length) sep = true;

        if (!(r->style & MD_STYLE_LINK)) {
            for (size_t k = rstart; k < rend && k < safe_limit; ++k) {
                unsigned char c = (unsigned char)buf[k];
                if (c == '`') {
                    safe_limit = k;
                    break;
                }
                if (c == '*') {
                    if (k + 1 == len || !is_ascii_space((unsigned char)buf[k + 1])) {
                        safe_limit = k;
                        break;
                    }
                } else if (c == '_') {
                    bool prev_alnum = k > 0 && is_ascii_alnum((unsigned char)buf[k - 1]);
                    if (!prev_alnum && (k + 1 == len || !is_ascii_space((unsigned char)buf[k + 1]))) {
                        safe_limit = k;
                        break;
                    }
                } else if (c == '~') {
                    if (k + 1 == len ||
                        (buf[k + 1] == '~' && (k + 2 == len || !is_ascii_space((unsigned char)buf[k + 2])))) {
                        safe_limit = k;
                        break;
                    }
                } else if (c == '[') {
                    if (bracket_depth == 0)
                        bracket_start = (k > 0 && buf[k - 1] == '!') ? (k - 1) : k;
                    ++bracket_depth;
                } else if (c == ']' && bracket_depth > 0) {
                    --bracket_depth;
                    if (bracket_depth == 0) {
                        if (k + 1 == len || buf[k + 1] == '(' || buf[k + 1] == '[' || buf[k + 1] == ':') {
                            safe_limit = bracket_start;
                            break;
                        }
                    }
                }
            }
        }
        pos = rend;
    }
    if (bracket_depth > 0 && bracket_start < safe_limit)
        safe_limit = bracket_start;
    return safe_limit;
}
static size_t skip_closing_quote(const char *buf, size_t pos, size_t limit)
{
    while (pos < limit) {
        unsigned char c = (unsigned char)buf[pos];
        if (c == '"' || c == '\'' || c == ')') { ++pos; continue; }
        if (pos + 3 <= limit) {
            unsigned char b1 = (unsigned char)buf[pos + 1];
            unsigned char b2 = (unsigned char)buf[pos + 2];
            /* UTF-8: ” (E2 80 9D), ’ (E2 80 99), 」 (E3 80 8D), 』 (E3 80 8F), ） (EF BC 89) */
            if ((c == 0xE2 && b1 == 0x80 && (b2 == 0x9D || b2 == 0x99)) ||
                (c == 0xE3 && b1 == 0x80 && (b2 == 0x8D || b2 == 0x8F)) ||
                (c == 0xEF && b1 == 0xBC && b2 == 0x89)) {
                pos += 3;
                continue;
            }
        }
        break;
    }
    return pos;
}
static size_t find_last_sentence_boundary(const char *buf, size_t safe_limit)
{
    size_t best = 0;
    size_t i = 0;
    while (i < safe_limit) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '\n') {
            best = i + 1;
            ++i;
            continue;
        }
        if (c == '.' || c == '!' || c == '?') {
            size_t end = skip_closing_quote(buf, i + 1, safe_limit);
            if (end < safe_limit && is_ascii_space((unsigned char)buf[end]))
                best = end + 1;
            ++i;
            continue;
        }
        if (c >= 0xE0 && c <= 0xEF && i + 3 <= safe_limit) {
            unsigned char b1 = (unsigned char)buf[i + 1];
            unsigned char b2 = (unsigned char)buf[i + 2];
            /* UTF-8: 。(E3 80 82), ！(EF BC 81), ？(EF BC 9F) */
            if ((c == 0xE3 && b1 == 0x80 && b2 == 0x82) ||
                (c == 0xEF && b1 == 0xBC && (b2 == 0x81 || b2 == 0x9F))) {
                size_t end = skip_closing_quote(buf, i + 3, safe_limit);
                if (end < safe_limit) best = end;
                i = end;
                continue;
            }
            i += 3;
            continue;
        }
        if (c < 0x80) ++i;
        else if (c < 0xE0) i += (i + 2 <= safe_limit) ? 2 : (safe_limit - i);
        else if (c < 0xF0) i += (i + 3 <= safe_limit) ? 3 : (safe_limit - i);
        else i += (i + 4 <= safe_limit) ? 4 : (safe_limit - i);
    }
    return best;
}
static void save_tail(const char *buf, size_t end_pos, char out[CHAT_SPEECH_TAIL_BYTES], uint8_t *out_len)
{
    size_t start = end_pos > CHAT_SPEECH_TAIL_BYTES ? end_pos - CHAT_SPEECH_TAIL_BYTES : 0;
    while (start < end_pos && ((unsigned char)buf[start] & 0xC0) == 0x80) ++start;
    size_t n = end_pos - start;
    if (n) memcpy(out, buf + start, n);
    *out_len = (uint8_t)n;
}
static size_t align_node_skip(const char *buf, size_t len, size_t expected,
                              const char *tail, uint8_t tail_len)
{
    if (!expected) return 0;
    if (tail_len && expected <= len && expected >= tail_len &&
        memcmp(buf + expected - tail_len, tail, tail_len) == 0)
        return expected;
    if (tail_len) {
        for (size_t sub_start = 0; sub_start < tail_len; ++sub_start) {
            if (((unsigned char)tail[sub_start] & 0xC0) == 0x80) continue;
            size_t sub_len = tail_len - sub_start;
            if (sub_len < 2 || sub_len > len) continue;
            bool found = false;
            size_t best_end = 0;
            size_t best_dist = (size_t)-1;
            for (size_t p = 0; p + sub_len <= len; ++p) {
                if (memcmp(buf + p, tail + sub_start, sub_len) == 0) {
                    size_t cand_end = p + sub_len;
                    size_t dist = cand_end > expected ? cand_end - expected : expected - cand_end;
                    if (!found || dist < best_dist) {
                        found = true;
                        best_dist = dist;
                        best_end = cand_end;
                    }
                }
            }
            if (found) return best_end;
        }
    }
    size_t clamped = expected < len ? expected : len;
    while (clamped && ((unsigned char)buf[clamped] & 0xC0) == 0x80) --clamped;
    return clamped;
}
size_t chat_speech_extract(chat_speech_t *s, char *out, size_t capacity)
{
    size_t used = 0;
    while (s->node < s->end && used < capacity) {
        const md_node_t *n = &s->document.nodes[s->node];
        if (!text_node(n->kind)) {
            ++s->node; s->run = 0; s->run_offset = 0;
            s->separator = false; s->node_emitted = 0; s->node_skip = 0;
            continue;
        }
        bool is_open = s->has_open_node && s->node == s->open_node;
        if (is_open && s->node_emitted >= s->open_limit) {
            ++s->node; s->run = 0; s->run_offset = 0;
            s->separator = false; s->node_emitted = 0; s->node_skip = 0;
            continue;
        }
        if (s->run == n->run_count) {
            if (!is_open && s->separator) {
                if (s->node_skip) {
                    --s->node_skip;
                    ++s->node_emitted;
                } else {
                    out[used++] = n->kind == MD_NODE_TH || n->kind == MD_NODE_TD ? ' ' : '\n';
                    ++s->node_emitted;
                }
            }
            ++s->node; s->run = 0; s->run_offset = 0;
            s->separator = false; s->node_emitted = 0; s->node_skip = 0;
            continue;
        }
        const md_run_t *r = &s->document.runs[n->first_run + s->run];
        if (r->style & MD_STYLE_CODE) {
            /* Keep the surrounding words separate without reading code. */
            if (s->separator) {
                if (s->node_skip) { --s->node_skip; ++s->node_emitted; }
                else { out[used++] = ' '; ++s->node_emitted; }
            }
            ++s->run; s->run_offset = 0; continue;
        }
        if (r->kind != MD_RUN_TEXT) {
            if (s->node_skip) { --s->node_skip; ++s->node_emitted; }
            else { out[used++] = ' '; ++s->node_emitted; }
            ++s->run; s->run_offset = 0; continue;
        }
        size_t remaining = r->text.length - s->run_offset;
        if (is_open) {
            size_t budget = s->open_limit - s->node_emitted;
            if (remaining > budget) remaining = budget;
        }
        if (s->node_skip) {
            size_t skip = remaining < s->node_skip ? remaining : s->node_skip;
            s->run_offset += skip;
            s->node_emitted += skip;
            s->node_skip -= skip;
            if (skip) s->separator = true;
            if (s->run_offset == r->text.length) { ++s->run; s->run_offset = 0; }
            continue;
        }
        size_t count = remaining < capacity - used ? remaining : capacity - used;
        const char *text = s->document.text + r->text.offset + s->run_offset;
        while (count && count < remaining && ((unsigned char)text[count] & 0xc0) == 0x80) --count;
        if (!count && remaining) break;
        memcpy(out + used, text, count); used += count; s->run_offset += count; s->node_emitted += count;
        if (count) s->separator = true;
        if (s->run_offset == r->text.length) { ++s->run; s->run_offset = 0; }
    }
    return used;
}
static epd_speech_error_t prepare(chat_speech_t *s, bool *finished)
{
    char *source = epd_app_alloc(MD_INPUT_MAX + 1, EPD_APP_PSRAM);
    if (!source) return EPD_SPEECH_NO_MEMORY;
    size_t bytes = 0;
    if (!s->hooks.source(s->hooks.user, s->chat, s->message, source, MD_INPUT_MAX + 1, &bytes, finished)) {
        epd_app_free(source); return EPD_SPEECH_NOT_FOUND;
    }
    if (s->source_seen && bytes == s->source_bytes && *finished == s->source_finished) {
        epd_app_free(source); return EPD_SPEECH_OK;
    }
    s->source_seen = true; s->source_bytes = bytes; s->source_finished = *finished;
    if (!bytes) {
        epd_app_free(source); return EPD_SPEECH_OK;
    }
    bool ends_nl = source_ends_newline(source, bytes);
    bool ends_blank = source_ends_blank_line(source, bytes);
    md_allocator_t a = {NULL, allocate, release};
    md_status_t result = md_document_parse(source, bytes, &a, NULL, &s->document);
    epd_app_free(source);
    if (result != MD_OK) return result == MD_OUT_OF_MEMORY ? EPD_SPEECH_NO_MEMORY : EPD_SPEECH_TEXT_TOO_LONG;

    uint32_t closed_end = s->document.node_count;
    uint32_t open_node = MD_INDEX_NONE;
    find_open_boundary(&s->document, *finished, ends_nl, ends_blank, &closed_end, &open_node);

    uint32_t closed_tn = 0;
    uint32_t first_closed = MD_INDEX_NONE;
    for (uint32_t i = 0; i < closed_end; ++i) {
        if (!text_node(s->document.nodes[i].kind)) continue;
        if (closed_tn == s->blocks && first_closed == MD_INDEX_NONE) first_closed = i;
        ++closed_tn;
    }

    size_t first_skip = 0;
    if (first_closed != MD_INDEX_NONE && s->open_fed > 0) {
        size_t len = measure_node_text(&s->document, first_closed, true);
        if (len) {
            char *buf = epd_app_alloc(len, EPD_APP_PSRAM);
            if (!buf) { clear_document(s); return EPD_SPEECH_NO_MEMORY; }
            extract_node_buffer(&s->document, first_closed, true, buf, NULL, NULL);
            first_skip = align_node_skip(buf, len, s->open_fed, s->open_tail, s->open_tail_len);
            epd_app_free(buf);
        }
    }

    bool emit_open = false;
    size_t open_limit = 0;
    size_t open_skip = 0;
    size_t next_open_fed = 0;
    uint8_t next_tail_len = 0;
    char next_tail[CHAT_SPEECH_TAIL_BYTES];

    if (open_node != MD_INDEX_NONE && closed_tn >= s->blocks) {
        bool same_open = (first_closed == MD_INDEX_NONE && closed_tn == s->blocks);
        size_t len = measure_node_text(&s->document, open_node, false);
        if (len) {
            char *buf = epd_app_alloc(len, EPD_APP_PSRAM);
            if (!buf) { clear_document(s); return EPD_SPEECH_NO_MEMORY; }
            size_t first_break = 0;
            uint32_t break_count = 0;
            extract_node_buffer(&s->document, open_node, false, buf, &first_break, &break_count);
            size_t safe_limit = compute_open_safe_limit(&s->document, open_node, buf, len, first_break, break_count);
            size_t safe_end = find_last_sentence_boundary(buf, safe_limit);
            size_t already = same_open ? align_node_skip(buf, len, s->open_fed, s->open_tail, s->open_tail_len) : 0;
            if (safe_end > already) {
                emit_open = true;
                open_limit = safe_end;
                open_skip = already;
                next_open_fed = safe_end;
                save_tail(buf, safe_end, next_tail, &next_tail_len);
            } else if (same_open) {
                next_open_fed = already;
                if (already) save_tail(buf, already, next_tail, &next_tail_len);
            }
            epd_app_free(buf);
        }
    }

    if (first_closed == MD_INDEX_NONE && !emit_open) {
        clear_document(s);
        return EPD_SPEECH_OK;
    }

    s->document_blocks = closed_tn;
    s->document_finished = *finished;
    s->document_open_fed = emit_open ? next_open_fed : (first_closed != MD_INDEX_NONE ? 0 : next_open_fed);
    s->document_open_tail_len = emit_open ? next_tail_len : (first_closed != MD_INDEX_NONE ? 0 : next_tail_len);
    if (s->document_open_tail_len) memcpy(s->document_open_tail, next_tail, s->document_open_tail_len);

    if (first_closed != MD_INDEX_NONE) {
        s->node = first_closed;
        s->node_skip = first_skip;
    } else {
        s->node = open_node;
        s->node_skip = open_skip;
    }
    s->end = emit_open ? (open_node + 1) : closed_end;
    s->has_open_node = emit_open;
    s->open_node = emit_open ? open_node : 0;
    s->open_limit = emit_open ? open_limit : 0;
    s->run = 0; s->run_offset = 0; s->node_emitted = 0; s->separator = false;
    return EPD_SPEECH_OK;
}
static void feed(chat_speech_t *s)
{
    if (s->finishing || s->view.output.state == EPD_SPEECH_STOPPING ||
        s->view.output.state == EPD_SPEECH_PAUSING || s->view.output.state == EPD_SPEECH_PAUSED) return;
    epd_speech_error_t error = EPD_SPEECH_OK;
    for (;;) {
        if (!s->document.nodes && !s->pending_size) {
            bool finished = false;
            error = prepare(s, &finished);
            if (error == EPD_SPEECH_NOT_FOUND) { chat_speech_stop_reading(s); return; }
            if (error != EPD_SPEECH_OK) goto failed;
            if (!s->document.nodes) {
                if (finished && !s->finishing) {
                    error = epd_speech_finish(s->owner, s->view.output.session);
                    if (error != EPD_SPEECH_OK) goto failed;
                    s->finishing = true;
                }
                return;
            }
        }
        if (!s->pending_size && s->document.nodes) {
            s->pending_size = chat_speech_extract(s, s->pending, sizeof(s->pending));
            s->pending_offset = 0;
        }
        if (s->pending_size) {
            int accepted = epd_speech_append(s->owner, s->view.output.session,
                s->pending + s->pending_offset, s->pending_size - s->pending_offset);
            if (accepted < 0) { error = (epd_speech_error_t)-accepted; goto failed; }
            s->pending_offset += (size_t)accepted;
            if (s->pending_offset == s->pending_size) s->pending_size = s->pending_offset = 0;
            if (accepted == 0 || s->pending_size != 0) return;
            continue;
        }
        s->blocks = s->document_blocks;
        s->open_fed = s->document_open_fed;
        s->open_tail_len = s->document_open_tail_len;
        if (s->open_tail_len) memcpy(s->open_tail, s->document_open_tail, s->open_tail_len);
        bool finished = s->document_finished;
        clear_document(s);
        if (finished) {
            error = epd_speech_finish(s->owner, s->view.output.session);
            if (error != EPD_SPEECH_OK) goto failed;
            s->finishing = true;
            return;
        }
    }
failed:
    /* Completion can race append/finish. Only polling the terminal consumes it;
     * a rejected append must not replace the provider's actual failure. */
    if (output_terminal_pending(s)) return;
    s->read_error = s->view.output_error = error; chat_speech_stop_reading(s);
}
void chat_speech_step(chat_speech_t *s)
{
    epd_speech_event_t event;
    for (unsigned i = 0; i < 16 && epd_speech_poll(s->owner, &event) == EPD_SPEECH_OK; ++i) {
        if (s->view.output_active && event.snapshot.session == s->view.output.session) {
            s->view.output = event.snapshot;
            if (event.kind == EPD_SPEECH_EVENT_TERMINAL) {
                s->view.output_active = false;
                epd_speech_error_t error = event.snapshot.error;
                s->view.output_error = s->read_error != EPD_SPEECH_OK &&
                    (error == EPD_SPEECH_OK || error == EPD_SPEECH_CANCELLED) ? s->read_error : error;
                clear_document(s);
            } else if (event.kind == EPD_SPEECH_EVENT_STATE && s->read_error == EPD_SPEECH_OK)
                s->view.output_error = event.snapshot.error;
        }
        epd_speech_event_release(&event);
    }
    if (s->view.output_active && !output_terminal_pending(s)) feed(s);
}
void chat_speech_dispose(chat_speech_t *s)
{
    chat_speech_stop_reading(s);
    s->view.output_active = false;
}
