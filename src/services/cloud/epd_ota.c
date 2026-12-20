/* SPDX-License-Identifier: Apache-2.0 */
#include "epd_ota.h"
#include "epd_cloud.h"
#include "ed25519_verify.h"
#include "epd_dfu_request.h"
#include "epd_http_stream.h"
#include "epd_json.h"
#include "epd_memory.h"
#include "storage.h"
#include "sleep_guard.h"
#include "network.h"
#include "battery.h"
#include "system_time.h"
#include "system_time_internal.h"
#include "weather_config.h"
#include "ai_internal.h"
#include "speech_settings.h"
#include "ui/platform/epd_system_internal.h"
#include "ui/platform/epd_locale.h"
#include "ui/platform/epd_power.h"
#include "mem_section.h"
#include <cJSON.h>
#include <rtthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#ifdef PKG_USING_MBEDTLS
#include "mbedtls/sha256.h"
#endif

#define OTA_PENDING_PATH   "/flash/system/ota_pending.json"
#define OTA_SD_DIR         "/sdcard/.epd/ota"
#define OTA_BACKUP_DIR     "/sdcard/.epd/ota_backup"
#define OTA_NOTIF_APP_ID   "settings"
#define OTA_NOTIF_PAGE     "update"
#define OTA_MIN_BATTERY_PCT 30
#define OTA_WRITE_BUF_SIZE (16u * 1024u)
#define OTA_CONFIRM_MS     30000u

#define EV_OTA_CHECK_NOW    (1u << 0)
#define EV_OTA_DOWNLOAD     (1u << 1)
#define EV_OTA_BOOT_CONFIRM (1u << 2)
#define EV_OTA_INSTALL      (1u << 3)

typedef struct
{
    bool initialized;
    epd_ota_state_t state;
    epd_ota_error_t error;
    uint32_t revision;
    bool has_offer;
    epd_ota_offer_t offer;
    uint64_t downloaded_bytes;
    uint64_t total_bytes;
    char local_zip_path[128];
    char notif_id[EPD_NOTIFICATION_ID_SIZE];

    volatile bool cancel_requested;
    volatile bool pause_requested;

    /* L3 mandatory prompt 24h throttle */
    int64_t last_mandatory_prompt_utc;
    uint32_t last_mandatory_prompt_ver;

    /* Pending post-DFU confirmation */
    bool boot_pending_confirm;
    uint32_t pending_release_id;
    uint32_t pending_target_ver;
    uint32_t pending_from_ver;
    char pending_zip_path[128];
    bool pending_migrate;
    bool migrate_in_progress;

    struct rt_mutex lock;
    struct rt_event ev;
    rt_thread_t worker;
} ota_state_t;

L2_RET_BSS_SECT_BEGIN(epd_ota_state)
static ota_state_t s_ota L2_RET_BSS_SECT(epd_ota_state);
L2_RET_BSS_SECT_END
static bool s_ota_zeroed;
static sleep_guard_owner_t s_ota_hold = { .id = "epd_ota" };

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void ensure_ota_zeroed(void)
{
    if (!s_ota_zeroed)
    {
        memset(&s_ota, 0, sizeof(s_ota));
        rt_mutex_init(&s_ota.lock, "epd_ota", RT_IPC_FLAG_PRIO);
        rt_event_init(&s_ota.ev, "epd_ota", RT_IPC_FLAG_FIFO);
        s_ota_zeroed = true;
    }
}

static bool hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
    if (!hex || strlen(hex) != out_len * 2u) return false;
    for (size_t i = 0; i < out_len; ++i)
    {
        int hi = -1, lo = -1;
        char c0 = hex[2u * i], c1 = hex[2u * i + 1u];
        if (c0 >= '0' && c0 <= '9') hi = c0 - '0';
        else if (c0 >= 'a' && c0 <= 'f') hi = c0 - 'a' + 10;
        else if (c0 >= 'A' && c0 <= 'F') hi = c0 - 'A' + 10;
        if (c1 >= '0' && c1 <= '9') lo = c1 - '0';
        else if (c1 >= 'a' && c1 <= 'f') lo = c1 - 'a' + 10;
        else if (c1 >= 'A' && c1 <= 'F') lo = c1 - 'A' + 10;
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool is_valid_sha256_hex(const char *hex)
{
    uint8_t tmp[32];
    return hex_to_bytes(hex, tmp, sizeof(tmp));
}

static bool ota_is_en(void)
{
    return strncmp(epd_locale_get(), "en", 2) == 0;
}

static void publish_ota_notification(const char *ver_name, const char *text, bool ongoing)
{
    epd_notification_t n;
    memset(&n, 0, sizeof(n));
    copy_str(n.app_id, sizeof(n.app_id), OTA_NOTIF_APP_ID);
    rt_snprintf(n.id, sizeof(n.id), "ota-%s", (ver_name && ver_name[0]) ? ver_name : "update");
    copy_str(s_ota.notif_id, sizeof(s_ota.notif_id), n.id);
    copy_str(n.title, sizeof(n.title), ota_is_en() ? "System update available" : "系统更新可用");
    copy_str(n.text, sizeof(n.text), text ? text : "");
    copy_str(n.page, sizeof(n.page), OTA_NOTIF_PAGE);
    n.ongoing = ongoing;
    (void)epd_notification_publish_resident(&n);
    epd_power_notify();
}

static void dismiss_ota_notification(void)
{
    if (s_ota.notif_id[0])
    {
        (void)epd_notification_dismiss(OTA_NOTIF_APP_ID, s_ota.notif_id);
        s_ota.notif_id[0] = '\0';
    }
}

static void report_ota_status_cloud(uint32_t release_id, const char *state,
                                    uint32_t from_ver, const char *err_detail)
{
    if (!epd_cloud_is_configured() || !network_ready() || release_id == 0) return;
    char body[320];
    int n = rt_snprintf(body, sizeof(body),
                        "{\"release_id\":%lu,\"state\":\"%s\",\"from_version_code\":%lu,\"error_detail\":\"%s\"}",
                        (unsigned long)release_id, state ? state : "failed",
                        (unsigned long)from_ver, err_detail ? err_detail : "");
    if (n <= 0) return;
    int st = 0;
    char *resp = NULL;
    size_t rlen = 0;
    (void)epd_cloud_signed_request("POST", "/api/v1/ota/status", body, (size_t)n,
                                   "application/json", NULL, &st, &resp, &rlen);
    if (resp) epd_app_free(resp);
}

static void set_state_locked(epd_ota_state_t st, epd_ota_error_t err)
{
    s_ota.state = st;
    s_ota.error = err;
    s_ota.revision++;
    epd_power_notify();
}

/* ---------- Config backup/restore for migrate_flash_config ---------- */

static bool copy_single_file(const char *src, const char *dst)
{
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return false;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out_fd < 0) { close(in_fd); return false; }
    bool ok = false;
    uint8_t *tmp = epd_app_alloc(4096u, EPD_APP_PSRAM);
    if (tmp)
    {
        ssize_t r;
        ok = true;
        while ((r = read(in_fd, tmp, 4096u)) > 0)
        {
            if (write(out_fd, tmp, (size_t)r) != r) { ok = false; break; }
        }
        if (r < 0) ok = false;
        if (ok && fsync(out_fd) != 0) ok = false;
        epd_app_free(tmp);
    }
    if (close(out_fd) != 0) ok = false;
    close(in_fd);
    return ok;
}

