/* SPDX-License-Identifier: Apache-2.0 */
#include "weather.h"
#include "weather_ui.h"
#include "weather_store.h"
#include "weather_history.h"
#include "weather_http.h"
#include "weather_error.h"
#include "weather_json.h"
#include "epd_memory.h"
#include "network.h"
#include "app_service.h"
#include "storage_file.h"
#include "system_time.h"
#include "platform/epd_i18n.h"
#include "services/cloud/epd_cloud.h"
#include "services/cloud/epd_eval.h"
#include <rthw.h>
#include <cJSON.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>

#define DBG_TAG "weather"
#define DBG_LVL DBG_INFO
#include <rtdbg.h>

#define UPDATE_INTERVAL_MS WEATHER_UPDATE_INTERVAL_MS
typedef struct
{
    weather_job_t job;
    uint32_t ticket;
    rt_tick_t enqueued_tick;
    char city_id[WEATHER_CITY_ID_MAX];
} weather_request_t;

static rt_mutex_t lock;
static rt_mq_t requests;
static weather_config_t config;
static weather_info_t info;
static weather_result_t result;
static uint32_t next_ticket;
static epd_service_t *service;
static bool refresh(const weather_config_t *cfg);
static void publish(const weather_config_t *cfg, weather_info_t *data);
static bool summary_published;
static uint32_t summary_revision, summary_locale_revision;
/* Single-worker scratch; copied into the result together with its business code. */
static char server_detail[96];
static weather_failure_t request_failure;
static weather_retry_t retries[WEATHER_RETRY_COUNT];
static weather_config_t retry_owner;
static char user_api_host[128], user_api_key[128];
static bool legacy_creds_in_config_bin;
static rt_tick_t last_period;
static rt_tick_t last_refresh_ok_tick;
static bool last_refresh_ok_valid;
static bool retry_initialized, retry_dirty;
static bool refresh_complete, refresh_config_missing;
static epd_http_session_t *active_http_session;
static bool defer_retry_save;
static weather_search_state_t search_state;
static char search_pending_query[WEATHER_SEARCH_QUERY_MAX];
static uint32_t search_pending_seq, search_handled_seq;
static bool search_job_queued;
static epd_service_t *search_job_service;
static bool reload_pending, reload_job_queued;
static epd_service_t *reload_job_service;
static bool locale_initialized, locale_is_en, locale_dirty, city_locale_stale;
static bool locale_refresh_pending, locale_refresh_job_queued;
static epd_service_t *locale_refresh_job_service;
static uint32_t last_shared_rev;
static bool shared_rev_initialized;
static bool last_eval_managed, applied_eval_managed;
static uint64_t last_eval_hash, applied_eval_hash;
static weather_city_candidate_t pending_selected_city;
static weather_city_candidate_t search_scratch[WEATHER_SEARCH_MAX];

static void weather_sync_locale_locked(void)
{
    bool current_en = !strcmp(epd_locale_get(), "en_us");
    if (locale_initialized && locale_is_en != current_en)
    {
        city_locale_stale = true;
        locale_dirty = true;
    }
    locale_is_en = current_en;
    locale_initialized = true;
}

static const char *weather_api_lang(void)
{
    bool en;
    if (lock)
    {
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        en = locale_initialized ? locale_is_en : (!strcmp(epd_locale_get(), "en_us"));
        rt_mutex_release(lock);
    }
    else
    {
        en = !strcmp(epd_locale_get(), "en_us");
    }
    return en ? "en" : "zh";
}

static void wipe_secret(void *data, size_t size)
{
    volatile unsigned char *p = data;
    while (size--) *p++ = 0;
}

static uint64_t fnv1a_update(uint64_t hash, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    while (len--)
    {
        hash ^= *p++;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t weather_eval_fingerprint(bool *managed_out)
{
    bool managed = epd_eval_is_weather_managed();
    if (managed_out) *managed_out = managed;
    if (!managed) return 0;
    char host[128] = {0}, key[128] = {0}, fb[32] = {0};
    if (!epd_eval_get_weather_creds(host, sizeof(host), key, sizeof(key), fb, sizeof(fb)))
    {
        if (managed_out) *managed_out = false;
        return 0;
    }
    uint64_t h = UINT64_C(14695981039346656037);
    const unsigned char sep = 0xffu;
    h = fnv1a_update(h, host, strlen(host));
    h = fnv1a_update(h, &sep, 1);
    h = fnv1a_update(h, key, strlen(key));
    h = fnv1a_update(h, &sep, 1);
    h = fnv1a_update(h, fb, strlen(fb));
    wipe_secret(key, sizeof(key));
    return h ? h : 1;
}

static void overlay_eval_creds(weather_config_t *cfg, char *fallback_city, size_t fallback_cap)
{
    if (fallback_city && fallback_cap) fallback_city[0] = '\0';
    if (!cfg || !epd_eval_is_weather_managed()) return;
    char host[128] = {0}, key[128] = {0}, fb[32] = {0};
    if (!epd_eval_get_weather_creds(host, sizeof(host), key, sizeof(key), fb, sizeof(fb))) return;
    const char *h = host;
    if (!strncmp(h, "https://", 8)) h += 8;
    rt_snprintf(cfg->api_host, sizeof(cfg->api_host), "%s", h);
    size_t n = strlen(cfg->api_host);
    if (n && cfg->api_host[n - 1] == '/') cfg->api_host[n - 1] = '\0';
    rt_snprintf(cfg->api_key, sizeof(cfg->api_key), "%s", key);
    if (fallback_city && fallback_cap) rt_snprintf(fallback_city, fallback_cap, "%s", fb);
    wipe_secret(key, sizeof(key));
}

static bool store_save_safe(const weather_config_t *cfg, const weather_info_t *snap)
{
    /* Never touch /flash/config/weather-service.json on city/cache saves; keep
     * config.bin credentials empty once migrated (or retain legacy creds only
     * if unmigrated during eval mode or a failed migration write). */
    weather_config_t to_save;
    memset(&to_save, 0, sizeof(to_save));
    rt_snprintf(to_save.city_id, sizeof(to_save.city_id), "%s", cfg->city_id);
    rt_snprintf(to_save.city, sizeof(to_save.city), "%s", cfg->city);
    rt_snprintf(to_save.region, sizeof(to_save.region), "%s", cfg->region);
    to_save.latitude = cfg->latitude;
    to_save.longitude = cfg->longitude;
    to_save.manual_city = cfg->manual_city;
    if (legacy_creds_in_config_bin)
    {
        rt_snprintf(to_save.api_host, sizeof(to_save.api_host), "%s", user_api_host);
        rt_snprintf(to_save.api_key, sizeof(to_save.api_key), "%s", user_api_key);
    }
    bool ok = weather_store_save(&to_save, snap);
    wipe_secret(to_save.api_key, sizeof(to_save.api_key));
    return ok;
}

static bool save_retries(void)
{
    if (defer_retry_save) return true;
    bool saved = weather_store_retry_save(&retry_owner, retries, last_period);
    if (!saved && !retry_dirty) LOG_W("retry state save failed; runtime cooldown retained");
    retry_dirty = !saved;
    return !retry_dirty;
}

static void schedule_refresh(bool explicit_request)
{
    weather_config_t effective;
    weather_get_config(&effective);
    if (strcmp(retry_owner.api_host, effective.api_host) || strcmp(retry_owner.api_key, effective.api_key))
    {
        memset(retries, 0, sizeof(retries));
        retry_owner = effective;
        last_period = rt_tick_get();
    }
    retry_initialized = true;
    for (unsigned i = 0; i < WEATHER_RETRY_COUNT; ++i)
        weather_retry_start(&retries[i], rt_tick_get(), explicit_request);
    save_retries();
}

bool weather_cancelled(void) { return service && epd_service_cancelled(service); }

static void empty_info(weather_info_t *out, const weather_config_t *cfg)
{
    memset(out, 0, sizeof(*out));
    out->code = 999;
    out->temperature = out->feels_like = out->high = out->low = WEATHER_MISSING;
    out->humidity = out->wind_speed = out->visibility = out->pressure = out->cloud = WEATHER_MISSING;
    out->wind_scale = WEATHER_MISSING;
    out->aqi = -1;
    rt_snprintf(out->city, sizeof(out->city), "%s", cfg->city);
    rt_snprintf(out->city_id, sizeof(out->city_id), "%s", cfg->city_id);
    rt_snprintf(out->region, sizeof(out->region), "%s", cfg->region);
}

bool weather_city_id_valid(const char *text)
{
    if (!text || !text[0] || strlen(text) >= WEATHER_CITY_ID_MAX) return false;
    for (; *text; ++text) if (*text < '0' || *text > '9') return false;
    return true;
}

static bool copy_string(char *dst, size_t capacity, cJSON *object, const char *name)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsString(item) || strlen(item->valuestring) >= capacity) return false;
    rt_snprintf(dst, capacity, "%s", item->valuestring);
    return dst[0] != '\0';
}

