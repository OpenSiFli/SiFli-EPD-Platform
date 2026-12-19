/* SPDX-License-Identifier: Apache-2.0 */
#include "weather_store.h"
#include "storage.h"
#include "storage_file.h"
#include "system_time.h"
#include <dfs_posix.h>
#include <dfs_fs.h>
#include <cJSON.h>
#include <string.h>
#include <stddef.h>
#include <ctype.h>
#include <errno.h>

#define CONFIG_MAGIC 0x57584332u
#define CACHE_MAGIC 0x57584932u
#define RECORD_VERSION 2u
#define RECORD_VERSION_V1 1u
#define CACHE_VERSION 4u
static char config_path[96], cache_path[96];

typedef struct
{
    char api_host[128], api_key[128];
    char city_id[WEATHER_CITY_ID_MAX], city[48], region[64];
    int32_t latitude, longitude;
} weather_config_v1_t;

typedef struct
{
    uint32_t host_crc, key_crc;
    int64_t saved_utc;
    rt_tick_t period_elapsed;
    weather_retry_t states[WEATHER_RETRY_COUNT];
} weather_retry_record_t;

typedef struct
{
    uint32_t config_crc;
    weather_info_t info;
    weather_retry_record_t retry;
} weather_cache_t;

static weather_config_t saved_config;
static bool saved_valid;
static weather_cache_t saved_cache;

static void wipe_secret(void *ptr, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) *p++ = 0u;
}

static void wipe_json_strings(cJSON *node)
{
    for (; node; node = node->next)
    {
        if (cJSON_IsString(node) && node->valuestring)
            wipe_secret(node->valuestring, strlen(node->valuestring));
        if (node->child) wipe_json_strings(node->child);
    }
}

bool weather_store_retry_save(const weather_config_t *config, const weather_retry_t *states, rt_tick_t last_period)
{
    if (!weather_config_valid(config)) return true;
    weather_retry_record_t record = {0};
    record.host_crc = storage_crc32(config->api_host, strlen(config->api_host));
    record.key_crc = storage_crc32(config->api_key, strlen(config->api_key));
    record.saved_utc = system_time_get_utc();
    rt_tick_t now = rt_tick_get();
    record.period_elapsed = now - last_period;
    memcpy(record.states, states, sizeof(record.states));
    for (unsigned i = 0; i < WEATHER_RETRY_COUNT; ++i)
        weather_retry_due(&record.states[i], now);
    saved_cache.retry = record;
    return storage_record_save(cache_path, CACHE_MAGIC, CACHE_VERSION, &saved_cache, sizeof(saved_cache));
}

bool weather_store_retry_load(const weather_config_t *config, weather_retry_t *states, rt_tick_t *last_period)
{
    weather_retry_record_t record = saved_cache.retry;
    if (!weather_config_valid(config) ||
        record.host_crc != storage_crc32(config->api_host, strlen(config->api_host)) ||
        record.key_crc != storage_crc32(config->api_key, strlen(config->api_key))) return false;
    int64_t utc = system_time_get_utc();
    uint64_t elapsed = 0;
    /* Whole-second clocks must never shorten a cooldown on reload. */
    if (record.saved_utc >= 1577836800 && utc > record.saved_utc)
        elapsed = (uint64_t)(utc - record.saved_utc - 1) * RT_TICK_PER_SECOND;
    rt_tick_t now = rt_tick_get();
    rt_tick_t period = rt_tick_from_millisecond(WEATHER_UPDATE_INTERVAL_MS);
    uint64_t age = elapsed + record.period_elapsed;
    *last_period = now - (age >= period ? period : (rt_tick_t)age);
    for (unsigned i = 0; i < WEATHER_RETRY_COUNT; ++i)
    {
        states[i] = record.states[i];
        states[i].remaining = elapsed >= states[i].remaining ? 0 : states[i].remaining - elapsed;
        states[i].observed_at = now;
    }
    return true;
}

