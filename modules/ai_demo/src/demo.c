#include "demo.h"
#include "chat_tools.h"
#include "platform/epd_memory.h"
#include "../../common/app_cleanup.h"
#include "../../common/memory_retry.h"
#include "storage_file.h"
#include "system_time.h"
#ifndef AI_DEMO_HOST_TEST
#include "frontlight.h"
#include "platform/epd_app.h"
#include "platform/epd_locale.h"
#endif
#include <rthw.h>
#include <errno.h>
#include <dlmodule.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _MSC_VER
#include <io.h>
#define unlink _unlink
#else
#include <unistd.h>
#endif

#define TEXT_BYTES (512u * 1024u)
#define NATIVE_BYTES (256u * 1024u)
#define RECORD_MAGIC 0x41494348u
#define INDEX_MAGIC 0x41494958u
#define RECORD_VERSION 4u
#define INDEX_VERSION 5u
#define DRAFT_DELAY_MS 1000
#define SPEECH_STREAM_WAKE_MS 40
#define SPEECH_STACK_BYTES 8192u
#define DEMO_MAX_TOOL_ROUNDS 5u
#define READ_START (1u << 8)
#define READ_STOP (1u << 9)
#define READ_PAUSE_TOGGLE (1u << 10)
#define READ_BUSY_RETRY_MAX 5u
#define UI_OP_NONE 0
#define UI_OP_READ_STATUS 1
#define UI_OP_SET_FRONTLIGHT 2

typedef struct {
    uint32_t role, complete, offset, length, native_offset, native_length, revision;
} saved_message_t;
typedef struct {
    uint32_t id, identity, count, used, native_used, context_start;
    uint32_t status, error;
    demo_failure_t failure;
    char title[DEMO_TITLE_SIZE], profile[EPD_AI_ID_SIZE], profile_name[EPD_AI_NAME_SIZE];
    char model[EPD_AI_MODEL_SIZE], draft[DEMO_DRAFT_SIZE];
    saved_message_t messages[DEMO_MAX_MESSAGES];
    char text[TEXT_BYTES], native[NATIVE_BYTES];
} demo_record_t;
typedef struct {
    uint32_t next_id, current_id, count, auto_read, web_search;
    demo_summary_t items[DEMO_MAX_SESSIONS];
} demo_index_t;

/* Legacy v4 index layout for seamless migration without losing chat history. */
typedef struct {
    demo_id_t id;
    char title[DEMO_TITLE_SIZE];
    char profile_id[EPD_AI_ID_SIZE], profile_name[EPD_AI_NAME_SIZE];
    char model[EPD_AI_MODEL_SIZE];
    size_t message_count;
    bool saved;
} demo_summary_v4_t;
typedef struct {
    uint32_t next_id, current_id, count, auto_read;
    demo_summary_v4_t items[DEMO_MAX_SESSIONS];
} demo_index_v4_t;

typedef struct {
    char *native;
    size_t native_size;
    size_t tool_count;
    char *call_ids[EPD_AI_MAX_TOOLS];
    char *outputs[EPD_AI_MAX_TOOLS];
    size_t output_sizes[EPD_AI_MAX_TOOLS];
    bool errors[EPD_AI_MAX_TOOLS];
} tool_round_t;

enum {
    CMD_SEND = 100, CMD_OPEN, CMD_DELETE, CMD_RENAME, CMD_SELECT, CMD_NEW_WITH,
    CMD_REGENERATE, CMD_SAVE_NOTE, CMD_PRUNE_EMPTY, CMD_CLEAR_ALL
};
typedef struct {
    int kind;
    demo_id_t id;
    char text[DEMO_DRAFT_SIZE], profile[EPD_AI_ID_SIZE], model[EPD_AI_MODEL_SIZE];
} command_t;
typedef struct {
    rt_mutex_t lock;
    epd_service_t *service;
    app_work_t work;
    epd_ai_cancel_t cancel;
    bool ready, queued, busy, dirty, save_ok, flushing, flush_pending, cancelled;
    bool search_succeeded;
    bool storage_bound, readonly, draft_pending;
    storage_volume_t volume;
    uint32_t session, draft_revision, message_revision;
    rt_tick_t draft_deadline;
    char directory[STORAGE_PATH_MAX - 32];
    demo_view_t view;
    demo_index_t index;
    demo_record_t *record;
    epd_ai_profile_t profiles[EPD_AI_MAX_PROFILES];
    size_t profile_count;
    command_t command;
    chat_speech_t *speech;
    struct rt_thread speech_thread;
    struct rt_event speech_wakeup;
    void *speech_stack;
    bool speech_started, speech_unavailable;
    volatile bool speech_done;
    bool speech_busy, worker_active, idle_stopping, retired;
    uint32_t read_commands, read_chat, read_message;
    uint8_t read_busy_retries;
    bool read_automatic;
    bool speech_wake_valid;
    rt_tick_t speech_wake_tick;
    /* UI-thread device state cache & marshaled hardware ops for AI tools. */
    chat_ui_device_state_t ui_cache;
    struct rt_event ui_op_done;
    bool ui_op_pending, ui_op_ok;
    int ui_op_kind, ui_op_brightness, ui_op_mode;
} demo_state_t;
static demo_state_t *state;

static void lock(void) { rt_mutex_take(state->lock, RT_WAITING_FOREVER); }
static void unlock(void) { rt_mutex_release(state->lock); }
static void settle_work_locked(void)
{
    if (!state->worker_active && !state->busy && !state->queued && !state->draft_pending &&
        !state->flush_pending && !state->read_commands && !state->speech_busy &&
        !state->view.speech.output_active) {
        app_work_release(&state->work);
        if (state->service) epd_service_sleep_release(state->service);
    }
}
static void changed(void)
{
    ++state->view.revision;
    epd_service_ui_request(state->service, 0);
}
static void publish_notice_locked(demo_notice_t code, uint32_t count)
{
    state->view.notice_code = code;
    state->view.notice_count = count;
    ++state->view.notice_seq;
    changed();
}
static int64_t current_utc_or_zero(void)
{
    int64_t utc = system_time_get_utc();
    return system_time_utc_valid(utc) ? utc : 0;
}
static uint32_t failure_reason(epd_ai_error_t error)
{
    return error == EPD_AI_OK ? DEMO_REASON_NONE :
        error == EPD_AI_INVALID ? DEMO_REASON_INVALID_REQUEST : DEMO_REASON_OTHER;
}
static void failure_stage(demo_failure_t *failure, demo_failure_phase_t phase, const char *stage)
{
    failure->phase = phase;
    snprintf(failure->stage, sizeof(failure->stage), "%s", stage);
}
/* Diagnostic identifiers have a bounded ASCII alphabet. Reject free-form
 * strings rather than retaining response prose or control characters. */
static void failure_token(char *out, size_t capacity, const char *input, size_t size)
{
    size_t length = 0;
    while (length < size && input[length]) {
        unsigned char c = (unsigned char)input[length];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
            out[0] = 0; return;
        }
        ++length;
    }
    if (length >= capacity) length = capacity - 1;
    memcpy(out, input, length); out[length] = 0;
}
static bool failure_valid(const demo_failure_t *failure)
{
    if (failure->reason > DEMO_REASON_OTHER || failure->phase > DEMO_PHASE_RESTORE ||
        failure->status > EPD_AI_NOT_FOUND ||
        ((failure->reason == DEMO_REASON_NONE) != (failure->status == EPD_AI_OK)) ||
        ((failure->phase == DEMO_PHASE_NONE) != (failure->status == EPD_AI_OK)) ||
        (failure->reason == DEMO_REASON_SERVICE_CHANGED &&
         (failure->status != EPD_AI_INVALID || failure->phase != DEMO_PHASE_PRECHECK)) ||
        (failure->reason == DEMO_REASON_INVALID_REQUEST && failure->status != EPD_AI_INVALID) ||
        (failure->http_status && (failure->http_status < 100 || failure->http_status > 599)) ||
        !memchr(failure->stage, 0, sizeof(failure->stage)) ||
        !memchr(failure->error_code, 0, sizeof(failure->error_code))) return false;
    char token[DEMO_FAILURE_CODE_SIZE];
    failure_token(token, sizeof(token), failure->stage, sizeof(failure->stage));
    if (strcmp(token, failure->stage)) return false;
    failure_token(token, sizeof(token), failure->error_code, sizeof(failure->error_code));
    return !strcmp(token, failure->error_code);
}
static void log_failure(const demo_failure_t *failure)
{
    /* stage/code have already passed failure_token's length/alphabet filter. */
    rt_kprintf("[ai_demo] failed reason=%lu phase=%lu status=%lu http=%ld detail=%ld tls=%lu stage=%s code=%s\n",
        (unsigned long)failure->reason, (unsigned long)failure->phase,
        (unsigned long)failure->status, (long)failure->http_status,
        (long)failure->detail, (unsigned long)failure->tls_verify_flags,
        failure->stage[0] ? failure->stage : "-", failure->error_code[0] ? failure->error_code : "-");
}
static void restore_status_locked(void)
{
    state->view.status = (demo_status_t)state->record->status;
    state->view.error = (epd_ai_error_t)state->record->error;
    state->view.failure = state->record->failure;
}
static int find_id(const demo_index_t *index, demo_id_t id)
{
    for (uint32_t i = 0; i < index->count; ++i)
        if (index->items[i].id == id) return (int)i;
    return -1;
}
static void summary(demo_summary_t *out, const demo_record_t *r, bool saved, int64_t updated_utc)
{
    int64_t keep = updated_utc ? updated_utc : out->updated_utc;
    memset(out, 0, sizeof(*out));
    out->id = r->id; out->message_count = r->count; out->saved = saved;
    out->updated_utc = keep;
    strcpy(out->title, r->title); strcpy(out->profile_id, r->profile);
    strcpy(out->profile_name, r->profile_name); strcpy(out->model, r->model);
}
static void publish_locked(void)
{
    demo_record_t *r = state->record;
    state->view.current_id = r->id;
    state->view.message_count = r->count;
    strcpy(state->view.title, r->title); strcpy(state->view.profile_id, r->profile);
    strcpy(state->view.profile_name, r->profile_name); strcpy(state->view.model, r->model);
    state->view.saved = !state->dirty && state->save_ok;
    state->view.search_available = false;
    state->view.tools_available = false;
    for (size_t p = 0; p < state->profile_count; ++p) {
        const epd_ai_profile_t *profile = &state->profiles[p];
        if (strcmp(profile->id, r->profile)) continue;
        for (size_t m = 0; m < profile->model_count; ++m) {
            if (strcmp(profile->models[m].id, r->model)) continue;
            uint32_t caps = profile->models[m].capabilities;
            if (profile->protocol != EPD_AI_CHAT)
                state->view.search_available = (caps & EPD_AI_CAP_WEB_SEARCH) != 0;
            state->view.tools_available = (caps & EPD_AI_CAP_TOOLS) != 0;
        }
    }
    state->view.web_search = state->view.search_available && (state->index.web_search != 0);
    int i = find_id(&state->index, r->id);
    if (i >= 0) summary(&state->index.items[i], r, state->view.saved, 0);
    changed();
}
static void dirty_locked(void)
{
    if (state->service) (void)epd_service_mark_dirty(state->service);
    state->dirty = true;
    int i = find_id(&state->index, state->record->id);
    int64_t now = current_utc_or_zero();
    if (i >= 0 && now) state->index.items[i].updated_utc = now;
    publish_locked();
}
static void status(demo_status_t value, epd_ai_error_t error)
{
    lock();
    state->view.status = value; state->view.error = error;
    if (error == EPD_AI_STORAGE) state->view.failure = state->record->failure;
    else {
        memset(&state->view.failure, 0, sizeof(state->view.failure));
        state->view.failure.reason = failure_reason(error);
        state->view.failure.status = error;
    }
    changed(); unlock();
}
static bool cancelled(void)
{
    lock(); bool value = state->cancelled; unlock();
    return value || epd_service_cancelled(state->service);
}
static bool allocation_cancelled(void *unused)
{
    (void)unused;
    return cancelled();
}
static void *worker_alloc(size_t bytes)
{
    void *memory = epd_app_alloc(bytes, EPD_APP_PSRAM);
    epd_memory_retry_t retry = {0};
    if (!memory && epd_memory_retry_wait(&retry, bytes, allocation_cancelled, NULL))
        memory = epd_app_alloc(bytes, EPD_APP_PSRAM);
    return memory;
}
static bool storage_valid(void)
{
    return state->storage_bound && !state->readonly &&
           storage_session_valid(state->volume, state->session);
}
static void path_for(char path[STORAGE_PATH_MAX], demo_id_t id)
{
    if (id) snprintf(path, STORAGE_PATH_MAX, "%s/chat-%08lx.bin", state->directory, (unsigned long)id);
    else snprintf(path, STORAGE_PATH_MAX, "%s/sessions.idx", state->directory);
}
static demo_id_t unused_id(demo_index_t *index)
{
    char path[STORAGE_PATH_MAX];
    demo_id_t id = 0;
    storage_lock();
    while (storage_valid() && index->next_id && index->next_id < UINT32_MAX)
    {
        demo_id_t candidate = index->next_id++;
        path_for(path, candidate);
        if (!storage_file_recover(path)) break;
        struct stat info;
        if (stat(path, &info) == 0) continue;
        if (errno == ENOENT || errno == -ENOENT) id = candidate;
        break;
    }
    storage_unlock(); return id;
}
static bool payload_valid(const char *data, size_t size, demo_id_t id)
{
    size_t head = offsetof(demo_record_t, messages);
    if (!data || size < head) return false;
    uint32_t rec_id, count, used, native_used, context_start, rec_status, rec_error;
    demo_failure_t failure;
    memcpy(&rec_id, data + offsetof(demo_record_t, id), sizeof(rec_id));
    memcpy(&count, data + offsetof(demo_record_t, count), sizeof(count));
    memcpy(&used, data + offsetof(demo_record_t, used), sizeof(used));
    memcpy(&native_used, data + offsetof(demo_record_t, native_used), sizeof(native_used));
    memcpy(&context_start, data + offsetof(demo_record_t, context_start), sizeof(context_start));
    memcpy(&rec_status, data + offsetof(demo_record_t, status), sizeof(rec_status));
    memcpy(&rec_error, data + offsetof(demo_record_t, error), sizeof(rec_error));
    memcpy(&failure, data + offsetof(demo_record_t, failure), sizeof(failure));
    if (!id || rec_id != id || count > DEMO_MAX_MESSAGES || used > TEXT_BYTES ||
        native_used > NATIVE_BYTES || context_start > count || !failure_valid(&failure) ||
        rec_status > DEMO_FAILED || rec_error > EPD_AI_NOT_FOUND ||
        !memchr(data + offsetof(demo_record_t, title), 0, DEMO_TITLE_SIZE) ||
        !memchr(data + offsetof(demo_record_t, profile), 0, EPD_AI_ID_SIZE) ||
        !memchr(data + offsetof(demo_record_t, profile_name), 0, EPD_AI_NAME_SIZE) ||
        !memchr(data + offsetof(demo_record_t, model), 0, EPD_AI_MODEL_SIZE) ||
        !memchr(data + offsetof(demo_record_t, draft), 0, DEMO_DRAFT_SIZE)) return false;
    size_t messages = (size_t)count * sizeof(saved_message_t);
    if (size != head + messages + used + native_used) return false;
    const char *text = data + head + messages;
    uint32_t end = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        saved_message_t m;
        memcpy(&m, data + head + (size_t)i * sizeof(m), sizeof(m));
        if (m.role > DEMO_ROLE_ASSISTANT || m.complete > 1 || m.offset != end ||
            m.offset >= used || m.length >= used - m.offset ||
            text[m.offset + m.length] || memchr(text + m.offset, 0, m.length) ||
            m.native_offset > native_used || m.native_length > native_used - m.native_offset ||
            (m.native_length && (m.role != DEMO_ROLE_ASSISTANT || !m.complete))) return false;
        end = m.offset + m.length + 1;
    }
    return end == used;
}
static void summary_from_payload(demo_summary_t *out, const char *data, bool saved, int64_t updated_utc)
{
    int64_t keep = updated_utc ? updated_utc : out->updated_utc;
    uint32_t rec_id = 0, count = 0;
    memcpy(&rec_id, data + offsetof(demo_record_t, id), sizeof(rec_id));
    memcpy(&count, data + offsetof(demo_record_t, count), sizeof(count));
    memset(out, 0, sizeof(*out));
    out->id = rec_id; out->message_count = count; out->saved = saved;
    out->updated_utc = keep;
    strcpy(out->title, data + offsetof(demo_record_t, title));
    strcpy(out->profile_id, data + offsetof(demo_record_t, profile));
    strcpy(out->profile_name, data + offsetof(demo_record_t, profile_name));
    strcpy(out->model, data + offsetof(demo_record_t, model));
}
static bool index_valid(const demo_index_t *index)
{
    if (!index->next_id || index->auto_read > 1 || index->web_search > 1 ||
        index->count > DEMO_MAX_SESSIONS ||
        (index->count && find_id(index, index->current_id) < 0) ||
        (!index->count && index->current_id)) return false;
    for (uint32_t i = 0; i < index->count; ++i)
    {
        const demo_summary_t *s = &index->items[i];
        if (!s->id || s->id >= index->next_id || s->message_count > DEMO_MAX_MESSAGES ||
            !memchr(s->title, 0, sizeof(s->title)) || !memchr(s->profile_id, 0, sizeof(s->profile_id)) ||
            !memchr(s->profile_name, 0, sizeof(s->profile_name)) || !memchr(s->model, 0, sizeof(s->model))) return false;
        for (uint32_t j = 0; j < i; ++j) if (index->items[j].id == s->id) return false;
    }
    return true;
}
/* storage_record framing consists of four uint32_t fields. The payload is
 * length-checked before allocation; record_load verifies its framing and CRC. */