static int number(cJSON *object, const char *name, int min, int max)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    double value;
    if (cJSON_IsNumber(item)) value = item->valuedouble;
    else if (cJSON_IsString(item) && item->valuestring[0])
    {
        char *end;
        value = strtod(item->valuestring, &end);
        if (*end) return WEATHER_MISSING;
    }
    else return WEATHER_MISSING;
    if (!isfinite(value) || value < min || value > max) return WEATHER_MISSING;
    return (int)(value >= 0 ? value + 0.5 : value - 0.5);
}

static bool api_ok(cJSON *root)
{
    /* A transport failure already has its own diagnostic. */
    if (!root) return false;
    int code = weather_api_code(root), problem = weather_problem_status(root);
    bool ok = code == 200 && !cJSON_GetObjectItemCaseSensitive(root, "error");
    if (!ok)
    {
        request_failure.error = weather_classify_api(root);
        if (request_failure.error == WEATHER_ERROR_NONE) request_failure.error = WEATHER_ERROR_TRANSIENT;
        if (request_failure.error == WEATHER_ERROR_RATE_LIMIT && !request_failure.retry_after)
            request_failure.retry_after = 60;
        const char *type = weather_problem_type(root);
        LOG_W("stage=api-code API=%d problem=%d type=%s", code, problem, type);
        rt_snprintf(server_detail, sizeof(server_detail), "stage=api-code API=%d problem=%d type=%s",
                    code, problem, type);
    }
    return ok;
}

static cJSON *get_json(const weather_config_t *cfg, const char *path)
{
    request_failure = (weather_failure_t){WEATHER_ERROR_TRANSIENT, 0};
    server_detail[0] = '\0';
    if (weather_cancelled() || !network_ready())
    {
        if (weather_cancelled()) request_failure.error = WEATHER_ERROR_CANCELLED;
        rt_snprintf(server_detail, sizeof(server_detail), "stage=%s",
                    weather_cancelled() ? "cancelled" : "network");
        return NULL;
    }
    int http_status;
    char *json = weather_http_get_session(active_http_session, cfg, path, &http_status, server_detail,
                                          sizeof(server_detail), &request_failure);
    if (!json) return NULL;
    cJSON *root = cJSON_ParseWithOpts(json, NULL, 1);
    epd_app_free(json);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        request_failure.error = WEATHER_ERROR_TRANSIENT;
        rt_snprintf(server_detail, sizeof(server_detail), "stage=json-parse");
        return NULL;
    }
    return root;
}

static bool wait_network(void)
{
    rt_tick_t start = rt_tick_get();
    rt_tick_t timeout = rt_tick_from_millisecond(15000);
    while (!weather_cancelled())
    {
        if (network_ready()) return true;
        rt_tick_t elapsed = rt_tick_get() - start;
        if (elapsed >= timeout) break;
        epd_service_wait(service, timeout - elapsed);
    }
    return false;
}

static bool parse_now(cJSON *root, weather_info_t *out)
{
    cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "now");
    if (!api_ok(root) || !cJSON_IsObject(now)) return false;
    out->temperature = number(now, "temp", -100, 100);
    out->code = number(now, "icon", 100, 999);
    if (out->temperature == WEATHER_MISSING || out->code == WEATHER_MISSING ||
        !copy_string(out->text, sizeof(out->text), now, "text")) return false;
    if (!copy_string(out->parts[WEATHER_NOW].update_time,
                     sizeof(out->parts[WEATHER_NOW].update_time), root, "updateTime")) return false;
    out->wind_dir[0] = out->wind_scale_text[0] = '\0';
    out->feels_like = number(now, "feelsLike", -150, 150);
    out->humidity = number(now, "humidity", 0, 100);
    out->wind_speed = number(now, "windSpeed", 0, 1000);
    out->wind_scale = number(now, "windScale", 0, 18);
    out->visibility = number(now, "vis", 0, 1000);
    out->pressure = number(now, "pressure", 0, 2000);
    out->cloud = number(now, "cloud", 0, 100);
    copy_string(out->wind_dir, sizeof(out->wind_dir), now, "windDir");
    copy_string(out->wind_scale_text, sizeof(out->wind_scale_text), now, "windScale");
    return true;
}

static bool parse_daily(cJSON *root, weather_info_t *out)
{
    cJSON *daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
    if (!api_ok(root) || !cJSON_IsArray(daily) || cJSON_GetArraySize(daily) < 4) return false;
    out->forecast_count = 0;
    memset(out->forecast, 0, sizeof(out->forecast));
    out->sunrise[0] = out->sunset[0] = '\0';
    if (!copy_string(out->parts[WEATHER_DAILY].update_time,
                     sizeof(out->parts[WEATHER_DAILY].update_time), root, "updateTime")) return false;
    cJSON *today = cJSON_GetArrayItem(daily, 0);
    out->high = number(today, "tempMax", -100, 100);
    out->low = number(today, "tempMin", -100, 100);
    copy_string(out->sunrise, sizeof(out->sunrise), today, "sunrise");
    copy_string(out->sunset, sizeof(out->sunset), today, "sunset");
    if (out->high == WEATHER_MISSING || out->low == WEATHER_MISSING) return false;
    for (unsigned i = 0; i < WEATHER_FORECAST_MAX; ++i)
    {
        cJSON *day = cJSON_GetArrayItem(daily, i + 1);
        weather_forecast_t *forecast = &out->forecast[i];
        forecast->code = number(day, "iconDay", 100, 999);
        forecast->high = number(day, "tempMax", -100, 100);
        forecast->low = number(day, "tempMin", -100, 100);
        if (!copy_string(forecast->date, sizeof(forecast->date), day, "fxDate") ||
            !copy_string(forecast->text, sizeof(forecast->text), day, "textDay") ||
            forecast->code == WEATHER_MISSING || forecast->high == WEATHER_MISSING ||
            forecast->low == WEATHER_MISSING) return false;
        copy_string(forecast->wind_dir, sizeof(forecast->wind_dir), day, "windDirDay");
        copy_string(forecast->wind_scale_text, sizeof(forecast->wind_scale_text), day, "windScaleDay");
        forecast->wind_scale = number(day, "windScaleDay", 0, 18);
        ++out->forecast_count;
    }
    return true;
}

static bool parse_coordinate(cJSON *city, const char *name, int limit, int32_t *out)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(city, name);
    char *end;
    if (!cJSON_IsString(item) || !item->valuestring[0]) return false;
    double value = strtod(item->valuestring, &end);
    if (*end || !isfinite(value) || value < -limit || value > limit) return false;
    *out = (int32_t)(value * 100 + (value >= 0 ? 0.5 : -0.5));
    return true;
}

static bool str_ends_with(const char *s, const char *suffix)
{
    if (!s || !suffix) return false;
    size_t slen = strlen(s), suflen = strlen(suffix);
    return slen >= suflen && memcmp(s + slen - suflen, suffix, suflen) == 0;
}

static bool url_encode(char *dst, size_t cap, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!dst || cap == 0 || !src) return false;
    size_t out = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p)
    {
        unsigned char c = *p;
        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                    c == '.' || c == '~' || c == ',';
        if (safe)
        {
            if (out + 1 >= cap) return false;
            dst[out++] = (char)c;
        }
        else
        {
            if (out + 3 >= cap) return false;
            dst[out++] = '%';
            dst[out++] = hex[c >> 4];
            dst[out++] = hex[c & 0x0Fu];
        }
    }
    dst[out] = '\0';
    return out > 0;
}

static bool lookup_city_query(weather_config_t *cfg, const char *location, const char *adm)
{
    weather_retry_t *retry = &retries[WEATHER_LOOKUP];
    weather_retry_start(retry, rt_tick_get(), true);
    if (!weather_retry_due(retry, rt_tick_get()))
    {
        rt_snprintf(server_detail, sizeof(server_detail), "stage=city-cooldown");
        return false;
    }
    bool is_id = weather_city_id_valid(location);
    char loc_enc[192], adm_enc[192];
    if (!url_encode(loc_enc, sizeof(loc_enc), location))
    {
        rt_snprintf(server_detail, sizeof(server_detail), "stage=city-encode");
        return false;
    }
    char path[512], returned_id[WEATHER_CITY_ID_MAX];
    const char *lang = weather_api_lang();
    if (adm && adm[0] && url_encode(adm_enc, sizeof(adm_enc), adm))
        rt_snprintf(path, sizeof(path), "/geo/v2/city/lookup?location=%s&adm=%s&number=1&lang=%s",
                    loc_enc, adm_enc, lang);
    else
        rt_snprintf(path, sizeof(path), "/geo/v2/city/lookup?location=%s&number=1&lang=%s",
                    loc_enc, lang);
    cJSON *root = get_json(cfg, path);
    cJSON *cities = cJSON_GetObjectItemCaseSensitive(root, "location");
    cJSON *city = cJSON_GetArrayItem(cities, 0);
    bool ok = false;
    if (!api_ok(root)) goto finish;
    if (!cJSON_IsArray(cities) || !cJSON_IsObject(city))
    {
        LOG_W("stage=city-list no location object");
        rt_snprintf(server_detail, sizeof(server_detail), "stage=city-list");
        goto finish;
    }
    if (!copy_string(returned_id, sizeof(returned_id), city, "id") ||
        !weather_city_id_valid(returned_id) ||
        (is_id && strcmp(location, returned_id)))
    {
        LOG_W("stage=city-id missing or mismatched ID");
        rt_snprintf(server_detail, sizeof(server_detail), "stage=city-id");
        goto finish;
    }
    if (!copy_string(cfg->city, sizeof(cfg->city), city, "name") ||
        !parse_coordinate(city, "lat", 90, &cfg->latitude) ||
        !parse_coordinate(city, "lon", 180, &cfg->longitude))
    {
        LOG_W("stage=city-fields invalid name or coordinates");
        rt_snprintf(server_detail, sizeof(server_detail), "stage=city-fields");
        goto finish;
    }
    {
        char province[32] = "", country[32] = "";
        copy_string(province, sizeof(province), city, "adm1");
        copy_string(country, sizeof(country), city, "country");
        rt_snprintf(cfg->city_id, sizeof(cfg->city_id), "%s", returned_id);
        rt_snprintf(cfg->region, sizeof(cfg->region), "%s %s", country, province);
    }
    ok = true;
finish:
    cJSON_Delete(root);
    if (ok && !weather_cancelled()) request_failure = (weather_failure_t){WEATHER_ERROR_NONE, 0};
    else if (request_failure.error == WEATHER_ERROR_NONE) request_failure.error = WEATHER_ERROR_TRANSIENT;
    if (request_failure.error != WEATHER_ERROR_CANCELLED)
        weather_retry_finish(retry, rt_tick_get(), request_failure);
    save_retries();
    if (weather_cancelled()) return false;
    return ok;
}

