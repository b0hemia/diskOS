/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* The App Store's screens: lines from diskOS in (storewire.h), pictures and lines out. LVGL and the theme kit only; the
 * program around it is storerun.c. */
#ifndef DISKOS_STOREAPP_H
#define DISKOS_STOREAPP_H
#include "lvgl/lvgl.h"

/* send gets one line without its '\n'; leave = the person goes out of the store. Draws on the active screen. */
void storeapp_start(void (*send)(const char *line), void (*leave)(void));
void storeapp_line(char *line);
void storeapp_back(void);           /* back arrow, or a swipe from the left edge */
void storeapp_home(void);           /* a swipe up from the bottom edge; not while it works or asks */
int  storeapp_scrolls_at(lv_point_t p);   /* 1 = there is a list there that can scroll */
#endif