static void *load_payload_ver(const char *path, uint32_t magic, uint32_t version,
                              size_t minimum, size_t maximum, size_t *size)
{
    struct stat info;
    if (!storage_file_recover(path) || stat(path, &info) || info.st_size < 16 ||
        (uint64_t)info.st_size - 16 < minimum || (uint64_t)info.st_size - 16 > maximum) return NULL;
    *size = (size_t)info.st_size - 16;
    void *data = epd_app_alloc(*size, EPD_APP_PSRAM);
    if (data && !storage_record_load(path, magic, version, data, *size))
    { epd_app_free(data); data = NULL; }
    return data;
}
static bool save_record(const char *path, const demo_record_t *r)
{
    size_t head = offsetof(demo_record_t, messages), messages = r->count * sizeof(saved_message_t);
    size_t size = head + messages + r->used + r->native_used;
    char *data = epd_app_alloc(size, EPD_APP_PSRAM);
    if (!data) return false;
    memcpy(data, r, head); memcpy(data + head, r->messages, messages);
    memcpy(data + head + messages, r->text, r->used);
    memcpy(data + head + messages + r->used, r->native, r->native_used);
    bool ok = storage_record_save(path, RECORD_MAGIC, RECORD_VERSION, data, size);
    epd_app_free(data); return ok;
}
static bool load_index(const char *path, demo_index_t *index, bool *migrated)
{
    if (migrated) *migrated = false;
    size_t head = offsetof(demo_index_t, items), size = 0;
    char *data = load_payload_ver(path, INDEX_MAGIC, INDEX_VERSION, head, sizeof(*index), &size);
    if (data)
    {
        memset(index, 0, sizeof(*index)); memcpy(index, data, head);
        bool ok = index->count <= DEMO_MAX_SESSIONS && size == head + index->count * sizeof(demo_summary_t);
        if (ok) { memcpy(index->items, data + head, size - head); ok = index_valid(index); }
        if (!ok) { memset(index, 0, sizeof(*index)); index->next_id = 1; }
        epd_app_free(data); return ok;
    }
    /* Seamless v4 migration: preserve all existing chat sessions and auto_read. */
    size_t head_v4 = offsetof(demo_index_v4_t, items);
    data = load_payload_ver(path, INDEX_MAGIC, RECORD_VERSION, head_v4, sizeof(demo_index_v4_t), &size);
    if (!data) return false;
    demo_index_v4_t *v4 = epd_app_alloc(sizeof(*v4), EPD_APP_PSRAM);
    if (!v4) { epd_app_free(data); return false; }
    memset(v4, 0, sizeof(*v4)); memcpy(v4, data, head_v4);
    bool ok = v4->count <= DEMO_MAX_SESSIONS && size == head_v4 + v4->count * sizeof(demo_summary_v4_t);
    if (ok) {
        memcpy(v4->items, data + head_v4, size - head_v4);
        memset(index, 0, sizeof(*index));
        index->next_id = v4->next_id;
        index->current_id = v4->current_id;
        index->count = v4->count;
        index->auto_read = v4->auto_read;
        index->web_search = 0;
        for (uint32_t i = 0; i < v4->count; ++i) {
            index->items[i].id = v4->items[i].id;
            memcpy(index->items[i].title, v4->items[i].title, sizeof(index->items[i].title));
            memcpy(index->items[i].profile_id, v4->items[i].profile_id, sizeof(index->items[i].profile_id));
            memcpy(index->items[i].profile_name, v4->items[i].profile_name, sizeof(index->items[i].profile_name));
            memcpy(index->items[i].model, v4->items[i].model, sizeof(index->items[i].model));
            index->items[i].message_count = v4->items[i].message_count;
            index->items[i].saved = v4->items[i].saved;
            index->items[i].updated_utc = 0;
        }
        ok = index_valid(index);
    }
    if (!ok) { memset(index, 0, sizeof(*index)); index->next_id = 1; }
    else if (migrated) *migrated = true;
    epd_app_free(v4); epd_app_free(data); return ok;
}
static bool persist(const demo_record_t *r, const demo_index_t *index)
{
    char path[STORAGE_PATH_MAX];
    storage_lock();
    bool ok = storage_valid();
    if (ok && r)
    {
        path_for(path, r->id);
        ok = save_record(path, r);
    }
    if (ok)
    {
        path_for(path, 0);
        ok = storage_record_save(path, INDEX_MAGIC, INDEX_VERSION, index,
                                 offsetof(demo_index_t, items) + index->count * sizeof(demo_summary_t));
    }
    storage_unlock(); return ok;
}
static bool persist_payload(demo_id_t id, const void *payload, size_t size, const demo_index_t *index)
{
    char path[STORAGE_PATH_MAX];
    storage_lock();
    bool ok = storage_valid();
    if (ok && payload)
    {
        path_for(path, id);
        ok = storage_record_save(path, RECORD_MAGIC, RECORD_VERSION, payload, size);
    }
    if (ok)
    {
        path_for(path, 0);
        ok = storage_record_save(path, INDEX_MAGIC, INDEX_VERSION, index,
                                 offsetof(demo_index_t, items) + index->count * sizeof(demo_summary_t));
    }
    storage_unlock(); return ok;
}
static char *load_record_payload(demo_id_t id, size_t *size)
{
    char path[STORAGE_PATH_MAX]; path_for(path, id);
    storage_lock();
    size_t head = offsetof(demo_record_t, messages);
    char *data = storage_valid() ? load_payload_ver(path, RECORD_MAGIC, RECORD_VERSION, head, sizeof(demo_record_t), size) : NULL;
    storage_unlock();
    if (!data) return NULL;
    if (!payload_valid(data, *size, id)) { epd_app_free(data); return NULL; }
    return data;
}
static bool unpack_record_locked(demo_record_t *r, const char *data, size_t size)
{
    size_t head = offsetof(demo_record_t, messages);
    (void)size;
    memcpy(r, data, head);
    size_t messages = (size_t)r->count * sizeof(saved_message_t);
    if (messages) memcpy(r->messages, data + head, messages);
    if (r->used) memcpy(r->text, data + head + messages, r->used);
    if (r->native_used) memcpy(r->native, data + head + messages + r->used, r->native_used);
    /* A persisted in-flight reply becomes an explicit retry, never a POST. */
    if (r->status == DEMO_RUNNING)
    {
        r->status = DEMO_FAILED; r->error = EPD_AI_CANCELLED;
        memset(&r->failure, 0, sizeof(r->failure));
        r->failure.reason = DEMO_REASON_OTHER; r->failure.status = EPD_AI_CANCELLED;
        failure_stage(&r->failure, DEMO_PHASE_RESTORE, "restore");
        return true;
    }
    return false;
}
static demo_index_t *copy_index(void)
{
    demo_index_t *next = epd_app_alloc(sizeof(*next), EPD_APP_PSRAM);
    if (next) { lock(); *next = state->index; unlock(); }
    return next;
}
static bool save_current(void)
{
    lock();
    epd_memory_owner_t previous;
    if (!app_work_cleanup_enter(&state->work, &previous)) {
        state->save_ok = false; unlock(); return false;
    }
    bool dirty = state->dirty;
    uint32_t revision = state->draft_revision;
    strcpy(state->record->draft, state->view.draft);
    uint32_t old_error = state->record->error, old_status = state->record->status;
    if (dirty && old_error == EPD_AI_STORAGE)
    {
        demo_record_t *r = state->record;
        bool incomplete = r->count && r->messages[r->count - 1].role == DEMO_ROLE_ASSISTANT &&
                          !r->messages[r->count - 1].complete;
        r->error = incomplete ? EPD_AI_INCOMPLETE : EPD_AI_OK;
        r->status = incomplete ? DEMO_FAILED : DEMO_READY;
    }
    unlock();
    if (!dirty) { app_work_cleanup_leave(previous); return state->save_ok; }
    demo_index_t *next = copy_index();
    bool ok = false;
    if (next && state->record->id)
    {
        int i = find_id(next, state->record->id);
        if (i >= 0) summary(&next->items[i], state->record, true, 0);
        ok = persist(state->record, next);
    }
    epd_app_free(next);
    lock();
    state->save_ok = ok;
    if (ok && revision == state->draft_revision) state->dirty = state->draft_pending = false;
    if (!ok) {
        state->record->status = old_status; state->record->error = old_error;
        state->view.status = DEMO_FAILED; state->view.error = EPD_AI_STORAGE;
    } else if (state->view.error == EPD_AI_STORAGE || old_error == EPD_AI_STORAGE) {
        restore_status_locked();
    }
    publish_locked(); unlock();
    app_work_cleanup_leave(previous);
    return ok;
}
static void install_current_locked(const demo_index_t *index)
{
    demo_record_t *r = state->record;
    state->index = *index;
    state->view.auto_read = index->auto_read != 0;
    state->view.searching = state->view.search_failed = state->search_succeeded = false;
    state->view.tool_status[0] = 0;
    state->dirty = state->draft_pending = false; state->save_ok = true;
    strcpy(state->view.draft, r->draft); ++state->draft_revision;
    for (uint32_t i = 0; i < r->count; ++i) r->messages[i].revision = ++state->message_revision;
    restore_status_locked();
    publish_locked();
}
static epd_ai_error_t refresh_profiles(void)
{
    epd_ai_profile_t *profiles = epd_app_alloc(sizeof(state->profiles), EPD_APP_PSRAM);
    if (!profiles) return EPD_AI_NO_MEMORY;
    size_t count = 0;
    epd_ai_error_t error = epd_ai_profile_list(state->service, profiles, EPD_AI_MAX_PROFILES, &count);
    if (count > EPD_AI_MAX_PROFILES) { count = 0; error = EPD_AI_PROTOCOL; }
    lock();
    state->profile_count = error == EPD_AI_OK ? count : 0;
    if (state->profile_count) memcpy(state->profiles, profiles, count * sizeof(*profiles));
    publish_locked(); unlock();
    epd_app_free(profiles); return error;
}
static epd_ai_error_t select_model(const epd_ai_profile_t *out, const char *model,
                                  const epd_ai_model_t **selected)
{
    if (!out->enabled) return EPD_AI_UNAUTHORIZED;
    for (unsigned i = 0; i < out->model_count && i < EPD_AI_MAX_MODELS; ++i)
        if (!strcmp(model, out->models[i].id))
        {
            const epd_ai_model_t *m = &out->models[i];
            if ((m->capabilities & (EPD_AI_CAP_TEXT | EPD_AI_CAP_NATIVE)) !=
                (EPD_AI_CAP_TEXT | EPD_AI_CAP_NATIVE) || !m->max_output_tokens) return EPD_AI_UNSUPPORTED;
            *selected = m; return EPD_AI_OK;
        }
    return EPD_AI_NOT_FOUND;
}