static bool lookup_city(weather_config_t *cfg, const char *location)
{
    return lookup_city_query(cfg, location, NULL);
}

static bool search_error_is_not_found(const char *detail)
{
    if (!detail || !detail[0]) return false;
    return strstr(detail, "type=no-such-location") != NULL ||
           strstr(detail, "type=not-found") != NULL ||
           strstr(detail, "HTTP=204") != NULL ||
           strstr(detail, "API=404") != NULL;
}

static void search_cities_worker(void)
{
    while (!weather_cancelled())
    {
        char query[WEATHER_SEARCH_QUERY_MAX];
        uint32_t seq;
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        if (result.busy || search_pending_seq == search_handled_seq)
        {
            search_job_queued = false;
            search_job_service = NULL;
            rt_mutex_release(lock);
            return;
        }
        rt_snprintf(query, sizeof(query), "%s", search_pending_query);
        seq = search_pending_seq;
        search_handled_seq = seq;
        rt_mutex_release(lock);

        if (!query[0]) continue;

        weather_config_t cfg;
        weather_get_config(&cfg);
        weather_search_status_t status = WEATHER_SEARCH_FAILED;
        unsigned count = 0;

        if (!weather_config_valid(&cfg))
        {
            status = WEATHER_SEARCH_NO_CONFIG;
        }
        else if (!network_ready())
        {
            status = WEATHER_SEARCH_NO_NETWORK;
        }
        else
        {
            char loc_enc[192], path[288];
            if (!url_encode(loc_enc, sizeof(loc_enc), query))
            {
                status = WEATHER_SEARCH_EMPTY;
            }
            else
            {
                rt_snprintf(path, sizeof(path), "/geo/v2/city/lookup?location=%s&number=%u&lang=%s",
                            loc_enc, (unsigned)WEATHER_SEARCH_MAX, weather_api_lang());
                cJSON *root = get_json(&cfg, path);
                if (!root)
                {
                    if (weather_cancelled()) break;
                    if (search_error_is_not_found(server_detail))
                        status = WEATHER_SEARCH_EMPTY;
                    else if (!network_ready())
                        status = WEATHER_SEARCH_NO_NETWORK;
                    else
                        status = WEATHER_SEARCH_FAILED;
                }
                else
                {
                    if (!api_ok(root))
                    {
                        const char *ptype = weather_problem_type(root);
                        if (weather_api_code(root) == 404 ||
                            !strcmp(ptype, "no-such-location") || !strcmp(ptype, "not-found"))
                            status = WEATHER_SEARCH_EMPTY;
                        else
                            status = WEATHER_SEARCH_FAILED;
                    }
                    else
                    {
                        cJSON *cities = cJSON_GetObjectItemCaseSensitive(root, "location");
                        cJSON *item = NULL;
                        cJSON_ArrayForEach(item, cities)
                        {
                            if (count >= WEATHER_SEARCH_MAX) break;
                            weather_city_candidate_t *cand = &search_scratch[count];
                            memset(cand, 0, sizeof(*cand));
                            if (!copy_string(cand->city_id, sizeof(cand->city_id), item, "id") ||
                                !weather_city_id_valid(cand->city_id))
                                continue;
                            if (!copy_string(cand->name, sizeof(cand->name), item, "name"))
                                continue;
                            if (!parse_coordinate(item, "lat", 90, &cand->latitude) ||
                                !parse_coordinate(item, "lon", 180, &cand->longitude))
                                continue;
                            copy_string(cand->adm2, sizeof(cand->adm2), item, "adm2");
                            copy_string(cand->adm1, sizeof(cand->adm1), item, "adm1");
                            copy_string(cand->country, sizeof(cand->country), item, "country");
                            ++count;
                        }
                        status = count > 0 ? WEATHER_SEARCH_OK : WEATHER_SEARCH_EMPTY;
                    }
                    cJSON_Delete(root);
                }
            }
        }

        bool published = false;
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        if (search_pending_seq == seq)
        {
            search_state.status = status;
            rt_snprintf(search_state.query, sizeof(search_state.query), "%s", query);
            search_state.count = count;
            if (count > 0)
                memcpy(search_state.items, search_scratch, count * sizeof(search_scratch[0]));
            ++search_state.revision;
            published = (service != NULL);
        }
        rt_mutex_release(lock);
        if (published) epd_service_ui_request(service, 0);
    }

    rt_mutex_take(lock, RT_WAITING_FOREVER);
    search_job_queued = false;
    search_job_service = NULL;
    rt_mutex_release(lock);
}

static bool try_auto_locate(weather_config_t *cfg, bool fetch_if_uncached)
{
    if (!cfg || cfg->manual_city || !weather_config_valid(cfg)) return false;
    char fallback_city[32] = {0};
    overlay_eval_creds(cfg, fallback_city, sizeof(fallback_city));

    epd_cloud_geo_t geo;
    memset(&geo, 0, sizeof(geo));
    if (!epd_cloud_get_cached_geo(&geo) && fetch_if_uncached)
        (void)epd_cloud_fetch_geo_ip(&geo);

    /* Prefer city-name lookup so city-level IP geolocation resolves to the city
     * itself (e.g. "南京" 101190101) instead of snapping to a downtown district. */
    if (geo.valid && geo.city[0] && !str_ends_with(geo.city, "\xE7\x9C\x81"))
    {
        const char *adm = (geo.adm1[0] && strcmp(geo.adm1, geo.city) != 0) ? geo.adm1 : NULL;
        if (lookup_city_query(cfg, geo.city, adm))
        {
            LOG_I("auto-located city=%s (%s) from name=%s", cfg->city, cfg->city_id, geo.city);
            return true;
        }
        if (!weather_cancelled() && request_failure.error != WEATHER_ERROR_RATE_LIMIT &&
            request_failure.error != WEATHER_ERROR_REJECTED)
            memset(&retries[WEATHER_LOOKUP], 0, sizeof(retries[WEATHER_LOOKUP]));
    }

    if (geo.valid && (geo.lon != 0.0 || geo.lat != 0.0))
    {
        int32_t lon_e4 = (int32_t)(geo.lon * 10000.0 + (geo.lon >= 0.0 ? 0.5 : -0.5));
        int32_t lat_e4 = (int32_t)(geo.lat * 10000.0 + (geo.lat >= 0.0 ? 0.5 : -0.5));
        unsigned long lon_abs = (unsigned long)(lon_e4 < 0 ? -lon_e4 : lon_e4);
        unsigned long lat_abs = (unsigned long)(lat_e4 < 0 ? -lat_e4 : lat_e4);
        char coord[40];
        rt_snprintf(coord, sizeof(coord), "%s%lu.%04lu,%s%lu.%04lu",
                    lon_e4 < 0 ? "-" : "", lon_abs / 10000ul, lon_abs % 10000ul,
                    lat_e4 < 0 ? "-" : "", lat_abs / 10000ul, lat_abs % 10000ul);
        if (lookup_city(cfg, coord))
        {
            LOG_I("auto-located city=%s (%s) from %s", cfg->city, cfg->city_id, coord);
            return true;
        }
    }

    if (!weather_city_id_valid(cfg->city_id) && weather_city_id_valid(fallback_city))
    {
        if (lookup_city(cfg, fallback_city))
        {
            LOG_I("fallback-located city=%s (%s)", cfg->city, cfg->city_id);
            return true;
        }
    }
    return false;
}

