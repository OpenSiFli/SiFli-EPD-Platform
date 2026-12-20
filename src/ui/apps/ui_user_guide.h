/* SPDX-License-Identifier: Apache-2.0 */
#ifndef UI_USER_GUIDE_H
#define UI_USER_GUIDE_H

#include "lvgl.h"
#include <stdbool.h>

void ui_user_guide_create(lv_obj_t *screen);
void ui_user_guide_resume(void);
void ui_user_guide_pause(void);
void ui_user_guide_stop(void);
void ui_user_guide_process(void);
void ui_user_guide_retranslate(void);
bool ui_user_guide_action(int *target);

#endif
