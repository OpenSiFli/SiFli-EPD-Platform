/* SPDX-License-Identifier: Apache-2.0 */
#include "portal_service_config.h"
#include "epd_memory.h"
#include "epd_resource_runtime.h"
#include "ai_settings.h"
#include "ai_internal.h"
#include "speech_settings.h"
#include "services/weather_config.h"
#include "services/cloud/epd_eval.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

/* Strict 64 KiB live_credit PSRAM allocator mirroring portal_http.c:1132 +
 * epd_memory_manager.c:2301 (EPD_MEMORY_REJECT_CREDIT_UNUSED). */
typedef struct {
    size_t physical;
    uint64_t magic;
} block_hdr_t;

#define BLOCK_MAGIC 0xA1C0DE5512345678ULL

static size_t credit_unused;
static size_t credit_expansions;
static size_t live_blocks;
static size_t live_bytes;
static bool deny_expand;
static int fake_thread;

static void reset_credit(size_t initial_bytes)
{
    credit_unused = initial_bytes;
    credit_expansions = 0;
    deny_expand = false;
}

size_t epd_app_allocation_peak(size_t payload)
{
    if (!payload) return 0;
    if (payload > SIZE_MAX - 128u) return SIZE_MAX;
    size_t rounded = (payload + 7u) & ~(size_t)7u;
    if (rounded < 12u) rounded = 12u;
    return rounded + 64u;
}

int epd_resource_context_reserve(epd_memory_region_t region, size_t physical_bytes)
{
    if (region != EPD_MEMORY_REGION_HCPU_PSRAM) return EPD_RESOURCE_OK;
    if (credit_unused >= physical_bytes) return EPD_RESOURCE_OK;
    if (deny_expand) return EPD_RESOURCE_NO_CAPACITY;
    credit_unused = physical_bytes;
    ++credit_expansions;
    return EPD_RESOURCE_OK;
}

void *epd_app_alloc(size_t size, epd_app_memory_t region)
{
    (void)region;
    if (!size) return NULL;
    size_t phys = epd_app_allocation_peak(size);
    if (phys == SIZE_MAX || credit_unused < phys) return NULL;
    block_hdr_t *hdr = malloc(sizeof(*hdr) + size);
    if (!hdr) return NULL;
    hdr->physical = phys;
    hdr->magic = BLOCK_MAGIC;
    credit_unused -= phys;
    ++live_blocks;
    live_bytes += phys;
    return hdr + 1;
}

void epd_app_free(void *memory)
{
    if (!memory) return;
    block_hdr_t *hdr = (block_hdr_t *)memory - 1;
    if (hdr->magic != BLOCK_MAGIC) {
        fprintf(stderr, "CORRUPT FREE\n");
        abort();
    }
    hdr->magic = 0;
    credit_unused += hdr->physical;
    --live_blocks;
    live_bytes -= hdr->physical;
    free(hdr);
}

void *ai_alloc(size_t size)
{
    if (!size) return NULL;
    size_t *hdr = epd_app_alloc(size + 16u, EPD_APP_PSRAM);
    if (!hdr) return NULL;
    hdr[0] = size;
    return (unsigned char *)hdr + 16u;
}

