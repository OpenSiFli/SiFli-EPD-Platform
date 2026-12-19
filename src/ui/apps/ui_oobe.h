/* SPDX-License-Identifier: Apache-2.0 */
#ifndef UI_OOBE_H
#define UI_OOBE_H

#include "lvgl.h"
#include <stdbool.h>

void ui_oobe_create(lv_obj_t *screen);
void ui_oobe_resume(void);
void ui_oobe_pause(void);
void ui_oobe_stop(void);
void ui_oobe_process(void);
void ui_oobe_retranslate(void);
bool ui_oobe_back(void);
bool ui_oobe_keep_awake(void);
bool ui_oobe_action(int *target);

#endif
