/* SPDX-License-Identifier: Apache-2.0 */
#include "ui_oobe.h"
#include "ui_internal.h"
#include "bloom_style.h"
#include "ui_shell.h"
#include "platform/epd_app.h"
#include "platform/epd_locale_internal.h"
#include "platform/epd_refresh.h"
#include "platform/epd_device_id.h"
#include "platform/app_catalog.h"
#include "services/oobe_store.h"
#include "services/reminder_internal.h"
#include "services/net/network.h"
#include "services/net/wlan_service.h"
#include "services/ai/ai_settings.h"
#include "services/speech/speech_settings.h"
#include "services/weather_config.h"
#include "services/cloud/epd_eval.h"
#include "services/cloud/epd_cloud.h"
#ifdef RT_USING_WIFI
#include "services/portal/portal.h"
#include "services/portal/portal_auth.h"
#endif
#include <stdio.h>
#include <string.h>

enum { S_WELCOME = 0, S_WIFI, S_AI, S_KEYS, S_GUIDE, S_DONE, S_EVAL, S_FOOT, S_COUNT = 6 };
enum { ACT_NEXT = -20, ACT_ZH, ACT_EN, ACT_GOTO_WIFI, ACT_CHIP_CLOSE, ACT_KTAB_BASE = -40, ACT_KOPT_BASE = -60 };

/* Bloom 16-gray nibble tokens (byte = nibble * 0x11; 0x1 = transparent). */
enum
{
    G_INK = 0x0, G_TRANSP = 0x1, G_PRESS = 0x2, G_SUB = 0x4, G_MUTED = 0x5,
    G_BORDER = 0x6, G_DIV = 0xC, G_MID = 0xD, G_LOW = 0xE, G_PAPER = 0xF
};

#define RF_BOLD 0x10u
#define LF_CTR  LV_TEXT_ALIGN_CENTER
#define LF_RGT  LV_TEXT_ALIGN_RIGHT
#define LF_WRAP 4u

#define CTR  (-128)
#define HAIR (-127)
#define D(v) ((int8_t)((v) / 4))

enum { N_RECT = 0, N_BTN, N_BADGE, N_TEXT };
enum { RAD_KEEP = 0, RAD_0 = 1, RAD_CTRL = 2, RAD_CARD = 3, RAD_PILL = 4 };

enum
{
    ST_CARD = 0, ST_BADGE, ST_RAD, ST_WBADGE, ST_BTN_OUT, ST_EV_BADGE,
    ST_HERO, ST_BAR, ST_DIV, ST_ROW, ST_IBARE, ST_BACK, ST_PRIM, ST_PRIM_DIS
};

#define MKST(bg, bd, bw, rad) ((uint16_t)((bg) | ((bd) << 4) | ((bw) << 8) | ((rad) << 12)))
#define OPS(op, par, st)      ((uint8_t)((op) | ((par) << 2) | ((st) << 4)))
#define SL(slot, al)          ((uint8_t)((slot) | ((al) << 5)))

static const uint16_t STY[] = {
    MKST(G_PAPER,  G_BORDER, 1, RAD_CARD), /* ST_CARD */
    MKST(G_PAPER,  G_BORDER, 1, RAD_PILL), /* ST_BADGE */
    MKST(G_PAPER,  G_DIV,    2, RAD_PILL), /* ST_RAD */
    MKST(G_PAPER,  G_DIV,    1, RAD_PILL), /* ST_WBADGE */
    MKST(G_PAPER,  G_INK,    1, RAD_CTRL), /* ST_BTN_OUT */
    MKST(G_PAPER,  G_INK,    1, RAD_PILL), /* ST_EV_BADGE */
    MKST(G_PAPER,  G_INK,    2, RAD_PILL), /* ST_HERO */
    MKST(G_INK,    G_INK,    0, RAD_PILL), /* ST_BAR */
    MKST(G_DIV,    G_INK,    0, RAD_0),    /* ST_DIV */
    MKST(G_TRANSP, G_INK,    0, RAD_CTRL), /* ST_ROW */
    MKST(G_TRANSP, G_INK,    0, RAD_PILL), /* ST_IBARE */
    MKST(G_PAPER,  G_BORDER, 1, RAD_PILL), /* ST_BACK */
    MKST(G_INK,    G_INK,    1, RAD_PILL), /* ST_PRIM */
    MKST(G_LOW,    G_DIV,    1, RAD_PILL), /* ST_PRIM_DIS */
};

enum
{
    W_NONE = 0, W_BLOOM, W_HEAD, W_NEXT,
    W_L0, W_L1, W_R0, W_R1,
    W_WB, W_WS, W_WIP,
    W_A0, W_A1, W_A2, W_QR, W_QRC, W_QU, W_QH, W_QV, W_NW, W_NWB,
    W_GK2, W_S0, W_S1, W_S2, W_S3, W_COUNT
};

_Static_assert(W_COUNT <= 32, "W_COUNT exceeds 5-bit slot field");

enum { IC_WIFI_OFF = 0, IC_WIFI_ON, IC_CHIP, IC_VOICE, IC_WEATHER, IC_WIFI_DARK, IC_PORTAL, IC_POWER, IC_SUN, IC_BOOK, IC_HOME };

static const lv_image_dsc_t *const ICONS[] = {
    &ui_icon_wifi_disconnected, &ui_icon_cc_wifi_white, &ui_icon_file_flash,
    &ui_icon_settings_voice, &ui_icon_weather_sun_cloudy, &ui_icon_cc_wifi,
    &ui_icon_cc_portal, &ui_icon_power, &ui_icon_cc_sun, &ui_icon_file_book,
    &ui_icon_home
};

/* Direct button targets: < 0 = OOBE action / NAV_BACK, >= 0 = ui_page_id_t */
static const int8_t BTNS[] = {
    ACT_ZH, ACT_EN, UI_PAGE_WIFI_SETTINGS, ACT_GOTO_WIFI, NAV_BACK, ACT_NEXT
};

enum
{
    K_CONT = 0, K_BACK, K_NEXT, K_SKIP, K_START, K_SAVE_ERR,
    K_LANG_SUB, K_WIFI_TITLE, K_WIFI_CHOOSE, K_CONN, K_DISCONN,
    K_AI_TITLE, K_EVAL_READY, K_AI_ROW, K_SP_ROW, K_WX_ROW, K_CFG, K_NOT_SET,
    K_QR_TITLE, K_QR_NOWIFI, K_CONNECT_WIFI, K_PAIR_CODE,
    K_GUIDE_TITLE, K_GK, K_GK1, K_GC, K_GC1, K_GC2, K_GM, K_GM1, K_GM2,
    K_DONE_TITLE, K_SUM_LANG, K_SUM_WIFI, K_SUM_KEYS, K_SUM_READY, K_LANG_ERR,
    K_KEYS_PAIR, K_KEY_UP, K_KEY_DOWN, K_SYNCING, K_DEV_ID, K_CLOSE,
    K_LIT_BASE,
    K_EMPTY = K_LIT_BASE, K_BLOOM, K_ZH, K_EN
};