static void backup_flash_configs_to_sd(void)
{
    static const char *const k_files[] = {
        "/flash/config/ai-services.json",
        "/flash/config/speech-services.json",
        "/flash/config/weather-service.json",
        "/flash/system/time.bin",
        "/flash/system/cloud_prefs.json",
    };
    if (!storage_card_io_available()) return;
    storage_lock();
    mkdir("/sdcard/.epd", 0755);
    mkdir(OTA_BACKUP_DIR, 0755);
    for (size_t i = 0; i < sizeof(k_files) / sizeof(k_files[0]); ++i)
    {
        const char *base = strrchr(k_files[i], '/');
        if (!base) continue;
        char dst[160];
        rt_snprintf(dst, sizeof(dst), "%s%s", OTA_BACKUP_DIR, base);
        (void)copy_single_file(k_files[i], dst);
    }
    storage_unlock();
}

static bool restore_flash_configs_from_sd(void)
{
    static const struct { const char *name; const char *dst; } k_map[] = {
        { "ai-services.json",     "/flash/config/ai-services.json" },
        { "speech-services.json", "/flash/config/speech-services.json" },
        { "weather-service.json", "/flash/config/weather-service.json" },
        { "time.bin",             "/flash/system/time.bin" },
        { "cloud_prefs.json",     "/flash/system/cloud_prefs.json" },
    };
    if (!storage_card_io_available()) return false;
    uint32_t restored_mask = 0;
    bool all_ok = true;
    storage_lock();
    mkdir("/flash/config", 0755);
    mkdir("/flash/system", 0755);
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); ++i)
    {
        char src[160];
        rt_snprintf(src, sizeof(src), "%s/%s", OTA_BACKUP_DIR, k_map[i].name);
        struct stat st;
        if (stat(src, &st) == 0 && st.st_size > 0)
        {
            if (copy_single_file(src, k_map[i].dst))
            {
                unlink(src);
                restored_mask |= (1u << i);
            }
            else
            {
                all_ok = false;
            }
        }
    }
    storage_unlock();

    /* Re-sync / reload in-memory caches for any configs restored after async SD mount. */
    if (restored_mask & (1u << 0)) (void)ai_config_reload();
    if (restored_mask & (1u << 1)) (void)speech_config_load();
    if (restored_mask & (1u << 2)) weather_config_reset_cache();
    if (restored_mask & (1u << 3)) (void)system_time_reload();
    if (restored_mask & (1u << 4)) epd_cloud_reload_prefs();
    return all_ok;
}

static void try_pending_migrate_restore(void)
{
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (!s_ota.pending_migrate || s_ota.migrate_in_progress)
    {
        rt_mutex_release(&s_ota.lock);
        return;
    }
    s_ota.migrate_in_progress = true;
    rt_mutex_release(&s_ota.lock);

    bool done = restore_flash_configs_from_sd();

    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    s_ota.migrate_in_progress = false;
    if (done) s_ota.pending_migrate = false;
    rt_mutex_release(&s_ota.lock);
}

/* ---------- Streaming Range Download + SHA-256 + Ed25519 Verify ---------- */

typedef struct
{
    int fd;
    const char *part_path;
    const epd_http_stream_response_t *resp;
    uint64_t existing;
    bool status_checked;
    uint8_t *wbuf;
    size_t wlen;
    uint64_t written_total;
    bool io_error;
} ota_dl_ctx_t;

static bool ota_dl_flush(ota_dl_ctx_t *ctx)
{
    if (ctx->wlen == 0) return true;
    if (ctx->fd < 0) { ctx->io_error = true; return false; }
    storage_lock();
    ssize_t w = write(ctx->fd, ctx->wbuf, ctx->wlen);
    storage_unlock();
    if (w != (ssize_t)ctx->wlen) { ctx->io_error = true; return false; }
    ctx->written_total += ctx->wlen;
    ctx->wlen = 0;
    return true;
}

static bool ota_dl_cancelled(void *user)
{
    (void)user;
    return s_ota.cancel_requested || s_ota.pause_requested;
}