static epd_ai_error_t set_selection(demo_record_t *r, const char *id, const char *model)
{
    if (!id[0] && !model[0]) return EPD_AI_OK;
    epd_ai_profile_t profile;
    const epd_ai_model_t *selected = NULL;
    epd_ai_error_t error = epd_ai_profile_get(state->service, id, &profile);
    if (error == EPD_AI_OK) error = select_model(&profile, model, &selected);
    if (error != EPD_AI_OK) return error;
    strcpy(r->profile, id); strcpy(r->profile_name, profile.name); strcpy(r->model, model);
    r->identity = profile.identity_revision;
    return EPD_AI_OK;
}
static epd_ai_error_t new_session(const char *id, const char *model)
{
    /* Reuse the active session if it is already empty (no messages, no draft,
     * no custom title) instead of leaking orphan chat-XXXXXXXX.bin files on /flash. */
    if (state->record->id != 0 && state->record->count == 0 &&
        !state->record->draft[0] && !state->view.draft[0] && !state->record->title[0])
    {
        bool same_selection = (!id[0] && !model[0]) ||
            (!strcmp(state->record->profile, id) && !strcmp(state->record->model, model));
        if (!same_selection)
        {
            epd_ai_error_t error = set_selection(state->record, id, model);
            if (error != EPD_AI_OK) return error;
            lock();
            state->record->status = DEMO_READY;
            state->record->error = EPD_AI_OK;
            memset(&state->record->failure, 0, sizeof(state->record->failure));
            dirty_locked();
            restore_status_locked();
            publish_locked();
            unlock();
            return save_current() ? EPD_AI_OK : EPD_AI_STORAGE;
        }
        lock();
        state->record->status = DEMO_READY;
        state->record->error = EPD_AI_OK;
        memset(&state->record->failure, 0, sizeof(state->record->failure));
        restore_status_locked();
        publish_locked();
        unlock();
        return EPD_AI_OK;
    }
    if (state->index.count >= DEMO_MAX_SESSIONS || state->index.next_id == UINT32_MAX) return EPD_AI_LIMIT;
    if (!save_current()) return EPD_AI_STORAGE;
    size_t head = offsetof(demo_record_t, messages);
    char *buf = epd_app_alloc(head, EPD_APP_PSRAM);
    demo_index_t *next = copy_index();
    if (!buf || !next) { epd_app_free(buf); epd_app_free(next); return EPD_AI_NO_MEMORY; }
    memset(buf, 0, head);
    demo_id_t new_id = unused_id(next);
    if (!new_id) { epd_app_free(buf); epd_app_free(next); return EPD_AI_STORAGE; }
    uint32_t rec_status = DEMO_READY;
    memcpy(buf + offsetof(demo_record_t, id), &new_id, sizeof(new_id));
    memcpy(buf + offsetof(demo_record_t, status), &rec_status, sizeof(rec_status));
    epd_ai_error_t error = EPD_AI_OK;
    if (id[0] || model[0])
    {
        epd_ai_profile_t profile;
        const epd_ai_model_t *selected = NULL;
        error = epd_ai_profile_get(state->service, id, &profile);
        if (error == EPD_AI_OK) error = select_model(&profile, model, &selected);
        if (error == EPD_AI_OK)
        {
            strcpy(buf + offsetof(demo_record_t, profile), id);
            strcpy(buf + offsetof(demo_record_t, profile_name), profile.name);
            strcpy(buf + offsetof(demo_record_t, model), model);
            memcpy(buf + offsetof(demo_record_t, identity), &profile.identity_revision,
                   sizeof(profile.identity_revision));
        }
    }
    if (error == EPD_AI_OK)
    {
        next->current_id = new_id;
        memset(&next->items[next->count], 0, sizeof(next->items[0]));
        summary_from_payload(&next->items[next->count++], buf, true, current_utc_or_zero());
        if (!persist_payload(new_id, buf, head, next)) error = EPD_AI_STORAGE;
    }
    if (error == EPD_AI_OK)
    {
        lock();
        memcpy(state->record, buf, head);
        install_current_locked(next);
        unlock();
    }
    epd_app_free(buf); epd_app_free(next); return error;
}
static epd_ai_error_t open_session(demo_id_t id)
{
    if (find_id(&state->index, id) < 0) return EPD_AI_NOT_FOUND;
    if (!save_current()) return EPD_AI_STORAGE;
    if (state->record->id == id) return EPD_AI_OK;
    size_t size = 0;
    char *data = load_record_payload(id, &size);
    demo_index_t *next = copy_index();
    if (!data || !next) { epd_app_free(data); epd_app_free(next); return EPD_AI_STORAGE; }
    next->current_id = id;
    summary_from_payload(&next->items[find_id(next, id)], data, true, 0);
    bool ok = persist(NULL, next);
    if (ok)
    {
        lock();
        bool normalized = unpack_record_locked(state->record, data, size);
        install_current_locked(next);
        if (normalized) dirty_locked();
        unlock();
    }
    epd_app_free(data); epd_app_free(next); return ok ? EPD_AI_OK : EPD_AI_STORAGE;
}
static epd_ai_error_t rename_session(demo_id_t id, const char *title)
{
    int i = find_id(&state->index, id);
    if (i < 0) return EPD_AI_NOT_FOUND;
    if (!save_current()) return EPD_AI_STORAGE;
    size_t size = 0;
    char *data = load_record_payload(id, &size);
    demo_index_t *next = copy_index();
    if (!data || !next) { epd_app_free(data); epd_app_free(next); return EPD_AI_STORAGE; }
    memset(data + offsetof(demo_record_t, title), 0, DEMO_TITLE_SIZE);
    strcpy(data + offsetof(demo_record_t, title), title);
    summary_from_payload(&next->items[i], data, true, current_utc_or_zero());
    bool ok = persist_payload(id, data, size, next);
    if (ok)
    {
        lock();
        if (id == state->record->id)
        {
            memset(state->record->title, 0, sizeof(state->record->title));
            strcpy(state->record->title, title);
            state->index = *next;
            state->save_ok = true;
            publish_locked();
        }
        else
        {
            state->index = *next;
            changed();
        }
        unlock();
    }
    epd_app_free(data); epd_app_free(next); return ok ? EPD_AI_OK : EPD_AI_STORAGE;
}
static bool remove_session_file(demo_id_t id)
{
    char path[STORAGE_PATH_MAX], extra[STORAGE_PATH_MAX + 4]; path_for(path, id);
    storage_lock();
    bool ok = storage_valid();
    if (ok)
    {
        const char *suffixes[] = {".old", ".tmp", ""};
        for (unsigned i = 0; i < 3; ++i)
        {
            snprintf(extra, sizeof(extra), "%s%s", path, suffixes[i]);
            if (unlink(extra) && errno != ENOENT && errno != -ENOENT) { ok = false; break; }
        }
    }
    storage_unlock(); return ok;
}
static bool finish_index_persist(const demo_index_t *next)
{
    bool ok = persist(NULL, next);
    lock();
    state->save_ok = ok;
    if (!ok)
    {
        state->view.status = DEMO_FAILED;
        state->view.error = EPD_AI_STORAGE;
        dirty_locked();
    }
    else
    {
        if (state->view.error == EPD_AI_STORAGE) restore_status_locked();
        publish_locked();
    }
    unlock();
    return ok;
}
static epd_ai_error_t delete_session(demo_id_t id)
{
    int i = find_id(&state->index, id);
    if (i < 0) return EPD_AI_NOT_FOUND;
    demo_index_t *next = copy_index();
    if (!next) return EPD_AI_NO_MEMORY;
    memmove(&next->items[i], &next->items[i + 1], (next->count - (unsigned)i - 1) * sizeof(next->items[0]));
    --next->count;
    bool deleting_current = (id == state->record->id);
    char *replacement_payload = NULL;
    size_t replacement_size = 0;
    demo_id_t replacement_id = 0;
    if (deleting_current)
    {
        if (next->count)
        {
            next->current_id = next->items[0].id;
            replacement_payload = load_record_payload(next->current_id, &replacement_size);
            if (!replacement_payload) { epd_app_free(next); return EPD_AI_STORAGE; }
            summary_from_payload(&next->items[0], replacement_payload, true, 0);
        }
        else
        {
            if (next->next_id != UINT32_MAX) replacement_id = unused_id(next);
            if (!replacement_id) { epd_app_free(next); return EPD_AI_STORAGE; }
            next->current_id = replacement_id;
        }
    }
    /* The user explicitly confirmed this deletion. Free its storage before
     * writing the index, so a full volume can be recovered inside the app. */
    bool ok = remove_session_file(id);
    if (ok)
    {
        bool need_save_record = false;
        if (deleting_current)
        {
            lock();
            if (replacement_payload)
            {
                need_save_record = unpack_record_locked(state->record, replacement_payload, replacement_size);
                install_current_locked(next);
                if (need_save_record) dirty_locked();
            }
            else
            {
                /* Preserve selected profile/model when replacing the last session. */
                char keep_profile[EPD_AI_ID_SIZE], keep_pname[EPD_AI_NAME_SIZE], keep_model[EPD_AI_MODEL_SIZE];
                uint32_t keep_identity = state->record->identity;
                strcpy(keep_profile, state->record->profile);
                strcpy(keep_pname, state->record->profile_name);
                strcpy(keep_model, state->record->model);
                memset(state->record, 0, offsetof(demo_record_t, messages));
                state->record->id = replacement_id;
                state->record->status = DEMO_READY;
                state->record->identity = keep_identity;
                strcpy(state->record->profile, keep_profile);
                strcpy(state->record->profile_name, keep_pname);
                strcpy(state->record->model, keep_model);
                memset(&next->items[next->count], 0, sizeof(next->items[0]));
                summary(&next->items[next->count++], state->record, true, current_utc_or_zero());
                install_current_locked(next);
                dirty_locked();
                need_save_record = true;
            }
            unlock();
            epd_app_free(replacement_payload);
            replacement_payload = NULL;
        }
        else
        {
            lock();
            need_save_record = state->dirty;
            state->index = *next;
            if (need_save_record) dirty_locked();
            else changed();
            unlock();
        }
        ok = need_save_record ? save_current() : finish_index_persist(next);
    }
    epd_app_free(replacement_payload);
    epd_app_free(next); return ok ? EPD_AI_OK : EPD_AI_STORAGE;
}
static epd_ai_error_t prune_empty_sessions(void)
{
    if (!save_current()) return EPD_AI_STORAGE;
    demo_index_t *next = copy_index();
    if (!next) return EPD_AI_NO_MEMORY;

    uint32_t non_empty = 0;
    for (uint32_t i = 0; i < next->count; ++i)
        if (next->items[i].message_count > 0) ++non_empty;

    /* If all sessions are empty, retain current_id (or item 0) so 1 session remains. */
    demo_id_t keep_empty_id = non_empty ? 0 : (next->current_id ? next->current_id :
                              (next->count ? next->items[0].id : 0));
    uint32_t pruned = 0;
    bool current_removed = false;
    uint32_t dst = 0;
    for (uint32_t i = 0; i < next->count; ++i) {
        demo_summary_t item = next->items[i];
        bool is_empty = item.message_count == 0;
        if (is_empty && item.id != keep_empty_id) {
            if (remove_session_file(item.id)) {
                ++pruned;
                if (item.id == state->record->id) current_removed = true;
                continue;
            }
        }
        next->items[dst++] = item;
    }
    next->count = dst;

    if (!pruned) {
        epd_app_free(next);
        lock(); publish_notice_locked(DEMO_NOTICE_NO_EMPTY, 0); unlock();
        return EPD_AI_OK;
    }

    bool ok = true;
    if (current_removed && next->count) {
        next->current_id = next->items[0].id;
        size_t sz = 0;
        char *payload = load_record_payload(next->current_id, &sz);
        if (!payload) { epd_app_free(next); return EPD_AI_STORAGE; }
        summary_from_payload(&next->items[0], payload, true, 0);
        ok = persist(NULL, next);
        if (ok) {
            lock();
            bool normalized = unpack_record_locked(state->record, payload, sz);
            install_current_locked(next);
            if (normalized) dirty_locked();
            publish_notice_locked(DEMO_NOTICE_PRUNED_EMPTY, pruned);
            unlock();
            if (normalized) ok = save_current();
        }
        epd_app_free(payload);
    } else {
        lock();
        state->index = *next;
        publish_notice_locked(DEMO_NOTICE_PRUNED_EMPTY, pruned);
        unlock();
        ok = finish_index_persist(next);
    }
    epd_app_free(next);
    return ok ? EPD_AI_OK : EPD_AI_STORAGE;
}
static epd_ai_error_t clear_all_sessions(void)
{
    demo_index_t *next = copy_index();
    if (!next) return EPD_AI_NO_MEMORY;

    char keep_profile[EPD_AI_ID_SIZE], keep_pname[EPD_AI_NAME_SIZE], keep_model[EPD_AI_MODEL_SIZE];
    uint32_t keep_identity = 0;
    lock();
    strcpy(keep_profile, state->record->profile);
    strcpy(keep_pname, state->record->profile_name);
    strcpy(keep_model, state->record->model);
    keep_identity = state->record->identity;
    unlock();

    uint32_t removed = 0;
    for (uint32_t i = 0; i < next->count; ++i) {
        if (remove_session_file(next->items[i].id)) ++removed;
    }
    next->count = 0;
    demo_id_t new_id = (next->next_id != UINT32_MAX) ? unused_id(next) : 0;
    if (!new_id) { epd_app_free(next); return EPD_AI_STORAGE; }
    next->current_id = new_id;

    lock();
    memset(state->record, 0, offsetof(demo_record_t, messages));
    state->record->id = new_id;
    state->record->status = DEMO_READY;
    state->record->identity = keep_identity;
    strcpy(state->record->profile, keep_profile);
    strcpy(state->record->profile_name, keep_pname);
    strcpy(state->record->model, keep_model);
    memset(&next->items[0], 0, sizeof(next->items[0]));
    summary(&next->items[0], state->record, true, current_utc_or_zero());
    next->count = 1;
    install_current_locked(next);
    dirty_locked();
    publish_notice_locked(DEMO_NOTICE_CLEARED_ALL, removed);
    unlock();
    epd_app_free(next);
    return save_current() ? EPD_AI_OK : EPD_AI_STORAGE;
}