static bool restore_city(weather_config_t *cfg, const char *id)
{
    weather_city_t city;
    if (!weather_history_find(id, &city)) return false;
    rt_snprintf(cfg->city_id, sizeof(cfg->city_id), "%s", city.city_id);
    rt_snprintf(cfg->city, sizeof(cfg->city), "%s", city.city);
    rt_snprintf(cfg->region, sizeof(cfg->region), "%s", city.region);
    cfg->latitude = city.latitude;
    cfg->longitude = city.longitude;
    return true;
}

static void reload_shared_config_worker(void)
{
    while (!weather_cancelled())
    {
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        if (!reload_pending)
        {
            reload_job_queued = false;
            reload_job_service = NULL;
            rt_mutex_release(lock);
            return;
        }
        reload_pending = false;
        rt_mutex_release(lock);

        char new_host[128], new_key[128];
        memset(new_host, 0, sizeof(new_host));
        memset(new_key, 0, sizeof(new_key));
        weather_shared_status_t st = weather_store_shared_load(new_host, sizeof(new_host),
                                                               new_key, sizeof(new_key));
        bool eval_managed = false;
        uint64_t eval_hash = weather_eval_fingerprint(&eval_managed);
        bool eval_changed = (eval_managed != applied_eval_managed) || (eval_hash != applied_eval_hash);
        if (st == WEATHER_SHARED_INVALID)
        {
            LOG_W("shared weather config reload skipped: invalid or unreadable");
            if (!eval_changed) continue;
        }
        else if (st != WEATHER_SHARED_OK)
        {
            new_host[0] = '\0';
            new_key[0] = '\0';
        }

        weather_config_t active;
        weather_info_t snap;

        rt_mutex_take(lock, RT_WAITING_FOREVER);
        if (st == WEATHER_SHARED_OK || st == WEATHER_SHARED_CLEARED ||
            (st == WEATHER_SHARED_NOT_FOUND && !legacy_creds_in_config_bin))
        {
            rt_snprintf(user_api_host, sizeof(user_api_host), "%s", new_host);
            rt_snprintf(user_api_key, sizeof(user_api_key), "%s", new_key);
        }
        rt_snprintf(config.api_host, sizeof(config.api_host), "%s", user_api_host);
        rt_snprintf(config.api_key, sizeof(config.api_key), "%s", user_api_key);
        active = config;
        snap = info;
        rt_mutex_release(lock);

        if (st == WEATHER_SHARED_OK || st == WEATHER_SHARED_CLEARED)
            legacy_creds_in_config_bin = false;

        overlay_eval_creds(&active, NULL, 0);
        bool creds_changed = strcmp(retry_owner.api_host, active.api_host) != 0 ||
                             strcmp(retry_owner.api_key, active.api_key) != 0;
        bool eff_changed = creds_changed || eval_changed;
        applied_eval_managed = eval_managed;
        applied_eval_hash = eval_hash;
        bool has_valid = weather_config_valid(&active);

        if (has_valid)
        {
            if (eff_changed || (!snap.valid && network_ready()))
            {
                memset(retries, 0, sizeof(retries));
                retry_owner = active;
                retry_initialized = true;
                last_period = rt_tick_get();
                for (unsigned i = 0; i < WEATHER_RETRY_COUNT; ++i)
                    weather_retry_start(&retries[i], last_period, true);
                save_retries();
                publish(&active, &snap);
                if (network_ready()) (void)refresh(&active);
            }
        }
        else if (!eval_managed && (eff_changed || snap.valid))
        {
            memset(retries, 0, sizeof(retries));
            retry_owner = active;
            retry_initialized = true;
            last_period = rt_tick_get();
            save_retries();
            empty_info(&snap, &active);
            snap.state = WEATHER_STATE_IDLE;
            publish(&active, &snap);
            (void)store_save_safe(&active, &snap);
        }

        wipe_secret(new_key, sizeof(new_key));
        wipe_secret(active.api_key, sizeof(active.api_key));
    }

    rt_mutex_take(lock, RT_WAITING_FOREVER);
    reload_job_queued = false;
    reload_job_service = NULL;
    rt_mutex_release(lock);
}

static void locale_refresh_worker(void)
{
    while (!weather_cancelled())
    {
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        if (!locale_refresh_pending)
        {
            locale_refresh_job_queued = false;
            locale_refresh_job_service = NULL;
            rt_mutex_release(lock);
            return;
        }
        locale_refresh_pending = false;
        rt_mutex_release(lock);

        weather_config_t active;
        weather_get_config(&active);
        if (weather_config_valid(&active))
        {
            memset(retries, 0, sizeof(retries));
            retry_owner = active;
            retry_initialized = true;
            last_period = rt_tick_get();
            for (unsigned i = 0; i < WEATHER_RETRY_COUNT; ++i)
                weather_retry_start(&retries[i], last_period, true);
            save_retries();
            if (network_ready()) (void)refresh(&active);
        }
        wipe_secret(active.api_key, sizeof(active.api_key));
    }

    rt_mutex_take(lock, RT_WAITING_FOREVER);
    locale_refresh_job_queued = false;
    locale_refresh_job_service = NULL;
    rt_mutex_release(lock);
}

