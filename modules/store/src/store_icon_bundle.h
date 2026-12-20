/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_STORE_ICON_BUNDLE_H
#define EPD_STORE_ICON_BUNDLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * EPIB v1 binary icon bundle parser (shared between store client & host tests).
 *
 * Wire format (little-endian):
 *   Header (8 bytes): "EPIB" (4) + version=1 (1) + flags=0 (1) + count (u16 LE)
 *   Entry: id_len (u8, 1..31) + sha_len (u8, 1..64) + png_len (u32 LE, 33..65536)
 *          + id[id_len] + sha[sha_len] + png[png_len]
 */
#define STORE_ICON_BUNDLE_VERSION       1u
#define STORE_ICON_BUNDLE_MAX_ENTRIES   64u
#define STORE_ICON_BUNDLE_MAX_ICON_SIZE 65536u

typedef void (*store_icon_bundle_cb)(const char *app_id, const char *sha_prefix,
                                     const uint8_t *png, size_t png_len, void *user);

static inline uint16_t store_bundle_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t store_bundle_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline bool store_icon_bundle_parse(const uint8_t *buf, size_t len,
                                           store_icon_bundle_cb cb, void *user,
                                           unsigned *out_parsed)
{
    static const uint8_t png_sig[8] = {137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u};
    if (out_parsed) *out_parsed = 0u;
    if (!buf || len < 8u) return false;
    if (buf[0] != 'E' || buf[1] != 'P' || buf[2] != 'I' || buf[3] != 'B') return false;
    if (buf[4] != STORE_ICON_BUNDLE_VERSION) return false;

    uint16_t count = store_bundle_le16(buf + 6);
    if (count > STORE_ICON_BUNDLE_MAX_ENTRIES) return false;

    size_t pos = 8u;
    unsigned parsed = 0u;
    for (uint16_t i = 0; i < count; ++i)
    {
        if (len - pos < 6u) return false;
        unsigned id_len = buf[pos];
        unsigned sha_len = buf[pos + 1u];
        uint32_t png_len = store_bundle_le32(buf + pos + 2u);
        pos += 6u;

        if (id_len == 0u || id_len >= 32u || sha_len == 0u || sha_len > 64u)
            return false;
        if (png_len <= 32u || png_len > STORE_ICON_BUNDLE_MAX_ICON_SIZE)
            return false;
        size_t payload = (size_t)id_len + (size_t)sha_len + (size_t)png_len;
        if (payload > len - pos) return false;

        char id_str[32];
        char sha_str[65];
        memcpy(id_str, buf + pos, id_len);
        id_str[id_len] = '\0';
        pos += id_len;

        memcpy(sha_str, buf + pos, sha_len);
        sha_str[sha_len] = '\0';
        pos += sha_len;

        const uint8_t *png = buf + pos;
        pos += png_len;

        if (memcmp(png, png_sig, 8u) != 0) return false;
        if (cb) cb(id_str, sha_str, png, (size_t)png_len, user);
        ++parsed;
    }

    if (pos != len) return false;
    if (out_parsed) *out_parsed = parsed;
    return true;
}

#endif