static size_t utf8_prefix(const char *text, size_t size, size_t capacity)
{
    size_t n = size < capacity ? size : capacity;
    if (!n) return 0;
    size_t start = n - 1;
    while (start && ((unsigned char)text[start] & 0xc0) == 0x80) --start;
    unsigned char lead = (unsigned char)text[start];
    size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    return start + width > n ? start : n;
}
/* Caller owns the short state lock; history text is append-only. */
static saved_message_t *append_message(demo_role_t role, const char *text, size_t size, bool complete)
{
    demo_record_t *r = state->record;
    if (r->count >= DEMO_MAX_MESSAGES || size >= TEXT_BYTES - r->used) return NULL;
    saved_message_t *m = &r->messages[r->count++]; memset(m, 0, sizeof(*m));
    m->role = role; m->complete = complete; m->offset = r->used; m->length = (uint32_t)size;
    m->revision = ++state->message_revision;
    if (size) memcpy(r->text + r->used, text, size);
    r->used += (uint32_t)size; r->text[r->used++] = 0;
    return m;
}
static bool speech_chunk_has_boundary(const char *msg, size_t old_len, size_t new_len)
{
    if (old_len > 0 && new_len > old_len) {
        unsigned char prev = (unsigned char)msg[old_len - 1];
        unsigned char cur = (unsigned char)msg[old_len];
        if ((prev == '.' || prev == '!' || prev == '?') &&
            (cur == ' ' || cur == '\t' || cur == '\r' || cur == '\n'))
            return true;
    }
    for (size_t i = old_len; i < new_len; ++i) {
        unsigned char c = (unsigned char)msg[i];
        if (c == '\n' || c == '.' || c == '!' || c == '?') return true;
        if (i >= 2) {
            unsigned char b0 = (unsigned char)msg[i - 2];
            unsigned char b1 = (unsigned char)msg[i - 1];
            /* UTF-8: 。(E3 80 82), ！(EF BC 81), ？(EF BC 9F) */
            if ((b0 == 0xE3 && b1 == 0x80 && c == 0x82) ||
                (b0 == 0xEF && b1 == 0xBC && (c == 0x81 || c == 0x9F)))
                return true;
        }
    }
    return false;
}
static void speech_wake_active_locked(bool immediate)
{
    if (!state->view.speech.output_active && !(state->read_commands & READ_START)) return;
    rt_tick_t now = rt_tick_get();
    if (!immediate && state->speech_wake_valid &&
        (int32_t)(now - state->speech_wake_tick) < (int32_t)rt_tick_from_millisecond(SPEECH_STREAM_WAKE_MS))
        return;
    state->speech_wake_tick = now;
    state->speech_wake_valid = true;
    rt_event_send(&state->speech_wakeup, 1);
}
static bool on_event(const epd_ai_event_t *event, void *user)
{
    (void)user;
    if (cancelled()) return false;
    if (event->kind == EPD_AI_EVENT_SEARCH_START || event->kind == EPD_AI_EVENT_SEARCH_DONE ||
        event->kind == EPD_AI_EVENT_SEARCH_ERROR) {
        lock();
        state->view.searching = event->kind == EPD_AI_EVENT_SEARCH_START;
        if (event->kind == EPD_AI_EVENT_SEARCH_DONE) {
            state->search_succeeded = true;
            state->view.search_failed = false;
        } else if (event->kind == EPD_AI_EVENT_SEARCH_ERROR && !state->search_succeeded) {
            state->view.search_failed = true;
        }
        changed(); unlock(); return true;
    }
    if (event->kind == EPD_AI_EVENT_TOOL_START) {
        lock();
        chat_tools_status_text(event->tool_name,
                               state->ui_cache.locale[0] ? state->ui_cache.locale : "zh_cn",
                               state->view.tool_status, sizeof(state->view.tool_status));
        changed(); unlock(); return true;
    }
    if (event->kind != EPD_AI_EVENT_TEXT) return true;
    lock();
    demo_record_t *r = state->record;
    saved_message_t *m = &r->messages[r->count - 1];
    if (event->text_size > EPD_AI_TEXT_LIMIT - m->length || event->text_size > TEXT_BYTES - r->used)
    { unlock(); return false; }
    if (event->text_size)
    {
        if (state->view.tool_status[0]) state->view.tool_status[0] = 0;
        size_t old_len = m->length;
        memcpy(r->text + m->offset + m->length, event->text, event->text_size);
        m->length += (uint32_t)event->text_size; r->used += (uint32_t)event->text_size;
        r->text[r->used - 1] = 0; m->revision = ++state->message_revision;
        dirty_locked();
        speech_wake_active_locked(speech_chunk_has_boundary(r->text + m->offset, old_len, m->length));
    }
    unlock(); return true;
}
static void discard_context_before(uint32_t start)
{
    demo_record_t *r = state->record;
    r->context_start = start;
    uint32_t used = 0;
    for (uint32_t i = 0; i < r->count; ++i)
    {
        saved_message_t *m = &r->messages[i];
        if (i < start) m->native_length = 0;
        if (m->native_length) memmove(r->native + used, r->native + m->native_offset, m->native_length);
        m->native_offset = used; used += m->native_length;
    }
    r->native_used = used;
}
static size_t request_messages(epd_ai_message_t *input, uint32_t user_index)
{
    demo_record_t *r = state->record;
    size_t count = 0;
    uint32_t user = UINT32_MAX;
    for (uint32_t i = r->context_start; i < user_index; ++i)
    {
        const saved_message_t *m = &r->messages[i];
        if (m->role == DEMO_ROLE_USER) user = i;
        else if (user != UINT32_MAX && m->complete && m->native_length)
        {
            const saved_message_t *u = &r->messages[user];
            input[count++] = (epd_ai_message_t){.kind = EPD_AI_USER, .text = r->text + u->offset, .text_size = u->length};
            input[count++] = (epd_ai_message_t){.kind = EPD_AI_NATIVE_ASSISTANT,
                .native = r->native + m->native_offset, .native_size = m->native_length};
            user = UINT32_MAX;
        }
    }
    const saved_message_t *u = &r->messages[user_index];
    input[count++] = (epd_ai_message_t){.kind = EPD_AI_USER, .text = r->text + u->offset, .text_size = u->length};
    return count;
}
static void read_current_locked(void)
{
    demo_record_t *r = state->record;
    if (!state->view.auto_read || state->speech_unavailable || state->cancelled ||
        !state->busy || r->status != DEMO_RUNNING || !r->count) return;
    const saved_message_t *message = &r->messages[r->count - 1];
    if (message->role != DEMO_ROLE_ASSISTANT || message->complete) return;
    state->read_chat = r->id; state->read_message = r->count - 1;
    state->read_automatic = true;
    state->read_commands = (state->read_commands & READ_STOP) | READ_START;
    state->read_busy_retries = 0;
    state->speech_wake_valid = false;
    rt_event_send(&state->speech_wakeup, 1);
}

/* ---------- UI-Thread Hardware Sync for Tools ---------- */

static void ui_device_sync_on_ui_thread(epd_service_t *service)
{
#ifndef AI_DEMO_HOST_TEST
    if (!state) return;
    int op = UI_OP_NONE, bright = -1, mode = -1;
    if (rt_mutex_take(state->lock, 0) != RT_EOK) {
        if (service) epd_service_ui_request(service, 10);
        return;
    }
    if (state->ui_op_pending) {
        op = state->ui_op_kind;
        bright = state->ui_op_brightness;
        mode = state->ui_op_mode;
    }
    unlock();

    bool op_ok = true;
    if (op == UI_OP_SET_FRONTLIGHT) {
        if (bright >= 0 && bright <= 100) op_ok = frontlight_commit((uint8_t)bright) && op_ok;
        if (mode >= 0 && mode < FRONTLIGHT_MODE_COUNT) op_ok = frontlight_set_mode((frontlight_mode_t)mode) && op_ok;
    }

    epd_app_status_t app_st = {0};
    epd_app_status(&app_st);
    frontlight_snapshot_t fl = {0};
    frontlight_get(&fl);
    const char *loc = epd_locale_get();

    if (rt_mutex_take(state->lock, RT_WAITING_FOREVER) == RT_EOK) {
        state->ui_cache.valid = true;
        state->ui_cache.battery_percent = app_st.battery_percent;
        state->ui_cache.frontlight_available = fl.available && fl.initialized;
        state->ui_cache.frontlight_mode_available = fl.mode_available;
        state->ui_cache.frontlight_percent = fl.output_valid ? fl.output_percent : fl.committed_percent;
        state->ui_cache.frontlight_mode = (uint8_t)fl.mode;
        snprintf(state->ui_cache.locale, sizeof(state->ui_cache.locale), "%s", (loc && *loc) ? loc : "zh_cn");
        if (op != UI_OP_NONE && state->ui_op_pending) {
            state->ui_op_ok = op_ok;
            state->ui_op_pending = false;
            state->ui_op_kind = UI_OP_NONE;
            rt_event_send(&state->ui_op_done, 1);
        }
        unlock();
    }
#else
    (void)service;
#endif
}

static bool run_ui_device_op(int kind, int brightness, int mode, chat_ui_device_state_t *out)
{
#ifdef AI_DEMO_HOST_TEST
    lock();
    if (kind == UI_OP_SET_FRONTLIGHT) {
        if (brightness >= 0 && brightness <= 100) state->ui_cache.frontlight_percent = (uint8_t)brightness;
        if (mode >= 0 && mode < 3) state->ui_cache.frontlight_mode = (uint8_t)mode;
    }
    if (out) *out = state->ui_cache;
    bool ok = state->ui_cache.valid;
    unlock();
    return ok;
#else
    if (!state || !state->service) return false;
    lock();
    state->ui_op_kind = kind;
    state->ui_op_brightness = brightness;
    state->ui_op_mode = mode;
    state->ui_op_ok = false;
    state->ui_op_pending = true;
    rt_uint32_t dummy = 0;
    (void)rt_event_recv(&state->ui_op_done, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR, 0, &dummy);
    epd_service_t *svc = state->service;
    unlock();

    bool completed = false;
    for (unsigned step = 0; step < 15 && !cancelled(); ++step) {
        epd_service_ui_request(svc, 0);
        rt_uint32_t recv = 0;
        if (rt_event_recv(&state->ui_op_done, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                          rt_tick_from_millisecond(100), &recv) == RT_EOK) {
            completed = true;
            break;
        }
    }

    lock();
    bool ok = completed ? state->ui_op_ok : (kind == UI_OP_READ_STATUS && state->ui_cache.valid);
    if (!completed) {
        state->ui_op_pending = false;
        state->ui_op_kind = UI_OP_NONE;
    }
    if (out) *out = state->ui_cache;
    unlock();
    return ok;
#endif
}

