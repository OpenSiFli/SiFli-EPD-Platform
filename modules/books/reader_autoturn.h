/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BOOKS_READER_AUTOTURN_H
#define BOOKS_READER_AUTOTURN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BOOKS_AUTOTURN_COUNT 5u

/* Supported intervals (seconds): 0 (off), 5, 10, 15, 20. */
uint8_t books_autoturn_seconds(void);
bool books_autoturn_active(void);

/* Enable (5/10/15/20) or disable (0) auto page-turn in the active reader session. */
void books_autoturn_set(uint8_t seconds, bool show_toast);

/* Stop auto page-turn immediately and release its timer. */
void books_autoturn_stop(bool show_toast);

/* Restart countdown after a manual page turn or user navigation. */
void books_autoturn_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* BOOKS_READER_AUTOTURN_H */
