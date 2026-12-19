/* SPDX-License-Identifier: Apache-2.0 */
#include "weather_config.h"
#include "storage_file.h"
#include "oobe_store.h"
#include "app_background.h"
#include "app_service_internal.h"
#include "services/cloud/epd_eval.h"
#include "platform/epd_json.h"
#include "ui/platform/app_catalog.h"
#include "ui/platform/epd_power.h"
#include <cJSON.h>
#include <dfs_posix.h>
#include <string.h>
#include <strings.h>

#define WEATHER_CONFIG_MAX_JSON 1024u
#define WEATHER_EVAL_REV_BASE   0x40000000u

static const char k_path[] = WEATHER_SERVICE_CONFIG_PATH;

static struct
{
    weather_config_snapshot_t snap;
    uint32_t last_path_rev;
} s_state;

static __attribute__((noinline)) void wipe_mem(void *ptr, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) *p++ = 0u;
}

static void publish(bool initialized, bool configured, const char *host, uint32_t path_rev)
{
    rt_enter_critical();
    s_state.snap.initialized = initialized;
    s_state.snap.configured = s_state.snap.has_key = configured;
    s_state.last_path_rev = path_rev;
    memset(s_state.snap.api_host, 0, sizeof(s_state.snap.api_host));
    if (configured && host) strcpy(s_state.snap.api_host, host);
    uint32_t rev = s_state.snap.revision + 1u;
    s_state.snap.revision = (rev >= WEATHER_EVAL_REV_BASE) ? 1u : rev;
    rt_exit_critical();
}

static __attribute__((noinline)) char *json_str(const cJSON *obj, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (item && (item->type & 0xFF) == cJSON_String) ? item->valuestring : NULL;
}