static epd_http_stream_action_t ota_dl_on_body(void *user, const unsigned char *data,
                                               size_t size, bool *valid_data)
{
    ota_dl_ctx_t *ctx = (ota_dl_ctx_t *)user;
    if (valid_data) *valid_data = true;
    if (s_ota.cancel_requested || s_ota.pause_requested) return EPD_HTTP_STREAM_CANCEL;

    int status = ctx->resp ? ctx->resp->status : 0;
    if (!ctx->status_checked)
    {
        ctx->status_checked = true;
        if (status != 200 && status != 206)
            return EPD_HTTP_STREAM_ERROR;
        if (status == 200 && ctx->existing > 0)
        {
            /* Server ignored Range or If-Range mismatched: restart cleanly from offset 0. */
            storage_lock();
            if (ctx->fd >= 0) { close(ctx->fd); ctx->fd = -1; }
            ctx->fd = open(ctx->part_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            storage_unlock();
            if (ctx->fd < 0) { ctx->io_error = true; return EPD_HTTP_STREAM_ERROR; }
            ctx->existing = 0;
            ctx->written_total = 0;
            ctx->wlen = 0;
            rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
            s_ota.downloaded_bytes = 0;
            s_ota.revision++;
            rt_mutex_release(&s_ota.lock);
            epd_power_notify();
        }
    }
    else if (status != 200 && status != 206)
    {
        return EPD_HTTP_STREAM_ERROR;
    }

    size_t off = 0;
    while (off < size)
    {
        size_t space = OTA_WRITE_BUF_SIZE - ctx->wlen;
        size_t take = (size - off) < space ? (size - off) : space;
        memcpy(ctx->wbuf + ctx->wlen, data + off, take);
        ctx->wlen += take;
        off += take;
        if (ctx->wlen == OTA_WRITE_BUF_SIZE)
        {
            if (!ota_dl_flush(ctx)) return EPD_HTTP_STREAM_ERROR;
            rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
            s_ota.downloaded_bytes = ctx->written_total;
            s_ota.revision++;
            rt_mutex_release(&s_ota.lock);
            epd_power_notify();
        }
    }
    return EPD_HTTP_STREAM_CONTINUE;
}

static bool verify_downloaded_package(const char *path, const epd_ota_offer_t *offer,
                                      epd_ota_error_t *out_err)
{
    if (!offer || !is_valid_sha256_hex(offer->package_sha256))
    {
        if (out_err) *out_err = EPD_OTA_ERR_SHA256;
        return false;
    }
#ifndef PKG_USING_MBEDTLS
    (void)path; (void)offer;
    if (out_err) *out_err = EPD_OTA_ERR_SHA256;
    return false;
#else
    uint8_t *rbuf = epd_app_alloc(8192u, EPD_APP_PSRAM);
    if (!rbuf) { if (out_err) *out_err = EPD_OTA_ERR_NO_SPACE; return false; }

    mbedtls_sha256_context sctx;
    mbedtls_sha256_init(&sctx);
    mbedtls_sha256_starts_ret(&sctx, 0);

    storage_lock();
    int fd = open(path, O_RDONLY);
    bool read_ok = false;
    if (fd >= 0)
    {
        ssize_t r;
        while ((r = read(fd, rbuf, 8192u)) > 0)
            mbedtls_sha256_update_ret(&sctx, rbuf, (size_t)r);
        read_ok = (r == 0);
        close(fd);
    }
    storage_unlock();

    uint8_t digest[32];
    mbedtls_sha256_finish_ret(&sctx, digest);
    mbedtls_sha256_free(&sctx);
    epd_app_free(rbuf);

    if (!read_ok) { if (out_err) *out_err = EPD_OTA_ERR_SHA256; return false; }

    char hex[65];
    static const char lut[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i)
    {
        hex[2 * i]     = lut[digest[i] >> 4];
        hex[2 * i + 1] = lut[digest[i] & 0x0Fu];
    }
    hex[64] = '\0';
    if (strcasecmp(hex, offer->package_sha256) != 0)
    {
        if (out_err) *out_err = EPD_OTA_ERR_SHA256;
        return false;
    }

    /* Ed25519 signature check over package_sha256 when OTA pubkey is configured.
     * Supports both canonical base64 (88 chars) and hex (128 chars) signatures. */
    const char *pub_hex = epd_cloud_ota_pubkey_hex();
    if (pub_hex && strlen(pub_hex) == 64u)
    {
        uint8_t pub[32], sig[64];
        bool sig_ok = false;
        size_t slen = strlen(offer->package_sig);
        if (slen == 128u)
        {
            sig_ok = hex_to_bytes(offer->package_sig, sig, 64u);
        }
        else if (slen >= 86u && slen <= 92u)
        {
            size_t olen = 0;
            /* Minimal standard base64 decode for 64-byte Ed25519 signature */
            uint32_t acc = 0;
            int bits = 0;
            bool b64_ok = true;
            for (size_t i = 0; i < slen && offer->package_sig[i] != '='; ++i)
            {
                unsigned char ch = (unsigned char)offer->package_sig[i];
                int v = -1;
                if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
                else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
                else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
                else if (ch == '+' || ch == '-') v = 62;
                else if (ch == '/' || ch == '_') v = 63;
                else { b64_ok = false; break; }
                acc = (acc << 6) | (uint32_t)v;
                bits += 6;
                if (bits >= 8)
                {
                    bits -= 8;
                    if (olen < sizeof(sig)) sig[olen++] = (uint8_t)((acc >> bits) & 0xFFu);
                    else { b64_ok = false; break; }
                }
            }
            sig_ok = b64_ok && (olen == 64u);
        }

        if (!hex_to_bytes(pub_hex, pub, 32u) || !sig_ok)
        {
            if (out_err) *out_err = EPD_OTA_ERR_SIGNATURE;
            return false;
        }
        bool verified = epd_ed25519_verify(pub, (const uint8_t *)offer->package_sha256,
                                           strlen(offer->package_sha256), sig) ||
                        epd_ed25519_verify(pub, digest, sizeof(digest), sig);
        if (!verified)
        {
            if (out_err) *out_err = EPD_OTA_ERR_SIGNATURE;
            return false;
        }
    }
    return true;
#endif
}

static void run_ota_check_worker(void)
{
    if (!epd_cloud_is_configured())
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_UNCONFIGURED);
        rt_mutex_release(&s_ota.lock);
        return;
    }
    if (!network_ready())
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_OFFLINE);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    char path[96];
    rt_snprintf(path, sizeof(path), "/api/v1/ota/check?lang=%s&fw_code=%lu",
                epd_locale_get(), (unsigned long)epd_cloud_fw_version_code());
    int status = 0;
    char *body = NULL;
    size_t len = 0;
    bool ok = epd_cloud_signed_request("GET", path, NULL, 0, NULL, NULL, &status, &body, &len);
    if (!ok || status != 200 || !body)
    {
        if (body) epd_app_free(body);
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NETWORK);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    cJSON *root = NULL;
    if (epd_json_parse(body, len, &root) == EPD_JSON_OK && cJSON_IsObject(root))
    {
        const cJSON *jtr = cJSON_GetObjectItemCaseSensitive(root, "build_trust");
        if (cJSON_IsString(jtr) && strcmp(jtr->valuestring, "unofficial") == 0)
        {
            epd_json_delete(root);
            epd_app_free(body);
            rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
            set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_UNOFFICIAL);
            rt_mutex_release(&s_ota.lock);
            return;
        }
        const cJSON *jota = cJSON_GetObjectItemCaseSensitive(root, "ota");
        if (cJSON_IsObject(jota))
        {
            epd_ota_offer_t offer;
            memset(&offer, 0, sizeof(offer));
            const cJSON *f;
            f = cJSON_GetObjectItemCaseSensitive(jota, "release_id");
            if (cJSON_IsNumber(f)) offer.release_id = (uint32_t)f->valuedouble;
            f = cJSON_GetObjectItemCaseSensitive(jota, "version_name");
            if (cJSON_IsString(f)) copy_str(offer.version_name, sizeof(offer.version_name), f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(jota, "version_code");
            if (cJSON_IsNumber(f)) offer.version_code = (uint32_t)f->valuedouble;
            f = cJSON_GetObjectItemCaseSensitive(jota, "build_id");
            if (cJSON_IsString(f)) copy_str(offer.build_id, sizeof(offer.build_id), f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(jota, "changelog");
            if (cJSON_IsString(f)) copy_str(offer.changelog, sizeof(offer.changelog), f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(jota, "package_url");
            if (cJSON_IsString(f)) copy_str(offer.package_url, sizeof(offer.package_url), f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(jota, "package_size");
            if (!cJSON_IsNumber(f)) f = cJSON_GetObjectItemCaseSensitive(jota, "package_bytes");
            if (cJSON_IsNumber(f)) offer.package_size = (uint64_t)f->valuedouble;
            f = cJSON_GetObjectItemCaseSensitive(jota, "package_sha256");
            if (cJSON_IsString(f)) copy_str(offer.package_sha256, sizeof(offer.package_sha256), f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(jota, "package_sig");
            if (cJSON_IsString(f)) copy_str(offer.package_sig, sizeof(offer.package_sig), f->valuestring);
            f = cJSON_GetObjectItemCaseSensitive(jota, "is_mandatory");
            if (!cJSON_IsBool(f)) f = cJSON_GetObjectItemCaseSensitive(jota, "mandatory");
            offer.mandatory = cJSON_IsBool(f) && cJSON_IsTrue(f);
            f = cJSON_GetObjectItemCaseSensitive(jota, "migrate_flash_config");
            offer.migrate_flash_config = cJSON_IsBool(f) && cJSON_IsTrue(f);

            if (offer.release_id > 0 && offer.version_code > epd_cloud_fw_version_code() &&
                is_valid_sha256_hex(offer.package_sha256))
                epd_ota_on_checkin_offer(&offer);
            else
            {
                rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
                s_ota.has_offer = false;
                set_state_locked(EPD_OTA_UP_TO_DATE, EPD_OTA_ERR_NONE);
                rt_mutex_release(&s_ota.lock);
            }
        }
        else
        {
            rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
            s_ota.has_offer = false;
            set_state_locked(EPD_OTA_UP_TO_DATE, EPD_OTA_ERR_NONE);
            rt_mutex_release(&s_ota.lock);
        }
    }
    else
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NETWORK);
        rt_mutex_release(&s_ota.lock);
    }
    if (root) epd_json_delete(root);
    epd_app_free(body);
}

static void run_ota_download_worker(void)
{
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (!s_ota.has_offer)
    {
        set_state_locked(EPD_OTA_IDLE, EPD_OTA_ERR_NONE);
        rt_mutex_release(&s_ota.lock);
        return;
    }
    epd_ota_offer_t offer = s_ota.offer;
    s_ota.cancel_requested = false;
    s_ota.pause_requested = false;
    set_state_locked(EPD_OTA_DOWNLOADING, EPD_OTA_ERR_NONE);
    rt_mutex_release(&s_ota.lock);

    if (!storage_card_io_available())
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NO_SDCARD);
        rt_mutex_release(&s_ota.lock);
        return;
    }
    storage_info_t sinfo;
    uint64_t need_bytes = (offer.package_size * 22u + 9u) / 10u;
    if (need_bytes < offer.package_size + (2u * 1024u * 1024u))
        need_bytes = offer.package_size + (2u * 1024u * 1024u);
    if (storage_info(STORAGE_SD, &sinfo) && sinfo.mounted &&
        sinfo.total > sinfo.used && (sinfo.total - sinfo.used) < need_bytes)
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NO_SPACE);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    char host[128], prefix[64];
    uint16_t port = 443u;
    if (!epd_cloud_get_endpoint(host, sizeof(host), &port, prefix, sizeof(prefix)))
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_UNCONFIGURED);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    char dl_path[192];
    rt_snprintf(dl_path, sizeof(dl_path), "%s/api/v1/ota/packages/%lu",
                prefix, (unsigned long)offer.release_id);

    char final_path[128], part_path[136];
    rt_snprintf(final_path, sizeof(final_path), "%s/ota_%lu.zip", OTA_SD_DIR, (unsigned long)offer.version_code);
    rt_snprintf(part_path, sizeof(part_path), "%s.part", final_path);

    storage_lock();
    mkdir("/sdcard/.epd", 0755);
    mkdir(OTA_SD_DIR, 0755);
    struct stat st;
    uint64_t existing = 0;
    if (stat(final_path, &st) == 0 && (uint64_t)st.st_size == offer.package_size && offer.package_size > 0)
    {
        storage_unlock();
        /* Already downloaded — skip directly to verification! */
        goto verify_file;
    }
    if (stat(part_path, &st) == 0 && st.st_size > 0 && (uint64_t)st.st_size < offer.package_size)
        existing = (uint64_t)st.st_size;
    else
        unlink(part_path);
    storage_unlock();

    report_ota_status_cloud(offer.release_id, "downloading", epd_cloud_fw_version_code(), "");

    uint8_t *wbuf = epd_app_alloc(OTA_WRITE_BUF_SIZE, EPD_APP_PSRAM);
    if (!wbuf)
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NO_SPACE);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    storage_lock();
    int fd = open(part_path, O_WRONLY | O_CREAT | (existing > 0 ? O_APPEND : O_TRUNC), 0644);
    storage_unlock();
    if (fd < 0)
    {
        epd_app_free(wbuf);
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NO_SDCARD);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    epd_http_stream_response_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.struct_size = sizeof(resp);
    resp.version = EPD_HTTP_STREAM_VERSION;

    ota_dl_ctx_t ctx = {
        .fd = fd,
        .part_path = part_path,
        .resp = &resp,
        .existing = existing,
        .status_checked = false,
        .wbuf = wbuf,
        .wlen = 0,
        .written_total = existing,
        .io_error = false,
    };
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    s_ota.downloaded_bytes = existing;
    s_ota.total_bytes = offer.package_size;
    s_ota.revision++;
    rt_mutex_release(&s_ota.lock);

    epd_http_header_t hdrs[2];
    size_t hc = 0;
    char range_val[48], if_range_val[32];
    if (existing > 0)
    {
        rt_snprintf(range_val, sizeof(range_val), "bytes=%lu-", (unsigned long)existing);
        hdrs[hc++] = (epd_http_header_t){ "Range", range_val };
        if (strlen(offer.package_sha256) >= 20u)
        {
            char sha20[21];
            memcpy(sha20, offer.package_sha256, 20u);
            sha20[20] = '\0';
            rt_snprintf(if_range_val, sizeof(if_range_val), "\"%s\"", sha20);
            hdrs[hc++] = (epd_http_header_t){ "If-Range", if_range_val };
        }
    }

    epd_http_stream_request_t req;
    memset(&req, 0, sizeof(req));
    req.struct_size = sizeof(req);
    req.version = EPD_HTTP_STREAM_VERSION;
    req.options = EPD_HTTP_STREAM_FIRST_BODY_DATA;
    req.host = host;
    req.port = port;
    req.path = dl_path;
    req.method = "GET";
    req.headers = hc > 0 ? hdrs : NULL;
    req.header_count = hc;
    req.connect_timeout_ms = 15000u;
    req.send_idle_timeout_ms = 15000u;
    req.first_data_timeout_ms = 30000u;
    req.idle_timeout_ms = 30000u;
    req.total_timeout_ms = 600000u;
    req.cancelled = ota_dl_cancelled;
    req.on_body = ota_dl_on_body;
    req.user = &ctx;

    bool ok = epd_http_stream_perform(&req, &resp);
    bool flush_ok = true;
    if (ctx.fd >= 0)
    {
        if (!s_ota.cancel_requested && !ctx.io_error &&
            (resp.status == 200 || resp.status == 206))
            flush_ok = ota_dl_flush(&ctx);
        storage_lock();
        fsync(ctx.fd);
        close(ctx.fd);
        storage_unlock();
        ctx.fd = -1;
    }
    epd_app_free(wbuf);

    if (s_ota.cancel_requested)
    {
        storage_lock(); unlink(part_path); storage_unlock();
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        s_ota.downloaded_bytes = 0;
        set_state_locked(EPD_OTA_AVAILABLE, EPD_OTA_ERR_NONE);
        rt_mutex_release(&s_ota.lock);
        return;
    }
    if (s_ota.pause_requested)
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        s_ota.downloaded_bytes = ctx.written_total;
        set_state_locked(EPD_OTA_PAUSED, EPD_OTA_ERR_NONE);
        rt_mutex_release(&s_ota.lock);
        return;
    }
    if (!ok || !flush_ok || ctx.io_error || (resp.status != 200 && resp.status != 206))
    {
        if (resp.status == 416)
        {
            storage_lock(); unlink(part_path); storage_unlock();
            ctx.written_total = 0;
        }
        report_ota_status_cloud(offer.release_id, "failed", epd_cloud_fw_version_code(), "download_error");
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        s_ota.downloaded_bytes = ctx.written_total;
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NETWORK);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    storage_lock();
    unlink(final_path);
    bool ren_ok = (rename(part_path, final_path) == 0);
    storage_unlock();
    if (!ren_ok)
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NO_SDCARD);
        rt_mutex_release(&s_ota.lock);
        return;
    }

