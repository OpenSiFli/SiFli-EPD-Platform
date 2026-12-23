#ifndef BOOKS_READER_ALOUD_H
#define BOOKS_READER_ALOUD_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    ALOUD_TIMER_OFF = 0,
    ALOUD_TIMER_PAGE,
    ALOUD_TIMER_15M,
    ALOUD_TIMER_30M,
    ALOUD_TIMER_60M,
    ALOUD_TIMER_COUNT
} books_aloud_timer_t;

/* Pure text cleaner exposed for host unit tests as well as runtime TTS.
 * Merges visual soft line-breaks cleanly (CJK without spaces, Latin with space,
 * sentence/paragraph endings preserved) and returns 0 if no speakable text exists. */
size_t books_aloud_clean_text(const char *src, char *dst, size_t dst_cap);

bool books_aloud_active(void);
bool books_aloud_lean_mode(void);
bool books_aloud_speaking(void);
bool books_aloud_need_next(void);
bool books_aloud_start(void);
void books_aloud_toggle(void);
void books_aloud_pause_toggle(void);
void books_aloud_cycle_timer(void);
void books_aloud_stop(void);
void books_aloud_suspend_for_rotation(void);
bool books_aloud_rotation_ready(void);
void books_aloud_suspend_for_nav(void);
bool books_aloud_nav_ready(void);
void books_aloud_nav_dispatched(bool ok);
bool books_aloud_turn(int delta);
void books_aloud_process(void);
bool books_aloud_action(int target);
bool books_aloud_shutdown(void);
bool books_aloud_idle(void);

#endif
