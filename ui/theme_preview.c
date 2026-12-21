/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "theme_preview.h"
#include "screens.h"

enum { PAGE_SIDE = 360, PAGE_BYTES = PAGE_SIDE * PAGE_SIDE * 4, PAGE_OBJECT_BUDGET = 1024 * 1024 };

void theme_preview_clear(theme_preview_t *preview)
{
    if (!preview->pixels) return;
    lv_image_cache_drop(&preview->bitmap);
    disktheme_budget_free(preview->pixels);
    *preview = (theme_preview_t){0};
}

bool theme_preview_render(theme_preview_t *preview, const theme_engine_t *candidate, unsigned page)
{
    static void (*const sample[THEME_PREVIEW_PAGES])(lv_obj_t *) = {
        home_theme_sample, ui_theme_np_sample, library_theme_sample
    };
    if (!candidate || page >= THEME_PREVIEW_PAGES) return false;
    disktheme_budget_t *budget = theme_engine_budget();
    /* The catalogue fixes the maximum object expansion. Reserve the preview's
     * object pool before creating any widgets. */
    if (!disktheme_budget_charge(budget, PAGE_OBJECT_BUDGET)) return false;
    if (!preview->pixels) {
        preview->pixels = disktheme_budget_alloc(budget, PAGE_BYTES);
        if (preview->pixels)
            lv_draw_buf_init(&preview->bitmap, PAGE_SIDE, PAGE_SIDE, LV_COLOR_FORMAT_XRGB8888,
                             PAGE_SIDE * 4, preview->pixels, PAGE_BYTES);
    }
    bool ok = false;
    lv_obj_t *root = preview->pixels ? lv_obj_create(NULL) : NULL;
    if (root) {
        theme_engine_render_with(candidate);
        lv_obj_remove_style_all(root);
        lv_obj_set_size(root, PAGE_SIDE, PAGE_SIDE);
        lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
        theme_screen_bg(root);
        sample[page](root);
        ok = theme_preview_texture_ok() &&
             lv_snapshot_take_to_draw_buf(root, LV_COLOR_FORMAT_XRGB8888,
                                          &preview->bitmap) == LV_RESULT_OK;
        lv_obj_delete(root);
        theme_preview_texture_release();
        theme_preview_fonts_release();
        theme_engine_render_with(NULL);
    }
    disktheme_budget_uncharge(budget, PAGE_OBJECT_BUDGET);
    if (!ok) theme_preview_clear(preview);
    return ok;
}