static const uint16_t SID[] = {
    (uint16_t)LV_EXT_STR_ID(oobe_continue), (uint16_t)LV_EXT_STR_ID(oobe_back),
    (uint16_t)LV_EXT_STR_ID(oobe_next), (uint16_t)LV_EXT_STR_ID(oobe_skip),
    (uint16_t)LV_EXT_STR_ID(oobe_start), (uint16_t)LV_EXT_STR_ID(oobe_save_failed),
    (uint16_t)LV_EXT_STR_ID(oobe_lang_sub), (uint16_t)LV_EXT_STR_ID(oobe_wifi_title),
    (uint16_t)LV_EXT_STR_ID(oobe_wifi_choose), (uint16_t)LV_EXT_STR_ID(center_connected),
    (uint16_t)LV_EXT_STR_ID(settings_no_network), (uint16_t)LV_EXT_STR_ID(oobe_ai_title),
    (uint16_t)LV_EXT_STR_ID(oobe_eval_ready), (uint16_t)LV_EXT_STR_ID(oobe_ai_row),
    (uint16_t)LV_EXT_STR_ID(oobe_speech_row), (uint16_t)LV_EXT_STR_ID(oobe_weather_row),
    (uint16_t)LV_EXT_STR_ID(speech_configured), (uint16_t)LV_EXT_STR_ID(oobe_not_set),
    (uint16_t)LV_EXT_STR_ID(oobe_qr_title), (uint16_t)LV_EXT_STR_ID(oobe_qr_nowifi),
    (uint16_t)LV_EXT_STR_ID(oobe_connect_wifi), (uint16_t)LV_EXT_STR_ID(oobe_pair_code),
    (uint16_t)LV_EXT_STR_ID(oobe_guide_title),
    (uint16_t)LV_EXT_STR_ID(oobe_guide_keys), (uint16_t)LV_EXT_STR_ID(oobe_guide_keys_1),
    (uint16_t)LV_EXT_STR_ID(oobe_guide_cc),
    (uint16_t)LV_EXT_STR_ID(oobe_guide_cc_1), (uint16_t)LV_EXT_STR_ID(oobe_guide_cc_2),
    (uint16_t)LV_EXT_STR_ID(oobe_guide_more), (uint16_t)LV_EXT_STR_ID(oobe_guide_more_1),
    (uint16_t)LV_EXT_STR_ID(oobe_guide_more_2), (uint16_t)LV_EXT_STR_ID(oobe_done_title),
    (uint16_t)LV_EXT_STR_ID(platform_title_language), (uint16_t)LV_EXT_STR_ID(oobe_sum_wifi),
    (uint16_t)LV_EXT_STR_ID(settings_config_side_keys), (uint16_t)LV_EXT_STR_ID(oobe_sum_ready),
    (uint16_t)LV_EXT_STR_ID(platform_language_save_failed),
    (uint16_t)LV_EXT_STR_ID(settings_config_side_keys_pair),
    (uint16_t)LV_EXT_STR_ID(settings_config_side_key_up),
    (uint16_t)LV_EXT_STR_ID(settings_config_side_key_down),
    (uint16_t)LV_EXT_STR_ID(oobe_wifi_syncing),
    (uint16_t)LV_EXT_STR_ID(oobe_device_id),
    (uint16_t)LV_EXT_STR_ID(oobe_close)
};

static const char *const LITS[] = {"", "Bloom UI", "简体中文", "English"};

typedef struct
{
    uint8_t ops, sl, arg;
    int8_t x, y, w, h;
} oobe_n_t;

#ifdef RT_USING_WIFI
#define AI_NODES 27
#else
#define AI_NODES 16
#endif

static const uint8_t PG_OFF[9] = {
    0, 11, 18, 18 + AI_NODES, 19 + AI_NODES, 35 + AI_NODES, 49 + AI_NODES, 53 + AI_NODES, 57 + AI_NODES
};