bool weather_store_load(weather_config_t *config, weather_info_t *info)
{
    if (!storage_app_path(config_path, sizeof(config_path), "weather", STORAGE_APP_DATA, "config.bin") ||
        !storage_app_path(cache_path, sizeof(cache_path), "weather", STORAGE_APP_CACHE, "current.bin")) return false;
    weather_config_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    memset(&saved_cache, 0, sizeof(saved_cache));
    saved_valid = storage_record_load(config_path, CONFIG_MAGIC, RECORD_VERSION,
                                      &candidate, sizeof(candidate));
    if (!saved_valid)
    {
        weather_config_v1_t v1;
        if (storage_record_load(config_path, CONFIG_MAGIC, RECORD_VERSION_V1, &v1, sizeof(v1)))
        {
            memcpy(candidate.api_host, v1.api_host, sizeof(candidate.api_host));
            memcpy(candidate.api_key, v1.api_key, sizeof(candidate.api_key));
            memcpy(candidate.city_id, v1.city_id, sizeof(candidate.city_id));
            memcpy(candidate.city, v1.city, sizeof(candidate.city));
            memcpy(candidate.region, v1.region, sizeof(candidate.region));
            candidate.latitude = v1.latitude;
            candidate.longitude = v1.longitude;
            candidate.manual_city = candidate.city_id[0] ? 1u : 0u;
            saved_valid = true;
            wipe_secret(&v1, sizeof(v1));
        }
    }
    if (!saved_valid)
    {
        wipe_secret(&candidate, sizeof(candidate));
        return false;
    }
    *config = saved_config = candidate;
    wipe_secret(&candidate, sizeof(candidate));
    /* Cache is dispensable. Never combine a city's old snapshot with new config. */
    if (storage_record_load(cache_path, CACHE_MAGIC, CACHE_VERSION, &saved_cache, sizeof(saved_cache)))
    {
        if (saved_cache.config_crc == storage_crc32(config, sizeof(*config))) *info = saved_cache.info;
    }
    else memset(&saved_cache, 0, sizeof(saved_cache));
    return true;
}

bool weather_store_save(const weather_config_t *config, const weather_info_t *info)
{
    if (!storage_app_available("weather")) return false;
    weather_cache_t cache = saved_cache;
    cache.config_crc = storage_crc32(config, sizeof(*config));
    cache.info = *info;
    if (!storage_record_save(cache_path, CACHE_MAGIC, CACHE_VERSION, &cache, sizeof(cache))) return false;
    saved_cache = cache;
    /* Publish config last. An interrupted pair can invalidate cache, not config. */
    if ((!saved_valid || memcmp(config, &saved_config, sizeof(*config))) &&
        !storage_record_save(config_path, CONFIG_MAGIC, RECORD_VERSION, config, sizeof(*config))) return false;
    saved_config = *config;
    saved_valid = true;
    return true;
}

bool weather_config_valid(const weather_config_t *config)
{
    static const char suffix1[] = ".qweatherapi.com";
    static const char suffix2[] = ".qweather.com";
    if (!config) return false;
    size_t host_len = strlen(config->api_host), key_len = strlen(config->api_key);
    bool host_ok = (host_len > sizeof(suffix1) - 1 &&
                    !strcmp(config->api_host + host_len - (sizeof(suffix1) - 1), suffix1)) ||
                   (host_len > sizeof(suffix2) - 1 &&
                    !strcmp(config->api_host + host_len - (sizeof(suffix2) - 1), suffix2));
    if (!host_ok || host_len >= sizeof(config->api_host) ||
        key_len == 0 || key_len >= sizeof(config->api_key)) return false;
    unsigned char prev = '.';
    for (size_t i = 0; i < host_len; ++i)
    {
        unsigned char c = (unsigned char)config->api_host[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && c != '-' && c != '.') return false;
        if ((c == '.' && (prev == '.' || prev == '-')) || (c == '-' && prev == '.'))
            return false;
        prev = c;
    }
    if (prev == '.' || prev == '-') return false;
    for (size_t i = 0; i < key_len; ++i)
    {
        unsigned char c = (unsigned char)config->api_key[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && c != '-' && c != '_') return false;
    }
    return true;
}

