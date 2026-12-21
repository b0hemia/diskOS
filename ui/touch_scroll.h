/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TOUCH_SCROLL_H
#define TOUCH_SCROLL_H
#include "lvgl/lvgl.h"
#include <stdint.h>

#define TOUCH_SCROLL_LIMIT 18

void touch_scroll_attach(lv_obj_t *list);
void touch_scroll_arm_list(lv_obj_t *list);
bool touch_scroll_list_armed(lv_obj_t *list);
void touch_scroll_model_reset(lv_obj_t *list);
lv_obj_t *touch_scroll_hit(lv_indev_t *in, lv_point_t point);
lv_obj_t *touch_scroll_candidate(lv_obj_t *hit, bool *native_control);
void touch_scroll_restore_chain(void);
bool touch_scroll_can_claim(int dx, int dy);
bool touch_scroll_hold(int dx, int dy);
bool touch_scroll_begin(lv_obj_t *list, lv_indev_t *in);
void touch_scroll_drag(double travel, uint32_t sequence);
void touch_scroll_lift(int64_t time_us, double velocity, bool snap, uint32_t sequence);
void touch_scroll_cancel(void);
bool touch_scroll_pause(lv_obj_t *list);
void touch_scroll_resume(void);
void touch_scroll_step(int64_t time_us);
bool touch_scroll_running(void);
lv_obj_t *touch_scroll_target(void);

#endif