verify_file:
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    s_ota.downloaded_bytes = offer.package_size;
    s_ota.total_bytes = offer.package_size;
    set_state_locked(EPD_OTA_VERIFYING, EPD_OTA_ERR_NONE);
    rt_mutex_release(&s_ota.lock);

    epd_ota_error_t verr = EPD_OTA_ERR_NONE;
    if (!verify_downloaded_package(final_path, &offer, &verr))
    {
        storage_lock(); unlink(final_path); storage_unlock();
        report_ota_status_cloud(offer.release_id, "failed", epd_cloud_fw_version_code(),
                                verr == EPD_OTA_ERR_SIGNATURE ? "sig_mismatch" : "sha256_mismatch");
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        s_ota.downloaded_bytes = 0;
        set_state_locked(EPD_OTA_ERROR, verr);
        rt_mutex_release(&s_ota.lock);
        return;
    }

    report_ota_status_cloud(offer.release_id, "verified", epd_cloud_fw_version_code(), "");
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    copy_str(s_ota.local_zip_path, sizeof(s_ota.local_zip_path), final_path);
    set_state_locked(EPD_OTA_READY_TO_INSTALL, EPD_OTA_ERR_NONE);
    rt_mutex_release(&s_ota.lock);

    char ntext[128];
    rt_snprintf(ntext, sizeof(ntext),
                ota_is_en() ? "%s ready; tap to restart & update" : "%s 已下载完成，点击重启更新",
                offer.version_name);
    publish_ota_notification(offer.version_name, ntext, false);
}