static bool starts_with_https(const char *s, size_t n)
{
    static const char prefix[] = "https://";
    if (n < 8u) return false;
    for (size_t i = 0; i < 8u; ++i)
    {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
        if (c != (unsigned char)prefix[i]) return false;
    }
    return true;
}

static bool normalize_host(const char *raw, char *out, size_t cap)
{
    if (!raw || !out || cap == 0) return false;
    const char *text = raw;
    while (*text == ' ' || (unsigned)((unsigned char)*text - '\t') < 5u) ++text;
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == ' ' || (unsigned)((unsigned char)text[len - 1] - '\t') < 5u)) --len;
    if (starts_with_https(text, len)) { text += 8; len -= 8; }
    while (len > 0 && text[len - 1] == '/') --len;
    if (len == 0 || len >= cap) return false;
    for (size_t i = 0; i < len; ++i)
    {
        unsigned char c = (unsigned char)text[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
        out[i] = (char)c;
    }
    out[len] = '\0';
    return true;
}

weather_shared_status_t weather_store_shared_load(char *host, size_t host_cap,
                                                  char *key, size_t key_cap)
{
    char json[1025];
    weather_config_t parsed;
    int fd = -1, count;
    struct stat st;
    cJSON *root = RT_NULL, *ver, *host_item, *key_item;
    weather_shared_status_t status = WEATHER_SHARED_INVALID;

    if (host && host_cap) host[0] = '\0';
    if (key && key_cap) key[0] = '\0';
    memset(&parsed, 0, sizeof(parsed));
    memset(json, 0, sizeof(json));

    storage_lock();
    if (!storage_path_available(WEATHER_SHARED_CONFIG_PATH)) goto finish;
    (void)storage_file_recover(WEATHER_SHARED_CONFIG_PATH);
    errno = 0;
    fd = open(WEATHER_SHARED_CONFIG_PATH, O_RDONLY, 0);
    if (fd < 0)
    {
        int err = errno;
        status = (err == ENOENT || err == -ENOENT) ? WEATHER_SHARED_NOT_FOUND : WEATHER_SHARED_INVALID;
        goto finish;
    }
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 1024) goto finish;
    count = read(fd, json, st.st_size);
    if (count != st.st_size) goto finish;
    json[count] = '\0';

    const char *start = json;
    if (count >= 3 && (unsigned char)json[0] == 0xef &&
        (unsigned char)json[1] == 0xbb && (unsigned char)json[2] == 0xbf) start += 3;
    root = cJSON_ParseWithOpts(start, RT_NULL, 1);
    if (!cJSON_IsObject(root)) goto finish;
    ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (ver && (!cJSON_IsNumber(ver) || ver->valuedouble != 1.0)) goto finish;
    host_item = cJSON_GetObjectItemCaseSensitive(root, "api_host");
    key_item = cJSON_GetObjectItemCaseSensitive(root, "api_key");
    if (!cJSON_IsString(host_item) || !cJSON_IsString(key_item)) goto finish;

    if (host_item->valuestring[0] == '\0' && key_item->valuestring[0] == '\0')
    {
        status = WEATHER_SHARED_CLEARED;
        goto finish;
    }

    if (!normalize_host(host_item->valuestring, parsed.api_host, sizeof(parsed.api_host)) ||
        strlen(key_item->valuestring) >= sizeof(parsed.api_key)) goto finish;
    rt_snprintf(parsed.api_key, sizeof(parsed.api_key), "%s", key_item->valuestring);
    if (!weather_config_valid(&parsed)) goto finish;
    if ((host && strlen(parsed.api_host) >= host_cap) ||
        (key && strlen(parsed.api_key) >= key_cap)) goto finish;
    if (host && host_cap) rt_snprintf(host, host_cap, "%s", parsed.api_host);
    if (key && key_cap) rt_snprintf(key, key_cap, "%s", parsed.api_key);
    status = WEATHER_SHARED_OK;

finish:
    if (root)
    {
        wipe_json_strings(root);
        cJSON_Delete(root);
    }
    if (fd >= 0) close(fd);
    wipe_secret(json, sizeof(json));
    wipe_secret(&parsed, sizeof(parsed));
    storage_unlock();
    return status;
}