static bool run_request(const weather_request_t *request)
{
    if (request->job == WEATHER_JOB_SEARCH)
    {
        search_cities_worker();
        return true;
    }
    if (request->job == WEATHER_JOB_RELOAD)
    {
        reload_shared_config_worker();
        return true;
    }
    if (request->job == WEATHER_JOB_LOCALE_REFRESH)
    {
        locale_refresh_worker();
        return true;
    }
    weather_config_t candidate;
    weather_info_t snapshot;
    weather_result_t completed = {0};
    completed.ticket = request->ticket;
    completed.job = request->job;
    completed.code = WEATHER_RESULT_SYNC_FAILED;
    server_detail[0] = '\0';
    bool ok = false;
    weather_get_config(&candidate);
    weather_get_info(&snapshot);
    if (request->job == WEATHER_JOB_SYNC)
    {
        if (!weather_config_valid(&candidate))
        {
            completed.code = WEATHER_RESULT_CONFIG_REQUIRED;
        }
        else if (last_refresh_ok_valid && refresh_complete && snapshot.valid &&
                 (rt_int32_t)(last_refresh_ok_tick - request->enqueued_tick) >= 0)
        {
            /* An in-flight background refresh already finished after this click. */
            ok = true;
            completed.code = WEATHER_RESULT_SYNC_OK;
        }
        else
        {
            schedule_refresh(true);
            ok = refresh(&candidate);
            if (ok) completed.code = refresh_complete ? WEATHER_RESULT_SYNC_OK : WEATHER_RESULT_SYNC_PARTIAL;
            else if (refresh_config_missing) completed.code = WEATHER_RESULT_CONFIG_REQUIRED;
        }
    }
    else if (request->job == WEATHER_JOB_IMPORT)
    {
        if (epd_eval_is_weather_managed())
        {
            completed.code = WEATHER_RESULT_OPERATION_FAILED;
        }
        else if (weather_store_import(&candidate, &completed.code))
        {
            if (weather_store_shared_save(candidate.api_host, candidate.api_key))
            {
                uint32_t shared_rev = storage_path_revision(WEATHER_SHARED_CONFIG_PATH);
                rt_mutex_take(lock, RT_WAITING_FOREVER);
                last_shared_rev = shared_rev;
                shared_rev_initialized = true;
                rt_mutex_release(lock);
                legacy_creds_in_config_bin = false;
                ok = store_save_safe(&candidate, &snapshot);
                if (ok)
                {
                    rt_mutex_take(lock, RT_WAITING_FOREVER);
                    config = candidate;
                    rt_snprintf(user_api_host, sizeof(user_api_host), "%s", candidate.api_host);
                    rt_snprintf(user_api_key, sizeof(user_api_key), "%s", candidate.api_key);
                    ++info.revision;
                    rt_mutex_release(lock);
                    completed.code = WEATHER_RESULT_IMPORT_OK;
                }
                else
                {
                    rt_mutex_take(lock, RT_WAITING_FOREVER);
                    shared_rev_initialized = false;
                    rt_mutex_release(lock);
                    completed.code = WEATHER_RESULT_CONFIG_SAVE_FAILED;
                }
            }
            else completed.code = WEATHER_RESULT_CONFIG_SAVE_FAILED;
        }
    }
    else if (request->job == WEATHER_JOB_AUTO_LOCATE)
    {
        if (!weather_config_valid(&candidate))
        {
            completed.code = WEATHER_RESULT_CONFIG_REQUIRED;
        }
        else if (!wait_network())
        {
            completed.code = WEATHER_RESULT_NETWORK_UNAVAILABLE;
        }
        else
        {
            candidate.manual_city = 0;
            if (!try_auto_locate(&candidate, true))
            {
                completed.code = WEATHER_RESULT_AUTO_LOCATE_FAILED;
            }
            else
            {
                (void)weather_history_record(&candidate, true);
                if (strcmp(candidate.city_id, snapshot.city_id)) empty_info(&snapshot, &candidate);
                rt_snprintf(snapshot.city, sizeof(snapshot.city), "%s", candidate.city);
                rt_snprintf(snapshot.region, sizeof(snapshot.region), "%s", candidate.region);
                ok = store_save_safe(&candidate, &snapshot);
                if (ok)
                {
                    publish(&candidate, &snapshot);
                    completed.code = WEATHER_RESULT_CITY_OK;
                    rt_snprintf(completed.city, sizeof(completed.city), "%s", candidate.city);
                }
                else
                {
                    completed.code = WEATHER_RESULT_CITY_SAVE_FAILED;
                }
            }
        }
    }
    else if (request->job == WEATHER_JOB_CITY || request->job == WEATHER_JOB_HISTORY_CITY ||
             request->job == WEATHER_JOB_SELECT_CITY)
    {
        bool from_history = request->job == WEATHER_JOB_HISTORY_CITY;
        bool from_select = request->job == WEATHER_JOB_SELECT_CITY;
        bool resolved = false;
        if (from_select)
        {
            weather_city_candidate_t sel;
            rt_mutex_take(lock, RT_WAITING_FOREVER);
            sel = pending_selected_city;
            rt_mutex_release(lock);
            if (weather_city_id_valid(sel.city_id) && !strcmp(sel.city_id, request->city_id) && sel.name[0])
            {
                rt_snprintf(candidate.city_id, sizeof(candidate.city_id), "%s", sel.city_id);
                rt_snprintf(candidate.city, sizeof(candidate.city), "%s", sel.name);
                if (sel.country[0] && sel.adm1[0])
                    rt_snprintf(candidate.region, sizeof(candidate.region), "%s %s", sel.country, sel.adm1);
                else if (sel.adm1[0])
                    rt_snprintf(candidate.region, sizeof(candidate.region), "%s", sel.adm1);
                else
                    rt_snprintf(candidate.region, sizeof(candidate.region), "%s", sel.country);
                candidate.latitude = sel.latitude;
                candidate.longitude = sel.longitude;
                resolved = true;
            }
            else completed.code = WEATHER_RESULT_CITY_LOOKUP_FAILED;
        }
        else if (from_history)
        {
            if (!restore_city(&candidate, request->city_id))
                completed.code = WEATHER_RESULT_HISTORY_NOT_FOUND;
            else resolved = true;
        }
        else if (!weather_config_valid(&candidate))
        {
            LOG_W("stage=city-config credentials not configured");
            completed.code = WEATHER_RESULT_CONFIG_REQUIRED;
        }
        else if (!wait_network())
        {
            LOG_W("stage=city-network IP route not ready");
            completed.code = WEATHER_RESULT_NETWORK_UNAVAILABLE;
        }
        else if (!lookup_city(&candidate, request->city_id))
            completed.code = WEATHER_RESULT_CITY_LOOKUP_FAILED;
        else resolved = true;

        if (resolved)
        {
            if (!weather_history_record(&candidate, true))
                completed.code = WEATHER_RESULT_HISTORY_SAVE_FAILED;
            else
            {
                candidate.manual_city = 1;
                if (strcmp(candidate.city_id, snapshot.city_id)) empty_info(&snapshot, &candidate);
                rt_snprintf(snapshot.city, sizeof(snapshot.city), "%s", candidate.city);
                rt_snprintf(snapshot.region, sizeof(snapshot.region), "%s", candidate.region);
                ok = store_save_safe(&candidate, &snapshot);
                if (ok)
                {
                    publish(&candidate, &snapshot);
                    completed.code = WEATHER_RESULT_CITY_OK;
                    rt_snprintf(completed.city, sizeof(completed.city), "%s", candidate.city);
                }
                else
                {
                    LOG_W("stage=city-store save failed");
                    completed.code = WEATHER_RESULT_CITY_SAVE_FAILED;
                }
            }
        }
    }
    if (ok && (request->job == WEATHER_JOB_IMPORT || request->job == WEATHER_JOB_CITY ||
               request->job == WEATHER_JOB_HISTORY_CITY || request->job == WEATHER_JOB_AUTO_LOCATE ||
               request->job == WEATHER_JOB_SELECT_CITY))
        schedule_refresh(true);
    completed.success = ok;
    if (!ok) rt_snprintf(completed.detail, sizeof(completed.detail), "%s", server_detail);
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    result = completed;
    bool run_pending_search = !weather_cancelled() &&
                              search_pending_seq != search_handled_seq &&
                              (!search_job_queued || search_job_service != service);
    if (run_pending_search)
    {
        search_job_queued = true;
        search_job_service = service;
    }
    rt_mutex_release(lock);
    wipe_secret(candidate.api_key, sizeof(candidate.api_key));
    epd_service_ui_request(service, 0);
    if (run_pending_search)
        search_cities_worker();
    return ok;
}

static void schedule_next_refresh(epd_service_t *context)
{
    weather_config_t current;
    weather_get_config(&current);
    if (!weather_config_valid(&current) || (!weather_city_id_valid(current.city_id) && current.manual_city)) {
        (void)epd_service_schedule(context, -1, false);
        return;
    }
    rt_tick_t now = rt_tick_get();
    rt_tick_t interval = rt_tick_from_millisecond(UPDATE_INTERVAL_MS);
    rt_tick_t elapsed = now - last_period;
    rt_int32_t delay = elapsed >= interval ? 0 : (rt_int32_t)(interval - elapsed);
    for (unsigned i = 0; i < WEATHER_PART_COUNT; ++i) {
        if (weather_retry_due(&retries[i], now)) delay = 0;
        else if (retries[i].pending && !retries[i].blocked &&
                 retries[i].remaining < (uint64_t)delay) delay = (rt_int32_t)retries[i].remaining;
    }
    /* The resident trigger survives a default RELEASE without keeping this
     * worker or module alive. Offline due work waits for a network event. */
    (void)epd_service_schedule(context, delay, true);
}

static void worker_entry(epd_service_t *context)
{
    rt_tick_t interval = rt_tick_from_millisecond(UPDATE_INTERVAL_MS);
    if (!lock || !requests) return;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    service = context;
    rt_mutex_release(lock);
    epd_service_set_reclaimable(context, true);
    if (!retry_initialized)
    {
        last_period = rt_tick_get();
        schedule_refresh(false);
    }

    while (!weather_cancelled())
    {
        weather_check_shared_config();
        weather_request_t request;
        if (rt_mq_recv(requests, &request, sizeof(request), 0) == RT_EOK)
        {
            (void)epd_service_schedule(context, -1, false);
            run_request(&request);
            schedule_next_refresh(context);
            epd_service_reclaim_release(context);
            continue;
        }
        rt_tick_t now = rt_tick_get();
        if ((rt_tick_t)(now - last_period) >= interval)
        {
            last_period = now;
            schedule_refresh(false);
        }
        rt_int32_t wait = interval - (rt_tick_t)(now - last_period);
        bool due = false;
        for (unsigned i = 0; i < WEATHER_PART_COUNT; ++i)
        {
            due |= weather_retry_due(&retries[i], now);
            if (retries[i].pending && !retries[i].blocked && retries[i].remaining &&
                retries[i].remaining < (uint64_t)wait) wait = (rt_int32_t)retries[i].remaining;
        }
        weather_config_t current;
        weather_get_config(&current);
        if (due && network_ready() && weather_config_valid(&current) &&
            (weather_city_id_valid(current.city_id) || !current.manual_city))
        {
            /* Timed refresh is accepted work just like a queued user refresh. */
            if (epd_service_reclaim_hold(context)) {
                (void)epd_service_schedule(context, -1, false);
                refresh(&current);
                schedule_next_refresh(context);
                epd_service_reclaim_release(context);
                continue;
            }
        }
        schedule_next_refresh(context);
        rt_tick_t eval_poll = rt_tick_from_millisecond(15000);
        if (wait > (rt_int32_t)eval_poll) wait = (rt_int32_t)eval_poll;
        epd_service_wait(service, wait);
    }
    weather_request_t abandoned;
    while (rt_mq_recv(requests, &abandoned, sizeof(abandoned), 0) == RT_EOK)
        epd_service_reclaim_release(context);
    /* Default quiesce may win before the first wait. Explicit stop rejects
     * this final registration through its resident trigger generation. */
    schedule_next_refresh(context);
    save_retries();
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    service = NULL;
    result.busy = false;
    result.success = false;
    result.code = WEATHER_RESULT_CANCELLED;
    result.city[0] = result.detail[0] = '\0';
    if (search_state.status == WEATHER_SEARCH_LOADING)
    {
        search_state.status = WEATHER_SEARCH_FAILED;
        ++search_state.revision;
    }
    search_job_queued = false;
    search_job_service = NULL;
    rt_mutex_release(lock);
}

