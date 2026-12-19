/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_OOBE_STORE_H
#define EPD_OOBE_STORE_H

#include <stdbool.h>
#include <rtthread.h>

bool oobe_init(void);
bool oobe_blocks_apps(void);
bool oobe_is_completed(void);
rt_err_t oobe_mark_complete(void);

#endif