static bool tool_read_ui_state(void *user, chat_ui_device_state_t *out)
{
    (void)user;
    return run_ui_device_op(UI_OP_READ_STATUS, -1, -1, out);
}

static bool tool_set_frontlight(void *user, int brightness, int mode, chat_ui_device_state_t *out)
{
    (void)user;
    return run_ui_device_op(UI_OP_SET_FRONTLIGHT, brightness, mode, out);
}

static bool tool_cancelled_cb(void *user)
{
    (void)user;
    return cancelled();
}

static void free_tool_rounds(tool_round_t *rounds, size_t count)
{
    if (!rounds) return;
    for (size_t i = 0; i < count; ++i) {
        epd_app_free(rounds[i].native);
        for (size_t k = 0; k < EPD_AI_MAX_TOOLS; ++k) {
            epd_app_free(rounds[i].call_ids[k]);
            epd_app_free(rounds[i].outputs[k]);
        }
    }
    epd_app_free(rounds);
}

static void rollback_trailing_assistant_locked(uint32_t user_index)
{
    demo_record_t *r = state->record;
    if (user_index >= r->count) return;
    r->count = user_index + 1;
    r->used = r->messages[user_index].offset + r->messages[user_index].length + 1;
    if (r->used > 0 && r->used <= TEXT_BYTES) r->text[r->used - 1] = 0;
    uint32_t native_used = 0;
    for (uint32_t i = 0; i < r->count; ++i) {
        if (r->messages[i].native_length) {
            uint32_t end = r->messages[i].native_offset + r->messages[i].native_length;
            if (end > native_used) native_used = end;
        }
    }
    r->native_used = native_used;
    if (r->context_start > r->count) r->context_start = 0;
}

static epd_ai_error_t generate(const char *text, bool retry, demo_failure_t *failure)
{
    demo_record_t *r = state->record;
    failure_stage(failure, DEMO_PHASE_PRECHECK, "precheck");
    if (cancelled()) return EPD_AI_CANCELLED;
    if (!r->id) return EPD_AI_INVALID;
    failure_stage(failure, DEMO_PHASE_PRECHECK, "selection");
    if (!r->profile[0] || !r->model[0]) return EPD_AI_UNAUTHORIZED;
    failure_stage(failure, DEMO_PHASE_PRECHECK, "retry");
    uint32_t user_index = r->count;
    if (retry)
    {
        if (!r->count) return EPD_AI_INVALID;
        if (r->messages[r->count - 1].role == DEMO_ROLE_ASSISTANT && r->messages[r->count - 1].complete)
            return EPD_AI_INVALID;
        while (user_index && r->messages[user_index - 1].role != DEMO_ROLE_USER) --user_index;
        if (!user_index) return EPD_AI_INVALID;
        --user_index;
    }
    size_t size = retry ? 0 : strlen(text);
    failure_stage(failure, DEMO_PHASE_PRECHECK, "capacity");
    /* If retrying a failed/cancelled assistant reply, reclaim its incomplete slot first. */
    if (retry && r->count > user_index + 1) {
        lock();
        rollback_trailing_assistant_locked(user_index);
        dirty_locked();
        unlock();
    }
    if (r->count + (retry ? 1u : 2u) > DEMO_MAX_MESSAGES ||
        size + (retry ? 0u : 1u) + EPD_AI_TEXT_LIMIT + 1 > TEXT_BYTES - r->used) return EPD_AI_LIMIT;
    epd_ai_profile_t profile;
    const epd_ai_model_t *model = NULL;
    failure_stage(failure, DEMO_PHASE_PRECHECK, "profile");
    epd_ai_error_t error = epd_ai_profile_get(state->service, r->profile, &profile);
    if (error != EPD_AI_OK) return error;
    failure_stage(failure, DEMO_PHASE_PRECHECK, "identity");
    if (r->count && r->identity != profile.identity_revision) {
        failure->reason = DEMO_REASON_SERVICE_CHANGED;
        return EPD_AI_INVALID;
    }
    failure_stage(failure, DEMO_PHASE_PRECHECK, "model");
    error = select_model(&profile, r->model, &model);
    if (error != EPD_AI_OK) return error;

    failure_stage(failure, DEMO_PHASE_PRECHECK, "allocate");
    const size_t max_input = DEMO_MAX_MESSAGES + DEMO_MAX_TOOL_ROUNDS * (1u + EPD_AI_MAX_TOOLS);
    epd_ai_message_t *input = worker_alloc(sizeof(*input) * max_input);
    char *instructions = worker_alloc(CHAT_INSTRUCTIONS_MAX);
    tool_round_t *rounds = worker_alloc(sizeof(*rounds) * DEMO_MAX_TOOL_ROUNDS);
    if (!input || !instructions || !rounds) {
        epd_app_free(input); epd_app_free(instructions); epd_app_free(rounds);
        return cancelled() ? EPD_AI_CANCELLED : EPD_AI_NO_MEMORY;
    }
    memset(rounds, 0, sizeof(*rounds) * DEMO_MAX_TOOL_ROUNDS);

    lock();
    r->identity = profile.identity_revision;
    if (!retry)
    {
        append_message(DEMO_ROLE_USER, text, size, true);
        if (!r->title[0])
        { size_t n = utf8_prefix(text, size, sizeof(r->title) - 1); memcpy(r->title, text, n); r->title[n] = 0; }
        if (!strcmp(state->view.draft, text))
        { state->view.draft[0] = 0; ++state->draft_revision; }
    }
    append_message(DEMO_ROLE_ASSISTANT, "", 0, false);
    r->status = DEMO_RUNNING; r->error = EPD_AI_OK;
    read_current_locked();
    state->view.searching = state->view.search_failed = state->search_succeeded = false;
    state->view.tool_status[0] = 0;
    bool web_search = state->view.web_search;
    char locale[16];
    snprintf(locale, sizeof(locale), "%s", state->ui_cache.locale[0] ? state->ui_cache.locale : "zh_cn");
    memset(&r->failure, 0, sizeof(r->failure));
    dirty_locked(); unlock();

    /* Persist the accepted question before starting its non-idempotent POST. */
    failure_stage(failure, DEMO_PHASE_SAVE, "save");
    if (!save_current()) {
        free_tool_rounds(rounds, DEMO_MAX_TOOL_ROUNDS);
        epd_app_free(instructions); epd_app_free(input);
        return EPD_AI_STORAGE;
    }

    bool use_tools = (model->capabilities & EPD_AI_CAP_TOOLS) != 0;
    size_t tool_def_count = 0;
    const epd_ai_tool_t *tool_defs = use_tools ? chat_tools_definitions(&tool_def_count) : NULL;
    size_t instr_len = chat_tools_build_instructions(instructions, CHAT_INSTRUCTIONS_MAX,
                                                     locale, use_tools, web_search);

    size_t base_count = request_messages(input, user_index);
    size_t history_skip = 0;
    size_t active_tail = 0;
    size_t round_count = 0;
    epd_ai_result_t result = {0};

    chat_tool_ctx_t tool_ctx = {
        .service = state->service,
        .read_ui_state = tool_read_ui_state,
        .set_frontlight = tool_set_frontlight,
        .cancelled = tool_cancelled_cb,
        .user = NULL
    };

    for (unsigned round = 0; round <= DEMO_MAX_TOOL_ROUNDS; ++round)
    {
        epd_ai_request_t request = {
            .struct_size = sizeof(request), .version = EPD_AI_VERSION,
            .profile_id = r->profile, .model = r->model,
            .instructions = instr_len ? instructions : NULL,
            .messages = input + history_skip,
            .message_count = (base_count - history_skip) + active_tail,
            .tools = use_tools ? tool_defs : NULL,
            .tool_count = use_tools ? tool_def_count : 0,
            .max_output_tokens = model->max_output_tokens,
            .stream = (model->capabilities & EPD_AI_CAP_STREAM) != 0,
            .format = EPD_AI_FORMAT_TEXT,
            .web_search = web_search
        };

        size_t encoded = 0;
        failure_stage(failure, DEMO_PHASE_MEASURE, "measure");
        do
        {
            if (cancelled()) { error = EPD_AI_CANCELLED; break; }
            error = epd_ai_request_measure(state->service, &request, 0, &encoded);
            if (error != EPD_AI_LIMIT || history_skip + 2 > base_count - 1) break;
            history_skip += 2;
            request.messages = input + history_skip;
            request.message_count = (base_count - history_skip) + active_tail;
        } while (true);

        memset(&result, 0, sizeof(result));
        if (error == EPD_AI_OK && !cancelled()) {
            failure_stage(failure, DEMO_PHASE_PERFORM, "perform");
            error = epd_ai_perform(state->service, &request, &state->cancel, on_event, NULL, &result);
            failure->http_status = result.http_status >= 100 && result.http_status <= 599 ? result.http_status : 0;
            failure->detail = result.detail; failure->tls_verify_flags = result.tls_verify_flags;
            char stage[DEMO_FAILURE_STAGE_SIZE];
            failure_token(stage, sizeof(stage), result.stage, sizeof(result.stage));
            if (stage[0]) memcpy(failure->stage, stage, strlen(stage) + 1);
            failure_token(failure->error_code, sizeof(failure->error_code), result.error_code, sizeof(result.error_code));
        }
        if (cancelled()) error = EPD_AI_CANCELLED;
        lock(); state->view.searching = false; changed(); unlock();

        bool wants_tools = (error == EPD_AI_OK && use_tools && result.complete && result.replayable &&
                            result.finish == EPD_AI_FINISH_TOOLS && result.tool_count > 0 &&
                            result.tool_count <= EPD_AI_MAX_TOOLS && result.native && result.native_size);
        if (!wants_tools) break;

        if (round >= DEMO_MAX_TOOL_ROUNDS) {
            failure->phase = DEMO_PHASE_RESPONSE;
            error = EPD_AI_INCOMPLETE;
            break;
        }

        /* Preflight request capacity BEFORE running side-effecting local tools. */
        input[base_count + active_tail] = (epd_ai_message_t){
            .kind = EPD_AI_NATIVE_ASSISTANT,
            .native = result.native, .native_size = result.native_size
        };
        size_t reserve = result.tool_count * (CHAT_TOOL_ENCODED_BUDGET + 160u);
        epd_ai_request_t preflight = request;
        preflight.messages = input + history_skip;
        preflight.message_count = (base_count - history_skip) + active_tail + 1u;
        failure_stage(failure, DEMO_PHASE_MEASURE, "tool-preflight");
        do {
            if (cancelled()) { error = EPD_AI_CANCELLED; break; }
            error = epd_ai_request_measure(state->service, &preflight, reserve, &encoded);
            if (error != EPD_AI_LIMIT || history_skip + 2 > base_count - 1) break;
            history_skip += 2;
            preflight.messages = input + history_skip;
            preflight.message_count = (base_count - history_skip) + active_tail + 1u;
        } while (true);
        if (error != EPD_AI_OK) break;

        /* Copy native envelope & call IDs into app PSRAM so epd_ai_result_clear()
         * frees platform AI pool memory cleanly before the next round. */
        tool_round_t *tr = &rounds[round_count++];
        tr->native = worker_alloc(result.native_size + 1u);
        if (!tr->native) { error = cancelled() ? EPD_AI_CANCELLED : EPD_AI_NO_MEMORY; break; }
        memcpy(tr->native, result.native, result.native_size);
        tr->native[result.native_size] = 0;
        tr->native_size = result.native_size;
        tr->tool_count = result.tool_count;

        for (size_t k = 0; k < result.tool_count; ++k) {
            if (cancelled()) { error = EPD_AI_CANCELLED; break; }
            const epd_ai_tool_call_t *tc = &result.tools[k];
            size_t id_len = tc->id ? strlen(tc->id) : 0;
            tr->call_ids[k] = worker_alloc(id_len + 1u);
            tr->outputs[k] = worker_alloc(CHAT_TOOL_OUTPUT_MAX + 1u);
            if (!tr->call_ids[k] || !tr->outputs[k]) {
                error = cancelled() ? EPD_AI_CANCELLED : EPD_AI_NO_MEMORY;
                break;
            }
            if (id_len) memcpy(tr->call_ids[k], tc->id, id_len);
            tr->call_ids[k][id_len] = 0;

            lock();
            chat_tools_status_text(tc->name, locale, state->view.tool_status, sizeof(state->view.tool_status));
            changed();
            unlock();

            bool tool_err = false;
            chat_tools_execute(&tool_ctx, tc->name, tc->arguments, tc->arguments_size,
                               tr->outputs[k], CHAT_TOOL_OUTPUT_MAX + 1u, &tool_err);
            tr->output_sizes[k] = strlen(tr->outputs[k]);
            tr->errors[k] = tool_err;
            rt_kprintf("[ai_demo] tool=%s err=%d out=%uB\n",
                       tc->name ? tc->name : "?", tool_err ? 1 : 0, (unsigned)tr->output_sizes[k]);
        }
        epd_ai_result_clear(&result);
        if (error != EPD_AI_OK || cancelled()) {
            if (cancelled()) error = EPD_AI_CANCELLED;
            break;
        }

        /* Append assistant tool-call envelope + tool results for next round. */
        input[base_count + active_tail++] = (epd_ai_message_t){
            .kind = EPD_AI_NATIVE_ASSISTANT,
            .native = tr->native, .native_size = tr->native_size
        };
        for (size_t k = 0; k < tr->tool_count; ++k) {
            input[base_count + active_tail++] = (epd_ai_message_t){
                .kind = EPD_AI_TOOL_RESULT,
                .call_id = tr->call_ids[k],
                .text = tr->outputs[k], .text_size = tr->output_sizes[k],
                .tool_error = tr->errors[k]
            };
        }

        /* If the tool-requesting round emitted preamble text, reset the bubble
         * cleanly so the final answer streams from offset 0 without mixing.
         * Also transition tool_status to "Analyzing results..." while waiting
         * for the model's next turn so it never appears stuck on the last tool. */
        lock();
        chat_tools_status_text(NULL, locale, state->view.tool_status, sizeof(state->view.tool_status));
        saved_message_t *am = &r->messages[r->count - 1];
        bool had_preamble = am->length > 0;
        if (had_preamble) {
            am->length = 0;
            r->used = am->offset + 1;
            r->text[am->offset] = 0;
            am->revision = ++state->message_revision;
            state->read_commands = READ_STOP;
            state->read_busy_retries = 0;
            rt_event_send(&state->speech_wakeup, 1);
            dirty_locked();
        } else {
            changed();
        }
        unlock();
        if (had_preamble) {
            lock(); read_current_locked(); unlock();
        }
    }

    lock();
    if (state->view.tool_status[0]) { state->view.tool_status[0] = 0; changed(); }
    unlock();

    saved_message_t *m = &r->messages[r->count - 1];
    if (result.text && result.text_size <= EPD_AI_TEXT_LIMIT &&
        result.text_size < TEXT_BYTES - m->offset && result.text_size >= m->length)
    {
        lock();
        memcpy(r->text + m->offset, result.text, result.text_size);
        m->length = (uint32_t)result.text_size; r->text[m->offset + m->length] = 0;
        r->used = m->offset + m->length + 1; m->revision = ++state->message_revision;
        dirty_locked(); unlock();
    }
    if (error == EPD_AI_OK && (!result.complete || !result.replayable ||
        result.finish != EPD_AI_FINISH_STOP || result.tool_count || !result.native || !result.native_size))
    {
        failure->phase = DEMO_PHASE_RESPONSE;
        error = EPD_AI_INCOMPLETE;
    }
    if (error == EPD_AI_OK && result.native_size > NATIVE_BYTES) {
        failure->phase = DEMO_PHASE_RESPONSE; error = EPD_AI_LIMIT;
    }
    if (error == EPD_AI_OK)
    {
        if (history_skip)
        {
            /* The request starts at a user message after whole completed turns. */
            for (uint32_t i = r->context_start; i <= user_index; ++i)
                if (r->text + r->messages[i].offset == input[history_skip].text)
                { discard_context_before(i); break; }
        }
        for (uint32_t i = r->context_start; result.native_size > NATIVE_BYTES - r->native_used && i < user_index; ++i)
            if (r->messages[i].native_length) discard_context_before(i + 1);
        m->native_offset = r->native_used; m->native_length = (uint32_t)result.native_size;
        memcpy(r->native + r->native_used, result.native, result.native_size);
        r->native_used += (uint32_t)result.native_size;
        lock(); m->complete = 1; m->revision = ++state->message_revision; dirty_locked(); speech_wake_active_locked(true); unlock();
    }
    epd_ai_result_clear(&result);
    free_tool_rounds(rounds, DEMO_MAX_TOOL_ROUNDS);
    epd_app_free(instructions);
    epd_app_free(input);
    return error;
}

