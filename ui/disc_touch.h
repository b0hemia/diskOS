/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISC_TOUCH_H
#define DISC_TOUCH_H

#include "lvgl/lvgl.h"

lv_indev_t *disc_touch_create(const char *path);
void disc_touch_configure(lv_indev_t *in, bool swap,
                          int x0, int y0, int x1, int y1);
int32_t disc_touch_press_travel(lv_indev_t *in);
bool disc_touch_press_origin(lv_indev_t *in, lv_point_t *out);
bool disc_touch_lift_timed_out(lv_indev_t *in, uint32_t limit_ms);
bool disc_touch_release_cancelled(lv_indev_t *in);
void disc_touch_begin_frame(lv_indev_t *in);
int disc_touch_deferred_fd(lv_indev_t *in);
bool disc_touch_live(lv_indev_t *in);
/* Frame trace only (frame_trace.c): switch to the traced reader and ask for CLOCK_MONOTONIC event times.
 * Returns 0 when the clock was set, else -errno (event times keep the kernel default clock). */
int disc_touch_trace(lv_indev_t *in);
typedef struct {
    int64_t time_us;
    uint32_t sequence;
    bool real;
} disc_touch_sample_t;

/* Ordered delivery for the application. Finish runs after LVGL dispatches each report. */
void disc_touch_stream(lv_indev_t *in, void (*finish)(void));
void disc_touch_read(lv_indev_t *in);
void disc_touch_finish(lv_indev_t *in);
disc_touch_sample_t disc_touch_sample(lv_indev_t *in);

void disc_touch_set_filter(lv_indev_t *in,
                           void (*filter)(lv_indev_t *, lv_indev_data_t *, bool));

#endif