static rt_err_t weather_service_init(void)
{
    if (requests) return RT_EOK;
    if (!lock) lock = rt_mutex_create("wx_lock", RT_IPC_FLAG_PRIO);
    if (!lock) return -RT_ENOMEM;
    memset(&config, 0, sizeof(config));
    memset(user_api_host, 0, sizeof(user_api_host));
    memset(user_api_key, 0, sizeof(user_api_key));
    legacy_creds_in_config_bin = false;
    empty_info(&info, &config);

    bool have_store = weather_store_load(&config, &info);
    bool had_legacy_creds = have_store && (config.api_host[0] != '\0' || config.api_key[0] != '\0');
    bool legacy_valid = have_store && weather_config_valid(&config);
    uint32_t rev = storage_path_revision(WEATHER_SHARED_CONFIG_PATH);

    char sh_host[128], sh_key[128];
    memset(sh_host, 0, sizeof(sh_host));
    memset(sh_key, 0, sizeof(sh_key));
    weather_shared_status_t shared_st = weather_store_shared_load(sh_host, sizeof(sh_host),
                                                                  sh_key, sizeof(sh_key));
    bool eval_managed = epd_eval_is_weather_managed();

    if (shared_st == WEATHER_SHARED_OK)
    {
        rt_snprintf(user_api_host, sizeof(user_api_host), "%s", sh_host);
        rt_snprintf(user_api_key, sizeof(user_api_key), "%s", sh_key);
        rt_snprintf(config.api_host, sizeof(config.api_host), "%s", sh_host);
        rt_snprintf(config.api_key, sizeof(config.api_key), "%s", sh_key);
        if (had_legacy_creds && !eval_managed)
            (void)store_save_safe(&config, &info);
    }
    else if (shared_st == WEATHER_SHARED_CLEARED)
    {
        memset(config.api_host, 0, sizeof(config.api_host));
        memset(config.api_key, 0, sizeof(config.api_key));
        if ((had_legacy_creds || info.valid) && !eval_managed)
        {
            empty_info(&info, &config);
            (void)store_save_safe(&config, &info);
        }
    }
    else if (shared_st == WEATHER_SHARED_NOT_FOUND)
    {
        if (legacy_valid)
        {
            rt_snprintf(user_api_host, sizeof(user_api_host), "%s", config.api_host);
            rt_snprintf(user_api_key, sizeof(user_api_key), "%s", config.api_key);
            if (!eval_managed)
            {
                if (weather_store_shared_save(user_api_host, user_api_key))
                {
                    rev = storage_path_revision(WEATHER_SHARED_CONFIG_PATH);
                    legacy_creds_in_config_bin = false;
                    (void)store_save_safe(&config, &info);
                }
                else
                {
                    LOG_W("legacy weather credential migration failed; retaining config.bin");
                    legacy_creds_in_config_bin = true;
                }
            }
            else
            {
                legacy_creds_in_config_bin = true;
            }
        }
        else
        {
            memset(config.api_host, 0, sizeof(config.api_host));
            memset(config.api_key, 0, sizeof(config.api_key));
        }
    }
    else
    {
        LOG_W("shared weather config invalid; ignoring stored credentials");
        memset(config.api_host, 0, sizeof(config.api_host));
        memset(config.api_key, 0, sizeof(config.api_key));
    }
    wipe_secret(sh_key, sizeof(sh_key));

    last_shared_rev = rev;
    last_eval_hash = weather_eval_fingerprint(&last_eval_managed);
    applied_eval_managed = last_eval_managed;
    applied_eval_hash = last_eval_hash;
    shared_rev_initialized = true;

    {
        weather_config_t eff = config;
        overlay_eval_creds(&eff, NULL, 0);
        bool eff_valid = weather_config_valid(&eff);
        bool had_valid_info = info.valid;
        if (!eff_valid || strcmp(info.city_id, config.city_id) ||
            info.forecast_count < 0 || info.forecast_count > WEATHER_FORECAST_MAX)
        {
            empty_info(&info, &config);
            if (had_valid_info && !eff_valid && !last_eval_managed)
                (void)store_save_safe(&config, &info);
        }
        info.state = info.valid ? WEATHER_STATE_CACHED : WEATHER_STATE_IDLE;
        retry_owner = eff;
        retry_initialized = weather_store_retry_load(&eff, retries, &last_period);
        wipe_secret(eff.api_key, sizeof(eff.api_key));
    }
    info.revision = 1;
    if (!weather_history_init())
    {
        rt_mutex_delete(lock);
        lock = RT_NULL;
        return -RT_ENOMEM;
    }
    /* Seed before pages can take their first history snapshot. */
    if (config.city[0] && weather_city_id_valid(config.city_id) &&
        !weather_history_record(&config, false)) LOG_W("city history seed failed");
    requests = rt_mq_create("wx_jobs", sizeof(weather_request_t), 4, RT_IPC_FLAG_FIFO);
    if (!requests)
    {
        weather_history_deinit();
        rt_mutex_delete(lock);
        lock = RT_NULL;
        return -RT_ENOMEM;
    }
    memset(&search_state, 0, sizeof(search_state));
    search_pending_query[0] = '\0';
    search_pending_seq = search_handled_seq = 0;
    search_job_queued = false;
    search_job_service = NULL;
    reload_pending = false;
    reload_job_queued = false;
    reload_job_service = NULL;
    locale_is_en = !strcmp(epd_locale_get(), "en_us");
    locale_initialized = true;
    locale_dirty = false;
    city_locale_stale = false;
    locale_refresh_pending = false;
    locale_refresh_job_queued = false;
    locale_refresh_job_service = NULL;
    memset(&pending_selected_city, 0, sizeof(pending_selected_city));
    return RT_EOK;
}

bool weather_service_ready(void) { return lock && requests; }

/* dlopen initializes the model before either a page or the worker can use it. */
static void weather_module_init(void)
{
    weather_json_init();
    weather_service_init();
}

static void weather_module_cleanup(void)
{
    /* Both the UI reference and the cooperative worker reference are gone. */
    if (requests) rt_mq_delete(requests);
    weather_history_deinit();
    if (lock) rt_mutex_delete(lock);
    requests = NULL;
    lock = NULL;
    service = NULL;
    summary_published = false;
    reload_pending = false;
    reload_job_queued = false;
    reload_job_service = NULL;
    locale_initialized = false;
    locale_is_en = false;
    locale_dirty = false;
    city_locale_stale = false;
    locale_refresh_pending = false;
    locale_refresh_job_queued = false;
    locale_refresh_job_service = NULL;
    shared_rev_initialized = false;
    last_shared_rev = 0;
    last_eval_managed = false;
    applied_eval_managed = false;
    last_eval_hash = 0;
    applied_eval_hash = 0;
    legacy_creds_in_config_bin = false;
    last_refresh_ok_valid = false;
    last_refresh_ok_tick = 0;
    defer_retry_save = false;
    active_http_session = NULL;
    wipe_secret(user_api_key, sizeof(user_api_key));
    wipe_secret(config.api_key, sizeof(config.api_key));
}

MODULE_INIT_DEF(weather_module_init)
MODULE_CLEANUP_DEF(weather_module_cleanup)

static rt_err_t weather_request_reload(void)
{
    if (!requests || !lock) return -RT_ERROR;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    if (!requests || !service || weather_cancelled())
    {
        rt_mutex_release(lock);
        return -RT_EBUSY;
    }
    rt_err_t ret = RT_EOK;
    if (!reload_job_queued || reload_job_service != service)
    {
        if (!epd_service_reclaim_hold(service))
        {
            rt_mutex_release(lock);
            return -RT_EBUSY;
        }
        weather_request_t req = {0};
        req.job = WEATHER_JOB_RELOAD;
        ret = rt_mq_send(requests, &req, sizeof(req));
        if (ret == RT_EOK)
        {
            reload_pending = true;
            reload_job_queued = true;
            reload_job_service = service;
            epd_service_wake(service);
        }
        else
        {
            epd_service_reclaim_release(service);
        }
    }
    else
    {
        reload_pending = true;
        epd_service_wake(service);
    }
    rt_mutex_release(lock);
    return ret;
}

void weather_check_shared_config(void)
{
    if (!requests || !lock) return;
    uint32_t rev = storage_path_revision(WEATHER_SHARED_CONFIG_PATH);
    bool eval_managed = false;
    uint64_t eval_hash = weather_eval_fingerprint(&eval_managed);
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    bool unchanged = shared_rev_initialized && rev == last_shared_rev &&
                     eval_managed == last_eval_managed && eval_hash == last_eval_hash;
    rt_mutex_release(lock);
    if (unchanged) return;
    if (weather_request_reload() == RT_EOK)
    {
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        last_shared_rev = rev;
        last_eval_managed = eval_managed;
        last_eval_hash = eval_hash;
        shared_rev_initialized = true;
        rt_mutex_release(lock);
    }
}

static bool weather_request_locale_refresh(void)
{
    if (!requests || !lock) return false;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    if (!requests || !service || weather_cancelled())
    {
        rt_mutex_release(lock);
        return false;
    }
    rt_err_t ret = RT_EOK;
    if (!locale_refresh_job_queued || locale_refresh_job_service != service)
    {
        if (!epd_service_reclaim_hold(service))
        {
            rt_mutex_release(lock);
            return false;
        }
        weather_request_t req = {0};
        req.job = WEATHER_JOB_LOCALE_REFRESH;
        ret = rt_mq_send(requests, &req, sizeof(req));
        if (ret == RT_EOK)
        {
            locale_refresh_pending = true;
            locale_refresh_job_queued = true;
            locale_refresh_job_service = service;
            epd_service_wake(service);
        }
        else
        {
            epd_service_reclaim_release(service);
        }
    }
    else
    {
        locale_refresh_pending = true;
        epd_service_wake(service);
    }
    rt_mutex_release(lock);
    return ret == RT_EOK;
}

