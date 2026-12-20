/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "store_icon_bundle.h"

static size_t append_le16(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    return 2u;
}

static size_t append_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
    return 4u;
}

static size_t append_entry(uint8_t *dst, const char *id, const char *sha,
                           const uint8_t *png, uint32_t png_len)
{
    size_t pos = 0;
    size_t id_len = strlen(id);
    size_t sha_len = strlen(sha);
    dst[pos++] = (uint8_t)id_len;
    dst[pos++] = (uint8_t)sha_len;
    pos += append_le32(dst + pos, png_len);
    memcpy(dst + pos, id, id_len); pos += id_len;
    memcpy(dst + pos, sha, sha_len); pos += sha_len;
    memcpy(dst + pos, png, png_len); pos += png_len;
    return pos;
}

typedef struct {
    unsigned count;
    char ids[4][32];
    char shas[4][65];
    size_t lens[4];
} seen_t;

static void on_icon(const char *id, const char *sha, const uint8_t *png, size_t len, void *user)
{
    seen_t *s = user;
    assert(s->count < 4u);
    assert(png[0] == 137u && png[1] == 'P');
    snprintf(s->ids[s->count], sizeof(s->ids[0]), "%s", id);
    snprintf(s->shas[s->count], sizeof(s->shas[0]), "%s", sha);
    s->lens[s->count] = len;
    ++s->count;
}

static void make_fake_png(uint8_t *buf, size_t len, uint8_t fill)
{
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    memcpy(buf, sig, 8u);
    memset(buf + 8u, fill, len - 8u);
}

static void test_valid_bundle(void)
{
    uint8_t png1[64], png2[128];
    make_fake_png(png1, sizeof(png1), 0x11);
    make_fake_png(png2, sizeof(png2), 0x22);

    uint8_t buf[512];
    size_t pos = 0;
    memcpy(buf, "EPIB", 4u); pos += 4u;
    buf[pos++] = 1u;
    buf[pos++] = 0u;
    pos += append_le16(buf + pos, 2u);
    pos += append_entry(buf + pos, "books", "0123456789abcdef", png1, sizeof(png1));
    pos += append_entry(buf + pos, "weather", "fedcba9876543210", png2, sizeof(png2));

    seen_t seen;
    memset(&seen, 0, sizeof(seen));
    unsigned parsed = 0;
    assert(store_icon_bundle_parse(buf, pos, on_icon, &seen, &parsed));
    assert(parsed == 2u && seen.count == 2u);
    assert(strcmp(seen.ids[0], "books") == 0 && strcmp(seen.shas[0], "0123456789abcdef") == 0 && seen.lens[0] == 64u);
    assert(strcmp(seen.ids[1], "weather") == 0 && strcmp(seen.shas[1], "fedcba9876543210") == 0 && seen.lens[1] == 128u);

    /* Trailing garbage rejected. */
    buf[pos] = 0xAA;
    assert(!store_icon_bundle_parse(buf, pos + 1u, NULL, NULL, &parsed));
    /* Truncated payload rejected. */
    assert(!store_icon_bundle_parse(buf, pos - 1u, NULL, NULL, &parsed));
}

static void test_empty_and_malformed_bundles(void)
{
    unsigned parsed = 99u;
    uint8_t empty[8] = {'E', 'P', 'I', 'B', 1, 0, 0, 0};
    assert(store_icon_bundle_parse(empty, sizeof(empty), NULL, NULL, &parsed));
    assert(parsed == 0u);

    /* Bad magic / version / too short */
    assert(!store_icon_bundle_parse(empty, 7u, NULL, NULL, &parsed));
    uint8_t bad_magic[8] = {'X', 'P', 'I', 'B', 1, 0, 0, 0};
    assert(!store_icon_bundle_parse(bad_magic, sizeof(bad_magic), NULL, NULL, &parsed));
    uint8_t bad_ver[8] = {'E', 'P', 'I', 'B', 2, 0, 0, 0};
    assert(!store_icon_bundle_parse(bad_ver, sizeof(bad_ver), NULL, NULL, &parsed));

    /* Integer overflow in png_len (0xFFFFFFFF) must fail safely without UB/OOB */
    uint8_t ovf[24] = {'E', 'P', 'I', 'B', 1, 0, 1, 0, 1, 1, 0xFF, 0xFF, 0xFF, 0xFF, 'a', 'b'};
    assert(!store_icon_bundle_parse(ovf, sizeof(ovf), NULL, NULL, &parsed));

    /* Non-PNG signature rejected */
    uint8_t bad_png[64];
    memset(bad_png, 0x42, sizeof(bad_png));
    uint8_t buf[256];
    size_t pos = 0;
    memcpy(buf, "EPIB", 4u); pos += 4u;
    buf[pos++] = 1u; buf[pos++] = 0u;
    pos += append_le16(buf + pos, 1u);
    pos += append_entry(buf + pos, "bad", "0123456789abcdef", bad_png, sizeof(bad_png));
    assert(!store_icon_bundle_parse(buf, pos, NULL, NULL, &parsed));
}

int main(void)
{
    test_valid_bundle();
    test_empty_and_malformed_bundles();
    printf("store_icon_bundle: all tests passed.\n");
    return 0;
}
