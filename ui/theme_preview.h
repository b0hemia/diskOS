/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef THEME_PREVIEW_H
#define THEME_PREVIEW_H

#include "theme_engine.h"

enum { THEME_PREVIEW_PAGES = 3 };
typedef struct {
    lv_draw_buf_t bitmap;
    void *pixels;
} theme_preview_t;

bool theme_preview_render(theme_preview_t *preview, const theme_engine_t *candidate, unsigned page);
void theme_preview_clear(theme_preview_t *preview);
void home_theme_sample(lv_obj_t *root);
void ui_theme_np_sample(lv_obj_t *root);
void library_theme_sample(lv_obj_t *root);

#endif