static void run_ota_install_worker(void)
{
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (s_ota.state != EPD_OTA_REBOOTING || !s_ota.local_zip_path[0])
    {
        rt_mutex_release(&s_ota.lock);
        return;
    }
    uint32_t rel_id = s_ota.offer.release_id;
    uint32_t ver_code = s_ota.offer.version_code;
    bool migrate_cfg = s_ota.offer.migrate_flash_config;
    char zip_path[128];
    copy_str(zip_path, sizeof(zip_path), s_ota.local_zip_path);
    rt_mutex_release(&s_ota.lock);

    if (migrate_cfg) backup_flash_configs_to_sd();

    /* Persist ota_pending.json before handing off to RAM DFU. */
    char pjson[320];
    int pn = rt_snprintf(pjson, sizeof(pjson),
                         "{\"release_id\":%lu,\"target_version_code\":%lu,\"from_version_code\":%lu,"
                         "\"zip_path\":\"%s\",\"migrate_flash_config\":%s}",
                         (unsigned long)rel_id,
                         (unsigned long)ver_code,
                         (unsigned long)epd_cloud_fw_version_code(),
                         zip_path,
                         migrate_cfg ? "true" : "false");
    storage_lock();
    mkdir("/flash/system", 0755);
    int fd = open(OTA_PENDING_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0)
    {
        if (pn > 0) { (void)write(fd, pjson, (size_t)pn); fsync(fd); }
        close(fd);
    }
    storage_unlock();

    /* Hand off to one-step RAM DFU (resets CPU on success). */
    rt_err_t rc = epd_dfu_request(zip_path);
    if (rc != RT_EOK)
    {
        storage_lock();
        unlink(OTA_PENDING_PATH);
        storage_unlock();
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_DFU_REQUEST);
        rt_mutex_release(&s_ota.lock);
    }
}