static bool weather_service_ui_process(epd_service_t *context, bool stopping)
{
    if (stopping)
    {
        if (retry_dirty) LOG_W("retry state not saved; stopping with memory-only cooldown");
        if (lock)
        {
            rt_mutex_take(lock, RT_WAITING_FOREVER);
            search_job_queued = false;
            search_job_service = NULL;
            reload_pending = false;
            reload_job_queued = false;
            reload_job_service = NULL;
            locale_refresh_pending = false;
            locale_refresh_job_queued = false;
            locale_refresh_job_service = NULL;
            rt_mutex_release(lock);
        }
        summary_published = false;
        summary_revision = summary_locale_revision = 0;
        return true;
    }
    epd_service_ui_watch(context, EPD_SERVICE_UI_DISPLAY | EPD_SERVICE_UI_SETTINGS | EPD_SERVICE_UI_FILES);
    weather_check_shared_config();
    bool need_locale_refresh = false;
    if (lock)
    {
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        weather_sync_locale_locked();
        need_locale_refresh = locale_dirty;
        rt_mutex_release(lock);
    }
    if (need_locale_refresh)
    {
        weather_config_t cfg;
        weather_get_config(&cfg);
        bool valid = weather_config_valid(&cfg);
        wipe_secret(cfg.api_key, sizeof(cfg.api_key));
        if (!valid || weather_request_locale_refresh())
        {
            rt_mutex_take(lock, RT_WAITING_FOREVER);
            locale_dirty = false;
            rt_mutex_release(lock);
        }
    }
    weather_data_update();
    weather_ui_process();
    weather_info_t snapshot;
    /* The revision belongs to the same copy as the displayed business data. */
    weather_get_info(&snapshot);
    uint32_t locale_revision = epd_locale_revision();
    if (!summary_published || snapshot.revision != summary_revision ||
        locale_revision != summary_locale_revision)
    {
        char text[128];
        if (snapshot.parts[WEATHER_NOW].valid)
            EPD_FMT_weather_summary(text, sizeof(text), snapshot.city, snapshot.text, snapshot.temperature);
        else
            rt_snprintf(text, sizeof(text), "%s", epd_get_str(weather_no_data));
        epd_service_publish_summary(context, text);
        summary_revision = snapshot.revision;
        summary_locale_revision = locale_revision;
        summary_published = true;
    }
    return false;
}

int weather_command(int argc, char **argv);
const epd_background_t epd_app_background = {
    .run = worker_entry, .stack_size = 12288, .priority = 21, .network = true,
    .command = weather_command, .ui_process = weather_service_ui_process
};

rt_err_t weather_request_job(weather_job_t job, const char *city_id, uint32_t *ticket)
{
    weather_request_t request = {0};
    if (!requests) return -RT_ERROR;
    if (job <= WEATHER_JOB_NONE || job > WEATHER_JOB_SELECT_CITY ||
        ((job == WEATHER_JOB_CITY || job == WEATHER_JOB_HISTORY_CITY ||
          job == WEATHER_JOB_SELECT_CITY) &&
         !weather_city_id_valid(city_id))) return -RT_EINVAL;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    weather_sync_locale_locked();
    if (!requests || !service || weather_cancelled()) { rt_mutex_release(lock); return -RT_EBUSY; }
    if (result.busy) { rt_mutex_release(lock); return -RT_EBUSY; }
    if (!epd_service_reclaim_hold(service)) { rt_mutex_release(lock); return -RT_EBUSY; }
    weather_result_t previous = result;
    memset(&result, 0, sizeof(result));
    if (++next_ticket == 0) ++next_ticket;
    request.job = job;
    request.ticket = next_ticket;
    request.enqueued_tick = rt_tick_get();
    if (city_id) rt_snprintf(request.city_id, sizeof(request.city_id), "%s", city_id);
    result.job = job;
    result.ticket = request.ticket;
    result.busy = true;
    result.code = WEATHER_RESULT_WORKING;
    rt_err_t ret = rt_mq_send(requests, &request, sizeof(request));
    if (ret == RT_EOK) { if (ticket) *ticket = request.ticket; epd_service_wake(service); }
    else
    {
        result = previous;
        epd_service_reclaim_release(service);
    }
    rt_mutex_release(lock);
    return ret;
}

void weather_get_result(weather_result_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!lock) return;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    *out = result;
    rt_mutex_release(lock);
}

void weather_get_config(weather_config_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!lock) return;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    *out = config;
    rt_mutex_release(lock);
    overlay_eval_creds(out, NULL, 0);
}

bool weather_get_info(weather_info_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!lock) return false;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    *out = info;
    rt_mutex_release(lock);
    return out->valid;
}

weather_state_t weather_get_state(void)
{
    if (!lock) return WEATHER_STATE_IDLE;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    weather_state_t state = info.state;
    rt_mutex_release(lock);
    return state;
}

rt_err_t weather_request_refresh(void)
{
    return weather_request_job(WEATHER_JOB_SYNC, RT_NULL, RT_NULL);
}

rt_err_t weather_set_city(const char *city_id)
{
    return weather_request_job(WEATHER_JOB_CITY, city_id, RT_NULL);
}

rt_err_t weather_search_cities(const char *query)
{
    if (!requests || !lock) return -RT_ERROR;
    if (!query || !query[0]) return -RT_EINVAL;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    weather_sync_locale_locked();
    if (!requests || !service || weather_cancelled())
    {
        rt_mutex_release(lock);
        return -RT_EBUSY;
    }
    rt_snprintf(search_pending_query, sizeof(search_pending_query), "%s", query);
    ++search_pending_seq;
    search_state.status = WEATHER_SEARCH_LOADING;
    rt_snprintf(search_state.query, sizeof(search_state.query), "%s", query);
    search_state.count = 0;
    ++search_state.revision;
    rt_err_t ret = RT_EOK;
    if (result.busy)
    {
        /* Active job will drain this pending search upon completion. */
        epd_service_wake(service);
    }
    else if (!search_job_queued || search_job_service != service)
    {
        if (!epd_service_reclaim_hold(service))
        {
            search_handled_seq = search_pending_seq;
            search_state.status = WEATHER_SEARCH_FAILED;
            ++search_state.revision;
            rt_mutex_release(lock);
            return -RT_EBUSY;
        }
        weather_request_t req = {0};
        req.job = WEATHER_JOB_SEARCH;
        ret = rt_mq_send(requests, &req, sizeof(req));
        if (ret == RT_EOK)
        {
            search_job_queued = true;
            search_job_service = service;
            epd_service_wake(service);
        }
        else
        {
            epd_service_reclaim_release(service);
            search_handled_seq = search_pending_seq;
            search_state.status = WEATHER_SEARCH_FAILED;
            ++search_state.revision;
        }
    }
    else
    {
        epd_service_wake(service);
    }
    rt_mutex_release(lock);
    return ret;
}

void weather_search_clear(void)
{
    if (!lock) return;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    search_pending_query[0] = '\0';
    ++search_pending_seq;
    search_handled_seq = search_pending_seq;
    search_state.status = WEATHER_SEARCH_IDLE;
    search_state.query[0] = '\0';
    search_state.count = 0;
    ++search_state.revision;
    rt_mutex_release(lock);
}

uint32_t weather_search_revision(void)
{
    if (!lock) return 0;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    uint32_t rev = search_state.revision;
    rt_mutex_release(lock);
    return rev;
}

void weather_get_search_state(weather_search_state_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!lock) return;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    *out = search_state;
    rt_mutex_release(lock);
}

rt_err_t weather_select_city_candidate(const weather_city_candidate_t *candidate, uint32_t *ticket)
{
    if (!candidate || !weather_city_id_valid(candidate->city_id) || !candidate->name[0])
        return -RT_EINVAL;
    if (!lock) return -RT_ERROR;
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    pending_selected_city = *candidate;
    rt_mutex_release(lock);
    return weather_request_job(WEATHER_JOB_SELECT_CITY, candidate->city_id, ticket);
}

static void coordinate_text(char *buffer, size_t capacity, int32_t coordinate)
{
    unsigned absolute = coordinate < 0 ? -coordinate : coordinate;
    rt_snprintf(buffer, capacity, "%s%u.%02u", coordinate < 0 ? "-" : "", absolute / 100, absolute % 100);
}