/* Returns 0 if empty after trim, 1 if valid, -1 if invalid. out may be NULL. */
static int normalize_field(const char *raw, char *out, bool is_host)
{
    if (!raw) return 0;
    const char *s = raw;
    while (*s == ' ' || (unsigned)((unsigned char)*s - '\t') < 5u) ++s;
    size_t n = strlen(s);
    while (n > 0u && (s[n - 1u] == ' ' || (unsigned)((unsigned char)s[n - 1u] - '\t') < 5u)) --n;
    if (n == 0u) return 0;
    if (is_host)
    {
        if (n >= 8u && strncasecmp(s, "https://", 8u) == 0) { s += 8u; n -= 8u; }
        while (n > 0u && s[n - 1u] == '/') --n;
    }
    size_t cap = is_host ? WEATHER_CONFIG_HOST_MAX : WEATHER_CONFIG_KEY_MAX;
    if (n == 0u || n >= cap) return -1;
    unsigned char extra = is_host ? '.' : '_';
    unsigned char prev = '.';
    char host_buf[WEATHER_CONFIG_HOST_MAX];
    for (size_t i = 0u; i < n; ++i)
    {
        unsigned char c = (unsigned char)s[i];
        if (is_host && c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
        bool alnum = (unsigned)((c | 0x20u) - 'a') < 26u || (unsigned)(c - '0') < 10u;
        if (!alnum && c != '-' && c != extra) return -1;
        if (is_host)
        {
            if ((c == '.' && (prev == '.' || prev == '-')) || (c == '-' && prev == '.'))
                return -1;
            host_buf[i] = (char)c;
        }
        prev = c;
    }
    if (is_host)
    {
        host_buf[n] = '\0';
        if (prev == '.' || prev == '-' ||
            !((n > 16u && memcmp(host_buf + n - 16u, ".qweatherapi.com", 16u) == 0) ||
              (n > 13u && memcmp(host_buf + n - 13u, ".qweather.com", 13u) == 0)))
            return -1;
        if (out) memcpy(out, host_buf, n + 1u);
    }
    else if (out)
    {
        memcpy(out, s, n);
        out[n] = '\0';
    }
    return 1;
}

/* Caller holds storage_lock(). Returns -1 on transient I/O/OOM, 0 if cleared/absent, 1 if valid. */
static int sync_from_disk_locked(char *key_out)
{
    char json[WEATHER_CONFIG_MAX_JSON + 2u];
    char host[WEATHER_CONFIG_HOST_MAX];
    size_t json_len = 0u;
    int rc = -1;

    host[0] = '\0';
    if (!storage_file_recover(k_path)) return -1;

    int fd = open(k_path, O_RDONLY, 0);
    if (fd < 0)
    {
        int err = errno;
        if (err != ENOENT && err != -ENOENT) return -1;
    }
    else
    {
        bool io_ok = true;
        while (json_len <= WEATHER_CONFIG_MAX_JSON)
        {
            int r = read(fd, json + json_len, WEATHER_CONFIG_MAX_JSON + 1u - json_len);
            if (r <= 0) { if (r < 0) io_ok = false; break; }
            json_len += (size_t)r;
        }
        if (close(fd) != 0 || !io_ok) goto out;
    }

    rc = 0;
    if (json_len > 0u && json_len <= WEATHER_CONFIG_MAX_JSON)
    {
        cJSON *root = NULL;
        epd_json_status_t pst = epd_json_parse(json, json_len, &root);
        if (pst == EPD_JSON_NO_MEMORY) { rc = -1; goto out; }
        if (pst == EPD_JSON_OK && root && (root->type & 0xFF) == cJSON_Object)
        {
            const cJSON *jv = cJSON_GetObjectItemCaseSensitive(root, "version");
            char *hs = json_str(root, "api_host");
            char *ks = json_str(root, "api_key");
            if (jv && (jv->type & 0xFF) == cJSON_Number && jv->valueint == 1 &&
                normalize_field(hs, host, true) == 1 &&
                normalize_field(ks, key_out, false) == 1)
                rc = 1;
            if (ks) wipe_mem(ks, strlen(ks));
        }
        epd_json_delete(root);
    }

    publish(true, rc == 1, host, storage_path_revision(k_path));

out:
    wipe_mem(json, sizeof(json));
    return rc;
}

static rt_err_t commit_config(const char *api_host, const char *api_key, bool keep_key, bool save)
{
    char host[WEATHER_CONFIG_HOST_MAX];
    char key[WEATHER_CONFIG_KEY_MAX];
    char json[320];
    rt_err_t err = RT_EOK;

    host[0] = key[0] = '\0';
    storage_lock();

    if (epd_eval_is_weather_managed())
    {
        err = WEATHER_CONFIG_ERR_MANAGED;
        goto done;
    }

    if (save)
    {
        if (normalize_field(api_host, host, true) != 1) { err = -RT_EINVAL; goto done; }
        int kr = normalize_field(api_key, key, false);
        if (kr < 0 || (kr == 0 && !keep_key)) { err = -RT_EINVAL; goto done; }
        if (kr == 0)
        {
            int rc = sync_from_disk_locked(key);
            if (rc <= 0) { err = (rc < 0) ? -RT_EIO : -RT_EINVAL; goto done; }
        }
    }

    int n = rt_snprintf(json, sizeof(json),
                        "{\"version\":1,\"api_host\":\"%s\",\"api_key\":\"%s\"}",
                        host, key);
    if (!storage_file_replace(k_path, json, (size_t)n)) { err = -RT_EIO; goto done; }
    publish(true, save, host, storage_path_revision(k_path));

done:
    storage_unlock();
    wipe_mem(json, sizeof(json));
    wipe_mem(key, sizeof(key));

    if (err == RT_EOK)
    {
        app_service_ui_signal(EPD_SERVICE_UI_SETTINGS);
        if (!oobe_blocks_apps() && app_background_wake("weather"))
        {
            app_catalog_changed();
            epd_power_notify();
        }
    }
    return err;
}

void weather_config_snapshot(weather_config_snapshot_t *out)
{
    if (!out) return;
    if (epd_eval_is_weather_managed())
    {
        memset(out, 0, sizeof(*out));
        out->initialized = out->configured = out->managed = out->has_key = true;
        out->revision = WEATHER_EVAL_REV_BASE + epd_eval_revision();
        return;
    }
    uint32_t path_rev = storage_path_revision(k_path);
    rt_enter_critical();
    bool need_sync = !s_state.snap.initialized || path_rev == 0u || path_rev != s_state.last_path_rev;
    if (!need_sync) *out = s_state.snap;
    rt_exit_critical();
    if (need_sync)
    {
        storage_lock();
        (void)sync_from_disk_locked(NULL);
        storage_unlock();
        rt_enter_critical();
        *out = s_state.snap;
        rt_exit_critical();
    }
}

rt_err_t weather_config_save(const char *api_host, const char *api_key, bool keep_key)
{
    return commit_config(api_host, api_key, keep_key, true);
}

rt_err_t weather_config_remove(void)
{
    return commit_config(NULL, NULL, false, false);
}

void weather_config_reset_cache(void)
{
    publish(false, false, NULL, 0u);
}