static void ota_worker_entry(void *arg)
{
    (void)arg;
    for (;;)
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        bool poll_boot = s_ota.boot_pending_confirm || s_ota.pending_migrate;
        rt_mutex_release(&s_ota.lock);

        rt_int32_t wait_ticks = poll_boot ? rt_tick_from_millisecond(2000u) : RT_WAITING_FOREVER;
        rt_uint32_t recved = 0;
        rt_err_t ev_rc = rt_event_recv(&s_ota.ev,
                                       EV_OTA_CHECK_NOW | EV_OTA_DOWNLOAD | EV_OTA_BOOT_CONFIRM | EV_OTA_INSTALL,
                                       RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                                       wait_ticks, &recved);
        if (ev_rc != RT_EOK) recved = 0;

        if (poll_boot || (recved & EV_OTA_BOOT_CONFIRM))
        {
            try_pending_migrate_restore();
            rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
            bool need_confirm = s_ota.boot_pending_confirm;
            rt_mutex_release(&s_ota.lock);
            if (need_confirm)
            {
                uint32_t up_ms = (uint32_t)((uint64_t)rt_tick_get() * 1000u / RT_TICK_PER_SECOND);
                if (up_ms >= OTA_CONFIRM_MS && sleep_guard_acquire_drain(&s_ota_hold))
                {
                    epd_ota_confirm_boot_if_due();
                    sleep_guard_release(&s_ota_hold);
                }
            }
        }
        if (recved & EV_OTA_CHECK_NOW)
        {
            if (sleep_guard_acquire_drain(&s_ota_hold))
            {
                run_ota_check_worker();
                sleep_guard_release(&s_ota_hold);
            }
            else
            {
                rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
                if (s_ota.state == EPD_OTA_CHECKING)
                    set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NETWORK);
                rt_mutex_release(&s_ota.lock);
            }
        }
        /* Active OTA download must cancel auto-sleep preparation so Wi-Fi is not
         * suspended mid-transfer; sleep_guard_acquire() keeps radio/UI awake. */
        if (recved & EV_OTA_DOWNLOAD)
        {
            if (sleep_guard_acquire(&s_ota_hold))
            {
                run_ota_download_worker();
                sleep_guard_release(&s_ota_hold);
            }
            else
            {
                rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
                if (s_ota.state == EPD_OTA_DOWNLOADING ||
                    s_ota.state == EPD_OTA_AVAILABLE ||
                    s_ota.state == EPD_OTA_PAUSED)
                    set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_NETWORK);
                rt_mutex_release(&s_ota.lock);
            }
        }
        if (recved & EV_OTA_INSTALL)
        {
            run_ota_install_worker();
        }
    }
}

/* ---------- Public API ---------- */

void epd_ota_init(void)
{
    ensure_ota_zeroed();
    if (s_ota.initialized) return;
    s_ota.initialized = true;

    /* Check if we just booted from an OTA DFU update. */
    storage_lock();
    struct stat st;
    if (stat(OTA_PENDING_PATH, &st) == 0 && st.st_size > 0 && st.st_size <= 1024)
    {
        char buf[1028];
        int fd = open(OTA_PENDING_PATH, O_RDONLY);
        ssize_t r = (fd >= 0) ? read(fd, buf, (size_t)st.st_size) : -1;
        if (fd >= 0) close(fd);
        storage_unlock();
        if (r > 0)
        {
            buf[r] = '\0';
            cJSON *root = NULL;
            if (epd_json_parse(buf, (size_t)r, &root) == EPD_JSON_OK && cJSON_IsObject(root))
            {
                const cJSON *rid = cJSON_GetObjectItemCaseSensitive(root, "release_id");
                const cJSON *tv  = cJSON_GetObjectItemCaseSensitive(root, "target_version_code");
                const cJSON *fv  = cJSON_GetObjectItemCaseSensitive(root, "from_version_code");
                const cJSON *zp  = cJSON_GetObjectItemCaseSensitive(root, "zip_path");
                const cJSON *mig = cJSON_GetObjectItemCaseSensitive(root, "migrate_flash_config");
                s_ota.pending_release_id = cJSON_IsNumber(rid) ? (uint32_t)rid->valuedouble : 0u;
                s_ota.pending_target_ver = cJSON_IsNumber(tv) ? (uint32_t)tv->valuedouble : 0u;
                s_ota.pending_from_ver   = cJSON_IsNumber(fv) ? (uint32_t)fv->valuedouble : 0u;
                if (cJSON_IsString(zp)) copy_str(s_ota.pending_zip_path, sizeof(s_ota.pending_zip_path), zp->valuestring);
                s_ota.pending_migrate = cJSON_IsBool(mig) && cJSON_IsTrue(mig);
                s_ota.boot_pending_confirm = true;
                if (s_ota.pending_migrate) try_pending_migrate_restore();
            }
            if (root) epd_json_delete(root);
        }
    }
    else
    {
        storage_unlock();
    }

    if (epd_cloud_is_configured() || s_ota.boot_pending_confirm)
    {
        s_ota.worker = epd_thread_create_psram("epd_ota", ota_worker_entry, NULL, 10240u, 24u, 10u);
        if (s_ota.worker) rt_thread_startup(s_ota.worker);
        if (s_ota.boot_pending_confirm) rt_event_send(&s_ota.ev, EV_OTA_BOOT_CONFIRM);
    }
}

