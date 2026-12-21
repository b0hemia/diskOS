/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FRAME_CLOCK_H
#define FRAME_CLOCK_H
#include "lvgl/lvgl.h"
#include <stdint.h>

void frame_clock_init(lv_display_t *display);
int64_t frame_clock_now(void);
bool frame_clock_installed(void);
void frame_clock_activity(void);
void frame_clock_native_drag_released(void);
void frame_clock_dark(bool dark);
void frame_clock_refresh(bool force);
void frame_clock_run(int64_t now, bool continuous, void (*step)(int64_t));
bool frame_clock_excludes(const lv_timer_t *timer);
uint64_t frame_clock_deadline(void);  /* absolute monotonic milliseconds, rounded up */

#endif
