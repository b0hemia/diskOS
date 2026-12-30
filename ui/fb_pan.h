/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#ifndef FB_PAN_H
#define FB_PAN_H
#include "lvgl/lvgl.h"
/* Custom triple-buffered framebuffer pan display driver for /dev/fb0 (XRGB8888, 360x360, vyres=1080). */
lv_display_t *fbpan_create(const char *dev);
/* Screen rotation (stock values 0..3, controls.c): fbpan_set_rotation turns the picture now and re-aims the touch bound
 * with fbpan_bind_touch (the evdev pointer; call it right after disc_touch_create). */
void fbpan_set_rotation(int v);
void fbpan_bind_touch(lv_indev_t *indev);
/* The same for a program that diskOS has opened (storerun.c): it draws on page 1 and leaves the shown page alone until
 * fbpan_app_show. The rotation is the caller's (ctl_rot_set). */
lv_display_t *fbpan_create_app(const char *dev);
void fbpan_app_show(void);
/* 1: another program draws on the panel and nothing of ours reaches it. 0: take it back - its page and picture are
 * undone and everything is black until the caller redraws. */
void fbpan_lend(int on);
#endif