void epd_ota_confirm_boot_if_due(void)
{
    if (!s_ota_zeroed) return;
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    bool pending = s_ota.boot_pending_confirm;
    bool need_mig = s_ota.pending_migrate;
    rt_mutex_release(&s_ota.lock);
    if (!pending) return;

    if (need_mig)
        try_pending_migrate_restore();

    uint32_t up_ms = (uint32_t)((uint64_t)rt_tick_get() * 1000u / RT_TICK_PER_SECOND);
    if (up_ms < OTA_CONFIRM_MS) return;

    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    bool still_mig = s_ota.pending_migrate;
    rt_mutex_release(&s_ota.lock);
    if (still_mig && up_ms < 120000u) return;
    if (epd_cloud_is_configured() && !network_ready() && up_ms < 120000u) return;

    uint32_t rel_id = 0, target_ver = 0, from_ver = 0;
    char zip_path[128] = {0};
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (!s_ota.boot_pending_confirm)
    {
        rt_mutex_release(&s_ota.lock);
        return;
    }
    s_ota.boot_pending_confirm = false;
    s_ota.pending_migrate = false;
    rel_id = s_ota.pending_release_id;
    target_ver = s_ota.pending_target_ver;
    from_ver = s_ota.pending_from_ver;
    copy_str(zip_path, sizeof(zip_path), s_ota.pending_zip_path);
    rt_mutex_release(&s_ota.lock);

    uint32_t cur_ver = epd_cloud_fw_version_code();
    bool ok = (target_ver == 0u || cur_ver >= target_ver);
    report_ota_status_cloud(rel_id, ok ? "installed" : "boot_failed",
                            from_ver, ok ? "" : "version_not_advanced");
    storage_lock();
    unlink(OTA_PENDING_PATH);
    if (ok && zip_path[0]) unlink(zip_path);
    storage_unlock();
    dismiss_ota_notification();
    rt_kprintf("epd_ota: boot confirmed ok=%u cur=%lu target=%lu\n",
               (unsigned)ok, (unsigned long)cur_ver, (unsigned long)target_ver);
}

void epd_ota_on_checkin_offer(const epd_ota_offer_t *offer)
{
    ensure_ota_zeroed();
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (!offer || offer->release_id == 0 ||
        offer->version_code <= epd_cloud_fw_version_code() ||
        !is_valid_sha256_hex(offer->package_sha256))
    {
        if (s_ota.state == EPD_OTA_AVAILABLE || s_ota.state == EPD_OTA_IDLE ||
            s_ota.state == EPD_OTA_CHECKING)
        {
            s_ota.has_offer = false;
            set_state_locked(EPD_OTA_UP_TO_DATE, EPD_OTA_ERR_NONE);
        }
        rt_mutex_release(&s_ota.lock);
        return;
    }

    if (s_ota.state == EPD_OTA_DOWNLOADING || s_ota.state == EPD_OTA_VERIFYING ||
        s_ota.state == EPD_OTA_READY_TO_INSTALL || s_ota.state == EPD_OTA_REBOOTING)
    {
        rt_mutex_release(&s_ota.lock);
        return;
    }

    bool changed = (!s_ota.has_offer || s_ota.offer.version_code != offer->version_code);
    if (changed && s_ota.state == EPD_OTA_PAUSED)
        s_ota.downloaded_bytes = 0;
    s_ota.offer = *offer;
    s_ota.has_offer = true;
    s_ota.total_bytes = offer->package_size;
    set_state_locked(EPD_OTA_AVAILABLE, EPD_OTA_ERR_NONE);
    rt_mutex_release(&s_ota.lock);

    if (changed)
    {
        char ntext[128];
        unsigned long mb10 = (unsigned long)(((uint64_t)offer->package_size * 10u + 524288u) / 1048576u);
        rt_snprintf(ntext, sizeof(ntext),
                    ota_is_en() ? "%s available (%lu.%lu MiB)" : "%s 可更新 (%lu.%lu MiB)",
                    offer->version_name, mb10 / 10u, mb10 % 10u);
        publish_ota_notification(offer->version_name, ntext, false);
    }
}

bool epd_ota_check_now(void)
{
    ensure_ota_zeroed();
    if (!epd_cloud_is_configured())
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_UNCONFIGURED);
        rt_mutex_release(&s_ota.lock);
        return false;
    }
    if (!s_ota.worker)
    {
        s_ota.worker = epd_thread_create_psram("epd_ota", ota_worker_entry, NULL, 10240u, 24u, 10u);
        if (s_ota.worker) rt_thread_startup(s_ota.worker);
    }
    if (!s_ota.worker) return false;
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (s_ota.state == EPD_OTA_DOWNLOADING || s_ota.state == EPD_OTA_VERIFYING ||
        s_ota.state == EPD_OTA_REBOOTING)
    {
        rt_mutex_release(&s_ota.lock);
        return false;
    }
    set_state_locked(EPD_OTA_CHECKING, EPD_OTA_ERR_NONE);
    rt_mutex_release(&s_ota.lock);
    rt_event_send(&s_ota.ev, EV_OTA_CHECK_NOW);
    return true;
}