static const oobe_n_t NODES[] = {
    /* 0: Step 0 — Welcome & Language + full-width Continue (11) */
    {OPS(N_TEXT, 0, G_INK),     SL(W_BLOOM, LF_CTR), K_BLOOM,      0,      D(96),  0,       EPD_FONT_DISPLAY | RF_BOLD},
    {OPS(N_RECT, 0, ST_BAR),    SL(W_NONE, 0),      0,             CTR,    D(192), D(48),   D(4)},
    {OPS(N_TEXT, 0, G_PRESS),   SL(W_HEAD, LF_CTR), K_LANG_SUB,    0,      D(240), 0,       EPD_FONT_TITLE},
    {OPS(N_BTN,  0, ST_CARD),   SL(W_L0,   0),      0,             0,      D(344), 0,       D(96)},
    {OPS(N_TEXT, 1, G_INK),     SL(W_NONE, 0),      K_ZH,          D(28),  CTR,    D(-96),  EPD_FONT_SUBTITLE},
    {OPS(N_RECT, 1, ST_RAD),    SL(W_R0,   0),      0,             D(-56), CTR,    D(28),   D(28)},
    {OPS(N_BTN,  0, ST_CARD),   SL(W_L1,   0),      1,             0,      D(456), 0,       D(96)},
    {OPS(N_TEXT, 1, G_INK),     SL(W_NONE, 0),      K_EN,          D(28),  CTR,    D(-96),  EPD_FONT_SUBTITLE},
    {OPS(N_RECT, 1, ST_RAD),    SL(W_R1,   0),      0,             D(-56), CTR,    D(28),   D(28)},
    {OPS(N_BTN,  0, ST_PRIM),   SL(W_NONE, 0),      5,             0,      D(-76), 0,       D(76)},
    {OPS(N_TEXT, 1, G_PAPER),   SL(W_NEXT, LF_CTR), K_EMPTY,       D(12),  CTR,    D(-24),  EPD_FONT_SUBTITLE},

    /* 1: Step 1 — Wi-Fi (7) */
    {OPS(N_TEXT,  0, G_INK),      SL(W_HEAD, 0),      K_WIFI_TITLE,  0,      D(36),  0,       EPD_FONT_HEADLINE | RF_BOLD},
    {OPS(N_RECT,  0, ST_CARD),    SL(W_NONE, 0),      0,             0,      D(136), 0,       D(244)},
    {OPS(N_BADGE, 1, ST_WBADGE),  SL(W_WB,   0),      IC_WIFI_OFF,   D(28),  D(32),  D(64),   D(64)},
    {OPS(N_TEXT,  1, G_INK),      SL(W_WS,   0),      K_EMPTY,       D(112), D(28),  D(-140), EPD_FONT_TITLE},
    {OPS(N_TEXT,  1, G_MUTED),    SL(W_WIP,  0),      K_EMPTY,       D(112), D(76),  D(-140), EPD_FONT_SMALL},
    {OPS(N_BTN,   1, ST_BTN_OUT), SL(W_NONE, 0),      2,             D(28),  D(140), D(-56),  D(76)},
    {OPS(N_TEXT,  2, G_INK),      SL(W_NONE, LF_CTR), K_WIFI_CHOOSE, D(12),  CTR,    D(-24),  EPD_FONT_SUBTITLE},

    /* 2: Step 2 (Standard) — AI · Speech · Weather Status + Phone QR / Wi-Fi Prompt (16 or 27) */
    {OPS(N_TEXT,  0, G_INK),    SL(W_HEAD, 0),      K_AI_TITLE,    0,      D(36),  0,       EPD_FONT_HEADLINE | RF_BOLD},
    {OPS(N_RECT,  0, ST_CARD),  SL(W_NONE, 0),      0,             0,      D(128), 0,       D(224)},
    {OPS(N_RECT,  1, ST_ROW),   SL(W_NONE, 0),      0,             0,      D(4),   0,       D(72)},
    {OPS(N_BADGE, 2, ST_BADGE), SL(W_NONE, 0),      IC_CHIP,       D(24),  CTR,    D(48),   D(48)},
    {OPS(N_TEXT,  2, G_INK),    SL(W_NONE, 0),      K_AI_ROW,      D(88),  CTR,    D(220),  EPD_FONT_SUBTITLE},
    {OPS(N_TEXT,  2, G_BORDER), SL(W_A0,   LF_RGT), K_EMPTY,       D(312), CTR,    D(-336), EPD_FONT_SMALL},
    {OPS(N_RECT,  1, ST_DIV),   SL(W_NONE, 0),      0,             D(88),  D(76),  D(-112), HAIR},
    {OPS(N_RECT,  1, ST_ROW),   SL(W_NONE, 0),      0,             0,      D(76),  0,       D(72)},
    {OPS(N_BADGE, 2, ST_BADGE), SL(W_NONE, 0),      IC_VOICE,      D(24),  CTR,    D(48),   D(48)},
    {OPS(N_TEXT,  2, G_INK),    SL(W_NONE, 0),      K_SP_ROW,      D(88),  CTR,    D(220),  EPD_FONT_SUBTITLE},
    {OPS(N_TEXT,  2, G_BORDER), SL(W_A1,   LF_RGT), K_EMPTY,       D(312), CTR,    D(-336), EPD_FONT_SMALL},
    {OPS(N_RECT,  1, ST_DIV),   SL(W_NONE, 0),      0,             D(88),  D(148), D(-112), HAIR},
    {OPS(N_RECT,  1, ST_ROW),   SL(W_NONE, 0),      0,             0,      D(148), 0,       D(72)},
    {OPS(N_BADGE, 2, ST_BADGE), SL(W_NONE, 0),      IC_WEATHER,    D(24),  CTR,    D(48),   D(48)},
    {OPS(N_TEXT,  2, G_INK),    SL(W_NONE, 0),      K_WX_ROW,      D(88),  CTR,    D(220),  EPD_FONT_SUBTITLE},
    {OPS(N_TEXT,  2, G_BORDER), SL(W_A2,   LF_RGT), K_EMPTY,       D(312), CTR,    D(-336), EPD_FONT_SMALL},
#ifdef RT_USING_WIFI
    {OPS(N_RECT,  0, ST_CARD),    SL(W_QR,   0),      0,              0,      D(376), 0,       D(248)},
    {OPS(N_BADGE, 1, ST_IBARE),   SL(W_NONE, 0),      IC_PORTAL,      D(240), D(20),  D(44),   D(44)},
    {OPS(N_TEXT,  1, G_INK),      SL(W_NONE, 0),      K_QR_TITLE,     D(284), D(28),  D(-308), EPD_FONT_SUBTITLE | RF_BOLD},
    {OPS(N_TEXT,  1, G_MUTED),    SL(W_QU,   0),      K_EMPTY,        D(248), D(76),  D(-272), EPD_FONT_CAPTION},
    {OPS(N_TEXT,  1, G_MUTED),    SL(W_QH,   0),      K_EMPTY,        D(248), D(132), D(-272), EPD_FONT_SMALL},
    {OPS(N_TEXT,  1, G_INK),      SL(W_QV,   0),      K_EMPTY,        D(248), D(168), D(-272), EPD_FONT_SUBTITLE | RF_BOLD},
    {OPS(N_RECT,  0, ST_CARD),    SL(W_NW,   0),      0,              0,      D(376), 0,       D(196)},
    {OPS(N_BADGE, 1, ST_BADGE),   SL(W_NONE, 0),      IC_WIFI_DARK,   D(24),  D(24),  D(48),   D(48)},
    {OPS(N_TEXT,  1, G_INK),      SL(W_NONE, 0),      K_QR_NOWIFI,    D(88),  D(32),  D(-112), EPD_FONT_SUBTITLE},
    {OPS(N_BTN,   1, ST_BTN_OUT), SL(W_NWB,  0),      3,              D(24),  D(96),  D(-48),  D(76)},
    {OPS(N_TEXT,  2, G_INK),      SL(W_NONE, LF_CTR), K_CONNECT_WIFI, D(12),  CTR,    D(-24),  EPD_FONT_SUBTITLE},
#endif

    /* 3: Step 3 — Side Keys (1 header node; tabs & options emitted dynamically) */
    {OPS(N_TEXT,  0, G_INK),    SL(W_HEAD, 0), K_SUM_KEYS,    0,     D(36),  0,       EPD_FONT_HEADLINE | RF_BOLD},

    /* 4: Step 4 — Quick Guide (16) */
    {OPS(N_TEXT,  0, G_INK),    SL(W_HEAD, 0),       K_GUIDE_TITLE, 0,     D(20),  0,       EPD_FONT_HEADLINE | RF_BOLD},
    {OPS(N_RECT,  0, ST_CARD),  SL(W_NONE, 0),       0,             0,     D(104), 0,       D(200)},
    {OPS(N_BADGE, 1, ST_BADGE), SL(W_NONE, 0),       IC_POWER,      D(24), D(16),  D(44),   D(44)},
    {OPS(N_TEXT,  1, G_INK),    SL(W_NONE, 0),       K_GK,          D(80), D(20),  D(-104), EPD_FONT_SUBTITLE | RF_BOLD},
    {OPS(N_TEXT,  1, G_SUB),    SL(W_NONE, LF_WRAP), K_GK1,         D(24), D(72),  D(-48),  EPD_FONT_SMALL},
    {OPS(N_TEXT,  1, G_SUB),    SL(W_GK2,  LF_WRAP), K_EMPTY,       D(24), D(132), D(-48),  EPD_FONT_SMALL},
    {OPS(N_RECT,  0, ST_CARD),  SL(W_NONE, 0),       0,             0,     D(320), 0,       D(200)},
    {OPS(N_BADGE, 1, ST_BADGE), SL(W_NONE, 0),       IC_SUN,        D(24), D(16),  D(44),   D(44)},
    {OPS(N_TEXT,  1, G_INK),    SL(W_NONE, 0),       K_GC,          D(80), D(20),  D(-104), EPD_FONT_SUBTITLE | RF_BOLD},
    {OPS(N_TEXT,  1, G_SUB),    SL(W_NONE, LF_WRAP), K_GC1,         D(24), D(72),  D(-48),  EPD_FONT_SMALL},
    {OPS(N_TEXT,  1, G_SUB),    SL(W_NONE, LF_WRAP), K_GC2,         D(24), D(132), D(-48),  EPD_FONT_SMALL},
    {OPS(N_RECT,  0, ST_CARD),  SL(W_NONE, 0),       0,             0,     D(536), 0,       D(200)},
    {OPS(N_BADGE, 1, ST_BADGE), SL(W_NONE, 0),       IC_BOOK,       D(24), D(16),  D(44),   D(44)},
    {OPS(N_TEXT,  1, G_INK),    SL(W_NONE, 0),       K_GM,          D(80), D(20),  D(-104), EPD_FONT_SUBTITLE | RF_BOLD},
    {OPS(N_TEXT,  1, G_SUB),    SL(W_NONE, LF_WRAP), K_GM1,         D(24), D(72),  D(-48),  EPD_FONT_SMALL},
    {OPS(N_TEXT,  1, G_SUB),    SL(W_NONE, LF_WRAP), K_GM2,         D(24), D(132), D(-48),  EPD_FONT_SMALL},

    /* 4: Step 4 — All Set (14) */
    {OPS(N_BADGE, 0, ST_HERO), SL(W_NONE, 0),      IC_HOME,      CTR,    D(56),  D(92),   D(92)},
    {OPS(N_TEXT,  0, G_INK),   SL(W_HEAD, LF_CTR), K_DONE_TITLE, 0,      D(176), 0,       EPD_FONT_HEADLINE | RF_BOLD},
    {OPS(N_RECT,  0, ST_CARD), SL(W_NONE, 0),      0,            0,      D(276), 0,       D(320)},
    {OPS(N_TEXT,  1, G_MUTED), SL(W_NONE, 0),      K_SUM_LANG,   D(28),  D(24),  D(240),  EPD_FONT_BODY},
    {OPS(N_TEXT,  1, G_INK),   SL(W_S0,   LF_RGT), K_EMPTY,      D(276), D(24),  D(-304), EPD_FONT_BODY},
    {OPS(N_RECT,  1, ST_DIV),  SL(W_NONE, 0),      0,            D(28),  D(80),  D(-56),  HAIR},
    {OPS(N_TEXT,  1, G_MUTED), SL(W_NONE, 0),      K_SUM_WIFI,   D(28),  D(104), D(240),  EPD_FONT_BODY},
    {OPS(N_TEXT,  1, G_INK),   SL(W_S1,   LF_RGT), K_EMPTY,      D(276), D(104), D(-304), EPD_FONT_BODY},
    {OPS(N_RECT,  1, ST_DIV),  SL(W_NONE, 0),      0,            D(28),  D(160), D(-56),  HAIR},
    {OPS(N_TEXT,  1, G_MUTED), SL(W_NONE, 0),      K_AI_TITLE,   D(28),  D(184), D(240),  EPD_FONT_BODY},
    {OPS(N_TEXT,  1, G_INK),   SL(W_S2,   LF_RGT), K_EMPTY,      D(276), D(184), D(-304), EPD_FONT_BODY},
    {OPS(N_RECT,  1, ST_DIV),  SL(W_NONE, 0),      0,            D(28),  D(240), D(-56),  HAIR},
    {OPS(N_TEXT,  1, G_MUTED), SL(W_NONE, 0),      K_SUM_KEYS,   D(28),  D(264), D(168),  EPD_FONT_BODY},
    {OPS(N_TEXT,  1, G_INK),   SL(W_S3,   LF_RGT), K_EMPTY,      D(200), D(264), D(-228), EPD_FONT_BODY},

    /* 6: Step 2 (Eval) — Services ready (4) */
    {OPS(N_TEXT,  0, G_INK),       SL(W_HEAD, 0), K_AI_TITLE,   0,     D(36),  0,       EPD_FONT_HEADLINE | RF_BOLD},
    {OPS(N_RECT,  0, ST_CARD),     SL(W_NONE, 0), 0,            0,     D(136), 0,       D(96)},
    {OPS(N_BADGE, 1, ST_EV_BADGE), SL(W_NONE, 0), IC_VOICE,     D(28), CTR,    D(52),   D(52)},
    {OPS(N_TEXT,  1, G_INK),       SL(W_NONE, 0), K_EVAL_READY, D(96), CTR,    D(-124), EPD_FONT_SUBTITLE},

    /* 7: Split Footer Back + Next for Steps 1–5 (4) */
    {OPS(N_BTN,  0, ST_BACK), SL(W_NONE, 0),      4,       0,      D(-76), D(204),  D(76)},
    {OPS(N_TEXT, 1, G_INK),   SL(W_NONE, LF_CTR), K_BACK,  D(12),  CTR,    D(-24),  EPD_FONT_SUBTITLE},
    {OPS(N_BTN,  0, ST_PRIM), SL(W_NONE, 0),      5,       D(228), D(-76), D(-228), D(76)},
    {OPS(N_TEXT, 1, G_PAPER), SL(W_NEXT, LF_CTR), K_EMPTY, D(12),  CTR,    D(-24),  EPD_FONT_SUBTITLE},
};

