/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Frame trace (debug flag, off by default). With the flag file present at start-up it records, per display refresh,
 * the refresh/render/band times, CPU draw and copy work, damage, the touch sample whose dispatch visibly moved the
 * measured content, and the content position, plus every touch sample, into RAM rings. Nothing is written to the SD
 * card. The rings dump to /tmp; summaries use stderr, which the product redirects to its persistent boot log. The dump
 * (<dir>/frame_trace.<pid>.txt) is written at exit, on request, and on SIGTERM, SIGINT, SIGHUP or SIGQUIT (by a
 * trace-only thread, then the default action runs); one summary line goes to stderr at most every 5 s of frames.
 * Without the flag nothing is registered, allocated, started or installed: no trace work in the ordinary touch reader
 * or the display refresh path, no event callback, no thread and no signal handler. */
#ifndef FRAME_TRACE_H
#define FRAME_TRACE_H
#include "lvgl/lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#define FTRACE_FLAG "/usr/data/frame_trace"
#define FTRACE_DIR  "/tmp"

/* Checks the flag once; returns true when tracing is on. touch may be NULL (no input recording). */
bool ftrace_init(lv_display_t *disp, lv_indev_t *touch, const char *flag, const char *dir);

/* The measured content: returns its signed position (positive = content moved down on screen, the finger's sense) and
 * sets *obj, or returns INT32_MIN with *obj NULL when there is none. */
typedef int32_t (*ftrace_content_cb_t)(lv_obj_t **obj);
void ftrace_set_content_cb(ftrace_content_cb_t cb);
/* For content callbacks: o's position in that sense (the negative of LVGL's scroll offset, which grows as the content
 * moves up), *obj = o; INT32_MIN when o is NULL. */
int32_t ftrace_scroll_position(lv_obj_t *o, lv_obj_t **obj);

/* Touch reader hooks: called only by the traced reader (disc_touch.c), never on the untraced path. */
void ftrace_touch_sample(int64_t ev_sec, int64_t ev_usec, int32_t x, int32_t y, bool down, bool dropped);
void ftrace_touch_delivered(void);
void ftrace_motion_applied(lv_obj_t *object, int32_t position, uint32_t sequence);
void ftrace_scroll_applied(lv_obj_t *list, uint32_t sequence);
/* Reports were lost (SYN_DROPPED) or the mapping changed: the contact's lift gets no velocity. */
void ftrace_touch_discontinuity(void);

/* Fields filled by later pipeline work (page flip, frame clock); they stay empty ("-") until then. No-ops when off. */
void ftrace_frame_pan(int64_t ns);
void ftrace_frame_wait(int64_t ns);
void ftrace_frame_carried(int32_t bytes);
void ftrace_set_mode(int mode, int n);

/* Writes the rings now (also used at exit). Returns 0 on success, -1 when off, in a forked child or on a write error. */
int ftrace_dump(void);

#endif