bool epd_ota_start_download(void)
{
    ensure_ota_zeroed();
    if (!epd_cloud_is_configured()) return false;
    if (!s_ota.worker)
    {
        s_ota.worker = epd_thread_create_psram("epd_ota", ota_worker_entry, NULL, 10240u, 24u, 10u);
        if (s_ota.worker) rt_thread_startup(s_ota.worker);
    }
    if (!s_ota.worker) return false;
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (!s_ota.has_offer || s_ota.state == EPD_OTA_DOWNLOADING ||
        s_ota.state == EPD_OTA_VERIFYING || s_ota.state == EPD_OTA_REBOOTING)
    {
        rt_mutex_release(&s_ota.lock);
        return false;
    }
    s_ota.cancel_requested = false;
    s_ota.pause_requested = false;
    rt_mutex_release(&s_ota.lock);
    rt_event_send(&s_ota.ev, EV_OTA_DOWNLOAD);
    return true;
}

void epd_ota_pause_download(void)
{
    if (!s_ota_zeroed) return;
    s_ota.pause_requested = true;
}

void epd_ota_cancel_download(void)
{
    if (!s_ota_zeroed) return;
    s_ota.cancel_requested = true;
}

bool epd_ota_install_now(void)
{
    ensure_ota_zeroed();
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (s_ota.state != EPD_OTA_READY_TO_INSTALL || !s_ota.local_zip_path[0])
    {
        rt_mutex_release(&s_ota.lock);
        return false;
    }
    rt_mutex_release(&s_ota.lock);

    /* Battery >= 30% or charging / USB power gate */
    battery_snapshot_t bat;
    battery_get_snapshot(&bat);
    if (!bat.charging && !bat.usb_present && bat.percentage_valid && bat.percentage >= 0 &&
        bat.percentage < OTA_MIN_BATTERY_PCT)
    {
        rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
        set_state_locked(EPD_OTA_ERROR, EPD_OTA_ERR_LOW_BATTERY);
        rt_mutex_release(&s_ota.lock);
        return false;
    }

    if (!s_ota.worker)
    {
        s_ota.worker = epd_thread_create_psram("epd_ota", ota_worker_entry, NULL, 10240u, 24u, 10u);
        if (s_ota.worker) rt_thread_startup(s_ota.worker);
    }
    if (!s_ota.worker) return false;

    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    set_state_locked(EPD_OTA_REBOOTING, EPD_OTA_ERR_NONE);
    rt_mutex_release(&s_ota.lock);

    /* Execute flash write + epd_dfu_request() on 10 KiB PSRAM worker stack so
     * callers on 4 KiB tshell or LVGL UI stacks never risk STKOF overflow. */
    rt_event_send(&s_ota.ev, EV_OTA_INSTALL);
    return true;
}

void epd_ota_clear_cache(void)
{
    ensure_ota_zeroed();
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    if (s_ota.state == EPD_OTA_DOWNLOADING ||
        s_ota.state == EPD_OTA_VERIFYING ||
        s_ota.state == EPD_OTA_REBOOTING)
    {
        rt_mutex_release(&s_ota.lock);
        return;
    }
    if (!storage_card_io_available())
    {
        rt_mutex_release(&s_ota.lock);
        return;
    }
    storage_lock();
    DIR *d = opendir(OTA_SD_DIR);
    if (d)
    {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL)
        {
            if (ent->d_name[0] == '.') continue;
            char full[192];
            rt_snprintf(full, sizeof(full), "%s/%s", OTA_SD_DIR, ent->d_name);
            unlink(full);
        }
        closedir(d);
    }
    storage_unlock();
    s_ota.local_zip_path[0] = '\0';
    s_ota.downloaded_bytes = 0;
    if (s_ota.state == EPD_OTA_READY_TO_INSTALL || s_ota.state == EPD_OTA_PAUSED)
        set_state_locked(s_ota.has_offer ? EPD_OTA_AVAILABLE : EPD_OTA_IDLE, EPD_OTA_ERR_NONE);
    rt_mutex_release(&s_ota.lock);
}

void epd_ota_get_snapshot(epd_ota_snapshot_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_ota_zeroed) return;
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    out->state = s_ota.state;
    out->error = s_ota.error;
    out->revision = s_ota.revision;
    out->has_offer = s_ota.has_offer;
    out->offer = s_ota.offer;
    out->downloaded_bytes = s_ota.downloaded_bytes;
    out->total_bytes = s_ota.total_bytes;
    if (s_ota.total_bytes > 0)
    {
        uint64_t pct = (s_ota.downloaded_bytes * 100u) / s_ota.total_bytes;
        out->progress_pct = (uint8_t)(pct > 100u ? 100u : pct);
    }
    copy_str(out->local_zip_path, sizeof(out->local_zip_path), s_ota.local_zip_path);
    rt_mutex_release(&s_ota.lock);
}

bool epd_ota_has_badge(bool *out_ready_to_install)
{
    if (out_ready_to_install) *out_ready_to_install = false;
    if (!s_ota_zeroed || !s_ota.has_offer) return false;
    epd_ota_state_t st = s_ota.state;
    if (st == EPD_OTA_READY_TO_INSTALL)
    {
        if (out_ready_to_install) *out_ready_to_install = true;
        return true;
    }
    return (st == EPD_OTA_AVAILABLE || st == EPD_OTA_DOWNLOADING ||
            st == EPD_OTA_PAUSED || st == EPD_OTA_VERIFYING);
}

bool epd_ota_consume_mandatory_prompt(epd_ota_offer_t *out_offer)
{
    if (!s_ota_zeroed) return false;
    rt_mutex_take(&s_ota.lock, RT_WAITING_FOREVER);
    bool show = false;
    if (s_ota.has_offer && s_ota.offer.mandatory &&
        (s_ota.state == EPD_OTA_AVAILABLE || s_ota.state == EPD_OTA_READY_TO_INSTALL))
    {
        int64_t now = system_time_get_utc();
        if (s_ota.last_mandatory_prompt_ver != s_ota.offer.version_code ||
            (now > 0 && (now - s_ota.last_mandatory_prompt_utc) >= 86400LL))
        {
            s_ota.last_mandatory_prompt_ver = s_ota.offer.version_code;
            s_ota.last_mandatory_prompt_utc = now;
            if (out_offer) *out_offer = s_ota.offer;
            show = true;
        }
    }
    rt_mutex_release(&s_ota.lock);
    return show;
}