_Static_assert((sizeof(NODES) / sizeof(NODES[0])) == (57u + AI_NODES), "PG_OFF mismatch");

/* Small hot fields first; large ai_snap LAST (stays in PSRAM, never on stack). */
typedef struct
{
    lv_obj_t *segs[S_COUNT];
    lv_obj_t *body;
    lv_obj_t *w[W_COUNT];
    lv_obj_t *kcards[UI_SIDE_KEY_ACTION_COUNT];
    lv_obj_t *krads[UI_SIDE_KEY_ACTION_COUNT];
    lv_obj_t *chip_modal;
    lv_obj_t *chip_title;
    lv_obj_t *chip_close_lbl;

    uint8_t step, key_tab, last_key_up, last_key_down, bloom_tap_count;
    int8_t last_wifi_conn, last_wifi_next, last_ai_ok, last_sp_ok, last_wx_ok;
    bool wifi_connected, eval_active, ai_ok, sp_ok, wx_ok;
    bool owns_bootstrap, bootstrap_wanted;
    bool cloud_sync_started, cloud_sync_done;
    uint32_t locale_rev, poll_tick, code_rem_disp, bloom_tap_tick;
    uint32_t cloud_sync_seq0, cloud_sync_tick;
    char wifi_ssid[WLAN_SERVICE_SSID_BYTES + 1];
    char cloud_sync_ssid[WLAN_SERVICE_SSID_BYTES + 1];
    char qr_payload[128];

    weather_config_snapshot_t weather_snap;
    speech_settings_snapshot_t speech_snap;
    ai_settings_snapshot_t ai_snap;
} oobe_view_t;

static void oobe_render_step(oobe_view_t *v);

static oobe_view_t *oobe_view(void)
{
    return (current && current->id == UI_PAGE_OOBE) ? (oobe_view_t *)current->feature : NULL;
}

static bool is_en(void) { return epd_locale_get()[0] == 'e'; }

static __attribute__((noinline)) const char *S(unsigned k)
{
    return k >= K_LIT_BASE ? LITS[k - K_LIT_BASE] : LV_EXT_STR_GET((lv_ext_str_id_t)SID[k]);
}

static void oobe_col(lv_obj_t *o, lv_style_prop_t p, unsigned idx)
{
    uint8_t g = (uint8_t)(idx * 0x11u);
    lv_style_value_t val = {.color = LV_COLOR_MAKE(g, g, g)};
    lv_obj_set_local_style_prop(o, p, val, 0);
}

static void oobe_sty(lv_obj_t *o, uint16_t st)
{
    static const uint8_t rads[4] = {0, BLOOM_RADIUS_CTRL, BLOOM_RADIUS_CARD, 255};
    unsigned bg = st & 15u, bd = (st >> 4) & 15u, bw = (st >> 8) & 15u, rd = st >> 12;
    if (bg == G_TRANSP) lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    else oobe_col(o, LV_STYLE_BG_COLOR, bg);
    if (bg == G_INK) lv_obj_set_local_style_prop(o, LV_STYLE_BG_COLOR,
        (lv_style_value_t){.color = LV_COLOR_MAKE(0x33, 0x33, 0x33)}, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(o, (int32_t)bw, 0);
    if (bw) oobe_col(o, LV_STYLE_BORDER_COLOR, bd);
    if (rd)
    {
        uint8_t r = rads[rd - 1u];
        lv_obj_set_style_radius(o, r == 255u ? LV_RADIUS_CIRCLE : epd_ui_px(r), 0);
    }
}

static int32_t oobe_dim(int8_t s, int32_t span, int32_t self)
{
    if (s == CTR) return (span - self) / 2;
    if (s == HAIR) return 1;
    int32_t px = epd_ui_px((s < 0 ? -s : s) * 4);
    return (s < 0 || (self < 0 && s == 0)) ? span - px : px;
}

static __attribute__((noinline)) void oobe_emit(oobe_view_t *v, uint8_t pg)
{
    lv_obj_t *par[3] = {v->body, NULL, NULL};
    int32_t pw[3] = {lv_obj_get_width(v->body), 0, 0};
    int32_t ph[3] = {lv_obj_get_height(v->body), 0, 0};
    for (unsigned i = PG_OFF[pg]; i < PG_OFF[pg + 1u]; ++i)
    {
        const oobe_n_t *n = &NODES[i];
        unsigned op = n->ops & 3u, pi = (n->ops >> 2) & 3u, st = n->ops >> 4;
        unsigned slot = n->sl & 31u, al = (n->sl >> 5) & 3u, wrap = (n->sl >> 7) & 1u;
        lv_obj_t *p = par[pi], *o;
        int32_t w = oobe_dim(n->w, pw[pi], -1);
        const lv_font_t *f = (op == N_TEXT)
            ? epd_app_font_style((epd_font_role_t)((uint8_t)n->h & 15u), (unsigned)(uint8_t)n->h >> 4)
            : NULL;
        int32_t h = (op == N_TEXT) ? (wrap ? f->line_height * 2 + epd_ui_px(4) : f->line_height)
                                   : oobe_dim(n->h, ph[pi], -1);
        int32_t x = oobe_dim(n->x, pw[pi], w), y = oobe_dim(n->y, ph[pi], h);
        if (op == N_TEXT)
        {
            o = label_create(p, S(n->arg), x, y, w, f);
            if (wrap)
            {
                lv_label_set_long_mode(o, LV_LABEL_LONG_WRAP);
                lv_obj_set_height(o, h);
            }
            oobe_col(o, LV_STYLE_TEXT_COLOR, st);
            if (al) lv_obj_set_style_text_align(o, (lv_text_align_t)al, 0);
        }
        else
        {
            o = (op == N_BTN) ? button_create(p, x, y, w, h, NULL, BTNS[n->arg]) : panel_create(p, x, y, w, h);
            if (op != N_BTN) lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
            oobe_sty(o, STY[st]);
            if (op == N_BADGE)
            {
                int32_t isz = (h * 9) >> 4;
                lv_obj_t *ic = icon_create(o, ICONS[n->arg], 0, 0);
                lv_obj_set_size(ic, isz, isz);
                lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CONTAIN);
                lv_obj_center(ic);
            }
            if (pi < 2u) { par[pi + 1u] = o; pw[pi + 1u] = w; ph[pi + 1u] = h; }
        }
        if (slot) v->w[slot] = o;
    }
}

#ifdef RT_USING_WIFI
static void oobe_wipe(void *data, size_t length)
{
    volatile unsigned char *p = data;
    while (length--) *p++ = 0;
}
#endif

static void oobe_bootstrap_close(oobe_view_t *v)
{
    if (!v) return;
    v->bootstrap_wanted = false;
#ifdef RT_USING_WIFI
    if (v->owns_bootstrap) { portal_auth_bootstrap_close(); v->owns_bootstrap = false; }
#endif
    if (v->w[W_QV]) text_update(v->w[W_QV], "");
}

static void oobe_chip_modal_close(oobe_view_t *v)
{
    if (!v || !v->chip_modal) return;
    lv_obj_delete(v->chip_modal);
    v->chip_modal = NULL;
    v->chip_title = NULL;
    v->chip_close_lbl = NULL;
    if (current && current->id == UI_PAGE_OOBE) focus_restore(0);
}

static void oobe_chip_backdrop_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) == lv_event_get_current_target(e))
        pending_page = ACT_CHIP_CLOSE;
}