static bool fetch_air(const weather_config_t *cfg, weather_info_t *out)
{
    char path[128], latitude[16], longitude[16];
    coordinate_text(latitude, sizeof(latitude), cfg->latitude);
    coordinate_text(longitude, sizeof(longitude), cfg->longitude);
    rt_snprintf(path, sizeof(path), "/airquality/v1/current/%s/%s?lang=%s",
                latitude, longitude, weather_api_lang());
    cJSON *root = get_json(cfg, path);
    bool ok = false;
    if (!root) return false;
    if (cJSON_GetObjectItemCaseSensitive(root, "error"))
    {
        api_ok(root);
        cJSON_Delete(root);
        return false;
    }
    cJSON *indexes = cJSON_GetObjectItemCaseSensitive(root, "indexes"), *item;
    /* Keep China's AQI scale; do not substitute a different international index. */
    cJSON_ArrayForEach(item, indexes)
    {
        cJSON *code = cJSON_GetObjectItemCaseSensitive(item, "code");
        if (cJSON_IsString(code) && !strcmp(code->valuestring, "cn-mee"))
        {
            int value = number(item, "aqi", 0, 500);
            if (value != WEATHER_MISSING)
            {
                out->aqi = value;
                out->aqi_category[0] = '\0';
                struct tm received;
                out->parts[WEATHER_AIR].update_time[0] = '\0';
                /* Air v1 has no provider timestamp; record local receipt time. */
                if (system_time_get_local(&received))
                    strftime(out->parts[WEATHER_AIR].update_time,
                             sizeof(out->parts[WEATHER_AIR].update_time), "%Y-%m-%dT%H:%M:%S", &received);
                ok = true;
                copy_string(out->aqi_category, sizeof(out->aqi_category), item, "category");
            }
            break;
        }
    }
    cJSON_Delete(root);
    return ok;
}

static void publish(const weather_config_t *cfg, weather_info_t *data)
{
    rt_mutex_take(lock, RT_WAITING_FOREVER);
    data->revision = info.revision + 1;
    config = *cfg;
    if (epd_eval_is_weather_managed())
    {
        rt_snprintf(config.api_host, sizeof(config.api_host), "%s", user_api_host);
        rt_snprintf(config.api_key, sizeof(config.api_key), "%s", user_api_key);
    }
    info = *data;
    rt_mutex_release(lock);
    epd_service_ui_request(service, 0);
}

static unsigned long ticks_to_ms(rt_tick_t ticks)
{
    return (unsigned long)((uint64_t)ticks * 1000u / RT_TICK_PER_SECOND);
}

static bool refresh(const weather_config_t *cfg_in)
{
    weather_config_t active = *cfg_in;
    overlay_eval_creds(&active, NULL, 0);
    const weather_config_t *cfg = &active;
    weather_info_t fresh;
    bool updated = false;
    bool city_updated = false;
    rt_tick_t t_start = rt_tick_get();
    unsigned long ms_locate = 0, ms_part[WEATHER_PART_COUNT] = {0};
    refresh_complete = false;
    refresh_config_missing = false;
    if (!weather_config_valid(&active))
    {
        refresh_config_missing = true;
        return false;
    }
    if (!wait_network())
        return false;
    /* Keep one HTTP/1.1 keep-alive TLS session across locate + now + 7d + air
     * to avoid paying CA parse + DNS + TCP + TLS handshake four times in a row. */
    active_http_session = epd_http_session_create();
    defer_retry_save = true;
    weather_get_info(&fresh);
    fresh.state = WEATHER_STATE_REFRESHING;
    publish(&active, &fresh);
    rt_tick_t t_loc = rt_tick_get();
    if (!active.manual_city && !weather_city_id_valid(active.city_id))
    {
        if (try_auto_locate(&active, true))
        {
            if (strcmp(fresh.city_id, active.city_id)) empty_info(&fresh, &active);
            rt_snprintf(fresh.city, sizeof(fresh.city), "%s", active.city);
            rt_snprintf(fresh.region, sizeof(fresh.region), "%s", active.region);
            fresh.state = WEATHER_STATE_REFRESHING;
            city_updated = true;
        }
    }
    else if (weather_city_id_valid(active.city_id))
    {
        bool re_lookup = false;
        rt_mutex_take(lock, RT_WAITING_FOREVER);
        re_lookup = city_locale_stale;
        rt_mutex_release(lock);
        if (re_lookup)
        {
            memset(&retries[WEATHER_LOOKUP], 0, sizeof(retries[WEATHER_LOOKUP]));
            if (lookup_city(&active, active.city_id))
            {
                rt_mutex_take(lock, RT_WAITING_FOREVER);
                city_locale_stale = false;
                rt_mutex_release(lock);
                if (strcmp(fresh.city_id, active.city_id)) empty_info(&fresh, &active);
                rt_snprintf(fresh.city, sizeof(fresh.city), "%s", active.city);
                rt_snprintf(fresh.region, sizeof(fresh.region), "%s", active.region);
                fresh.state = WEATHER_STATE_REFRESHING;
                city_updated = true;
            }
        }
    }
    ms_locate = ticks_to_ms(rt_tick_get() - t_loc);
    if (strcmp(fresh.city_id, cfg->city_id)) empty_info(&fresh, cfg);
    if (!weather_config_valid(cfg) || !weather_city_id_valid(cfg->city_id))
    {
        defer_retry_save = false;
        fresh.state = fresh.valid ? WEATHER_STATE_CACHED : WEATHER_STATE_FAILED;
        publish(cfg, &fresh);
        (void)save_retries();
        if (city_updated) (void)store_save_safe(cfg, &fresh);
        epd_http_session_destroy(active_http_session);
        active_http_session = NULL;
        return false;
    }
    fresh.state = WEATHER_STATE_REFRESHING;
    for (unsigned i = 0; i < WEATHER_PART_COUNT && !weather_cancelled(); ++i)
    {
        if (!weather_retry_due(&retries[i], rt_tick_get())) continue;
        rt_tick_t t_part = rt_tick_get();
        weather_info_t candidate = fresh;
        char path[128];
        bool parsed;
        if (i == WEATHER_AIR) parsed = fetch_air(cfg, &candidate);
        else
        {
            rt_snprintf(path, sizeof(path), "/v7/weather/%s?location=%s&lang=%s",
                        i == WEATHER_NOW ? "now" : "7d", cfg->city_id, weather_api_lang());
            cJSON *root = get_json(cfg, path);
            parsed = i == WEATHER_NOW ? parse_now(root, &candidate) : parse_daily(root, &candidate);
            cJSON_Delete(root);
        }
        ms_part[i] = ticks_to_ms(rt_tick_get() - t_part);
        if (weather_cancelled())
        {
            if (request_failure.error == WEATHER_ERROR_RATE_LIMIT ||
                request_failure.error == WEATHER_ERROR_REJECTED || request_failure.retry_after)
                weather_retry_finish(&retries[i], rt_tick_get(), request_failure);
            break;
        }
        if (parsed)
        {
            fresh = candidate;
            fresh.parts[i].valid = true;
            fresh.valid = true;
            updated = true;
            request_failure = (weather_failure_t){WEATHER_ERROR_NONE, 0};
        }
        else if (request_failure.error == WEATHER_ERROR_NONE)
            request_failure.error = WEATHER_ERROR_TRANSIENT;
        fresh.parts[i].error = request_failure.error;
        weather_retry_finish(&retries[i], rt_tick_get(), request_failure);
        if (!parsed)
            LOG_W("part=%u error=%u attempts=%u blocked=%d", i, (unsigned)request_failure.error,
                  retries[i].attempts, retries[i].blocked);
        /* Publish WEATHER_NOW immediately so live temp/condition/icon appear at once;
         * defer remaining parts to the final publish to avoid intermediate EPD stalls. */
        if (i == WEATHER_NOW && parsed)
            publish(cfg, &fresh);
    }
    epd_http_session_destroy(active_http_session);
    active_http_session = NULL;
    defer_retry_save = false;
    refresh_complete = true;
    for (unsigned i = 0; i < WEATHER_PART_COUNT; ++i)
        if (!fresh.parts[i].valid || fresh.parts[i].error != WEATHER_ERROR_NONE || retries[i].pending)
            refresh_complete = false;
    fresh.state = updated ? WEATHER_STATE_UPDATED : fresh.valid ? WEATHER_STATE_CACHED : WEATHER_STATE_FAILED;
    rt_snprintf(fresh.status, sizeof(fresh.status), "%s",
                refresh_complete ? "updated" : updated ? "partial" : "sync_failed");
    if (updated && refresh_complete)
    {
        last_refresh_ok_tick = rt_tick_get();
        last_refresh_ok_valid = true;
    }
    publish(cfg, &fresh);
    unsigned long ui_ms = ticks_to_ms(rt_tick_get() - t_start);
    (void)save_retries();
    if (updated || city_updated)
    {
        if (!store_save_safe(cfg, &fresh)) LOG_W("weather cache save failed");
        if (updated && !weather_history_record(cfg, false)) LOG_W("city history save failed");
    }
    LOG_I("refresh ok=%u complete=%u ui=%lu ms total=%lu ms (locate=%lu now=%lu daily=%lu air=%lu)",
          (unsigned)updated, (unsigned)refresh_complete, ui_ms, ticks_to_ms(rt_tick_get() - t_start),
          ms_locate, ms_part[0], ms_part[1], ms_part[2]);
    return updated;
}