bool weather_store_shared_save(const char *host, const char *key)
{
    weather_config_t parsed;
    char buf[384];
    bool ok = false;

    memset(&parsed, 0, sizeof(parsed));
    memset(buf, 0, sizeof(buf));
    if (!host) host = "";
    if (!key) key = "";

    if (host[0] != '\0' || key[0] != '\0')
    {
        if (!normalize_host(host, parsed.api_host, sizeof(parsed.api_host)) ||
            strlen(key) >= sizeof(parsed.api_key)) goto finish;
        rt_snprintf(parsed.api_key, sizeof(parsed.api_key), "%s", key);
        if (!weather_config_valid(&parsed)) goto finish;
    }

    int n = rt_snprintf(buf, sizeof(buf),
                        "{\"version\":1,\"api_host\":\"%s\",\"api_key\":\"%s\"}\n",
                        parsed.api_host, parsed.api_key);
    if (n <= 0 || (size_t)n >= sizeof(buf)) goto finish;
    ok = storage_file_replace(WEATHER_SHARED_CONFIG_PATH, buf, (size_t)n);

finish:
    wipe_secret(buf, sizeof(buf));
    wipe_secret(&parsed, sizeof(parsed));
    return ok;
}

bool weather_store_import(weather_config_t *config, weather_result_code_t *error)
{
    char path[128], json[1025];
    weather_config_t parsed;
    int fd = -1, count;
    struct stat st;
    cJSON *root = RT_NULL, *ver, *host, *key;
    bool ok = false;
    memset(&parsed, 0, sizeof(parsed));
    memset(json, 0, sizeof(json));
    *error = WEATHER_RESULT_SD_REQUIRED;
    storage_lock();
    if (!storage_available(STORAGE_SD)) goto finish;
    rt_snprintf(path, sizeof(path), STORAGE_SD_ROOT "/%s", WEATHER_CONFIG_FILE);
    *error = WEATHER_RESULT_CONFIG_NOT_FOUND;
    fd = open(path, O_RDONLY, 0);
    if (fd < 0) goto finish;
    *error = WEATHER_RESULT_CONFIG_INVALID;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 1024) goto finish;
    count = read(fd, json, st.st_size);
    if (count != st.st_size) goto finish;
    json[count] = '\0';
    const char *start = json;
    if (count >= 3 && (unsigned char)json[0] == 0xef &&
        (unsigned char)json[1] == 0xbb && (unsigned char)json[2] == 0xbf) start += 3;
    root = cJSON_ParseWithOpts(start, RT_NULL, 1);
    if (!cJSON_IsObject(root)) goto finish;
    ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (ver)
    {
        if (cJSON_GetArraySize(root) != 3 || !cJSON_IsNumber(ver) || ver->valuedouble != 1.0) goto finish;
    }
    else if (cJSON_GetArraySize(root) != 2) goto finish;
    host = cJSON_GetObjectItemCaseSensitive(root, "api_host");
    key = cJSON_GetObjectItemCaseSensitive(root, "api_key");
    if (!cJSON_IsString(host) || !cJSON_IsString(key) ||
        !normalize_host(host->valuestring, parsed.api_host, sizeof(parsed.api_host)) ||
        strlen(key->valuestring) >= sizeof(parsed.api_key)) goto finish;
    rt_snprintf(parsed.api_key, sizeof(parsed.api_key), "%s", key->valuestring);
    ok = weather_config_valid(&parsed);
    if (ok)
    {
        rt_snprintf(config->api_host, sizeof(config->api_host), "%s", parsed.api_host);
        rt_snprintf(config->api_key, sizeof(config->api_key), "%s", parsed.api_key);
        *error = WEATHER_RESULT_IMPORT_OK;
    }
finish:
    if (root)
    {
        wipe_json_strings(root);
        cJSON_Delete(root);
    }
    if (fd >= 0) close(fd);
    wipe_secret(json, sizeof(json));
    wipe_secret(&parsed, sizeof(parsed));
    storage_unlock();
    return ok;
}