static __attribute__((noinline)) void oobe_chip_modal_open(oobe_view_t *v)
{
    if (!v || v->chip_modal || !current || !current->screen || current->popup) return;
    const char *full = epd_device_id_get();
    const char *sid = epd_device_id_short();
    if (!full || !full[0]) return;

    int32_t sw = lv_obj_get_width(current->screen);
    int32_t sh = lv_obj_get_height(current->screen);
    int32_t sb = ui_shell_content_bottom();
    lv_obj_t *mask = panel_create(current->screen, 0, 0, sw, sh);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(mask, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mask, 0, 0);
    lv_obj_set_style_radius(mask, 0, 0);
    lv_obj_add_event_cb(mask, oobe_chip_backdrop_cb, LV_EVENT_CLICKED, NULL);
    v->chip_modal = mask;

    int32_t cw = LV_MIN(epd_ui_px(560), sw - epd_ui_px(64));
    int32_t pad = epd_ui_px(28), iw = cw - 2 * pad;
    lv_obj_t *dlg = panel_create(mask, 0, 0, cw, epd_ui_px(560));
    lv_obj_add_flag(dlg, LV_OBJ_FLAG_CLICKABLE);
    oobe_sty(dlg, MKST(G_PAPER, G_INK, 2, RAD_CARD));

    const lv_font_t *ft = epd_app_font_style(EPD_FONT_TITLE, 1u);
    const lv_font_t *fs = epd_app_font_style(EPD_FONT_SMALL, 0u);
    const lv_font_t *fb = epd_app_font_style(EPD_FONT_SUBTITLE, 0u);
    int32_t y = pad;

    v->chip_title = centered_label(dlg, S(K_DEV_ID), pad, y, iw, ft);
    oobe_col(v->chip_title, LV_STYLE_TEXT_COLOR, G_INK);
    y += ft->line_height + epd_ui_px(20);

    int32_t qr_sz = epd_ui_px(248);
    lv_obj_t *qr = lv_qrcode_create(dlg);
    lv_qrcode_set_size(qr, qr_sz);
    lv_qrcode_set_quiet_zone(qr, true);
    lv_obj_set_pos(qr, (cw - qr_sz) / 2, y);
    if (lv_qrcode_update(qr, full, (uint32_t)strlen(full)) == LV_RESULT_OK)
        epd_app_clean_draw_buffer(lv_canvas_get_draw_buf(qr));
    y += qr_sz + epd_ui_px(20);

    lv_obj_t *sl = centered_label(dlg, sid ? sid : "", pad, y, iw, ft);
    oobe_col(sl, LV_STYLE_TEXT_COLOR, G_INK);
    lv_obj_set_style_text_letter_space(sl, 2, 0);
    y += ft->line_height + epd_ui_px(10);

    char split[40];
    if (strlen(full) > 16u) snprintf(split, sizeof(split), "%.16s\n%s", full, full + 16u);
    else snprintf(split, sizeof(split), "%s", full);
    lv_obj_t *fl = centered_label(dlg, split, pad, y, iw, fs);
    oobe_col(fl, LV_STYLE_TEXT_COLOR, G_SUB);
    lv_obj_set_style_text_letter_space(fl, 1, 0);
    lv_obj_set_height(fl, fs->line_height * 2 + epd_ui_px(8));
    y += fs->line_height * 2 + epd_ui_px(24);

    int32_t bh = epd_ui_px(72);
    lv_obj_t *btn = button_create(dlg, pad, y, iw, bh, NULL, ACT_CHIP_CLOSE);
    oobe_sty(btn, STY[ST_PRIM]);
    v->chip_close_lbl = centered_label(btn, S(K_CLOSE), epd_ui_px(12), (bh - fb->line_height) / 2,
                                       iw - epd_ui_px(24), fb);
    oobe_col(v->chip_close_lbl, LV_STYLE_TEXT_COLOR, G_PAPER);
    y += bh + pad;

    lv_obj_set_size(dlg, cw, y);
    lv_obj_set_pos(dlg, (sw - cw) / 2, (sb - y) / 2);
    lv_group_focus_obj(btn);
}

static void oobe_bloom_tap_cb(lv_event_t *e)
{
    (void)e;
    oobe_view_t *v = oobe_view();
    if (!v || v->step != S_WELCOME || v->chip_modal || current->popup) return;
    uint32_t now = lv_tick_get();
    if (v->bloom_tap_count > 0u && lv_tick_elaps(v->bloom_tap_tick) > 3000u)
        v->bloom_tap_count = 0u;
    v->bloom_tap_tick = now;
    if (++v->bloom_tap_count >= 5u)
    {
        v->bloom_tap_count = 0u;
        oobe_chip_modal_open(v);
    }
}

static void oobe_sample_wifi(oobe_view_t *v)
{
    wlan_snapshot_t w;
    v->wifi_connected = false;
    v->wifi_ssid[0] = '\0';
    if (!wlan_service_snapshot(&w))
    {
        v->wifi_connected = w.connected;
        if (w.connected) strcpy(v->wifi_ssid, w.current.id.ssid);
        wlan_service_snapshot_free(&w);
    }
}

static void oobe_sample_services(oobe_view_t *v)
{
    ai_settings_snapshot_t *as = &v->ai_snap;
    speech_settings_snapshot_t *ss = &v->speech_snap;
    v->ai_ok = v->sp_ok = v->wx_ok = false;
    if (!ai_settings_snapshot(as) && as->initialized)
    {
        for (size_t i = 0; i < as->profile_count; ++i)
        {
            if (as->profiles[i].enabled) { v->ai_ok = true; break; }
        }
    }
    if (!speech_settings_snapshot(ss) && ss->initialized)
    {
        v->sp_ok = (ss->asr || ss->tts);
        for (unsigned p = 1; !v->sp_ok && p < SPEECH_PROVIDER_COUNT; ++p)
            v->sp_ok = ss->accounts[p].configured && ss->accounts[p].enabled;
    }
    weather_config_snapshot(&v->weather_snap);
    v->wx_ok = v->weather_snap.initialized && (v->weather_snap.configured || v->weather_snap.managed);
}

static const char *oobe_wifi_text(const oobe_view_t *v)
{
    return v->wifi_connected ? (v->wifi_ssid[0] ? v->wifi_ssid : S(K_CONN)) : S(K_DISCONN);
}

#define OOBE_CLOUD_SYNC_TIMEOUT_MS 20000u

static bool oobe_wifi_sync_update(oobe_view_t *v)
{
    if (!v->wifi_connected)
    {
        v->cloud_sync_started = false;
        v->cloud_sync_tick = 0u;
        return false;
    }
    if (!epd_cloud_is_configured() || epd_eval_is_active())
    {
        v->cloud_sync_done = true;
        return true;
    }
    if (v->cloud_sync_done)
    {
        /* If user switched to a different network after a failed offline sync, retry once. */
        if (strcmp(v->cloud_sync_ssid, v->wifi_ssid) != 0)
        {
            epd_cloud_status_t cs;
            epd_cloud_get_status(&cs);
            if (cs.checkin_count == 0u)
            {
                v->cloud_sync_done = false;
                v->cloud_sync_started = false;
                v->cloud_sync_tick = 0u;
            }
            else
            {
                strcpy(v->cloud_sync_ssid, v->wifi_ssid);
                return true;
            }
        }
        else return true;
    }
    if (!v->cloud_sync_started)
    {
        if (v->cloud_sync_tick == 0u) v->cloud_sync_tick = lv_tick_get();
        if (network_ready())
        {
            v->cloud_sync_seq0 = epd_cloud_checkin_seq();
            v->cloud_sync_started = true;
            v->cloud_sync_tick = lv_tick_get();
            strcpy(v->cloud_sync_ssid, v->wifi_ssid);
            epd_cloud_trigger_checkin();
        }
        else if (lv_tick_elaps(v->cloud_sync_tick) >= OOBE_CLOUD_SYNC_TIMEOUT_MS)
        {
            strcpy(v->cloud_sync_ssid, v->wifi_ssid);
            v->cloud_sync_done = true;
            return true;
        }
        return false;
    }
    if (epd_cloud_checkin_seq() != v->cloud_sync_seq0 ||
        epd_eval_is_active() ||
        lv_tick_elaps(v->cloud_sync_tick) >= OOBE_CLOUD_SYNC_TIMEOUT_MS)
    {
        v->cloud_sync_done = true;
        return true;
    }
    return false;
}

static const uint16_t RAD_ST[4] = {
    MKST(G_PAPER, G_BORDER, 1, 0), MKST(G_PAPER, G_INK, 2, 0),
    MKST(G_PAPER, G_DIV,    2, 0), MKST(G_PAPER, G_INK, 8, 0)
};

static void oobe_sync_lang(oobe_view_t *v)
{
    bool en = is_en();
    for (unsigned i = 0; i < 2; ++i)
    {
        unsigned act = (i == 1u) == en;
        oobe_sty(v->w[W_L0 + i], RAD_ST[act]);
        oobe_sty(v->w[W_R0 + i], RAD_ST[2u + act]);
    }
}