static epd_ai_error_t regenerate_message(size_t msg_index, demo_failure_t *failure)
{
    lock();
    demo_record_t *r = state->record;
    if (!r->id || !r->count || msg_index >= r->count) { unlock(); return EPD_AI_INVALID; }
    if (!r->profile[0] || !r->model[0]) { unlock(); return EPD_AI_UNAUTHORIZED; }
    uint32_t user_idx = UINT32_MAX;
    if (r->messages[msg_index].role == DEMO_ROLE_USER) {
        user_idx = (uint32_t)msg_index;
    } else {
        for (size_t i = msg_index; i > 0; --i) {
            if (r->messages[i - 1].role == DEMO_ROLE_USER) {
                user_idx = (uint32_t)(i - 1);
                break;
            }
        }
    }
    if (user_idx == UINT32_MAX) { unlock(); return EPD_AI_INVALID; }

    /* Latest turn: replace assistant reply in-place cleanly. */
    bool is_latest_turn = true;
    for (uint32_t i = user_idx + 1; i < r->count; ++i) {
        if (r->messages[i].role == DEMO_ROLE_USER) { is_latest_turn = false; break; }
    }
    if (is_latest_turn) {
        state->read_commands = READ_STOP;
        state->read_busy_retries = 0;
        rt_event_send(&state->speech_wakeup, 1);
        rollback_trailing_assistant_locked(user_idx);
        r->status = DEMO_READY; r->error = EPD_AI_OK;
        memset(&r->failure, 0, sizeof(r->failure));
        dirty_locked();
        unlock();
        return generate("", true, failure);
    }

    /* Earlier turn: re-ask that user prompt as a fresh turn without erasing history. */
    const saved_message_t *u = &r->messages[user_idx];
    size_t len = u->length < DEMO_DRAFT_SIZE - 1 ? u->length : utf8_prefix(r->text + u->offset, u->length, DEMO_DRAFT_SIZE - 1);
    char *prompt = epd_app_alloc(len + 1u, EPD_APP_PSRAM);
    if (!prompt) { unlock(); return EPD_AI_NO_MEMORY; }
    memcpy(prompt, r->text + u->offset, len);
    prompt[len] = 0;
    unlock();

    epd_ai_error_t err = generate(prompt, false, failure);
    epd_app_free(prompt);
    return err;
}

static epd_ai_error_t save_message_to_note(size_t msg_index)
{
    char title[DEMO_TITLE_SIZE] = {0};
    char locale[16] = "zh_cn";
    char *content = NULL;

    lock();
    demo_record_t *r = state->record;
    if (msg_index < r->count && r->messages[msg_index].length > 0) {
        const saved_message_t *m = &r->messages[msg_index];
        content = epd_app_alloc(m->length + 1u, EPD_APP_PSRAM);
        if (content) {
            memcpy(content, r->text + m->offset, m->length);
            content[m->length] = 0;
        }
        /* Prefer preceding user prompt as note title; fall back to session title. */
        for (size_t i = msg_index; i > 0; --i) {
            if (r->messages[i - 1].role == DEMO_ROLE_USER && r->messages[i - 1].length > 0) {
                const saved_message_t *u = &r->messages[i - 1];
                size_t n = utf8_prefix(r->text + u->offset, u->length, sizeof(title) - 1);
                memcpy(title, r->text + u->offset, n);
                title[n] = 0;
                break;
            }
        }
        if (!title[0] && r->title[0]) snprintf(title, sizeof(title), "%s", r->title);
        if (state->ui_cache.locale[0]) snprintf(locale, sizeof(locale), "%s", state->ui_cache.locale);
    }
    unlock();

    if (!content) {
        lock(); publish_notice_locked(DEMO_NOTICE_NOTE_FAILED, 0); unlock();
        return EPD_AI_OK;
    }

    const char *notebook = !strcmp(locale, "en_us") ? "AI Chat" : "AI 对话";
    char err_code[32] = {0};
    bool ok = chat_notes_create(title[0] ? title : notebook, content, notebook,
                                NULL, 0, NULL, err_code, sizeof(err_code));
    epd_app_free(content);

    lock();
    if (ok) publish_notice_locked(DEMO_NOTICE_NOTE_SAVED, 1);
    else if (!strcmp(err_code, "sd_unavailable")) publish_notice_locked(DEMO_NOTICE_NOTE_NO_SD, 0);
    else publish_notice_locked(DEMO_NOTICE_NOTE_FAILED, 0);
    unlock();
    return EPD_AI_OK;
}

