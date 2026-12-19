#ifndef CHAT_TOOLS_H
#define CHAT_TOOLS_H

#include "app_service.h"
#include "platform/epd_ai.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CHAT_TOOL_COUNT 8u
#define CHAT_TOOL_OUTPUT_MAX 3584u
#define CHAT_TOOL_ENCODED_BUDGET 4096u
#define CHAT_INSTRUCTIONS_MAX 1536u
#define CHAT_NOTE_ID_SIZE 9u

typedef struct {
    bool valid;
    int battery_percent;      /* -1 if unknown, 0..100 */
    bool frontlight_available;
    bool frontlight_mode_available;
    uint8_t frontlight_percent;
    uint8_t frontlight_mode;  /* 0=mixed, 1=cool, 2=warm */
    char locale[16];          /* "zh_cn" / "en_us" */
} chat_ui_device_state_t;

typedef struct {
    epd_service_t *service;
    /* UI-thread marshaling hooks implemented by demo.c:
     * - read_ui_state refreshes battery/frontlight/locale on the UI thread.
     * - set_frontlight applies brightness (>=0) and/or mode (>=0) on the UI thread. */
    bool (*read_ui_state)(void *user, chat_ui_device_state_t *out);
    bool (*set_frontlight)(void *user, int brightness, int mode, chat_ui_device_state_t *out);
    bool (*cancelled)(void *user);
    void *user;
} chat_tool_ctx_t;

/* Static descriptors for all on-device assistant tools (<= EPD_AI_MAX_TOOLS). */
const epd_ai_tool_t *chat_tools_definitions(size_t *count);

/* Build dynamic system instructions containing local date/time/timezone/lunar,
 * cached location, locale, e-ink formatting guidance, and tool guidance. */
size_t chat_tools_build_instructions(char *out, size_t capacity,
                                     const char *locale, bool with_tools, bool with_search);

/* Localized status notice text while a tool is running (e.g. "正在查询设备状态…").
 * Passing tool_name == NULL produces the post-tool analysis status ("正在整理结果…"). */
void chat_tools_status_text(const char *tool_name, const char *locale,
                            char *out, size_t capacity);

/* Execute one tool call. Always writes a valid UTF-8 JSON object into out. */
bool chat_tools_execute(const chat_tool_ctx_t *ctx,
                        const char *name, const char *arguments, size_t arguments_size,
                        char *out, size_t out_capacity, bool *is_error);

/* Create a native NOT1 note in /sdcard/Notes/<8hex>/note.bin (+ summary.bin),
 * immediately compatible with the Notes app. Shared by bubble "Save to Notes"
 * and the create_note AI tool. */
bool chat_notes_create(const char *title, const char *content, const char *notebook,
                       char *out_id, size_t out_id_cap,
                       size_t *out_blocks, char *out_err, size_t out_err_cap);

#endif