static void oobe_sync_keys(oobe_view_t *v)
{
    uint8_t up = (uint8_t)ui_settings_index(UI_SETTING_SIDE_KEY_UP);
    uint8_t dn = (uint8_t)ui_settings_index(UI_SETTING_SIDE_KEY_DOWN);
    v->last_key_up = up;
    v->last_key_down = dn;
    if (v->key_tab == 0u)
    {
        int preset = ui_settings_side_keys_preset();
        for (unsigned i = 0; i < UI_SIDE_KEYS_COUNT; ++i)
        {
            unsigned sel = ((int)i == preset);
            if (v->kcards[i]) oobe_sty(v->kcards[i], RAD_ST[sel]);
            if (v->krads[i]) oobe_sty(v->krads[i], RAD_ST[2u + sel]);
        }
        return;
    }
    unsigned cur = (v->key_tab == 1u) ? up : dn;
    for (unsigned i = 0; i < UI_SIDE_KEY_ACTION_COUNT; ++i)
        if (v->krads[i]) oobe_sty(v->krads[i], RAD_ST[2u + (i == cur)]);
}

static __attribute__((noinline)) void oobe_render_keys(oobe_view_t *v)
{
    static const uint8_t tk[3] = {K_KEYS_PAIR, K_KEY_UP, K_KEY_DOWN};
    int32_t bw = lv_obj_get_width(v->body), bh = lv_obj_get_height(v->body);
    int32_t bar_h = epd_ui_px(64), pad = epd_ui_px(4), rsz = epd_ui_px(28);
    lv_obj_t *bar = panel_create(v->body, 0, epd_ui_px(116), bw, bar_h);
    oobe_sty(bar, MKST(G_LOW, G_DIV, 1, RAD_PILL));
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    int32_t tw = (bw - 4 * pad) / 3, th = bar_h - 2 * pad;
    for (unsigned t = 0; t < 3u; ++t)
    {
        int32_t tx = pad + (int32_t)t * (tw + pad);
        int32_t cur_w = (t == 2u) ? (bw - tx - pad) : tw;
        bool act = (v->key_tab == t);
        lv_obj_t *tb = button_create(bar, tx, pad, cur_w, th, NULL, ACT_KTAB_BASE - (int)t);
        oobe_sty(tb, act ? STY[ST_PRIM] : STY[ST_IBARE]);
        const lv_font_t *tf = epd_app_font_style(EPD_FONT_BODY, act ? 1u : 0u);
        lv_obj_t *tl = label_create(tb, S(tk[t]), epd_ui_px(8), (th - tf->line_height) / 2,
                                    cur_w - epd_ui_px(16), tf);
        oobe_col(tl, LV_STYLE_TEXT_COLOR, act ? G_PAPER : G_SUB);
        lv_obj_set_style_text_align(tl, LV_TEXT_ALIGN_CENTER, 0);
    }

    int32_t ly = epd_ui_px(204), lmax = bh - epd_ui_px(96) - ly;
    const lv_font_t *ft = epd_app_font_style(EPD_FONT_SUBTITLE, 0u);
    if (v->key_tab == 0u)
    {
        int32_t ch = epd_ui_px(100), gap = epd_ui_px(16);
        const lv_font_t *fc = epd_app_font_style(EPD_FONT_CAPTION, 0u);
        for (unsigned i = 0; i < UI_SIDE_KEYS_COUNT; ++i)
        {
            lv_obj_t *c = button_create(v->body, 0, ly + epd_ui_px(8) + (int32_t)i * (ch + gap),
                                        bw, ch, NULL, ACT_KOPT_BASE - (int)i);
            oobe_sty(c, STY[ST_CARD]);
            v->kcards[i] = c;
            const char *title = ui_settings_side_keys_preset_label((ui_side_keys_mode_t)i);
            int32_t tx = epd_ui_px(28), rx = bw - epd_ui_px(72);
            int32_t max_tw = (i == UI_SIDE_KEYS_OFF) ? (rx - tx) : epd_ui_px(260);
            lv_point_t tsz = {0};
            lv_text_get_size(&tsz, title, ft, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            int32_t tw = LV_MIN(max_tw, tsz.x + epd_ui_px(4));
            lv_obj_t *tl = label_create(c, title, tx, (ch - ft->line_height) / 2, tw, ft);
            oobe_col(tl, LV_STYLE_TEXT_COLOR, G_INK);
            if (i != UI_SIDE_KEYS_OFF)
            {
                ui_side_key_action_t ua, da;
                char pair[64];
                ui_settings_side_keys_preset_actions((ui_side_keys_mode_t)i, &ua, &da);
                snprintf(pair, sizeof(pair), "%s / %s",
                         ui_settings_option(UI_SETTING_SIDE_KEY_UP, ua),
                         ui_settings_option(UI_SETTING_SIDE_KEY_DOWN, da));
                int32_t px = tx + tw + epd_ui_px(12);
                int32_t pw = LV_MAX(1, rx - px);
                lv_point_t psz = {0};
                lv_text_get_size(&psz, pair, fc, 0, 0, pw, LV_TEXT_FLAG_NONE);
                int32_t ph = LV_CLAMP(fc->line_height, psz.y, ch - epd_ui_px(16));
                lv_obj_t *pl = label_create(c, pair, px, (ch - ph) / 2, pw, fc);
                if (ph > fc->line_height)
                {
                    lv_label_set_long_mode(pl, LV_LABEL_LONG_WRAP);
                    lv_obj_set_height(pl, ph);
                }
                oobe_col(pl, LV_STYLE_TEXT_COLOR, G_SUB);
                lv_obj_set_style_text_align(pl, LV_TEXT_ALIGN_RIGHT, 0);
            }
            lv_obj_t *r = panel_create(c, bw - epd_ui_px(56), (ch - rsz) / 2, rsz, rsz);
            lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
            oobe_sty(r, STY[ST_RAD]);
            v->krads[i] = r;
        }
    }
    else
    {
        ui_setting_id_t sid = (v->key_tab == 1u) ? UI_SETTING_SIDE_KEY_UP : UI_SETTING_SIDE_KEY_DOWN;
        int32_t rh = epd_ui_px(76), total_h = (int32_t)UI_SIDE_KEY_ACTION_COUNT * rh + 2 * pad;
        int32_t card_h = total_h <= lmax ? total_h : lmax;
        lv_obj_t *card = panel_create(v->body, 0, ly, bw, card_h);
        oobe_sty(card, STY[ST_CARD]);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
        if (total_h > card_h)
        {
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_scroll_dir(card, LV_DIR_VER);
        }
        for (unsigned i = 0; i < UI_SIDE_KEY_ACTION_COUNT; ++i)
        {
            int32_t ry = pad + (int32_t)i * rh;
            if (i)
            {
                lv_obj_t *div = panel_create(card, epd_ui_px(28), ry, bw - epd_ui_px(56), 1);
                lv_obj_remove_flag(div, LV_OBJ_FLAG_CLICKABLE);
                oobe_sty(div, STY[ST_DIV]);
            }
            lv_obj_t *row = button_create(card, 0, ry, bw, rh, NULL, ACT_KOPT_BASE - (int)i);
            oobe_sty(row, STY[ST_ROW]);
            lv_obj_t *tl = label_create(row, ui_settings_option(sid, i), epd_ui_px(28),
                                        (rh - ft->line_height) / 2, bw - epd_ui_px(108), ft);
            oobe_col(tl, LV_STYLE_TEXT_COLOR, G_INK);
            lv_obj_t *r = panel_create(row, bw - epd_ui_px(56), (rh - rsz) / 2, rsz, rsz);
            lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
            oobe_sty(r, STY[ST_RAD]);
            v->krads[i] = r;
        }
    }
    oobe_sync_keys(v);
}

static __attribute__((noinline)) void oobe_row_st(lv_obj_t *l, int8_t *last, bool ok)
{
    text_update(l, S(ok ? K_CFG : K_NOT_SET));
    if ((int8_t)ok != *last)
    {
        *last = (int8_t)ok;
        oobe_col(l, LV_STYLE_TEXT_COLOR, ok ? G_INK : G_BORDER);
        lv_obj_set_style_text_font(l, epd_app_font_style(EPD_FONT_SMALL, ok ? 1u : 0u), 0);
    }
}

static __attribute__((noinline)) void oobe_poll_state(oobe_view_t *v)
{
    static const uint8_t next_keys[S_COUNT] = {K_CONT, K_NEXT, K_NEXT, K_NEXT, K_NEXT, K_START};
    if (epd_locale_revision() != v->locale_rev) { ui_oobe_retranslate(); return; }
    char buf[128];
    unsigned nk = next_keys[v->step];
    if (v->step == S_WIFI)
    {
        oobe_sample_wifi(v);
        bool conn = v->wifi_connected;
        bool next_en = oobe_wifi_sync_update(v);
        text_update(v->w[W_WS], oobe_wifi_text(v));
        if ((int8_t)conn != v->last_wifi_conn)
        {
            v->last_wifi_conn = (int8_t)conn;
            oobe_sty(v->w[W_WB], STY[conn ? ST_PRIM : ST_WBADGE]);
            oobe_col(v->w[W_WS], LV_STYLE_TEXT_COLOR, conn ? G_INK : G_SUB);
            lv_obj_set_y(v->w[W_WS], epd_ui_px(conn ? 28 : 44));
            image_update(lv_obj_get_child(v->w[W_WB], 0), ICONS[conn]);
        }
        if ((int8_t)next_en != v->last_wifi_next)
        {
            v->last_wifi_next = (int8_t)next_en;
            lv_obj_t *nb = v->w[W_NEXT] ? lv_obj_get_parent(v->w[W_NEXT]) : NULL;
            if (nb)
            {
                oobe_sty(nb, STY[next_en ? ST_PRIM : ST_PRIM_DIS]);
                oobe_col(v->w[W_NEXT], LV_STYLE_TEXT_COLOR, next_en ? G_PAPER : G_BORDER);
                if (next_en)
                {
                    lv_obj_remove_state(nb, LV_STATE_DISABLED);
                    lv_obj_add_flag(nb, LV_OBJ_FLAG_CLICKABLE);
                }
                else
                {
                    lv_obj_add_state(nb, LV_STATE_DISABLED);
                    lv_obj_remove_flag(nb, LV_OBJ_FLAG_CLICKABLE);
                    if (lv_group_get_focused(current->group) == nb) focus_restore(0);
                }
            }
        }
        const char *st = "";
        if (conn && !next_en)
        {
            st = S(K_SYNCING);
        }
        else if (conn)
        {
            wlan_ipv4_state_t ip;
            st = S(K_CONN);
            if (!wlan_service_get_ipv4(&ip) && ip.ready && ip.address)
            {
                const uint8_t *b = (const uint8_t *)&ip.address;
                snprintf(buf, sizeof(buf), "%s · %u.%u.%u.%u", st, b[0], b[1], b[2], b[3]);
                st = buf;
            }
        }
        text_update(v->w[W_WIP], st);
    }
    else if (v->step == S_AI)
    {
        bool ev_now = epd_eval_is_active();
        if (ev_now != v->eval_active)
        {
            oobe_bootstrap_close(v);
            oobe_render_step(v);
            return;
        }
        if (!v->eval_active)
        {
            oobe_sample_services(v);
            if (!v->ai_ok && !v->sp_ok && !v->wx_ok) nk = K_SKIP;
            oobe_row_st(v->w[W_A0], &v->last_ai_ok, v->ai_ok);
            oobe_row_st(v->w[W_A1], &v->last_sp_ok, v->sp_ok);
            oobe_row_st(v->w[W_A2], &v->last_wx_ok, v->wx_ok);
#ifdef RT_USING_WIFI
            portal_snapshot_t ps;
            portal_auth_snapshot_t au;
            portal_snapshot(&ps);
            bool qr_show = ps.phase == PORTAL_ON && ps.lan_available && ps.url[0];
            portal_auth_snapshot(&au);
            if (!qr_show && v->owns_bootstrap)
            {
                portal_auth_bootstrap_close();
                v->owns_bootstrap = false;
                v->bootstrap_wanted = true;
                portal_auth_snapshot(&au);
            }
            else if (v->bootstrap_wanted && au.initialized && qr_show && !au.busy)
            {
                if (au.configured || au.setup_open) v->bootstrap_wanted = false;
                else if (portal_auth_bootstrap_open() == PORTAL_AUTH_OK)
                {
                    v->bootstrap_wanted = false;
                    v->owns_bootstrap = true;
                    portal_auth_snapshot(&au);
                }
            }
            if (!au.setup_open) v->owns_bootstrap = false;
            object_visible(v->w[W_QR], qr_show);
            object_visible(v->w[W_NW], !qr_show);
            if (v->w[W_NWB] && qr_show && lv_group_get_focused(current->group) == v->w[W_NWB])
                focus_restore(0);
            bool show_code = qr_show && !au.configured && au.setup_open && au.setup_code[0];
            if (qr_show)
            {
                int n = snprintf(buf, sizeof(buf), "%s%s", ps.url,
                                 "/#settings?tab=ai" + (ps.url[strlen(ps.url) - 1] == '/'));
                if (n > 0 && (size_t)n < sizeof(buf) && strcmp(v->qr_payload, buf) &&
                    lv_qrcode_update(v->w[W_QRC], buf, (uint32_t)n) == LV_RESULT_OK)
                {
                    epd_app_clean_draw_buffer(lv_canvas_get_draw_buf(v->w[W_QRC]));
                    strcpy(v->qr_payload, buf);
                }
                text_update(v->w[W_QU], ps.url);
                text_update(v->w[W_QV], show_code ? au.setup_code : "");
                if (show_code)
                {
                    uint32_t disp = ((au.setup_remaining_seconds + 9u) / 10u) * 10u;
                    if (disp != v->code_rem_disp)
                    {
                        v->code_rem_disp = disp;
                        snprintf(buf, sizeof(buf), "%s · %02u:%02u", S(K_PAIR_CODE),
                                 (unsigned)(disp / 60u), (unsigned)(disp % 60u));
                        epd_app_status_text(v->w[W_QH], buf);
                    }
                }
                else { text_update(v->w[W_QH], ""); v->code_rem_disp = ~0u; }
            }
            else { v->qr_payload[0] = '\0'; v->code_rem_disp = ~0u; }
            oobe_wipe(&au, sizeof(au));
            oobe_wipe(&ps, sizeof(ps));
#endif
        }
    }
    else if (v->step == S_KEYS)
    {
        if ((uint8_t)ui_settings_index(UI_SETTING_SIDE_KEY_UP) != v->last_key_up ||
            (uint8_t)ui_settings_index(UI_SETTING_SIDE_KEY_DOWN) != v->last_key_down)
            oobe_sync_keys(v);
    }
    else if (v->step == S_GUIDE)
    {
        EPD_FMT_oobe_guide_keys_2(buf, sizeof(buf),
                                  ui_settings_value(UI_SETTING_SIDE_KEY_UP),
                                  ui_settings_value(UI_SETTING_SIDE_KEY_DOWN));
        text_update(v->w[W_GK2], buf);
    }
    else if (v->step == S_DONE)
    {
        v->eval_active = epd_eval_is_active();
        oobe_sample_wifi(v);
        oobe_sample_services(v);
        text_update(v->w[W_S0], LITS[2 + is_en()]);
        text_update(v->w[W_S1], oobe_wifi_text(v));
        text_update(v->w[W_S2], S(v->eval_active ? K_SUM_READY : (v->ai_ok || v->sp_ok || v->wx_ok) ? K_CFG : K_NOT_SET));
        int kp = ui_settings_side_keys_preset();
        if (kp >= 0) text_update(v->w[W_S3], ui_settings_side_keys_preset_label((ui_side_keys_mode_t)kp));
        else
        {
            snprintf(buf, sizeof(buf), "%s / %s",
                     ui_settings_value(UI_SETTING_SIDE_KEY_UP),
                     ui_settings_value(UI_SETTING_SIDE_KEY_DOWN));
            text_update(v->w[W_S3], buf);
        }
    }
    text_update(v->w[W_NEXT], S(nk));
}

static void oobe_render_step(oobe_view_t *v)
{
    v->locale_rev = epd_locale_revision();
    v->eval_active = epd_eval_is_active();
    memset(v->w, 0, sizeof(v->w));
    memset(v->kcards, 0, sizeof(v->kcards));
    memset(v->krads, 0, sizeof(v->krads));
    v->qr_payload[0] = '\0';
    v->code_rem_disp = ~0u;
    v->last_wifi_conn = v->last_wifi_next = v->last_ai_ok = v->last_sp_ok = v->last_wx_ok = -1;

    lv_group_remove_all_objs(current->group);
    current->focus_count = 0;
    lv_obj_clean(v->body);

    for (unsigned i = 0; i < S_COUNT; ++i)
        oobe_col(v->segs[i], LV_STYLE_BG_COLOR, i <= v->step ? G_INK : G_MID);

    oobe_emit(v, (v->step == S_AI && v->eval_active) ? S_EVAL : v->step);
    if (v->step == S_KEYS) oobe_render_keys(v);
    if (v->step) oobe_emit(v, S_FOOT);

    if (v->step == S_WELCOME)
    {
        oobe_sync_lang(v);
        if (v->w[W_BLOOM])
        {
            lv_obj_add_flag(v->w[W_BLOOM], LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(v->w[W_BLOOM], epd_ui_px(24));
            lv_obj_add_event_cb(v->w[W_BLOOM], oobe_bloom_tap_cb, LV_EVENT_CLICKED, NULL);
        }
    }
#ifdef RT_USING_WIFI
    if (v->w[W_QR])
    {
        int32_t pad = epd_ui_px(24);
        lv_obj_update_layout(v->w[W_QR]);
        lv_obj_t *qr = lv_qrcode_create(v->w[W_QR]);
        v->w[W_QRC] = qr;
        lv_qrcode_set_size(qr, lv_obj_get_height(v->w[W_QR]) - 2 * pad);
        lv_qrcode_set_quiet_zone(qr, true);
        lv_obj_set_pos(qr, pad, pad);
        lv_obj_set_style_text_letter_space(v->w[W_QV], 2, 0);
        portal_auth_start();
        v->bootstrap_wanted = true;
    }
#endif
    oobe_poll_state(v);
    focus_restore(0);
}

static __attribute__((noinline)) void oobe_set_step(oobe_view_t *v, uint8_t next)
{
    oobe_chip_modal_close(v);
    v->bloom_tap_count = 0u;
    if (v->step == S_AI) oobe_bootstrap_close(v);
    v->step = next;
    if (next == S_KEYS) v->key_tab = ui_settings_side_keys_preset() >= 0 ? 0u : 1u;
    oobe_render_step(v);
}

void ui_oobe_create(lv_obj_t *screen)
{
    static const uint8_t dp[7] = {36, 56, 66, 84, 6, 124, 24};
    epd_app_header(screen);
    oobe_view_t *v = epd_app_alloc(sizeof(*v), EPD_APP_PSRAM);
    if (!v) return;
    memset(v, 0, sizeof(*v));
    current->feature = v;
    (void)ai_settings_start();
    (void)speech_settings_start();

    int32_t p[7];
    for (unsigned i = 0; i < 7; ++i) p[i] = epd_ui_px(dp[i]);
    int32_t width = lv_obj_get_width(screen), x0 = (width - (int32_t)(S_COUNT - 1u) * p[2] - p[1]) / 2;
    for (unsigned i = 0; i < S_COUNT; ++i)
    {
        lv_obj_t *s = panel_create(screen, x0 + (int32_t)i * p[2], p[3], p[1], p[4]);
        oobe_sty(s, STY[ST_BAR]);
        v->segs[i] = s;
    }
    v->body = panel_create(screen, p[0], p[5], width - 2 * p[0], ui_shell_content_bottom() - p[5] - p[6]);
    oobe_sty(v->body, STY[ST_ROW]);
    lv_obj_update_layout(v->body);
    oobe_render_step(v);
}

void ui_oobe_resume(void)
{
    oobe_view_t *v = oobe_view();
    if (!v) return;
#ifdef RT_USING_WIFI
    if (v->step == S_AI && !v->eval_active) { portal_auth_start(); v->bootstrap_wanted = true; }
#endif
    v->poll_tick = lv_tick_get();
    oobe_poll_state(v);
}

void ui_oobe_pause(void) { oobe_bootstrap_close(oobe_view()); }

void ui_oobe_stop(void)
{
    oobe_view_t *v = oobe_view();
    if (!v) return;
    oobe_chip_modal_close(v);
    oobe_bootstrap_close(v);
    epd_app_free(v);
    current->feature = NULL;
}

void ui_oobe_process(void)
{
    oobe_view_t *v = oobe_view();
    if (!v || (v->step != S_WIFI && v->step != S_AI && v->step != S_KEYS && v->step != S_DONE) || !current->foreground || current->popup ||
        ui_shell_modal_visible() || pending_page != NAV_IDLE || !lv_refreshing_done() ||
        lv_tick_elaps(v->poll_tick) < 250u)
        return;
    v->poll_tick = lv_tick_get();
    oobe_poll_state(v);
}

void ui_oobe_retranslate(void)
{
    oobe_view_t *v = oobe_view();
    if (!v) return;
    v->locale_rev = epd_locale_revision();
    if (v->chip_title) text_update(v->chip_title, S(K_DEV_ID));
    if (v->chip_close_lbl) text_update(v->chip_close_lbl, S(K_CLOSE));
    if (v->step == S_WELCOME)
    {
        text_update(v->w[W_HEAD], S(K_LANG_SUB));
        oobe_sync_lang(v);
        text_update(v->w[W_NEXT], S(K_CONT));
    }
    else oobe_render_step(v);
}

bool ui_oobe_back(void)
{
    oobe_view_t *v = oobe_view();
    if (!v) return true;
    if (v->chip_modal) { oobe_chip_modal_close(v); return true; }
    if (current->popup) { popup_close(); return true; }
    if (v->step > S_WELCOME) oobe_set_step(v, (uint8_t)(v->step - 1u));
    return true;
}

bool ui_oobe_keep_awake(void)
{
    oobe_view_t *v = oobe_view();
    return v && current->foreground && v->step == S_AI && !v->eval_active;
}

bool ui_oobe_action(int *target)
{
    oobe_view_t *v = oobe_view();
    if (!v || !target) return false;
    int act = *target;
    if (act == NAV_BACK) return ui_oobe_back();
    if (act == ACT_CHIP_CLOSE) { oobe_chip_modal_close(v); return true; }
    if (v->chip_modal) return true;
    if (act == ACT_NEXT)
    {
        if (v->step == S_WIFI)
        {
            oobe_sample_wifi(v);
            if (!oobe_wifi_sync_update(v)) return true;
        }
        if (v->step + 1u < S_COUNT) { oobe_set_step(v, (uint8_t)(v->step + 1u)); return true; }
        oobe_bootstrap_close(v);
        if (oobe_mark_complete() != RT_EOK) { epd_app_toast(S(K_SAVE_ERR), 2500); return true; }
        reminder_start();
        app_catalog_background_resume();
        epd_cloud_status_t cs;
        epd_cloud_get_status(&cs);
        if (cs.checkin_count == 0u) epd_cloud_trigger_checkin();
        if (gui_app_goback() == RT_EOK) gui_app_exec_now();
        epd_refresh_request_full();
        return true;
    }
    if (act == ACT_GOTO_WIFI) { oobe_set_step(v, S_WIFI); return true; }
    if (act <= ACT_KTAB_BASE && act > ACT_KTAB_BASE - 3)
    {
        uint8_t tab = (uint8_t)(ACT_KTAB_BASE - act);
        if (v->step == S_KEYS && v->key_tab != tab) { v->key_tab = tab; oobe_render_step(v); }
        return true;
    }
    if (act <= ACT_KOPT_BASE && act > ACT_KOPT_BASE - (int)UI_SIDE_KEY_ACTION_COUNT)
    {
        unsigned idx = (unsigned)(ACT_KOPT_BASE - act);
        if (v->step == S_KEYS)
        {
            bool ok = (v->key_tab == 0u)
                ? ui_settings_set_side_keys_preset((ui_side_keys_mode_t)idx)
                : ui_settings_set(v->key_tab == 1u ? UI_SETTING_SIDE_KEY_UP : UI_SETTING_SIDE_KEY_DOWN, idx);
            if (!ok) epd_app_toast(S(K_SAVE_ERR), 2500);
            else oobe_sync_keys(v);
        }
        return true;
    }
    if (act == ACT_ZH || act == ACT_EN)
    {
        if (!epd_locale_request(act == ACT_EN ? "en_us" : "zh_cn")) epd_app_toast(S(K_LANG_ERR), 2500);
        else page_retranslate();
        return true;
    }
    if (act >= 0)
    {
        oobe_bootstrap_close(v);
        if (!ui_navigation_open((ui_page_id_t)act))
        {
            v->bootstrap_wanted = (v->step == S_AI && !v->eval_active);
            popup_open_i18n(LV_EXT_STR_ID(platform_page_open_failed), NULL);
        }
        return true;
    }
    return false;
}