static bool missing_file(const char *path)
{
    struct stat info;
    return stat(path, &info) != 0 && (errno == ENOENT || errno == -ENOENT);
}
static bool prune_deleted_sessions(demo_index_t *index, bool *changed_index)
{
    char path[STORAGE_PATH_MAX];
    *changed_index = false;
    for (uint32_t i = 0; i < index->count;)
    {
        path_for(path, index->items[i].id);
        if (!storage_file_recover(path)) return false;
        if (!missing_file(path)) { ++i; continue; }
        memmove(&index->items[i], &index->items[i + 1],
                (index->count - i - 1) * sizeof(index->items[0]));
        --index->count; *changed_index = true;
    }
    if (find_id(index, index->current_id) < 0)
        index->current_id = index->count ? index->items[0].id : 0;
    return true;
}
static void initialize_storage(void)
{
    char path[STORAGE_PATH_MAX];
    storage_lock();
    state->session = storage_card_session();
    state->storage_bound = storage_app_path(path, sizeof(path), "ai_demo", STORAGE_APP_DATA, "sessions.idx");
    if (state->storage_bound)
    {
        const char *root = storage_path_root(path);
        state->volume = root && !strcmp(root, STORAGE_SD_ROOT) ? STORAGE_SD : STORAGE_FLASH;
        char *slash = strrchr(path, '/');
        if (!slash || (size_t)(slash - path) >= sizeof(state->directory)) state->storage_bound = false;
        else { memcpy(state->directory, path, (size_t)(slash - path)); state->directory[slash - path] = 0; }
    }
    bool migrated = false;
    bool loaded = storage_valid() && load_index(path, &state->index, &migrated);
    bool pruned = false;
    if (loaded && !prune_deleted_sessions(&state->index, &pruned)) loaded = false;
    bool missing = storage_valid() && !loaded && missing_file(path);
    storage_unlock();
    epd_ai_error_t error = EPD_AI_OK;
    if (loaded && state->index.count)
    {
        size_t size = 0;
        char *data = load_record_payload(state->index.current_id, &size);
        if (data) {
            lock();
            bool normalized = unpack_record_locked(state->record, data, size);
            install_current_locked(&state->index);
            if (pruned || normalized || migrated) dirty_locked();
            unlock();
            epd_app_free(data);
            if ((pruned || normalized || migrated) && !save_current()) error = EPD_AI_STORAGE;
        } else error = EPD_AI_STORAGE;
    }
    else if (loaded || missing)
    {
        if (missing) { memset(&state->index, 0, sizeof(state->index)); state->index.next_id = 1; }
        error = new_session("", "");
    }
    else { state->readonly = true; error = EPD_AI_STORAGE; }
    epd_ai_error_t profiles_error = refresh_profiles();
    if (error == EPD_AI_OK && profiles_error != EPD_AI_OK) error = profiles_error;
    lock(); state->ready = true; publish_locked(); unlock();
    if (error != EPD_AI_OK) status(DEMO_FAILED, error);
    else if (state->view.status == DEMO_LOADING) status(DEMO_READY, EPD_AI_OK);
}
static epd_ai_error_t execute(const command_t *command, demo_failure_t *failure)
{
    switch (command->kind)
    {
    case DEMO_REFRESH: return refresh_profiles();
    case DEMO_SAVE: return save_current() ? EPD_AI_OK : EPD_AI_STORAGE;
    case DEMO_NEW: return new_session(state->record->profile, state->record->model);
    case CMD_NEW_WITH: return new_session(command->profile, command->model);
    case CMD_OPEN: return open_session(command->id);
    case CMD_DELETE: return delete_session(command->id);
    case CMD_PRUNE_EMPTY: return prune_empty_sessions();
    case CMD_CLEAR_ALL: return clear_all_sessions();
    case CMD_RENAME: return rename_session(command->id, command->text);
    case CMD_SAVE_NOTE: return save_message_to_note(command->id);
    case CMD_REGENERATE: return regenerate_message(command->id, failure);
    case CMD_SELECT:
    {
        if (state->record->count) return EPD_AI_INVALID;
        epd_ai_error_t error = set_selection(state->record, command->profile, command->model);
        if (error == EPD_AI_OK)
        {
            lock(); state->record->status = DEMO_READY; state->record->error = EPD_AI_OK;
            memset(&state->record->failure, 0, sizeof(state->record->failure));
            dirty_locked(); unlock();
        }
        return error;
    }
    case CMD_SEND: return generate(command->text, false, failure);
    case DEMO_RETRY:
    {
        demo_record_t *r = state->record;
        if (r->count && ((r->messages[r->count - 1].role == DEMO_ROLE_ASSISTANT &&
                          !r->messages[r->count - 1].complete) ||
                         r->messages[r->count - 1].role == DEMO_ROLE_USER))
            return generate("", true, failure);
        char draft[DEMO_DRAFT_SIZE];
        lock(); strcpy(draft, state->view.draft); unlock();
        return draft[0] ? generate(draft, false, failure) : generate("", true, failure);
    }
    default: return EPD_AI_INVALID;
    }
}
/* Process one queued command or one due persistence barrier. */
static bool worker_step(void)
{
    lock();
    bool queued = state->queued, flushing = state->flush_pending;
    bool draft_due = state->draft_pending && (int32_t)(rt_tick_get() - state->draft_deadline) >= 0;
    if (queued) state->queued = false;
    if (flushing || queued || draft_due) state->draft_pending = false;
    unlock();
    if (!queued && !flushing && !draft_due) return false;
    if (queued)
    {
        bool generation = state->command.kind == CMD_SEND || state->command.kind == DEMO_RETRY ||
                          state->command.kind == CMD_REGENERATE;
        if (generation) { epd_ai_cancel_init(&state->cancel); status(DEMO_RUNNING, EPD_AI_OK); }
        demo_failure_t failure = {0};
        epd_ai_error_t error = execute(&state->command, &failure);
        if (generation)
        {
            if (error == EPD_AI_OK) memset(&failure, 0, sizeof(failure));
            else {
                failure.status = error;
                if (failure.reason == DEMO_REASON_NONE) failure.reason = failure_reason(error);
                log_failure(&failure);
            }
            lock();
            state->record->status = error == EPD_AI_OK ? DEMO_DONE : DEMO_FAILED;
            state->record->error = error;
            state->record->failure = failure;
            restore_status_locked();
            dirty_locked();
            speech_wake_active_locked(true);
            unlock();
        }
        else if (error != EPD_AI_OK) status(DEMO_FAILED, error);
        else if (state->command.kind == DEMO_REFRESH || state->command.kind == CMD_SELECT ||
                 state->command.kind == DEMO_SAVE || state->command.kind == CMD_SAVE_NOTE ||
                 state->command.kind == CMD_PRUNE_EMPTY || state->command.kind == CMD_CLEAR_ALL)
        {
            lock(); restore_status_locked(); changed(); unlock();
        }
    }
    save_current();
    lock();
    if (queued) {
        state->busy = state->view.busy = false;
        speech_wake_active_locked(true);
    }
    if (flushing || state->flush_pending) state->flush_pending = false;
    changed(); unlock();
    return true;
}
static bool speech_source(void *user, uint32_t chat, uint32_t message, char *text,
                          size_t capacity, size_t *bytes, bool *finished)
{
    (void)user;
    lock();
    demo_record_t *r = state->record;
    bool valid = r->id == chat && message < r->count && r->messages[message].role == DEMO_ROLE_ASSISTANT;
    if (valid) {
        const saved_message_t *m = &r->messages[message];
        valid = m->length < capacity;
        if (valid) {
            *bytes = m->length; memcpy(text, r->text + m->offset, *bytes); text[*bytes] = 0;
            *finished = m->complete || (r->status != DEMO_RUNNING && !state->busy);
        }
    }
    unlock(); return valid;
}
static bool speech_state_stopping(epd_speech_state_t s)
{
    return s == EPD_SPEECH_STOPPING || s == EPD_SPEECH_COMPLETED ||
           s == EPD_SPEECH_STOPPED || s == EPD_SPEECH_FAILED;
}
static bool speech_step(void)
{
    lock();
    if (state->idle_stopping) { unlock(); return false; }
    state->speech_busy = true;
    chat_speech_t *speech = state->speech;
    speech->owner = state->service;
    uint32_t commands = state->read_commands;
    bool was_active = commands || state->view.speech.output_active;
    uint32_t chat = state->read_chat, message = state->read_message;
    bool automatic = state->read_automatic;
    state->read_commands &= ~(READ_STOP | READ_PAUSE_TOGGLE);
    bool active = speech->view.output_active;
    bool stopping = active && speech_state_stopping(speech->view.output.state);
    bool same_target = active && speech->chat == chat && speech->message == message;
    bool already_reading = (commands & READ_START) && !(commands & READ_STOP) &&
                           same_target && !stopping;
    bool stop = (commands & READ_STOP) ||
                ((commands & READ_START) && active && !same_target && !stopping);
    bool start = (commands & READ_START) && !active;
    if (start || already_reading) state->read_commands &= ~READ_START;
    if ((commands & READ_STOP) && !(commands & READ_START)) state->read_busy_retries = 0;
    unlock();
    if (stop)
        chat_speech_stop_reading(speech);
    else if (commands & READ_PAUSE_TOGGLE)
        chat_speech_pause_toggle(speech);
    bool busy_retry = false;
    if (start) {
        chat_speech_read(speech, chat, message, automatic);
        busy_retry = !speech->view.output_active && speech->view.output_error == EPD_SPEECH_BUSY;
    }
    chat_speech_step(speech);
    chat_speech_view_t view = speech->view;
    uint32_t active_chat = view.output_active ? speech->chat : 0;
    uint32_t active_msg = view.output_active ? speech->message : 0;
    lock();
    epd_service_t *owner = state->service;
    bool reap_wake = false;
    if (busy_retry) {
        if (!state->idle_stopping && owner && !epd_service_cancelled(owner) &&
            !(state->read_commands & (READ_STOP | READ_START)) &&
            state->read_chat == chat && state->read_message == message &&
            state->read_automatic == automatic &&
            state->read_busy_retries < READ_BUSY_RETRY_MAX) {
            ++state->read_busy_retries;
            state->read_commands |= READ_START;
            speech->view.output_error = EPD_SPEECH_OK;
            view.output_error = EPD_SPEECH_OK;
            reap_wake = true;
        } else {
            state->read_busy_retries = 0;
            if (state->read_commands & (READ_STOP | READ_START)) {
                speech->view.output_error = EPD_SPEECH_OK;
                view.output_error = EPD_SPEECH_OK;
            }
        }
    } else if (start) {
        state->read_busy_retries = 0;
    }
    /* Speech controls/notices have their own UI comparison, separate from the
     * conversation revision that triggers message layout. */
    bool ui_changed =
        state->view.speech.output_active != view.output_active ||
        state->view.speech.output_error != view.output_error ||
        state->view.speech.output.session != view.output.session ||
        state->view.speech.output.state != view.output.state ||
        state->view.speech.output.error != view.output.error ||
        state->view.speech.output.reason != view.output.reason ||
        state->view.speech_chat != active_chat ||
        state->view.speech_message != active_msg;
    state->view.speech = view;
    state->view.speech_chat = active_chat;
    state->view.speech_message = active_msg;
    state->speech_busy = false;
    settle_work_locked();
    bool pending = view.output_active || state->read_commands != 0;
    bool finished = was_active && !pending;
    unlock();
    if ((ui_changed || reap_wake || finished) && owner) epd_service_ui_request(owner, 0);
    if (finished && owner) epd_service_wake(owner);
    return pending;
}
static void speech_run(void *parameter)
{
    epd_service_t *owner = parameter;
    while (!epd_service_cancelled(owner))
    {
        rt_int32_t timeout = speech_step() ? rt_tick_from_millisecond(100) : RT_WAITING_FOREVER;
        rt_uint32_t received;
        rt_event_recv(&state->speech_wakeup, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                      timeout, &received);
    }
    chat_speech_dispose(state->speech);
    /* Owner stop suppresses events; the platform retains the service until
     * teardown ends. No platform work borrows this controller or its hooks. */
}
static void speech_cleanup(struct rt_thread *thread)
{
    (void)thread; state->speech_done = true;
}
static bool speech_start_worker(epd_service_t *service)
{
    state->speech_stack = epd_app_alloc(SPEECH_STACK_BYTES, EPD_APP_PSRAM);
    if (!state->speech_stack) return false;
    int result = rt_thread_init(&state->speech_thread, "ai_read", speech_run, service,
                               state->speech_stack, SPEECH_STACK_BYTES, 21, 10);
    if (result == RT_EOK) {
        state->speech_done = false;
        state->speech_thread.cleanup = speech_cleanup;
        result = rt_thread_startup(&state->speech_thread);
        if (result != RT_EOK) rt_thread_detach(&state->speech_thread);
    }
    if (result != RT_EOK) { epd_app_free(state->speech_stack); state->speech_stack = NULL; return false; }
    state->speech_started = true; return true;
}
static void speech_join(void)
{
    if (!state->speech_started) return;
    rt_event_send(&state->speech_wakeup, 1);
    for (;;) {
        rt_base_t level = rt_hw_interrupt_disable();
        bool closed = state->speech_done;
        rt_hw_interrupt_enable(level);
        if (closed) break;
        rt_thread_mdelay(1);
    }
    epd_app_free(state->speech_stack); state->speech_stack = NULL; state->speech_started = false;
}
static void run(epd_service_t *service)
{
    if (!state) return;
    lock(); state->service = service; unlock();
    while (!epd_service_cancelled(service)) {
        lock(); bool accepted = app_work_acquire(&state->work, service); unlock();
        if (accepted) break;
        epd_service_wait(service, RT_WAITING_FOREVER);
    }
    if (!epd_service_cancelled(service)) initialize_storage();
    if (!epd_service_cancelled(service) && !speech_start_worker(service)) {
        lock(); state->speech_unavailable = true;
        state->view.speech.output_error = EPD_SPEECH_NO_MEMORY;
        changed(); unlock();
    }
    while (!epd_service_cancelled(service))
    {
        lock(); state->worker_active = true; unlock();
        worker_step();
        lock();
        state->worker_active = false;
        bool pending = state->queued || state->flush_pending;
        rt_int32_t timeout = RT_WAITING_FOREVER;
        if (!pending && state->draft_pending)
        {
            timeout = (rt_int32_t)(state->draft_deadline - rt_tick_get());
            if (timeout <= 0) pending = true;
        }
        settle_work_locked();
        unlock();
        if (!pending) epd_service_wait(service, timeout);
    }
    /* A queued send has not posted yet; its accepted input is still a draft. */
    lock(); state->cancelled = true; state->queued = false; unlock();
    speech_join();
    save_current();
    lock(); state->busy = state->view.busy = false; app_work_release(&state->work); changed(); unlock();
    epd_service_sleep_release(service);
}
static bool flush(void)
{
    if (!demo_ui_flush()) return false;
    if (!state) return true;
    if (rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    /* ui_process() clears state->ready right before calling app_service_stop("ai_demo")
     * during idle_stopping. Allow the post-worker dirty barrier to succeed once
     * idle_stopping has been entered cleanly with no pending work or unsaved changes. */
    bool ok = (state->ready || state->idle_stopping) && !state->busy && !state->queued &&
              !state->flush_pending && !state->dirty && state->save_ok;
    bool wake = false;
    if (!ok && !state->flush_pending && state->service && app_work_cleanup_acquire(&state->work, state->service))
    {
        state->flushing = state->flush_pending = state->cancelled = true;
        wake = true;
    }
    epd_service_t *service = state->service;
    unlock();
    if (wake) { epd_ai_cancel(&state->cancel); epd_service_wake(service); }
    return ok;
}
static bool ui_process(epd_service_t *service, bool stopping)
{
    if (!stopping) {
        epd_service_ui_watch(service, EPD_SERVICE_UI_DISPLAY | EPD_SERVICE_UI_SETTINGS);
        if (!state) return false;
        ui_device_sync_on_ui_thread(service);
        if (demo_ui_present()) { demo_ui_process(); return false; }
        if (rt_mutex_take(state->lock, 0) != RT_EOK) {
            epd_service_ui_request(service, 100); return false;
        }
        bool idle = state->ready && !state->busy && !state->queued &&
            !state->dirty && state->save_ok && !state->draft_pending &&
            !state->flush_pending && (!state->speech_started || !state->read_commands) &&
            !state->speech_busy && !state->view.speech.output_active && !state->ui_op_pending;
        if (idle) { state->idle_stopping = true; state->ready = false; }
        unlock();
        if (idle) app_service_stop("ai_demo");
        return false;
    }
    if (!state || !state->idle_stopping) demo_ui_release();
    if (state) {
        lock();
        if (state->ui_op_pending) {
            state->ui_op_pending = false;
            state->ui_op_ok = false;
            rt_event_send(&state->ui_op_done, 1);
        }
        state->service = NULL; state->retired = true;
        unlock();
    }
    return true;
}
const epd_background_t epd_app_background = {
    .run = run, .stack_size = 12288, .priority = 24, .ui_process = ui_process, .flush = flush
};

void demo_init(void)
{
    if (state) return;
    state = epd_app_alloc(sizeof(*state), EPD_APP_PSRAM);
    if (!state) return;
    memset(state, 0, sizeof(*state));
    state->record = epd_app_alloc(sizeof(*state->record), EPD_APP_PSRAM);
    state->speech = epd_app_alloc(sizeof(*state->speech), EPD_APP_PSRAM);
    state->lock = rt_mutex_create("ai_demo", RT_IPC_FLAG_PRIO);
    bool speech_ev = state->record && state->lock && state->speech &&
        rt_event_init(&state->speech_wakeup, "ai_read", RT_IPC_FLAG_FIFO) == RT_EOK;
    bool ui_ev = speech_ev &&
        rt_event_init(&state->ui_op_done, "ai_uiop", RT_IPC_FLAG_FIFO) == RT_EOK;
    if (!ui_ev)
    {
        if (speech_ev) rt_event_detach(&state->speech_wakeup);
        epd_app_free(state->record);
        epd_app_free(state->speech);
        if (state->lock) rt_mutex_delete(state->lock);
        epd_app_free(state); state = NULL; return;
    }
    memset(state->record, 0, sizeof(*state->record));
    state->record->status = DEMO_READY; state->view.status = DEMO_LOADING;
    state->save_ok = true; state->index.next_id = 1;
    state->ui_cache.battery_percent = -1;
    strcpy(state->ui_cache.locale, "zh_cn");
    chat_speech_hooks_t hooks = {speech_source, NULL};
    chat_speech_init(state->speech, NULL, &hooks);
    epd_ai_cancel_init(&state->cancel);
}
void demo_deinit(void)
{
    if (!state) return;
    chat_speech_dispose(state->speech); epd_app_free(state->speech);
    rt_event_detach(&state->ui_op_done);
    rt_event_detach(&state->speech_wakeup);
    rt_mutex_delete(state->lock); epd_app_free(state->record); epd_app_free(state); state = NULL;
}
bool demo_start(void)
{
    if (!state) return false;
    if (app_service_running("ai_demo"))
        return !state->idle_stopping && (!state->service || !epd_service_cancelled(state->service));
    if (state->retired) { demo_deinit(); demo_init(); if (!state) return false; }
    void *module = dlmodule_find("ai_demo");
    return module && app_service_start("ai_demo", &epd_app_background, module) != NULL;
}
void demo_ui_closed(void)
{
    if (state && state->service) epd_service_ui_request(state->service, 0);
}
epd_service_t *demo_owner(void)
{
    if (!state || rt_mutex_take(state->lock, 0) != RT_EOK) return NULL;
    epd_service_t *service = state->service; unlock(); return service;
}
static bool has_text(const char *text)
{
    if (!text) return false;
    for (; *text; ++text) if (!strchr(" \t\r\n", *text)) return true;
    return false;
}
static bool enqueue(int kind, demo_id_t id, const char *text, const char *profile, const char *model)
{
    if (!state || (text && strlen(text) >= DEMO_DRAFT_SIZE) ||
        (profile && strlen(profile) >= EPD_AI_ID_SIZE) || (model && strlen(model) >= EPD_AI_MODEL_SIZE) ||
        rt_mutex_take(state->lock, rt_tick_from_millisecond(20)) != RT_EOK) return false;
    bool accepted = state->ready && state->service && !state->busy && !state->queued &&
        !state->flush_pending && !state->readonly && !epd_service_cancelled(state->service);
    if (accepted && kind == CMD_SELECT && state->record->count)
    {
        accepted = false;
    }
    if (accepted && !app_work_acquire(&state->work, state->service)) accepted = false;
    if (accepted)
    {
        if (kind == DEMO_NEW || kind == CMD_NEW_WITH || kind == CMD_CLEAR_ALL ||
            (kind == CMD_OPEN && id != state->record->id) ||
            (kind == CMD_DELETE && id == state->record->id)) {
            state->read_commands = READ_STOP;
            state->read_busy_retries = 0;
            rt_event_send(&state->speech_wakeup, 1);
        }
        memset(&state->command, 0, sizeof(state->command));
        state->command.kind = kind; state->command.id = id;
        if (text) strcpy(state->command.text, text);
        if (profile) strcpy(state->command.profile, profile);
        if (model) strcpy(state->command.model, model);
        if (kind == CMD_SEND)
        {
            strcpy(state->view.draft, text); ++state->draft_revision; dirty_locked();
        }
        state->queued = state->busy = state->view.busy = true;
        state->flushing = state->cancelled = false;
        changed();
    }
    epd_service_t *service = state->service;
    unlock();
    if (accepted) epd_service_wake(service);
    return accepted;
}
bool demo_submit(demo_command_t command)
{
    if (command < DEMO_REFRESH || command > DEMO_RETRY) return false;
    return enqueue(command, 0, NULL, NULL, NULL);
}
bool demo_send(const char *text) { return has_text(text) && enqueue(CMD_SEND, 0, text, NULL, NULL); }
bool demo_open(demo_id_t id) { return id && enqueue(CMD_OPEN, id, NULL, NULL, NULL); }
bool demo_delete(demo_id_t id) { return id && enqueue(CMD_DELETE, id, NULL, NULL, NULL); }
bool demo_prune_empty(void) { return enqueue(CMD_PRUNE_EMPTY, 0, NULL, NULL, NULL); }
bool demo_clear_all(void) { return enqueue(CMD_CLEAR_ALL, 0, NULL, NULL, NULL); }
bool demo_rename(demo_id_t id, const char *title)
{
    return id && has_text(title) && strlen(title) < DEMO_TITLE_SIZE && enqueue(CMD_RENAME, id, title, NULL, NULL);
}
bool demo_regenerate(size_t message_index)
{
    return message_index < DEMO_MAX_MESSAGES && enqueue(CMD_REGENERATE, (demo_id_t)message_index, NULL, NULL, NULL);
}
bool demo_save_note(size_t message_index)
{
    return message_index < DEMO_MAX_MESSAGES && enqueue(CMD_SAVE_NOTE, (demo_id_t)message_index, NULL, NULL, NULL);
}
bool demo_read_message(size_t message_index)
{
    if (!state || rt_mutex_take(state->lock, rt_tick_from_millisecond(20)) != RT_EOK) return false;
    bool ok = state->ready && !state->speech_unavailable && state->service &&
              !epd_service_cancelled(state->service) &&
              message_index < state->record->count &&
              state->record->messages[message_index].role == DEMO_ROLE_ASSISTANT &&
              state->record->messages[message_index].length > 0;
    if (ok) {
        bool stopping = (state->read_commands & READ_STOP) != 0 ||
                        speech_state_stopping(state->view.speech.output.state);
        bool same_active = state->view.speech.output_active && !stopping &&
                           !(state->read_commands & READ_START) &&
                           state->view.speech_chat == state->record->id &&
                           state->view.speech_message == (uint32_t)message_index;
        if (same_active) {
            state->read_commands |= READ_PAUSE_TOGGLE;
        } else {
            if (!app_work_acquire(&state->work, state->service)) {
                unlock(); return false;
            }
            state->read_chat = state->record->id;
            state->read_message = (uint32_t)message_index;
            state->read_automatic = false;
            uint32_t pending_stop = (state->read_commands & READ_STOP) |
                                    ((state->view.speech.output_active && !stopping) ? READ_STOP : 0u);
            state->read_commands = pending_stop | READ_START;
            state->read_busy_retries = 0;
            state->speech_wake_valid = false;
        }
        rt_event_send(&state->speech_wakeup, 1);
    }
    unlock();
    return ok;
}
void demo_speech_pause_toggle(void)
{
    if (!state || rt_mutex_take(state->lock, rt_tick_from_millisecond(20)) != RT_EOK) return;
    if (state->view.speech.output_active) {
        state->read_commands |= READ_PAUSE_TOGGLE;
        rt_event_send(&state->speech_wakeup, 1);
    }
    unlock();
}
void demo_speech_stop(void)
{
    if (!state || rt_mutex_take(state->lock, rt_tick_from_millisecond(20)) != RT_EOK) return;
    state->read_commands = READ_STOP;
    state->read_busy_retries = 0;
    rt_event_send(&state->speech_wakeup, 1);
    unlock();
}
bool demo_select(const char *profile, const char *model)
{
    return profile && *profile && model && *model && enqueue(CMD_SELECT, 0, NULL, profile, model);
}
bool demo_new_with(const char *profile, const char *model)
{
    return profile && *profile && model && *model && enqueue(CMD_NEW_WITH, 0, NULL, profile, model);
}
bool demo_set_draft(demo_id_t expected_id, const char *text)
{
    if (!state || !text || strlen(text) >= DEMO_DRAFT_SIZE || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    if (!state->ready || state->readonly || !state->record->id || expected_id != state->record->id ||
        state->flush_pending || !state->service ||
        (state->busy && state->command.kind != CMD_SEND && state->command.kind != DEMO_RETRY &&
         state->command.kind != CMD_REGENERATE) ||
        epd_service_cancelled(state->service)) { unlock(); return false; }
    if (!strcmp(state->view.draft, text)) { unlock(); return true; }
    if (!app_work_acquire(&state->work, state->service)) { unlock(); return false; }
    bool wake = !state->draft_pending;
    strcpy(state->view.draft, text); ++state->draft_revision;
    state->draft_pending = true; state->draft_deadline = rt_tick_get() + rt_tick_from_millisecond(DRAFT_DELAY_MS);
    dirty_locked();
    epd_service_t *service = state->service;
    unlock();
    if (wake) epd_service_wake(service);
    return true;
}
bool demo_set_web_search(bool enabled)
{
    if (!state || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    if (!state->ready || state->busy || state->readonly || !state->service || state->flush_pending ||
        (enabled && !state->view.search_available)) { unlock(); return false; }
    if (state->view.web_search == enabled && (state->index.web_search != 0) == enabled) {
        unlock(); return true;
    }
    if (!app_work_acquire(&state->work, state->service)) { unlock(); return false; }
    state->index.web_search = enabled ? 1u : 0u;
    state->view.web_search = enabled;
    state->view.search_failed = state->search_succeeded = false;
    ++state->draft_revision; state->draft_pending = true;
    state->draft_deadline = rt_tick_get() + rt_tick_from_millisecond(DRAFT_DELAY_MS);
    dirty_locked();
    epd_service_t *owner = state->service;
    unlock();
    epd_service_wake(owner);
    return true;
}
bool demo_set_auto_read(bool enabled)
{
    if (!state || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    if (state->view.auto_read == enabled) { unlock(); return true; }
    if (!state->ready || state->readonly || !state->service || state->flush_pending ||
        (state->busy && state->command.kind != CMD_SEND && state->command.kind != DEMO_RETRY &&
         state->command.kind != CMD_REGENERATE) ||
        !app_work_acquire(&state->work, state->service)) { unlock(); return false; }
    state->view.auto_read = enabled; state->index.auto_read = enabled;
    if (!enabled) {
        state->read_commands = READ_STOP;
        state->read_busy_retries = 0;
        rt_event_send(&state->speech_wakeup, 1);
    } else read_current_locked();
    ++state->draft_revision; state->draft_pending = true;
    state->draft_deadline = rt_tick_get() + rt_tick_from_millisecond(DRAFT_DELAY_MS);
    dirty_locked(); epd_service_t *owner = state->service;
    unlock(); epd_service_wake(owner); return true;
}
void demo_cancel(void)
{
    if (!state) return;
    lock(); state->cancelled = true; state->read_commands = READ_STOP;
    state->read_busy_retries = 0;
    rt_event_send(&state->speech_wakeup, 1);
    epd_service_t *service = state->service; unlock();
    epd_ai_cancel(&state->cancel);
    if (service) epd_service_wake(service);
}
bool demo_snapshot(demo_view_t *view)
{
    if (!state || !view || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    *view = state->view;
    view->generating = state->busy && (state->command.kind == CMD_SEND ||
                                       state->command.kind == DEMO_RETRY ||
                                       state->command.kind == CMD_REGENERATE);
    unlock(); return true;
}
bool demo_message(size_t index, demo_message_meta_t *meta, size_t offset, char *text, size_t capacity)
{
    if (!state || !meta || (capacity && !text) || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    if (!state->ready || index >= state->record->count) { unlock(); return false; }
    const saved_message_t *m = &state->record->messages[index];
    const char *source = state->record->text + m->offset;
    meta->role = (demo_role_t)m->role; meta->user = m->role == DEMO_ROLE_USER;
    meta->complete = m->complete != 0; meta->revision = m->revision;
    meta->length = utf8_prefix(source, m->length, m->length);
    if (capacity)
    {
        if (offset > meta->length) offset = meta->length;
        while (offset < meta->length && ((unsigned char)source[offset] & 0xc0) == 0x80) ++offset;
        size_t length = utf8_prefix(source + offset, meta->length - offset, capacity - 1);
        memcpy(text, source + offset, length); text[length] = 0;
    }
    unlock(); return true;
}
bool demo_list(demo_summary_t *items, size_t capacity, size_t *count)
{
    if (!state || !count || (capacity && !items) || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    *count = state->ready ? state->index.count : 0;
    if (capacity > *count) capacity = *count;
    if (capacity) memcpy(items, state->index.items, capacity * sizeof(*items));
    unlock(); return true;
}
bool demo_profiles(epd_ai_profile_t *items, size_t capacity, size_t *count)
{
    if (!state || !count || (capacity && !items) || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    *count = state->profile_count;
    if (capacity > *count) capacity = *count;
    if (capacity) memcpy(items, state->profiles, capacity * sizeof(*items));
    unlock(); return true;
}
bool demo_profile_get(const char *id, epd_ai_profile_t *profile)
{
    if (!state || !id || !profile || rt_mutex_take(state->lock, 0) != RT_EOK) return false;
    bool found = false;
    for (size_t i = 0; i < state->profile_count; ++i)
        if (!strcmp(id, state->profiles[i].id)) { *profile = state->profiles[i]; found = true; break; }
    unlock(); return found;
}