void *ai_calloc(size_t count, size_t size)
{
    if (!count || !size || count > SIZE_MAX / size) return NULL;
    void *p = ai_alloc(count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

void ai_free(void *memory)
{
    if (!memory) return;
    epd_app_free((unsigned char *)memory - 16u);
}

void *ai_realloc(void *old, size_t size)
{
    if (!size) { ai_free(old); return NULL; }
    if (!old) return ai_alloc(size);
    size_t prev = *(size_t *)((unsigned char *)old - 16u);
    void *next = ai_alloc(size);
    if (!next) return NULL;
    memcpy(next, old, prev < size ? prev : size);
    ai_free(old);
    return next;
}

rt_thread_t rt_thread_self(void) { return &fake_thread; }
rt_err_t rt_mutex_init(rt_mutex_t m, const char *name, uint8_t flag)
{ (void)name; (void)flag; m->held = false; return RT_EOK; }
rt_err_t rt_mutex_take(rt_mutex_t m, int32_t timeout)
{ (void)timeout; m->held = true; return RT_EOK; }
rt_err_t rt_mutex_release(rt_mutex_t m) { m->held = false; return RT_EOK; }
rt_err_t rt_thread_mdelay(int32_t ms) { (void)ms; return RT_EOK; }
rt_base_t rt_hw_interrupt_disable(void) { return 0; }
void rt_hw_interrupt_enable(rt_base_t level) { (void)level; }

/* Mock AI / Speech / Weather / Eval services with realistic ai_config_t PSRAM
 * copy charging so we faithfully reproduce real firmware peak usage. */
static ai_config_t mock_ai_cfg;
static bool mock_ai_initialized = true;
static unsigned mock_ai_busy_countdown;
static uint32_t mock_submit_count;
static ai_settings_job_t last_ai_job;
static bool mock_weather_saved;
static char mock_wx_host[128];
static char mock_wx_key[128];

epd_ai_error_t ai_settings_snapshot(ai_settings_snapshot_t *out)
{
    if (mock_ai_busy_countdown) { --mock_ai_busy_countdown; return EPD_AI_BUSY; }
    memset(out, 0, sizeof(*out));
    out->initialized = mock_ai_initialized;
    if (!out->initialized) return EPD_AI_OK;
    /* Mirror ai_config_snapshot(): temporary ai_config_t allocated in PSRAM. */
    ai_config_t *copy = ai_alloc(sizeof(*copy));
    if (!copy) return EPD_AI_NO_MEMORY;
    *copy = mock_ai_cfg;
    out->generation = copy->generation;
    out->profile_count = copy->profile_count;
    out->grant_count = copy->grant_count;
    memcpy(out->default_id, copy->default_id, sizeof(out->default_id));
    memcpy(out->grants, copy->grants, copy->grant_count * sizeof(out->grants[0]));
    for (size_t i = 0; i < copy->profile_count; ++i) out->profiles[i] = copy->profiles[i].public;
    ai_free(copy);
    return EPD_AI_OK;
}

epd_ai_error_t ai_settings_profile_get(const char *id, ai_profile_t *out, bool *has_secret)
{
    if (mock_ai_busy_countdown) { --mock_ai_busy_countdown; return EPD_AI_BUSY; }
    ai_config_t *copy = ai_alloc(sizeof(*copy));
    if (!copy) return EPD_AI_NO_MEMORY;
    *copy = mock_ai_cfg;
    epd_ai_error_t err = EPD_AI_NOT_FOUND;
    for (size_t i = 0; i < copy->profile_count; ++i) {
        if (!strcmp(copy->profiles[i].public.id, id)) {
            *out = copy->profiles[i];
            *has_secret = out->secret[0] != 0;
            memset(out->secret, 0, sizeof(out->secret));
            err = EPD_AI_OK;
            break;
        }
    }
    ai_free(copy);
    return err;
}

epd_ai_error_t ai_settings_submit(const ai_settings_job_t *job, uint32_t *job_id)
{
    last_ai_job = *job;
    *job_id = ++mock_submit_count;
    return EPD_AI_OK;
}

epd_ai_error_t ai_settings_poll(uint32_t job_id, ai_settings_result_t *out)
{ (void)job_id; memset(out, 0, sizeof(*out)); return EPD_AI_OK; }

const char *speech_provider_id(speech_provider_t provider)
{
    static const char *ids[] = {"none", "tencent", "aliyun", "doubao"};
    return (unsigned)provider < 4u ? ids[provider] : "";
}
bool speech_provider_supports(speech_provider_t provider, epd_speech_kind_t cap)
{ (void)provider; (void)cap; return true; }
const speech_voice_t *speech_settings_voices(speech_provider_t provider, size_t *count)
{ (void)provider; if (count) *count = 0; return NULL; }
epd_speech_error_t speech_settings_snapshot(speech_settings_snapshot_t *out)
{ memset(out, 0, sizeof(*out)); out->initialized = true; return EPD_SPEECH_OK; }
epd_speech_error_t speech_settings_submit(const speech_settings_job_t *job, uint32_t *id)
{ (void)job; *id = ++mock_submit_count; return EPD_SPEECH_OK; }
epd_speech_error_t speech_settings_poll(uint32_t id, speech_settings_result_t *out)
{ (void)id; memset(out, 0, sizeof(*out)); return EPD_SPEECH_OK; }

void weather_config_snapshot(weather_config_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    out->initialized = true;
    out->configured = mock_weather_saved;
    out->has_key = mock_wx_key[0] != 0;
    strncpy(out->api_host, mock_wx_host, sizeof(out->api_host) - 1);
}
rt_err_t weather_config_save(const char *host, const char *key, bool keep_key)
{
    strncpy(mock_wx_host, host, sizeof(mock_wx_host) - 1);
    if (!keep_key) strncpy(mock_wx_key, key, sizeof(mock_wx_key) - 1);
    mock_weather_saved = true;
    return RT_EOK;
}
rt_err_t weather_config_remove(void)
{ mock_wx_host[0] = mock_wx_key[0] = 0; mock_weather_saved = false; return RT_EOK; }

bool epd_eval_is_active(void) { return false; }
bool epd_eval_is_weather_managed(void) { return false; }
bool epd_eval_ai_set_default_id(const char *id) { (void)id; return false; }
bool epd_eval_ai_set_selected_model(const char *p, const char *m) { (void)p; (void)m; return false; }
bool epd_eval_speech_has_provider(int provider) { (void)provider; return false; }
bool epd_eval_speech_set_default(bool is_tts, int provider) { (void)is_tts; (void)provider; return false; }
bool epd_eval_speech_set_voice_rate(int provider, const char *voice, float rate)
{ (void)provider; (void)voice; (void)rate; return false; }

static void populate_full_ai_config(void)
{
    memset(&mock_ai_cfg, 0, sizeof(mock_ai_cfg));
    mock_ai_cfg.version = EPD_AI_VERSION;
    mock_ai_cfg.generation = 7u;
    mock_ai_cfg.profile_count = EPD_AI_MAX_PROFILES;
    mock_ai_cfg.grant_count = AI_MAX_GRANTS;
    strcpy(mock_ai_cfg.default_id, "prof-0");
    for (size_t i = 0; i < EPD_AI_MAX_PROFILES; ++i) {
        ai_profile_t *p = &mock_ai_cfg.profiles[i];
        snprintf(p->public.id, sizeof(p->public.id), "prof-%zu", i);
        snprintf(p->public.name, sizeof(p->public.name), "Provider \"%zu\" \\ line\n", i);
        p->public.protocol = EPD_AI_CHAT;
        p->public.enabled = true;
        p->public.is_default = (i == 0);
        p->public.model_count = EPD_AI_MAX_MODELS;
        for (unsigned m = 0; m < EPD_AI_MAX_MODELS; ++m) {
            snprintf(p->public.models[m].id, sizeof(p->public.models[m].id),
                     "model-long-name-%zu-%u-test", i, m);
            p->public.models[m].capabilities = EPD_AI_CAP_TEXT | EPD_AI_CAP_STREAM;
            p->public.models[m].max_output_tokens = 4096;
        }
        snprintf(p->endpoint, sizeof(p->endpoint),
                 "https://api.example-%zu.com/v1/chat/completions", i);
        strcpy(p->secret, "sk-super-secret-must-never-appear-in-json");
        p->header_count = AI_EXTRA_HEADERS;
        for (unsigned h = 0; h < AI_EXTRA_HEADERS; ++h) {
            snprintf(p->headers[h].name, sizeof(p->headers[h].name), "X-Custom-%u", h);
            snprintf(p->headers[h].value, sizeof(p->headers[h].value), "val-\"%zu-%u\"", i, h);
        }
    }
    for (size_t g = 0; g < AI_MAX_GRANTS; ++g) {
        snprintf(mock_ai_cfg.grants[g].app, sizeof(mock_ai_cfg.grants[g].app), "app_%zu", g);
        snprintf(mock_ai_cfg.grants[g].profile, sizeof(mock_ai_cfg.grants[g].profile),
                 "prof-%zu", g % EPD_AI_MAX_PROFILES);
    }
}

int main(void)
{
    char *text = NULL;
    char out[384];

    /* 1. Fresh device (0 profiles, 0 grants) must succeed within the 64 KiB
     *    default portal credit with ZERO credit expansion! */
    memset(&mock_ai_cfg, 0, sizeof(mock_ai_cfg));
    mock_ai_cfg.version = EPD_AI_VERSION;
    mock_ai_cfg.generation = 1u;
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_read(PORTAL_SERVICE_AI, &text) == 200);
    CHECK(text != NULL);
    CHECK(credit_expansions == 0);
    CHECK(strstr(text, "\"initialized\":true") != NULL);
    CHECK(strstr(text, "\"profiles\":[]") != NULL);
    epd_app_free(text); text = NULL;
    CHECK(live_blocks == 0 && live_bytes == 0);

    /* 2. Max-populated AI config (8 profiles x 8 models x 4 headers + 64 grants)
     *    must cleanly expand the 64 KiB credit, return 200, redact secrets, and
     *    never fail or leak. */
    populate_full_ai_config();
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_read(PORTAL_SERVICE_AI, &text) == 200);
    CHECK(text != NULL);
    CHECK(credit_expansions >= 1);
    CHECK(strstr(text, "\"prof-7\"") != NULL);
    CHECK(strstr(text, "\"app_63\"") != NULL);
    CHECK(strstr(text, "\"has_secret\":true") != NULL);
    CHECK(strstr(text, "sk-super-secret") == NULL);
    epd_app_free(text); text = NULL;
    CHECK(live_blocks == 0 && live_bytes == 0);

    /* 3. Transient EPD_AI_BUSY during read must retry and still return 200. */
    mock_ai_busy_countdown = 2u;
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_read(PORTAL_SERVICE_AI, &text) == 200);
    CHECK(text != NULL);
    epd_app_free(text); text = NULL;
    CHECK(live_blocks == 0 && live_bytes == 0);

    /* 4. Denied credit expansion on full config must cleanly return 503 with 0 leaks. */
    reset_credit(64u * 1024u);
    deny_expand = true;
    CHECK(portal_service_config_read(PORTAL_SERVICE_AI, &text) == 503);
    CHECK(text == NULL);
    CHECK(live_blocks == 0 && live_bytes == 0);

    /* 5. Speech & Weather config reads succeed within 64 KiB credit. */
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_read(PORTAL_SERVICE_SPEECH, &text) == 200);
    CHECK(text != NULL && strstr(text, "\"providers\":[") != NULL);
    epd_app_free(text); text = NULL;
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_read(PORTAL_SERVICE_WEATHER, &text) == 200);
    CHECK(text != NULL && strstr(text, "\"configured\":false") != NULL);
    epd_app_free(text); text = NULL;
    CHECK(live_blocks == 0 && live_bytes == 0);

    /* 6. Large POST /api/ai/config (8 models + 4 headers + long secret) succeeds
     *    with 202 under strict 64 KiB initial credit. */
    static char post_body[8192];
    int n = snprintf(post_body, sizeof(post_body),
        "{\"operation\":\"save\",\"keep_secret\":false,\"profile\":{"
        "\"id\":\"deepseek\",\"name\":\"DeepSeek\",\"protocol\":0,\"enabled\":true,"
        "\"is_default\":true,\"endpoint\":\"https://api.deepseek.com/v1/chat/completions\","
        "\"auth\":0,\"features\":1,\"secret\":\"sk-");
    for (int i = 0; i < 400; ++i) post_body[n++] = 'a';
    n += snprintf(post_body + n, sizeof(post_body) - (size_t)n, "\",\"models\":[");
    for (int m = 0; m < 8; ++m) {
        n += snprintf(post_body + n, sizeof(post_body) - (size_t)n,
            "%s{\"id\":\"deepseek-model-%d\",\"capabilities\":7,\"max_output_tokens\":4096,\"token_field\":0}",
            m ? "," : "", m);
    }
    n += snprintf(post_body + n, sizeof(post_body) - (size_t)n, "],\"headers\":[");
    for (int h = 0; h < 4; ++h) {
        n += snprintf(post_body + n, sizeof(post_body) - (size_t)n,
            "%s{\"name\":\"X-Hdr-%d\",\"value\":\"header-value-%d\"}", h ? "," : "", h, h);
    }
    n += snprintf(post_body + n, sizeof(post_body) - (size_t)n,
        "],\"connect_ms\":10000,\"send_idle_ms\":15000,\"first_event_ms\":30000,"
        "\"read_idle_ms\":30000,\"total_ms\":120000}}");
    CHECK(n > 0 && (size_t)n < sizeof(post_body));
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_submit(PORTAL_SERVICE_AI, post_body, (size_t)n, out, sizeof(out)) == 202);
    CHECK(strstr(out, "\"ticket\":") != NULL);
    CHECK(last_ai_job.operation == AI_SETTINGS_SAVE_PROFILE);
    CHECK(last_ai_job.profile.public.model_count == 8);
    CHECK(last_ai_job.profile.header_count == 4);
    CHECK(live_blocks == 0 && live_bytes == 0);

    /* 7. POST /api/ai/config sanitizes leading/trailing whitespace and redundant
     *    "Bearer " prefix for Bearer auth, while only trimming spaces for x-api-key. */
    const char *bearer_body =
        "{\"operation\":\"save\",\"keep_secret\":false,\"profile\":{"
        "\"id\":\"ds\",\"name\":\"DeepSeek\",\"protocol\":0,\"enabled\":true,"
        "\"is_default\":true,\"endpoint\":\"https://api.deepseek.com/responses\","
        "\"auth\":0,\"features\":2,\"secret\":\"  Bearer  bearer sk-clean-123 \\t\","
        "\"models\":[{\"id\":\"deepseek-v4-pro\",\"capabilities\":7,\"max_output_tokens\":4096,\"token_field\":0}],"
        "\"headers\":[],\"connect_ms\":0,\"send_idle_ms\":0,\"first_event_ms\":0,"
        "\"read_idle_ms\":0,\"total_ms\":0}}";
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_submit(PORTAL_SERVICE_AI, bearer_body, strlen(bearer_body), out, sizeof(out)) == 202);
    CHECK(!strcmp(last_ai_job.profile.secret, "sk-clean-123"));
    CHECK(live_blocks == 0 && live_bytes == 0);

    const char *apikey_body =
        "{\"operation\":\"save\",\"keep_secret\":false,\"profile\":{"
        "\"id\":\"cl\",\"name\":\"Claude\",\"protocol\":2,\"enabled\":true,"
        "\"is_default\":false,\"endpoint\":\"https://api.anthropic.com/v1/messages\","
        "\"auth\":1,\"features\":0,\"secret\":\"  sk-ant-456  \","
        "\"models\":[{\"id\":\"claude-sonnet\",\"capabilities\":3,\"max_output_tokens\":4096,\"token_field\":0}],"
        "\"headers\":[{\"name\":\"anthropic-version\",\"value\":\"2023-06-01\"}],"
        "\"connect_ms\":0,\"send_idle_ms\":0,\"first_event_ms\":0,"
        "\"read_idle_ms\":0,\"total_ms\":0}}";
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_submit(PORTAL_SERVICE_AI, apikey_body, strlen(apikey_body), out, sizeof(out)) == 202);
    CHECK(!strcmp(last_ai_job.profile.secret, "sk-ant-456"));
    CHECK(live_blocks == 0 && live_bytes == 0);

    /* 8. POST /api/weather/config save + remove under 64 KiB credit. */
    const char *wx_save = "{\"operation\":\"save\",\"api_host\":\"abc.qweatherapi.com\",\"api_key\":\"test-key-123\",\"keep_key\":false}";
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_submit(PORTAL_SERVICE_WEATHER, wx_save, strlen(wx_save), out, sizeof(out)) == 200);
    CHECK(mock_weather_saved && !strcmp(mock_wx_host, "abc.qweatherapi.com"));
    const char *wx_rm = "{\"operation\":\"remove\"}";
    reset_credit(64u * 1024u);
    CHECK(portal_service_config_submit(PORTAL_SERVICE_WEATHER, wx_rm, strlen(wx_rm), out, sizeof(out)) == 200);
    CHECK(!mock_weather_saved);
    CHECK(live_blocks == 0 && live_bytes == 0);

    puts("PASS portal_service_config under strict 64 KiB live_credit (0/8 profiles, busy retry, OOM deny, large POST, speech, weather)");
    return 0;
}
