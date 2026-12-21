/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* theme_kit.c - the action registry and the active kit (see theme_kit.h). */
#include "indic.h"
#include "disc_touch.h"
#include "rowpool.h"
#include "theme_kit.h"
#include "theme_engine.h"
#include "theme.h"
#include "screens.h"
#include "ui_dialog.h"
#include "i18n.h"
#include "lvgl/src/misc/lv_text_private.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

#pragma weak row_pool_phase

#ifdef DISKOS_HOST
/* host tests only: remember which object carries which action. Entries are dropped when the object is deleted, so a
 * reused address never inherits a stale name. */
typedef struct act { const lv_obj_t *obj; char name[96]; int tier; struct act *next; } act_t;
static act_t *g_acts;
static void act_deleted(lv_event_t *e){
    const lv_obj_t *o = lv_event_get_target(e);
    for(act_t **p = &g_acts; *p; ){ if((*p)->obj == o){ act_t *d = *p; *p = d->next; free(d); } else p = &(*p)->next; }
}
static void act_add(lv_obj_t *o, const char *name, int tier){
    for(act_t *a = g_acts; a; a = a->next) if(a->obj == o){
        size_t n = strlen(a->name);
        if(!strstr(a->name, name) && n + strlen(name) + 2 < sizeof a->name){ a->name[n] = '|'; strcpy(a->name + n + 1, name); }
        if(tier < a->tier) a->tier = tier;
        return;
    }
    act_t *a = calloc(1, sizeof *a); if(!a) return;
    a->obj = o; a->tier = tier; strncpy(a->name, name, sizeof a->name - 1);
    a->next = g_acts; g_acts = a;
    lv_obj_add_event_cb(o, act_deleted, LV_EVENT_DELETE, NULL);
}
const char *ui_action_of(const lv_obj_t *o){ for(act_t *a = g_acts; a; a = a->next) if(a->obj == o) return a->name; return NULL; }
lv_obj_t *ui_action_find(const char *name){   /* "name#K" = the K-th newest (0 = newest) */
    const char *h = strchr(name, '#'); size_t n = h ? (size_t)(h - name) : strlen(name); int k = h ? atoi(h + 1) : 0;
    for(act_t *a = g_acts; a; a = a->next){
        for(const char *p = a->name; ; ){   /* each '|'-separated action of this object */
            const char *q = strchr(p, '|'); size_t len = q ? (size_t)(q - p) : strlen(p);
            if(len == n && !strncmp(p, name, n) && k-- == 0) return (lv_obj_t *)a->obj;
            if(!q) break;
            p = q + 1;
        }
    }
    return NULL;
}
int ui_action_tier(const lv_obj_t *o){ for(act_t *a = g_acts; a; a = a->next) if(a->obj == o) return a->tier; return -1; }
#endif

#ifdef DISKOS_HOST
/* host tests: the role the styling pass gave each object (newest entry wins, so a reused address reads its latest
 * classification; -1 = never classified) and how many times a styler ran. No handler is added to the objects. */
typedef struct role_rec { const lv_obj_t *obj; int role; struct role_rec *next; } role_rec_t;
static role_rec_t *g_roles;
static uint32_t g_style_calls;
static void role_note(lv_obj_t *o, kit_role_t r){
    role_rec_t *a = calloc(1, sizeof *a);
    if(a){ a->obj = o; a->role = (int)r; a->next = g_roles; g_roles = a; }
    g_style_calls++;
}
int kit_host_role(const lv_obj_t *o){ for(role_rec_t *a = g_roles; a; a = a->next) if(a->obj == o) return a->role; return -1; }
uint32_t kit_host_style_calls(void){ return g_style_calls; }
#endif

/* A touch that moved like a swipe is not a tap. LVGL keeps a button pressed when the finger slides off it (press
 * lock), so a swipe that STARTS on a control would CLICK it on release as well as doing the swipe: the left-edge
 * back swipe went back twice from an edge back arrow, or opened/changed a left-edge row and then went back (a slow,
 * held swipe could also fire a row's long-press action). For every ui_on() CLICKED / SHORT_CLICKED / LONG_PRESSED
 * handler the guard runs first (registration order) and stops the event - and its bubbling - when the active pointer moved more than UI_CLICK_SLOP from where THIS press began at any time during the press. The origin is taken
 * on the object's own PRESSED event (not the main loop's gesture state, which the keyboard bypasses); key/encoder
 * clicks have no pointer travel and are never stopped. */
#define UI_CLICK_SLOP 16        /* below the swipe threshold's 20 px floor, so every recognised swipe is covered */
static lv_point_t g_click_origin;
static int g_click_dragged;

static void click_origin_cb(lv_event_t *e){
    (void)e;
    lv_indev_t *in = lv_indev_active();
    if(!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_indev_get_point(in, &g_click_origin);
    g_click_dragged = 0;
}

/* the travel is latched for the whole press: a finger that slides away and back to where it began is still a drag */
static void click_motion_cb(lv_event_t *e){
    (void)e;
    lv_indev_t *in = lv_indev_active();
    if(!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    if(abs(p.x - g_click_origin.x) > UI_CLICK_SLOP ||
       abs(p.y - g_click_origin.y) > UI_CLICK_SLOP)
        g_click_dragged = 1;
}

static void click_swipe_guard(lv_event_t *e){
    lv_indev_t *in = lv_indev_active();
    if(!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
    click_motion_cb(e);
#if LV_USE_EVDEV
    if(disc_touch_press_travel(in) > UI_CLICK_SLOP) g_click_dragged = 1;
#endif
    if(g_click_dragged) lv_event_stop_processing(e);
}

void ui_on(lv_obj_t *obj, lv_event_cb_t cb, lv_event_code_t code, void *user_data, const char *action, ui_tier_t tier){
    if(!obj || theme_engine_previewing() || !cb) return;
    if(code == LV_EVENT_CLICKED || code == LV_EVENT_SHORT_CLICKED || code == LV_EVENT_LONG_PRESSED){
        lv_obj_add_event_cb(obj, click_origin_cb, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(obj, click_motion_cb, LV_EVENT_PRESSING, NULL);
        lv_obj_add_event_cb(obj, click_swipe_guard, code, NULL);       /* before the handler: see above */
    }
    lv_obj_add_event_cb(obj, cb, code, user_data);
#ifdef DISKOS_HOST
    if(action) act_add(obj, action, (int)tier);
#else
    (void)action; (void)tier;
#endif
}

const char *ui_transport_action(const char *cmd, const char *prefix, char *buf, int cap){
    const char *what = !cmd ? "cmd" : !strcmp(cmd, "0201000C0002") ? "prev" : !strcmp(cmd, "0201000C0000") ? "pp"
                     : !strcmp(cmd, "0201000C0001") ? "next" : "cmd";
    lv_snprintf(buf, cap, "%s.%s", prefix, what);
    return buf;
}

/* ---- the styling pass ---- */
#define KIT_DONE LV_OBJ_FLAG_USER_4     /* already styled */
static char g_kit_isolated_tag;
static char g_kit_section_tag;
static char g_kit_button_tag;
static char g_parts[KIT_OTHER + 1][KIT_FILL_OTHER + 1];

static void owned_tag(lv_event_t *e){ (void)e; }

static kit_role_t part_tag(lv_obj_t *o, kit_fill_t *fill){
    const void *tag = lv_obj_get_user_data(o);
    uintptr_t n = (uintptr_t)tag - (uintptr_t)g_parts;
    *fill = KIT_FILL_UNKNOWN;
    if(tag && n >= sizeof g_parts){
        for(uint32_t i = 0; i < lv_obj_get_event_count(o); i++){
            lv_event_dsc_t *d = lv_obj_get_event_dsc(o, i);
            if(lv_event_dsc_get_cb(d) != owned_tag) continue;
            n = (uintptr_t)lv_event_dsc_get_user_data(d) - (uintptr_t)g_parts;
            break;
        }
    }
    if(n < sizeof g_parts){
        *fill = (kit_fill_t)(n % sizeof g_parts[0]);
        return (kit_role_t)(n / sizeof g_parts[0]);
    }
    if(tag == &g_kit_button_tag){ *fill = KIT_FILL_NEUTRAL; return KIT_BUTTON; }
    if(tag == &g_kit_section_tag) return KIT_SECTION;
    if(tag == (const void *)&theme_title_tag) return KIT_TITLE;
    lv_obj_t *parent = lv_obj_get_parent(o);
    if(parent && lv_obj_get_class(o) == &lv_button_class &&
       ui_dialog_part_of(parent) == UI_DLG_ACTIONS){
        *fill = KIT_FILL_NEUTRAL;
        return KIT_BUTTON;
    }
    return KIT_OTHER;
}

bool kit_is_list_row(lv_obj_t *obj){
    kit_fill_t fill;
    kit_role_t part = part_tag(obj, &fill);
    return (part == KIT_ROW || part == KIT_CHOICE_ROW) &&
           lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE);
}

kit_role_t kit_widget_role(lv_obj_t *obj)
{
    kit_fill_t fill;
    return part_tag(obj, &fill);
}

bool kit_choice_unselected(lv_obj_t *obj){
    kit_fill_t fill;
    return part_tag(obj, &fill) == KIT_CHOICE_ROW && fill != KIT_FILL_PRIMARY;
}

void kit_tag_fill(lv_obj_t *o, kit_role_t part, kit_fill_t fill){
    const theme_engine_t *engine = theme_engine_active();
    if(!o || !engine) return;
    if(part == KIT_CHOICE_ROW){
        if(!engine->choice_selected_only) return;
        lv_obj_remove_flag(o, KIT_DONE);
    }
    if(part == KIT_CATEGORY_TEXT && !engine->category_face) part = KIT_ROW_TEXT;
    void *data = lv_obj_get_user_data(o);
    void *tag = &g_parts[part][fill];
    if(!data || data == &g_kit_button_tag || (uintptr_t)data - (uintptr_t)g_parts < sizeof g_parts){
        lv_obj_set_user_data(o, tag);
    } else {
        /* The builder owns user_data. The event list owns the tag for the same lifetime. */
        if(lv_obj_remove_event_cb(o, owned_tag) && part == KIT_ROW)
            lv_obj_remove_flag(o, KIT_DONE);   /* the builder has rebound this owned row */
        lv_obj_add_event_cb(o, owned_tag, LV_EVENT_DELETE, tag);
    }
}
void kit_tag(lv_obj_t *o, kit_role_t part){ kit_tag_fill(o, part, KIT_FILL_NONE); }
static void shape_row_refit(lv_obj_t *row);
void kit_tag_list_row(lv_obj_t *o){
    if(!o) return;
    void *data = lv_obj_get_user_data(o);
    if(!data) kit_tag(o, KIT_ROW);
    const theme_engine_t *engine = theme_engine_active();
    if(engine && engine->shape_rows && data == &g_kit_isolated_tag &&
       lv_obj_has_flag(o, LV_OBJ_FLAG_USER_1))
        shape_row_refit(o);
}

int screen_figure_number(int which);

void kit_outline(lv_obj_t *o, lv_color_t c){
    kit_keep(o);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, c, 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
}
lv_obj_t *kit_rule(lv_obj_t *parent, int x, int y, int w, int h, lv_color_t c){
    lv_obj_t *l = lv_obj_create(parent);
    lv_obj_remove_style_all(l);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(l, x, y); lv_obj_set_size(l, w, h);
    lv_obj_set_style_bg_color(l, c, 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
    return l;
}
void kit_draw_rule(lv_layer_t *layer, int x1, int y1, int x2, int y2, int dashed, lv_color_t ink){
    lv_draw_line_dsc_t d; lv_draw_line_dsc_init(&d);
    d.p1 = (lv_point_precise_t){x1, y1}; d.p2 = (lv_point_precise_t){x2, y2};
    d.color = ink; d.width = 1; d.opa = LV_OPA_COVER;
    if(dashed){ d.dash_width = 5; d.dash_gap = 4; }
    lv_draw_line(layer, &d);
}
/* A top-layer title inherits the current screen's permanent figure number. */
static int figure_number(lv_obj_t *o){
    for(lv_obj_t *p = o; p; p = lv_obj_get_parent(p))
        for(int id = SCR_HOME; id < SCR_COUNT; id++) if(p == screen_get_root(id)) return screen_figure_number(id);
    return screen_figure_number(screen_current());
}
void kit_framed_clock_update(lv_obj_t *clock, lv_obj_t *meridiem, const char *t){
    char hm[16], mer[8]; clock_parts(t, hm, sizeof hm, mer, sizeof mer);
    lv_label_set_text(clock, hm);
    lv_label_set_text(meridiem, mer);
    /* AM/PM just past the time's text (the block around it is wider) */
    lv_point_t tw; lv_text_get_size(&tw, hm, lv_obj_get_style_text_font(clock, 0), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_align_to(meridiem, clock, LV_ALIGN_OUT_RIGHT_BOTTOM, 2 - (192 - tw.x) / 2, -11);
}
void kit_figure_title(lv_obj_t *o, const char *text, char *out, size_t cap){
    lv_snprintf(out, cap, "fig.%d  %s", figure_number(o), text ? text : "");
}

void kit_draw_blob(lv_layer_t *layer, const lv_area_t *box, lv_color_t color, lv_opa_t opa){
    /* Three fills give the ends different shoulders. */
    lv_draw_rect_dsc_t d; lv_draw_rect_dsc_init(&d);
    d.bg_color = color; d.bg_opa = opa; d.radius = LV_RADIUS_CIRCLE;
    lv_area_t a = *box;
    a.x1 += 5; a.x2 -= 5;
    lv_draw_rect(layer, &d, &a);
    a = *box; a.x2 -= 11; a.y1 += 3; a.y2 -= 8;
    lv_draw_rect(layer, &d, &a);
    a = *box; a.x1 += 11; a.y1 += 8; a.y2 -= 2;
    lv_draw_rect(layer, &d, &a);
}

static int is_glyph(const char *t){    /* one symbol / icon glyph (private use area or LVGL symbol), no words */
    if(!t || !*t) return 0;
    if(!theme_engine_active()) return (unsigned char)t[0] == 0xEF && strlen(t) == 3;
    for(uint32_t i = 0; t[i]; ){
        uint32_t cp = lv_text_encoded_next(t, &i);
        if(cp < 0xE000 || cp > 0xF8FF) return 0;
    }
    return 1;
}
static lv_obj_t *first_label(lv_obj_t *o){
    uint32_t n = lv_obj_get_child_count(o);
    for(uint32_t i = 0; i < n; i++){ lv_obj_t *c = lv_obj_get_child(o, (int32_t)i); if(lv_obj_check_type(c, &lv_label_class)) return c; }
    return NULL;
}
#ifdef DISKOS_HOST
static kit_role_t classify(lv_obj_t *o, kit_role_t parent_role, int is_root, int on_top){
    const lv_obj_class_t *c = lv_obj_get_class(o);
    /* a shared dialog's parts are known by identity (ui_dialog.h), whatever their size or ancestry: the panel is a
     * popup, the wrappers are plain containers (never a card or a row) */
    switch(ui_dialog_part_of(o)){
    case UI_DLG_SCRIM:  return KIT_SCRIM;
    case UI_DLG_PANEL:  return KIT_POPUP;
    case UI_DLG_VIEWPORT: case UI_DLG_CONTENT: case UI_DLG_ACTIONS: return KIT_OTHER;
    default: break;
    }
    if(lv_obj_get_user_data(o) == &g_kit_button_tag) return KIT_BUTTON;
    if(is_root && !on_top) return KIT_SCREEN;
    if(c == &lv_switch_class)   return KIT_TOGGLE;
    if(c == &lv_slider_class)   return KIT_SLIDER;
    if(c == &lv_roller_class)   return KIT_ROLLER;
    if(c == &lv_arc_class)      return KIT_ARC;
    if(c == &lv_bar_class)      return KIT_BAR;
    if(c == &lv_textarea_class) return KIT_TEXTAREA;
    if(c == &lv_keyboard_class) return KIT_KEYBOARD;
    if(c == &lv_image_class)    return KIT_IMAGE;
    if(c == &lv_label_class){
        const char *t = lv_label_get_text(o);
        if(lv_obj_get_user_data(o) == &g_kit_section_tag) return KIT_SECTION;
        if(parent_role == KIT_ROW){
            if(is_glyph(t) && !strcmp(t, LV_SYMBOL_RIGHT)) return KIT_ROW_CHEVRON;
            return lv_obj_get_index(o) == lv_obj_get_index(first_label(lv_obj_get_parent(o))) ? KIT_ROW_TEXT : KIT_ROW_SUB;
        }
        if(lv_obj_get_style_text_font(o, 0) == theme_font(THEME_FONT_HEADER) || lv_obj_has_flag(o, THEME_TITLE_STEPPED)
           || lv_obj_get_user_data(o) == (void *)&theme_title_tag)
            return KIT_TITLE;
        return KIT_TEXT;
    }
    if(lv_obj_get_parent(o) && ui_dialog_part_of(lv_obj_get_parent(o)) == UI_DLG_ACTIONS && first_label(o))
        return is_glyph(lv_label_get_text(first_label(o))) ? KIT_ICON_BUTTON : KIT_BUTTON;   /* a dialog's button, any width */
    int32_t w = lv_obj_get_width(o), h = lv_obj_get_height(o);
    if(is_root && on_top) return (w >= 340 && h >= 340) ? KIT_SCRIM : KIT_POPUP;
    if(lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) && lv_obj_get_event_count(o) > 0){
        lv_obj_t *l = first_label(o);
        if(w >= 200 && h >= 34 && h <= 90 && l) return KIT_ROW;
        if(l && is_glyph(lv_label_get_text(l))) return KIT_ICON_BUTTON;
        if(l) return KIT_BUTTON;
    }
    /* a filled container on the top layer (a dialog's panel inside its dimmer) is part of a popup: it stays a solid
     * window in every theme, where a flat-list theme draws the cards of a screen as bare text */
    if(lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10 && lv_obj_get_child_count(o) > 0) return on_top ? KIT_POPUP : KIT_CARD;
    return KIT_OTHER;
}
#endif
static kit_role_t intrinsic_part(lv_obj_t *o){
    switch(ui_dialog_part_of(o)){
    case UI_DLG_PANEL: return KIT_POPUP;
    case UI_DLG_SCRIM: return KIT_SCRIM;
    }
    const lv_obj_class_t *c = lv_obj_get_class(o);
    if(c == &lv_switch_class) return KIT_TOGGLE;
    if(c == &lv_slider_class) return KIT_SLIDER;
    if(c == &lv_bar_class) return KIT_BAR;
    if(c == &lv_roller_class) return KIT_ROLLER;
    if(c == &lv_textarea_class) return KIT_TEXTAREA;
    if(c == &lv_keyboard_class) return KIT_KEYBOARD;
    if(c == &lv_button_class) return KIT_BUTTON;
    if(c == &lv_label_class) return KIT_TEXT;
    return KIT_OTHER;
}

static void refresh_accent(lv_obj_t *o){
    if(!o || lv_obj_get_user_data(o) == &g_kit_isolated_tag) return;
    kit_fill_t fill;
    kit_role_t part = part_tag(o, &fill);
    if(ui_dialog_part_of(o) == UI_DLG_PANEL) part = KIT_POPUP;
    if(lv_obj_has_flag(o, KIT_DONE)) theme_engine_widget_accent(o, part, fill);
    for(uint32_t i = 0; i < lv_obj_get_child_count(o); i++) refresh_accent(lv_obj_get_child(o, (int32_t)i));
}

void kit_accent_changed(void){
    const theme_engine_t *e = theme_engine_active();
    if(!e || !lv_display_get_default()) return;
    const theme_controls_t *c = &e->controls;
    if(c->drill_role != THEME_ENGINE_ACCENT &&
       !(c->blob_row && (c->row_fill == THEME_ENGINE_ACCENT || c->row_pressed_fill == THEME_ENGINE_ACCENT ||
                        c->row_edge.role == THEME_ENGINE_ACCENT)) &&
       !(c->pill_button && c->button_edge.role == THEME_ENGINE_ACCENT) &&
       !(c->pebble_popup && c->popup_edge.role == THEME_ENGINE_ACCENT)) return;
    for(int i = 0; i < SCR_COUNT; i++) refresh_accent(screen_get_root(i));
    refresh_accent(lv_layer_top());
    refresh_accent(lv_layer_sys());
}

static void pass(lv_obj_t *o, kit_role_t parent_role, int is_root, int on_top, int force){
    if(lv_obj_get_user_data(o) == &g_kit_isolated_tag) return;
    const theme_engine_t *engine = theme_engine_active();
    void (*style)(lv_obj_t *, kit_role_t) = theme_kit()->style;
    kit_fill_t fill = KIT_FILL_UNKNOWN;
    kit_role_t tag = engine ? part_tag(o, &fill) : KIT_OTHER;
    kit_role_t r = tag == KIT_OTHER ? intrinsic_part(o) : tag;
#ifdef DISKOS_HOST
    if(!engine) r = classify(o, parent_role, is_root, on_top);
#endif
    if(force || !lv_obj_has_flag(o, KIT_DONE)){
        lv_obj_add_flag(o, KIT_DONE);
#ifdef DISKOS_HOST
        role_note(o, r);
#endif
        bool label = lv_obj_check_type(o, &lv_label_class);
        bool glyph = label && (tag == KIT_ICON || tag == KIT_ROW_CHEVRON ||
                               is_glyph(lv_label_get_text(o)));
        if(label && !glyph){
            const lv_font_t *replacement = theme_font_substitute(lv_obj_get_style_text_font(o, 0));
            if(replacement) lv_obj_set_style_text_font(o, replacement, 0);
        }
        if(ui_dialog_part_of(o) == UI_DLG_VIEWPORT)
            lv_obj_set_style_bg_color(o, TC(TEXT_SECONDARY), LV_PART_SCROLLBAR);
        if(engine) theme_engine_style_widget(o, r, fill);
        else if(style) style(o, r);
        if((r == KIT_ROW || r == KIT_CHOICE_ROW) && theme_kit()->row_decor) theme_kit()->row_decor(o, first_label(o));
        /* a one-line label with a fixed height shorter than the theme's face: grow it to the face (accents and
         * descenders are not cut off) */
        if(label && lv_label_get_long_mode(o) != LV_LABEL_LONG_WRAP){
            int32_t sh = lv_obj_get_style_height(o, 0);
            int lh = indic_line_height(lv_label_get_text(o), lv_obj_get_style_text_font(o, 0));
            if(sh != LV_SIZE_CONTENT && !LV_COORD_IS_PCT(sh) && sh > 0 && sh < lh) {
                if(indic_text(lv_label_get_text(o))) {
                    lv_obj_set_style_min_height(o, lh, LV_STATE_USER_4);
                    lv_obj_add_state(o, LV_STATE_USER_4);
                } else lv_obj_set_height(o, lh);
            }
        }
        /* a label in a button that no longer fits (a wider theme face): step down to the theme's smaller sizes
         * (one line: content-sized, or clipped rather than wrapped) */
        if(r == KIT_TEXT && (style || !glyph) && (parent_role == KIT_BUTTON || parent_role == KIT_ICON_BUTTON) &&
           (lv_obj_get_style_width(o, 0) == LV_SIZE_CONTENT || lv_label_get_long_mode(o) != LV_LABEL_LONG_WRAP)){
            lv_obj_t *b = lv_obj_get_parent(o);
            int room = lv_obj_get_content_width(b);
            for(int k = 0; k < 3 && room > 0; k++){
                const lv_font_t *f = lv_obj_get_style_text_font(o, 0);
                lv_point_t sz; indic_text_get_size(&sz, lv_label_get_text(o), f, lv_obj_get_style_text_letter_space(o, 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
                if(sz.x <= room) break;
                const lv_font_t *sm = theme_font_smaller(f);
                if(!sm) break;
                lv_obj_set_style_text_font(o, sm, 0);
            }
        }
    }
    if(ui_dialog_part_of(o)) on_top = 1;      /* a filled container inside a dialog is part of that popup */
    uint32_t n = lv_obj_get_child_count(o);
    for(uint32_t i = 0; i < n; i++) pass(lv_obj_get_child(o, (int32_t)i), r, 0, on_top, force);
}
static int on_top_layer(lv_obj_t *o){ return lv_obj_get_parent(o) == lv_layer_top() || lv_obj_get_parent(o) == lv_layer_sys(); }
static bool has_style_pass(void){
    const theme_engine_t *engine = theme_engine_active();
    if(engine) return theme_engine_widget_pass(engine);
#ifdef DISKOS_HOST
    return theme_kit()->style != NULL;
#else
    return false;
#endif
}
/* sizes decide roles (a row is wide): lay out first, or content built this frame still measures 0 */
void kit_pass(lv_obj_t *root){
    if(!root) return;
    if(has_style_pass()){ lv_obj_update_layout(root); pass(root, KIT_OTHER, 1, on_top_layer(root), 0); }
    if(theme_kit()->pass_end) theme_kit()->pass_end();
    ui_headers_fit(root);
}
void kit_restyle(lv_obj_t *root){
    if(!root || !has_style_pass()) return;
    lv_obj_update_layout(root); pass(root, KIT_OTHER, 1, on_top_layer(root), 1);
    if(theme_kit()->pass_end) theme_kit()->pass_end();
    ui_headers_fit(root);
    ui_dialog_restyled(root);     /* fonts and borders may have changed: its dialogs are measured again */
}

/* A recycled row is restyled in isolation. Its labels survive; decorations can
 * change shape with the logical row and are rebuilt without action handlers. */
void kit_row_recycle(lv_obj_t *row, lv_obj_t **labels, int count){
    kit_row_decor_reset(row);
    for(int i = (int)lv_obj_get_child_count(row) - 1; i >= 0; i--){
        lv_obj_t *child = lv_obj_get_child(row, i);
        int keep = 0;
        for(int j = 0; j < count; j++) if(child == labels[j]) keep = 1;
        if(!keep) lv_obj_delete(child);
    }
    lv_obj_remove_state(row, LV_STATE_USER_4);
    lv_obj_remove_style_all(row);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_USER_1 | LV_OBJ_FLAG_USER_2 | LV_OBJ_FLAG_USER_3 | KIT_DONE);
    for(int j = 0; j < count; j++) if(labels[j]){
        lv_obj_clean(labels[j]);
        lv_obj_remove_style_all(labels[j]);
        lv_obj_remove_state(labels[j], LV_STATE_USER_3 | LV_STATE_USER_4);
        lv_obj_remove_flag(labels[j], LV_OBJ_FLAG_USER_1 | LV_OBJ_FLAG_USER_2 | KIT_DONE | LV_OBJ_FLAG_HIDDEN);
    }
}
void kit_row_rebind(lv_obj_t *row){
    if(!has_style_pass()) return;
    lv_obj_update_layout(row);
    pass(row, KIT_OTHER, 0, 0, 0);
    if(theme_kit()->pass_end) theme_kit()->pass_end();
}
void kit_keep(lv_obj_t *obj){ if(obj) lv_obj_add_flag(obj, KIT_DONE); }
void kit_button(lv_obj_t *obj){ if(obj) lv_obj_set_user_data(obj, &g_kit_button_tag); }
void kit_isolate(lv_obj_t *obj){ if(obj) lv_obj_set_user_data(obj, &g_kit_isolated_tag); }
void kit_section(lv_obj_t *label){ if(label) lv_obj_set_user_data(label, &g_kit_section_tag); }
void kit_row_layout(lv_obj_t *row, kit_row_layout_t layout){
    if(!row) return;
    if(layout & 1) lv_obj_add_flag(row, LV_OBJ_FLAG_USER_2);
    if(layout & 2) lv_obj_add_flag(row, LV_OBJ_FLAG_USER_3);
}
kit_row_layout_t kit_row_layout_get(const lv_obj_t *row){
    return (kit_row_layout_t)((lv_obj_has_flag(row, LV_OBJ_FLAG_USER_2) ? 1 : 0) |
                              (lv_obj_has_flag(row, LV_OBJ_FLAG_USER_3) ? 2 : 0));
}

/* content can be built after a screen is shown (lists fill asynchronously, popups open on the top layer): before
 * each redraw, style whatever is new on the visible screen and the top layer. Styled widgets are skipped, and nothing
 * runs while the screen is idle. */
static void before_redraw(lv_event_t *e){
    (void)e;
    {
        lv_obj_t *cur = screen_get_root(screen_current());
        if(cur) kit_pass(cur);
        lv_obj_t *top = lv_layer_top();
        uint32_t n = lv_obj_get_child_count(top);
        for(uint32_t i = 0; i < n; i++) kit_pass(lv_obj_get_child(top, (int32_t)i));
    }
    ui_dialog_pass();     /* after styling: shared dialogs measure with their final theme (every theme, Default too) */
}

/* the styling pass watches redraws (Default has no styler, but shared dialogs still reflow); screens_init calls this
 * once the display exists */
void kit_install(void){
    static int done;
    if(done || !lv_display_get_default()) return;
    done = 1;
    lv_display_add_event_cb(lv_display_get_default(), before_redraw, LV_EVENT_REFR_START, NULL);
}

/* ---- the active kit ---- */
lv_obj_t *kit_default_header(lv_obj_t *root, const char *title, lv_event_cb_t back_cb);   /* ui.c */
void kit_default_empty_state(kit_empty_kind_t kind, lv_obj_t *message);
void kit_default_np_cover_state(lv_obj_t *cover, lv_obj_t *note, int show, int loading);
void kit_default_home_progress(lv_obj_t *pill, int progress, int have_track, lv_color_t accent);
const theme_kit_t theme_kit_default = {
    .id = "default",
    .header = kit_default_header,
    .empty_state = kit_default_empty_state,
    .np_cover_state = kit_default_np_cover_state,
    .home_progress = kit_default_home_progress,
};

static theme_kit_t g_kit;
static int g_kit_ready;
const theme_kit_t *theme_kit(void){
    if(theme_engine_previewing()) return theme_engine_kit();
    if(!g_kit_ready){
        const theme_kit_t *k = theme_kit_for_active();
        g_kit = *k;
        if(!g_kit.header) g_kit.header = theme_kit_default.header;
        if(!g_kit.empty_state) g_kit.empty_state = theme_kit_default.empty_state;
        if(!g_kit.np_cover_state) g_kit.np_cover_state = theme_kit_default.np_cover_state;
        if(!g_kit.home_progress) g_kit.home_progress = theme_kit_default.home_progress;
        g_kit_ready = 1;
    }
    return &g_kit;
}
void kit_row_value(lv_obj_t *row, lv_obj_t *title, lv_obj_t *sub, lv_obj_t *value, kit_value_kind_t kind){
    if(value && theme_kit()->row_value) theme_kit()->row_value(row, title, sub, value, kind);
}

#define MC_CELL 9      /* 7 px block + 2 px gap */
#define MC_W   360     /* the full screen width, so the time is centred on the screen itself */
#define MC_H   63      /* 7 rows */
static const uint8_t MC_DIGIT[10][7] = {   /* 5x7, bit 4 = leftmost column */
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}, {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C} };
static void mc_block(uint8_t *buf, int px, int cy, uint32_t rgb){   /* a block at pixel column px, cell row cy */
    for(int y = 0; y < MC_CELL - 2; y++) for(int x = 0; x < MC_CELL - 2; x++){
        uint8_t *p = buf + ((cy * MC_CELL + y) * MC_W + px + x) * 4;
        p[0] = rgb & 255; p[1] = rgb >> 8 & 255; p[2] = rgb >> 16 & 255; p[3] = 255;
    }
}
/* draw "H:MM" / "HH:MM" centred on the screen. With AM/PM (ampm_w > 0: the label's width) the digits and the label
 * are centred together, and the label's x is returned through *ampm_x. */
static void mc_draw(kit_matrix_clock_t *m, const char *t, int ampm_w, int *ampm_x){
    if(!m->canvas || !m->buf) return;
    uint8_t *buf = m->buf;
    int d[4], n = 0;
    for(const char *c = t; *c && n < 4; c++) if(*c >= '0' && *c <= '9') d[n++] = *c - '0';
    memset(buf, 0, MC_W * MC_H * 4);
    if(n >= 3){
        int hd = n - 2;
        /* each digit is 5 blocks + 1 gap, the colon 3 blocks + 1 gap; the last digit has no trailing gap */
        int width = (hd * 6 + 4 + 2 * 6 - 1) * MC_CELL - 2;
        /* centre what is LIT, not the cell box: a "1" leaves its outer columns empty, which would push the time
         * off centre. lead/trail = empty columns at the far left of the first digit / far right of the last. */
        int lead = 5, trail = 5;
        for(int r = 0; r < 7; r++) for(int col = 0; col < 5; col++){
            if(MC_DIGIT[d[0]][r] >> (4 - col) & 1){ if(col < lead) lead = col; }
            if(MC_DIGIT[d[n - 1]][r] >> (4 - col) & 1){ if(4 - col < trail) trail = 4 - col; }
        }
        int ink = width - (lead + trail) * MC_CELL;
        int group = ink + (ampm_w > 0 ? 6 + ampm_w : 0);
        int x = (MC_W - group) / 2 - lead * MC_CELL;
        if(ampm_x) *ampm_x = x + width - trail * MC_CELL + 6;
        uint32_t fg = m->ink;
        for(int i = 0; i < n; i++){
            if(i == hd){                               /* the colon: two accent plus signs, one row apart */
                for(int k = 0; k < 2; k++) lv_obj_set_pos(m->colon[k], x, m->y + k * 4 * MC_CELL);
                x += 4 * MC_CELL;
            }
            for(int r = 0; r < 7; r++) for(int col = 0; col < 5; col++)
                if(MC_DIGIT[d[i]][r] >> (4 - col) & 1) mc_block(buf, x + col * MC_CELL, r, fg);
            x += 6 * MC_CELL;
        }
    }
    lv_obj_invalidate(m->canvas);
}
static void mc_colon_new(kit_matrix_clock_t *m, lv_obj_t *parent, lv_color_t color){
    static const uint8_t xy[5][2] = {{1,0},{0,1},{1,1},{2,1},{1,2}};
    for(int k = 0; k < 2; k++){
        lv_obj_t *group = lv_obj_create(parent);
        lv_obj_remove_style_all(group);
        lv_obj_set_size(group, 3 * MC_CELL, 3 * MC_CELL);
        lv_obj_clear_flag(group, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        m->colon[k] = group;
        for(int i = 0; i < 5; i++){
            lv_obj_t *dot = lv_obj_create(group);
            lv_obj_remove_style_all(dot);
            lv_obj_set_size(dot, MC_CELL - 2, MC_CELL - 2);
            lv_obj_set_pos(dot, xy[i][0] * MC_CELL, xy[i][1] * MC_CELL);
            lv_obj_set_style_bg_color(dot, color, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
            lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        }
    }
}
bool kit_matrix_clock_create(kit_matrix_clock_t *m, lv_obj_t *parent, int y, lv_color_t ink, lv_color_t colon){
    if(m->canvas) return true;
    m->ink = lv_color_to_u32(ink);
    m->buf = calloc(1, MC_W * MC_H * 4);
    if(!m->buf) return false;
    m->canvas = lv_canvas_create(parent);
    lv_canvas_set_buffer(m->canvas, m->buf, MC_W, MC_H, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_set_pos(m->canvas, 0, y);
    m->y = y;
    mc_colon_new(m, parent, colon);
    m->ampm = lv_label_create(parent);
    lv_label_set_text(m->ampm, "");
    lv_obj_set_style_text_font(m->ampm, TF(UI_12), 0);
    lv_obj_set_style_text_color(m->ampm, TC(TEXT_SECONDARY), 0);
    return true;
}
/* draw the time ("H:MM", "HH:MM", with " AM"/" PM" shown beside the digits) */
void kit_matrix_clock_set(kit_matrix_clock_t *m, const char *time_text){
    if(!m->canvas) return;
    const char *t = time_text ? time_text : "";
    if(m->drawn && !strcmp(m->time, t)) return;   /* the buffer, colon and AM/PM follow from the text alone */
    m->drawn = strlen(t) < sizeof m->time;
    if(m->drawn) strcpy(m->time, t);
    const char *a = time_text ? strpbrk(time_text, "AaPp") : NULL;
    const char *mer = (a && (a[1] == 'M' || a[1] == 'm')) ? (a[0] == 'A' || a[0] == 'a' ? "AM" : "PM") : "";
    int ax = 0;
    lv_label_set_text(m->ampm, mer);
    lv_obj_update_layout(m->ampm);
    mc_draw(m, time_text ? time_text : "", mer[0] ? lv_obj_get_width(m->ampm) : 0, &ax);
    lv_obj_set_pos(m->ampm, ax, m->y + MC_H - lv_obj_get_height(m->ampm) - 2);   /* on the clock's baseline */
}
void kit_matrix_clock_place(kit_matrix_clock_t *m, int y, int shown){
    if(!m->canvas) return;
    int old_y = m->y;
    m->y = y;
    lv_obj_set_y(m->canvas, y);
    lv_obj_set_y(m->ampm, y + MC_H - lv_obj_get_height(m->ampm) - 2);
    for(int k = 0; k < 2; k++){
        lv_obj_set_y(m->colon[k], lv_obj_get_style_y(m->colon[k], 0) + y - old_y);
        if(!shown) lv_obj_add_flag(m->colon[k], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(m->colon[k], LV_OBJ_FLAG_HIDDEN);
    }
    if(shown){ lv_obj_remove_flag(m->canvas, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(m->ampm, LV_OBJ_FLAG_HIDDEN); }
    else     { lv_obj_add_flag(m->canvas, LV_OBJ_FLAG_HIDDEN);    lv_obj_add_flag(m->ampm, LV_OBJ_FLAG_HIDDEN); }
}

void kit_matrix_arrow(lv_obj_t *glyph, int left, lv_color_t color){
    if(!glyph || lv_obj_get_child_count(glyph)) return;
    static const uint8_t x_right[5] = {0, 5, 10, 5, 0};
    lv_obj_set_style_text_opa(glyph, LV_OPA_TRANSP, 0);
    for(int i = 0; i < 5; i++){
        lv_obj_t *dot = lv_obj_create(glyph);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 4, 4);
        lv_obj_set_pos(dot, left ? 10 - x_right[i] : x_right[i], i * 5);
        lv_obj_set_style_bg_color(dot, color, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
}

void kit_waveform_thumb(const home_parts_t *p, lv_color_t ring, lv_color_t color){
    kit_tag(p->np_thumb, KIT_ICON);
    lv_obj_set_pos(p->np_thumb, 12, 10);
    lv_obj_set_size(p->np_thumb, 44, 44);
    lv_obj_set_style_bg_opa(p->np_thumb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p->np_thumb, 2, 0);
    lv_obj_set_style_border_color(p->np_thumb, ring, 0);
    lv_obj_add_flag(p->np_glyph, LV_OBJ_FLAG_HIDDEN);
    if(lv_obj_get_child_count(p->np_thumb) > 2) return;
    static const int bars[5] = { 8, 14, 20, 14, 8 };
    for(int i = 0; i < 5; i++){
        lv_obj_t *b = lv_obj_create(p->np_thumb);
        lv_obj_remove_style_all(b);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(b, 2, bars[i]);
        lv_obj_align(b, LV_ALIGN_CENTER, (i - 2) * 5, 0);
        lv_obj_set_style_bg_color(b, color, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    }
}
static void matrix_pixels_free(lv_event_t *e){ free(lv_event_get_user_data(e)); }
void kit_matrix_cover(lv_obj_t *cover, lv_obj_t *note, int show, int loading, lv_color_t dots, lv_color_t mark){
    if(!cover || !note) return;
    lv_obj_t *pattern = lv_obj_get_child_by_type(cover, 0, &lv_canvas_class);
    if(!pattern){
        uint8_t *pixels = calloc(140 * 140, 4);
        if(!pixels) return;
        pattern = lv_canvas_create(cover);
        if(!lv_obj_add_event_cb(pattern, matrix_pixels_free, LV_EVENT_DELETE, pixels)){
            lv_obj_delete(pattern);
            free(pixels);
            return;
        }
        lv_canvas_set_buffer(pattern, pixels, 140, 140, LV_COLOR_FORMAT_ARGB8888);
        lv_obj_center(pattern);
        lv_obj_clear_flag(pattern, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        uint32_t dim = lv_color_to_u32(dots), red = lv_color_to_u32(mark);
        for(int y = 0; y < 14; y++) for(int x = 0; x < 14; x++){
            for(int yy = 0; yy < 2; yy++) for(int xx = 0; xx < 2; xx++){
                uint8_t *p = pixels + ((y * 10 + yy + 4) * 140 + x * 10 + xx + 4) * 4;
                p[0] = dim & 255; p[1] = dim >> 8 & 255; p[2] = dim >> 16 & 255; p[3] = 100;
            }
        }
        static const uint8_t note_xy[][2] = {
            {7,3},{8,3},{9,3},{7,4},{9,4},{7,5},{9,5},{7,6},{9,6},{7,7},{9,7},
            {6,8},{7,8},{8,8},{9,8},{5,9},{6,9},{8,9},{9,9},{5,10},{6,10},{8,10},{9,10}
        };
        for(unsigned i = 0; i < sizeof note_xy / sizeof note_xy[0]; i++){
            for(int yy = 0; yy < 5; yy++) for(int xx = 0; xx < 5; xx++){
                uint8_t *p = pixels + ((note_xy[i][1] * 8 + 14 + yy) * 140 + note_xy[i][0] * 8 + 14 + xx) * 4;
                p[0] = red & 255; p[1] = red >> 8 & 255; p[2] = red >> 16 & 255; p[3] = 255;
            }
        }
        lv_obj_invalidate(pattern);
    }
    lv_obj_set_style_radius(cover, 0, 0);
    if(show && !loading){ lv_obj_remove_flag(pattern, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(note, LV_OBJ_FLAG_HIDDEN); }
    else { lv_obj_add_flag(pattern, LV_OBJ_FLAG_HIDDEN); if(show) lv_obj_remove_flag(note, LV_OBJ_FLAG_HIDDEN); }
}

lv_obj_t *kit_ring_dot(lv_obj_t *parent, int x, int y, lv_color_t color){
    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 4, 4);
    lv_obj_set_pos(dot, x, y);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, color, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return dot;
}

void kit_dotted_rim(lv_obj_t *arc, lv_color_t color){
    if(lv_obj_get_style_arc_opa(arc, LV_PART_MAIN) == LV_OPA_TRANSP) return;
    lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_t *root = lv_obj_get_parent(arc);
    for(int i = 0; i < 128; i++){
        double a = 6.283185307179586 * i / 128;
        kit_ring_dot(root, 178 + (int)lround(174 * cos(a)), 178 + (int)lround(174 * sin(a)), color);
    }
}

void kit_disc_face(lv_obj_t *key, lv_obj_t *glyph, lv_color_t fill, lv_color_t ink){
    lv_obj_set_style_radius(key, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(key, fill, 0);
    lv_obj_set_style_bg_opa(key, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(glyph, ink, 0);
}

void kit_ring_tile(lv_obj_t *c, lv_obj_t *g, lv_obj_t *caption, int on, lv_color_t color){
    /* lit = accent ring + a faint accent halo (a wide translucent outline: no blur, cheap on this CPU) with an
     * accent glyph and caption; off = a plain dark disc */
    lv_obj_set_style_bg_color(c, on ? TC(SURFACE) : TC(SURFACE_RAISED), 0);
    lv_obj_set_style_border_width(c, on ? 2 : 0, 0);
    lv_obj_set_style_border_color(c, color, 0);
    lv_obj_set_style_outline_width(c, on ? 5 : 0, 0);
    lv_obj_set_style_outline_color(c, color, 0);
    lv_obj_set_style_outline_opa(c, LV_OPA_20, 0);
    if(g) lv_obj_set_style_text_color(g, on ? color : TC(TEXT_PRIMARY), 0);
    if(caption) lv_obj_set_style_text_color(caption, on ? color : TC(TEXT_SECONDARY), 0);
}

void kit_cap_title(lv_obj_t *label, const char *text, const lv_color_t pairs[3][2]){
    unsigned hash = 0;
    for(const char *c = text; *c; c++) hash = hash * 31 + (unsigned char)*c;
    lv_label_set_text(label, text);
    lv_obj_set_style_bg_color(label, pairs[hash % 3][0], 0);
    lv_obj_set_style_text_color(label, pairs[hash % 3][1], 0);
}
void kit_block_face(lv_obj_t *o, lv_color_t bg){
    kit_keep(o);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_bg_color(o, bg, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
}
static void shape_triangle(lv_event_t *e){
    lv_obj_t *o = lv_event_get_target(e); lv_area_t a; lv_obj_get_coords(o, &a);
    lv_draw_triangle_dsc_t d; lv_draw_triangle_dsc_init(&d);
    d.bg_color = lv_obj_get_style_bg_color(o, 0); d.bg_opa = LV_OPA_COVER;
    d.p[0] = (lv_point_precise_t){a.x2, a.y2};
    d.p[1] = (lv_point_precise_t){a.x1, a.y2};
    d.p[2] = (lv_point_precise_t){(a.x1 + a.x2)/2, a.y1};
    lv_draw_triangle(lv_event_get_layer(e), &d);
}
static lv_obj_t *shape_create(lv_obj_t *parent, int x, int y, int w, int h, int kind, lv_color_t color){
    lv_obj_t *o = lv_obj_create(parent); lv_obj_remove_style_all(o); kit_keep(o);
    lv_obj_set_pos(o, x, y); lv_obj_set_size(o, w, h);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(o, color, 0);
    if(kind == 2) lv_obj_add_event_cb(o, shape_triangle, LV_EVENT_DRAW_MAIN_END, NULL);
    else { lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
           lv_obj_set_style_radius(o, kind == 0 ? LV_RADIUS_CIRCLE : 0, 0); }
    return o;
}
static void shape_row_press(lv_event_t *e){
    lv_obj_t *row = lv_event_get_target(e);
    lv_obj_t *mark = lv_event_get_user_data(e);   /* not the last child: a list picker moves its tick onto the row */
    if(!lv_obj_is_valid(mark) || lv_obj_get_parent(mark) != row) return;
    if(lv_event_get_code(e) == LV_EVENT_PRESSED) lv_obj_add_state(mark, LV_STATE_PRESSED);
    else lv_obj_remove_state(mark, LV_STATE_PRESSED);
    lv_obj_invalidate(mark);
}
static void shape_row_inset(lv_obj_t *row, kit_row_layout_t layout, const lv_area_t *bounds){
    uint32_t count = lv_obj_get_child_count(row);
    for(uint32_t i = 0; i < count; i++){
        lv_obj_t *child = lv_obj_get_child(row, (int32_t)i);
        lv_area_t a; lv_obj_get_coords(child, &a);
        int x = a.x1 - bounds->x1;
        if(layout == KIT_ROW_ICON){
            if(i == 0) lv_obj_set_x(child, 24);
            else if(i == 1){ lv_obj_set_x(child, 50); lv_obj_set_width(child, lv_obj_get_width(child) - 10); }
        } else if(layout == KIT_ROW_SWATCH){
            if(i < 3) lv_obj_set_x(child, x + 6);
            else if(i == 3){
                lv_obj_set_x(child, x + 6);
                lv_obj_set_width(child, 148);
                theme_label_one_line(child);
            }
        } else if(lv_obj_check_type(child, &lv_label_class) && x >= 11 && x <= 24){
            int shift = 24 - x;
            if(shift > 0){
                lv_obj_set_x(child, 24);
                if(lv_label_get_long_mode(child) != LV_LABEL_LONG_WRAP)
                    lv_obj_set_width(child, lv_obj_get_width(child) - shift);
            }
        }
    }
}

/* Some rows measure painted labels before sizing their wrapped content. */
static void shape_row_refit(lv_obj_t *row){
    lv_obj_t *title = first_label(row);
    if(!title || kit_row_layout_get(row) != KIT_ROW_PLAIN ||
       lv_obj_get_style_x(title, 0) >= 24) return;
    lv_obj_update_layout(row);
    lv_area_t bounds;
    lv_obj_get_coords(row, &bounds);
    shape_row_inset(row, KIT_ROW_PLAIN, &bounds);
}

void kit_shape_row(lv_obj_t *row, lv_obj_t *title, const lv_color_t sequence[3], lv_color_t pressed){
    if(!title || lv_obj_has_flag(row, LV_OBJ_FLAG_USER_1)) return;
    kit_row_layout_t layout = kit_row_layout_get(row);
    const char *s = lv_label_get_text(title);
    if(!s || !*s) return;
    /* kit_pass laid out the screen once before styling. Use those coordinates:
     * flushing here repeats the entire growing list's flex layout for each row. */
    lv_area_t r, t; lv_obj_get_coords(row, &r); lv_obj_get_coords(title, &t);
    int inset = t.x1 - r.x1;
    if(lv_obj_get_width(row) < 260) return;
    if(layout == KIT_ROW_PLAIN && (inset < 11 || inset > 24 || (unsigned char)s[0] == 0xEF)) return;
    shape_row_inset(row, layout, &r);
    int kind = (row_pool_phase ? row_pool_phase(row) : lv_obj_get_index(row)) % 3;
    lv_obj_t *mark = shape_create(row, 8, 0, 8, 8, kind, sequence[kind]);
    lv_obj_set_style_bg_color(mark, pressed, LV_STATE_PRESSED);
    lv_obj_align(mark, LV_ALIGN_LEFT_MID, 8, 0);
    lv_obj_add_event_cb(row, shape_row_press, LV_EVENT_PRESSED, mark);
    lv_obj_add_event_cb(row, shape_row_press, LV_EVENT_RELEASED, mark);
    lv_obj_add_event_cb(row, shape_row_press, LV_EVENT_PRESS_LOST, mark);
    lv_obj_add_event_cb(row, shape_row_press, LV_EVENT_INDEV_RESET, mark);
    lv_obj_add_flag(row, LV_OBJ_FLAG_USER_1);
}
void kit_shape_row_reset(lv_obj_t *row){
    while(lv_obj_remove_event_cb(row, shape_row_press)) {}
}

typedef struct {
    lv_obj_t *hours, *minutes, *meridiem, *date, *weather;
} poster_clock_t;

static void poster_clock_delete(lv_event_t *e){
    poster_clock_t *state = lv_event_get_user_data(e);
    if(lv_obj_is_valid(state->hours)) lv_obj_delete(state->hours);
    if(lv_obj_is_valid(state->minutes)) lv_obj_delete(state->minutes);
    if(lv_obj_is_valid(state->meridiem)) lv_obj_delete(state->meridiem);
    free(state);
}

void kit_poster_clock(lv_obj_t *clock, const char *t){
    poster_clock_t *parts = kit_component_state(clock, poster_clock_delete);
    if(!parts) return;
    lv_obj_t *hours = parts->hours, *minutes = parts->minutes, *meridiem = parts->meridiem;
    lv_obj_t *date = parts->date, *weather = parts->weather;
    split_clock(t, hours, minutes);
    char hm[16], mer[8]; clock_parts(t, hm, sizeof hm, mer, sizeof mer);
    if(meridiem) lv_label_set_text(meridiem, mer);
    /* 12-hour: PM takes the top of the column (right under the square, which ends at 195), and the date and weather step
     * down to clear it (they collided by 7 px); the weather line keeps its full 20 px (a 28 px tap target with its reach) */
    if(meridiem) lv_obj_set_y(meridiem, mer[0] ? 196 : 200);
    if(date) lv_obj_set_y(date, mer[0] ? 222 : 218);
    if(weather) lv_obj_set_y(weather, mer[0] ? 240 : 236);
}
static lv_obj_t *poster_numeral(lv_obj_t *root, lv_color_t c, int x, int y){
    lv_obj_t *l = lv_label_create(root);
    lv_obj_set_style_text_font(l, TF(CLOCK), 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_obj_set_style_text_letter_space(l, -6, 0);
    lv_obj_set_pos(l, x, y);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}
void kit_poster_home(const home_parts_t *p, lv_color_t hours, lv_color_t minutes,
                     lv_color_t meridiem, lv_color_t play_ink, bool hide_thumb){
    if(kit_component_state(p->clock, poster_clock_delete)) return;
    poster_clock_t *parts = calloc(1, sizeof *parts);
    if(!parts) return;
    if(!lv_obj_add_event_cb(p->clock, poster_clock_delete, LV_EVENT_DELETE, parts)){
        free(parts);
        return;
    }
    lv_obj_set_pos(p->status, 0, 14);
    lv_obj_add_flag(p->clock, LV_OBJ_FLAG_HIDDEN);
    /* place the numerals by their ink, not their line box: the digit tops sit at y 40 and y 146 */
    const lv_font_t *f = TF(CLOCK);
    lv_font_glyph_dsc_t g; int top = 0;
    if(lv_font_get_glyph_dsc(f, &g, '3', 0))
        top = (lv_font_get_line_height(f) - f->base_line) - (g.ofs_y + g.box_h);   /* ink top inside the label box */
    parts->hours = poster_numeral(p->root, hours, 62, 44 - top);          /* inside the glass at its corner */
    /* each numeral sits against the round edge at its own height: the circle is wider where the minutes are */
    parts->minutes = poster_numeral(p->root, minutes, 34, 146 - top);
    parts->meridiem = mer_label(p->root, TF(DATE), meridiem);             /* PM, beside the red minutes */
    lv_obj_set_width(parts->meridiem, 100); lv_obj_set_style_text_align(parts->meridiem, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(parts->meridiem, 197, 200);                                       /* the right column: x 197..297, under the square */
    /* Library: the yellow circle; Search: the blue square */
    lv_obj_set_pos(p->library, 226, 44); lv_obj_set_size(p->library, 84, 84);
    kit_block_face(p->library, TC(DECOR_2));
    lv_obj_set_style_radius(p->library, LV_RADIUS_CIRCLE, 0);
    for(uint32_t i = 0; i < lv_obj_get_child_count(p->library); i++){
        lv_obj_t *c = lv_obj_get_child(p->library, (int32_t)i);
        if(!lv_obj_check_type(c, &lv_label_class)) continue;
        lv_obj_set_style_text_color(c, TC(DOT_GRID), 0);
        if(strlen(lv_label_get_text(c)) == 3) lv_obj_align(c, LV_ALIGN_CENTER, 0, -10);
        else {
            char up[48];
            theme_label_fit(c, theme_upper(up, sizeof up, tr("Library")), TF(UI_14), 72);
            lv_obj_align(c, LV_ALIGN_CENTER, 0, 14);
        }
    }
    lv_obj_set_pos(p->search, 239, 140); lv_obj_set_size(p->search, 58, 58);   /* centred under the Library circle (268) */
    kit_block_face(p->search, TC(DECOR_1));
    home_search_glyph(p->search, TC(ON_ACCENT));
    lv_obj_set_style_text_align(p->date, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(p->date, 197, 218); lv_obj_set_width(p->date, 100);         /* right edge = the square's (297) */
    parts->date = p->date; parts->weather = p->weather;
    lv_obj_set_style_text_font(p->date, TF(UI_16), 0);
    lv_obj_set_style_text_align(p->weather, LV_TEXT_ALIGN_RIGHT, 0);
    /* the column's own 100 px: wider would run under the minutes (a round "00" reaches x ~193 at these rows). A forecast
     * too long for it drops its icon first (home_set_weather), then ends in "..." */
    lv_obj_set_pos(p->weather, 197, 236); lv_obj_set_size(p->weather, 100, 20);
    lv_obj_set_style_min_height(p->weather, 20, 0);   /* one-line font updates must preserve the tap area */
    lv_obj_set_ext_click_area(p->weather, 4);                                   /* tight column: no reach into the band */
    kit_poster_clock(p->clock, lv_label_get_text(p->clock));                                     /* 12-hour: step the column clear of PM */
    /* now playing: an ink band with a red play disc */
    lv_obj_set_pos(p->np, 54, 262); lv_obj_set_size(p->np, 252, 46);   /* its corners inside the round glass */
    kit_block_face(p->np, TC(TEXT_PRIMARY));
    if(hide_thumb){
        home_set_art_enabled(0);
        lv_obj_add_flag(p->np_thumb, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_pos(p->np_title, 14, 4);  lv_obj_set_width(p->np_title, 180);
    lv_obj_set_pos(p->np_artist, 14, 24); lv_obj_set_width(p->np_artist, 180);
    lv_obj_set_style_text_color(p->np_title, TC(CANVAS), 0);
    lv_obj_set_style_text_color(p->np_artist, TC(CANVAS), 0);
    lv_obj_set_pos(p->pp, 202, 2); lv_obj_set_size(p->pp, 42, 42);   /* 8 px from the band's end */
    kit_block_face(p->pp, TC(ACCENT_PRIMARY));
    lv_obj_set_style_radius(p->pp, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_text_color(p->pp_label, play_ink, 0);
    lv_obj_add_flag(p->hint, LV_OBJ_FLAG_HIDDEN);
}
void kit_split_art(const np_parts_t *p, const kit_split_art_t *paint){
    if(kit_component_state(p->cover, kit_parts_destroy)) return;
    kit_parts_t *parts = kit_parts_attach(p->cover, 3);
    if(!parts) return;
    /* the split: the art block on the left, a red rule, everything else on the right; seek is a straight bar */
    lv_obj_add_flag(p->ring, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->backdrop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(p->cover, 176, 360); lv_obj_align(p->cover, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(p->cover, 0, 0);
    lv_obj_set_style_bg_color(p->cover, paint->field, 0);
    lv_obj_align(p->cover_img, LV_ALIGN_CENTER, 0, 0);
    lv_image_set_scale(p->cover_img, 623); /* 148 px art fills the 360 px height; parent clips its blue half */
    lv_obj_clear_flag(p->cover, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    if(paint->triangle)
        parts->obj[0] = shape_create(p->cover, 27, 110, 122, 140, 2, paint->missing);
    lv_obj_t *rule = parts->obj[1] = lv_obj_create(p->root);
    lv_obj_remove_style_all(rule);
    lv_obj_clear_flag(rule, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(rule, 176, 0); lv_obj_set_size(rule, paint->rule_width, 360);
    lv_obj_set_style_bg_color(rule, paint->rule, 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    lv_obj_t *txt[3] = { p->title, p->artist, p->album };
    for(int i = 0; i < 3; i++){
        lv_obj_set_style_text_align(txt[i], LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_width(txt[i], 140);
        lv_obj_align(txt[i], LV_ALIGN_TOP_LEFT, 194, i == 0 ? 74 : 106 + i * 18);
    }
    /* the queue position gets its own line under the album ("Album - 1605/3285" was cut off) */
    lv_obj_remove_flag(p->pos, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_align(p->pos, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_width(p->pos, 140);
    lv_obj_align(p->pos, LV_ALIGN_TOP_LEFT, 194, 160);
    lv_obj_set_style_text_font(p->title, TF(UI_20), 0);
    lv_obj_set_width(p->title, 128);   /* a 2-line title starts at y 72, where the glass ends at x ~335: 194+128 fits */
    lv_label_set_long_mode(p->title, LV_LABEL_LONG_WRAP);
    /* the title stands on the artist: its last line ends at y 122 whether it takes one line or two (moved up 18 px
     * into the free top so the position fits on its own line) */
    lv_obj_set_height(p->title, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(p->title, 50, 0);
    lv_obj_align(p->title, LV_ALIGN_BOTTOM_LEFT, 194, -(360 - 122));
    lv_obj_align(p->prev, LV_ALIGN_TOP_LEFT, 196, 204);
    lv_obj_align(p->next, LV_ALIGN_TOP_LEFT, 300, 204);
    lv_obj_set_ext_click_area(p->prev, 8); lv_obj_set_ext_click_area(p->next, 8);   /* never into the play disc */
    lv_obj_set_ext_click_area(p->cover, 0);                                        /* the art stops at the rule */
    lv_obj_set_size(p->pp, 54, 54);
    kit_block_face(p->pp, paint->play);
    ui_np_pp_filled(1);
    lv_obj_set_style_radius(p->pp, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_text_color(p->pp, TC(ON_ACCENT), 0);
    lv_obj_set_style_text_align(p->pp, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(p->pp, 10, 0);
    lv_obj_align(p->pp, LV_ALIGN_TOP_LEFT, 234, 194);
    lv_obj_set_ext_click_area(p->pp, 4);
    lv_obj_t *bar = parts->obj[2] = lv_bar_create(p->root);
    lv_obj_set_size(bar, 116, 8);
    lv_obj_set_pos(bar, 194, 264);
    lv_obj_set_style_radius(bar, 0, LV_PART_MAIN); lv_obj_set_style_radius(bar, 0, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, paint->track, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, paint->fill, LV_PART_INDICATOR);
    if(paint->border_width){
        lv_obj_set_style_border_width(bar, paint->border_width, 0);
        lv_obj_set_style_border_color(bar, paint->border, 0);
    }
    if(paint->pad) lv_obj_set_style_pad_all(bar, paint->pad, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    if(p->seek_line) p->seek_line(bar);
    lv_obj_align(p->elapsed, LV_ALIGN_TOP_LEFT, 194, 276);
    lv_obj_set_style_text_align(p->elapsed, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_align(p->remain, LV_ALIGN_TOP_LEFT, 230, 276);
    lv_obj_set_style_text_align(p->remain, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_add_flag(p->sep, LV_OBJ_FLAG_HIDDEN);
    /* shuffle and heart (or moon) in the free top of the right column, fully on the glass */
    lv_obj_set_size(p->mode, 38, 36); lv_obj_align(p->mode, LV_ALIGN_TOP_LEFT, 186, 36);   /* y 36: the heart's box; three keys of 38 */
    lv_obj_set_size(p->fav, 38, 36);  lv_obj_align(p->fav, LV_ALIGN_TOP_LEFT, 227, 36);    /* with Beam (18) in the third, all of them  */
    lv_obj_set_size(p->sleep, 38, 36); lv_obj_align(p->sleep, LV_ALIGN_TOP_LEFT, 227, 36); /* inside the glass (the last ends at x 306) */
    lv_obj_set_size(p->beam, 38, 36); lv_obj_align(p->beam, LV_ALIGN_TOP_LEFT, 268, 36);
    lv_obj_add_flag(p->dots[0], LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(p->dots[1], LV_OBJ_FLAG_HIDDEN);
}
void kit_split_cover(lv_obj_t *cover, lv_obj_t *note, int show, int loading){
    if(!cover || !note) return;
    kit_parts_t *parts = kit_component_state(cover, kit_parts_destroy);
    if(parts) rx_show(parts->obj[0], show && !loading);
    if(show && !loading) lv_obj_add_flag(note, LV_OBJ_FLAG_HIDDEN);
    else if(show){ lv_obj_remove_flag(note, LV_OBJ_FLAG_HIDDEN); lv_obj_center(note); }
}
typedef struct { lv_obj_t *rule, *bar, *triangle; int owned; } split_receiver_t;

static void split_receiver_delete(lv_event_t *e){
    split_receiver_t *state = lv_event_get_user_data(e);
    if(lv_obj_is_valid(state->rule)) lv_obj_delete(state->rule);
    if(lv_obj_is_valid(state->bar)) lv_obj_delete(state->bar);
    if(lv_obj_is_valid(state->triangle)) lv_obj_delete(state->triangle);
    free(state);
}

void kit_split_receiver(const rx_parts_t *p, rx_state_t *s, lv_color_t (*color)(int)){
    split_receiver_t *state = kit_component_state(p->arc, split_receiver_delete);
    if(s->first){
        if(state) return;
        state = calloc(1, sizeof *state);
        if(!state) return;
        if(!lv_obj_add_event_cb(p->arc, split_receiver_delete, LV_EVENT_DELETE, state)){
            free(state);
            return;
        }
        lv_obj_set_style_arc_opa(p->arc, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_radius(p->frame, 0, 0);
        lv_image_set_scale(p->art, 623);   /* the 148 px art fills the 360 px height; the frame clips its right part */
        state->triangle = shape_create(p->frame, 28, 110, 120, 140, 2, color(THEME_CLR_ACCENT_PRIMARY));   /* 2 px narrower than Now Playing's, so the two stay tellable apart */
        state->rule = shape_create(p->root, 176, 0, 5, 360, 1, color(THEME_CLR_ACCENT_PRIMARY));
        state->bar = shape_create(p->root, 194, 264, 116, 8, 1, color(THEME_CLR_SURFACE_STRONG));
        rx_label(p->text[0], TF(UI_12), color(THEME_CLR_ACCENT_PRIMARY)); lv_obj_set_style_text_letter_space(p->text[0], 2, 0);
        rx_label(p->text[1], TF(UI_20), color(THEME_CLR_TEXT_PRIMARY)); rx_label(p->text[2], TF(USER_16), color(THEME_CLR_TEXT_SECONDARY));
        rx_label(p->text[3], TF(USER_14), color(THEME_CLR_TEXT_MUTED)); rx_label(p->text[4], TF(UI_12), color(THEME_CLR_TEXT_MUTED));
        kit_block_face(p->key[1], color(THEME_CLR_ACCENT_PRIMARY)); lv_obj_set_style_radius(p->key[1], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_text_color(p->label[1], color(THEME_CLR_ON_ACCENT), 0);
        rx_times_style(p, TF(UI_12), color(THEME_CLR_TEXT_MUTED)); lv_obj_move_foreground(p->bar);   /* above the track */
        return;
    }
    if(!state) return;
    int rx = s->mode == RX_RECEIVING || s->mode == RX_PAUSED, wait = s->mode == RX_WAITING;
    rx_show(state->rule, rx || wait); rx_show(state->bar, rx); rx_show(state->triangle, wait);
    if(s->mode == RX_OTHER){ rx_show(p->bar, 0); rx_show(p->elapsed, 0); rx_show(p->remain, 0); rx_recenter(p, &state->owned); return; }
    state->owned = 1;
    s->frame = 1; s->icon = 0;                            /* the triangle is the waiting picture */
    rx_bg(p->frame, wait ? color(THEME_CLR_DECOR_1) : color(THEME_CLR_ART_PLACEHOLDER));
    rx_frame(p->frame, 0, 0, 176, 360);
    for(int i = 0; i < 5; i++) if(lv_obj_get_style_text_align(p->text[i], 0) != LV_TEXT_ALIGN_LEFT) lv_obj_set_style_text_align(p->text[i], LV_TEXT_ALIGN_LEFT, 0);
    lv_opa_t dim = s->mode == RX_PAUSED ? LV_OPA_50 : LV_OPA_COVER;
    if(lv_obj_get_style_opa(state->bar, 0) != dim) lv_obj_set_style_opa(state->bar, dim, 0);
    if(lv_obj_get_style_opa(p->bar, 0) != dim) lv_obj_set_style_opa(p->bar, dim, 0);
    rx_fill(p, s, 194, 264, 116, 8, color(THEME_CLR_ACCENT_PRIMARY)); rx_times(p, s, 194, 276, 116);
    if(wait) lv_snprintf(s->text[0], sizeof s->text[0], "AIRPLAY");
    const lv_font_t *tf = wait || s->has_title ? TF(UI_20) : TF(USER_16);
    rx_place(p->text[0], LV_ALIGN_TOP_LEFT, 194, 34, 120, NULL);
    if(wait) rx_place(p->text[1], LV_ALIGN_TOP_LEFT, 194, 70, 120, tf);
    else rx_place(p->text[1], LV_ALIGN_BOTTOM_LEFT, 194, -238, 120, tf);   /* the title stands on the artist, one or two lines */
    int lh = indic_line_height(s->text[1],tf), cap = wait ? LV_COORD_MAX : 2 * lh;
    if(lv_obj_get_style_max_height(p->text[1], 0) != cap) lv_obj_set_style_max_height(p->text[1], cap, 0);
    if(wait) rx_wrap(p->text[1], 1);
    else{   /* one line or two, then an ellipsis; the box is exactly that tall (ui.c leaves a capped label alone) */
        lv_point_t sz; indic_text_get_size(&sz, s->text[1], tf, 0, 0, 120, LV_TEXT_FLAG_NONE);
        int h = sz.y > lh ? cap : lh;
        if(lv_label_get_long_mode(p->text[1]) != LV_LABEL_LONG_DOT) lv_label_set_long_mode(p->text[1], LV_LABEL_LONG_DOT);
        if(lv_obj_get_style_height(p->text[1], 0) != h) lv_obj_set_height(p->text[1], h);
    }
    rx_place(p->text[2], LV_ALIGN_TOP_LEFT, 194, wait ? 124 : 126, 120, NULL); rx_wrap(p->text[2], 0);
    rx_place(p->text[3], LV_ALIGN_TOP_LEFT, 194, 148, 118, NULL); rx_wrap(p->text[3], wait);
    rx_place(p->text[4], LV_ALIGN_TOP_LEFT, 194, 276, 116, NULL);
    rx_box(p->key[0], 32, 199, 44, 44); rx_box(p->key[1], 87, 194, 54, 54); rx_box(p->key[2], 142, 199, 44, 44);
}
void kit_shape_tile(lv_obj_t *c, lv_obj_t *g, lv_obj_t *cap, int on, int toggle, int border_width){
    /* switches are squares, actions are circles; a lit switch is a solid red block */
    lv_obj_set_style_radius(c, toggle ? 0 : LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(c, on ? TC(ACCENT_PRIMARY) : TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(c, on ? 0 : border_width, 0);
    lv_obj_set_style_border_color(c, TC(TEXT_PRIMARY), 0);
    lv_obj_set_style_border_opa(c, LV_OPA_COVER, 0);
    if(g) lv_obj_set_style_text_color(g, on ? TC(ON_ACCENT) : TC(TEXT_PRIMARY), 0);
    if(cap){ char up[32]; lv_label_set_text(cap, theme_upper(up, sizeof up, lv_label_get_text(cap)));
             lv_obj_set_style_text_color(cap, on ? TC(ACCENT_PRIMARY) : TC(TEXT_SECONDARY), 0); }
}
void kit_song_panel(const saver_parts_t *p, const lv_font_t *track, const lv_font_t *artist,
                    lv_color_t fill, lv_color_t cap, lv_color_t dot, lv_color_t ink){
    if(!p->track || !p->artist) return;
    int panel_y = 270;
    if(p->date && !lv_obj_has_flag(p->date, LV_OBJ_FLAG_HIDDEN)){
        lv_obj_update_layout(p->date);
        int below_date = lv_obj_get_y(p->date) + lv_obj_get_height(p->date) + 3;
        if(below_date > panel_y) panel_y = below_date;
    }
    lv_obj_t *panel = lv_obj_get_parent(p->track);
    if(panel == p->root){
        lv_obj_t *bar = shape_create(p->root, 24, 95, 26, 135, 1, cap);
        lv_obj_move_background(bar);
        kit_parts_t *parts = kit_parts_attach(p->track, 1);
        if(parts) parts->obj[0] = bar;
        panel = shape_create(p->root, 84, panel_y, 192, 52, 1, fill);
        shape_create(panel, 0, 0, 40, 5, 1, cap);
        shape_create(panel, 180, 0, 12, 12, 0, dot);
        lv_obj_set_parent(p->track, panel); lv_obj_set_parent(p->artist, panel);
    }
    lv_obj_set_pos(panel, 84, panel_y);
    lv_obj_set_width(p->track, 176); lv_obj_set_width(p->artist, 176);
    lv_obj_set_style_text_font(p->track, track, 0);
    lv_obj_set_style_text_font(p->artist, artist, 0);
    lv_obj_set_style_text_color(p->track, ink, 0);
    lv_obj_set_style_text_color(p->artist, ink, 0);
    lv_obj_align(p->track, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_align(p->artist, LV_ALIGN_TOP_MID, 0, 29);
    lv_obj_move_foreground(panel);
}

void kit_paper_rect(lv_layer_t *layer, int x1, int y1, int x2, int y2, lv_color_t color){
    lv_draw_rect_dsc_t d; lv_draw_rect_dsc_init(&d);
    d.bg_color = color; d.bg_opa = LV_OPA_COVER;
    lv_area_t a = { x1, y1, x2, y2 };
    lv_draw_rect(layer, &d, &a);
}

static void scrap_ink(lv_obj_t *o, lv_color_t ink);
void kit_scrap(lv_obj_t *o, lv_color_t bg, lv_color_t ink, lv_color_t edge, int width, int dx, int dy){      /* a stamped paper scrap with an ink edge */
    kit_keep(o);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_bg_color(o, bg, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, width, 0);
    lv_obj_set_style_border_color(o, edge, 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_translate_x(o, dx, LV_STATE_PRESSED);
    lv_obj_set_style_translate_y(o, dy, LV_STATE_PRESSED);
    scrap_ink(o, ink);
}
static void scrap_ink(lv_obj_t *o, lv_color_t ink){
    for(uint32_t i = 0; i < lv_obj_get_child_count(o); i++){       /* ink type on the scrap */
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if(ui_dialog_part_of(c) == UI_DLG_VIEWPORT || ui_dialog_part_of(c) == UI_DLG_CONTENT) scrap_ink(c, ink);   /* a dialog's body */
        else if(lv_obj_check_type(c, &lv_label_class)) lv_obj_set_style_text_color(c, ink, 0);
        /* drawn glyph marks (the playlist menu dots) are small filled objects: ink them too, or they vanish on paper */
        else if(lv_obj_check_type(c, &lv_obj_class) && lv_obj_get_style_width(c, 0) <= 6 && lv_obj_get_style_height(c, 0) <= 6
                && lv_obj_get_style_bg_opa(c, 0) > LV_OPA_50) lv_obj_set_style_bg_color(c, ink, 0);
    }
}

lv_obj_t *kit_cover_tape(lv_obj_t *root, int x, int y, lv_color_t fill, lv_opa_t opa){
    lv_obj_t *t = lv_obj_create(root);
    lv_obj_remove_style_all(t);
    lv_obj_clear_flag(t, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(t, 40, 12); lv_obj_set_pos(t, x, y);
    lv_obj_set_style_bg_color(t, fill, 0);
    lv_obj_set_style_bg_opa(t, opa, 0);
    return t;
}

typedef struct { lv_obj_t *tape[2], *bar; int placed; } taped_receiver_t;

static void taped_receiver_delete(lv_event_t *e){
    taped_receiver_t *state = lv_event_get_user_data(e);
    for(int i = 0; i < 2; i++)
        if(lv_obj_is_valid(state->tape[i])) lv_obj_delete(state->tape[i]);
    if(lv_obj_is_valid(state->bar)) lv_obj_delete(state->bar);
    free(state);
}

void kit_taped_receiver(const rx_parts_t *p, rx_state_t *s, lv_color_t (*color)(int),
                        lv_color_t paper, lv_color_t ink){
    taped_receiver_t *state = kit_component_state(p->arc, taped_receiver_delete);
    if(s->first){
        if(state) return;
        state = calloc(1, sizeof *state);
        if(!state) return;
        if(!lv_obj_add_event_cb(p->arc, taped_receiver_delete, LV_EVENT_DELETE, state)){
            free(state);
            return;
        }
        lv_obj_set_style_arc_opa(p->arc, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_radius(p->frame, 0, 0);
        lv_obj_move_foreground(p->icon);                  /* the glyph sits on the note card */
        for(int i = 0; i < 2; i++) state->tape[i] = kit_cover_tape(p->root, 0, 0, color(THEME_CLR_DECOR_1), LV_OPA_90);
        state->bar = lv_obj_create(p->root);
        lv_obj_remove_style_all(state->bar);
        kit_keep(state->bar);
        lv_obj_set_pos(state->bar, 80, 246);
        lv_obj_set_size(state->bar, 200, 10);
        lv_obj_clear_flag(state->bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(state->bar, color(THEME_CLR_BORDER_STRONG), 0);
        lv_obj_set_style_bg_opa(state->bar, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(state->bar, 0, 0);
        lv_obj_set_width(p->text[0], LV_SIZE_CONTENT);
        rx_label(p->text[0], TF(UI_12), color(THEME_CLR_DECOR_2)); lv_obj_set_style_text_letter_space(p->text[0], 2, 0);
        lv_obj_set_style_bg_color(p->text[0], color(THEME_CLR_DECOR_1), 0); lv_obj_set_style_bg_opa(p->text[0], LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(p->text[0], 8, 0); lv_obj_set_style_pad_ver(p->text[0], 1, 0);
        lv_obj_set_style_transform_pivot_x(p->text[0], LV_PCT(50), 0); lv_obj_set_style_transform_pivot_y(p->text[0], LV_PCT(50), 0);
        lv_obj_set_style_transform_rotation(p->text[0], -20, 0);   /* stuck on a little crooked */
        /* The fresh heading keeps the tape ink until a layout owns it. */
        rx_label(p->text[1], TF(HEADER), color(THEME_CLR_DECOR_2)); rx_label(p->text[2], TF(USER_16), color(THEME_CLR_TEXT_SECONDARY));
        rx_label(p->text[3], TF(USER_14), color(THEME_CLR_TEXT_MUTED)); rx_label(p->text[4], TF(UI_12), color(THEME_CLR_TEXT_SECONDARY));
        for(int i = 0; i < 3; i++){
            kit_scrap(p->key[i], i == 1 ? color(THEME_CLR_ACCENT_PRIMARY) : paper, ink,
                      color(THEME_CLR_DECOR_2), 2, 2, 2);
            lv_obj_set_style_text_font(p->label[i], TF(UI_20), 0);
        }
        lv_obj_set_style_text_color(p->label[1], color(THEME_CLR_ON_ACCENT), 0);
        rx_times_style(p, TF(UI_12), color(THEME_CLR_TEXT_SECONDARY)); lv_obj_move_foreground(p->bar);
        return;
    }
    if(!state) return;
    int rx = s->mode == RX_RECEIVING || s->mode == RX_PAUSED, wait = s->mode == RX_WAITING;
    rx_show(p->text[0], rx || wait); rx_show(state->bar, rx);
    rx_show(state->tape[0], rx || wait); rx_show(state->tape[1], rx);
    if(s->mode == RX_OTHER){ rx_show(p->bar, 0); rx_show(p->elapsed, 0); rx_show(p->remain, 0); rx_recenter(p, &state->placed); return; }
    state->placed = 1;
    s->frame = 1;                                         /* the taped cover, or the note card */
    rx_show(p->text[3], wait);                            /* the album stays off the page */
    rx_bg(p->frame, wait ? paper : color(THEME_CLR_ART_PLACEHOLDER));
    if(lv_obj_get_style_bg_opa(p->frame, 0) != LV_OPA_COVER) lv_obj_set_style_bg_opa(p->frame, LV_OPA_COVER, 0);   /* the styling pass clears it */
    if(!lv_color_eq(lv_obj_get_style_text_color(p->text[1], 0), color(THEME_CLR_ACCENT_PRIMARY))) lv_obj_set_style_text_color(p->text[1], color(THEME_CLR_ACCENT_PRIMARY), 0);
    if(lv_obj_get_style_border_width(p->frame, 0) != (wait ? 2 : 0)){
        lv_obj_set_style_border_side(p->frame, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(p->frame, wait ? 2 : 0, 0); lv_obj_set_style_border_color(p->frame, color(THEME_CLR_DECOR_2), 0);
    }
    for(int i = 0; i < 2; i++){                           /* the glyph is ink on the card */
        lv_obj_t *l = lv_obj_get_child(p->icon, i);
        lv_color_t c = wait ? ink : color(THEME_CLR_ACCENT_PRIMARY);
        if(!lv_color_eq(lv_obj_get_style_line_color(l, 0), c)) lv_obj_set_style_line_color(l, c, 0);
    }
    if(wait){ lv_snprintf(s->text[0], sizeof s->text[0], "AIRPLAY"); theme_upper(s->text[1], sizeof s->text[1], s->text[1]); }
    rx_frame(p->frame, wait ? 130 : 106, wait ? 40 : 34, wait ? 100 : 148, wait ? 100 : 148);
    rx_place(state->tape[0], LV_ALIGN_TOP_LEFT, wait ? 136 : 112, wait ? 34 : 28, 0, NULL);
    rx_place(state->tape[1], LV_ALIGN_TOP_LEFT, 210, 176, 0, NULL);
    lv_opa_t dim = s->mode == RX_PAUSED ? LV_OPA_50 : LV_OPA_COVER;
    if(lv_obj_get_style_opa(state->bar, 0) != dim) lv_obj_set_style_opa(state->bar, dim, 0);
    if(lv_obj_get_style_opa(p->bar, 0) != dim) lv_obj_set_style_opa(p->bar, dim, 0);
    rx_fill(p, s, 80, 246, 200, 10, color(THEME_CLR_ACCENT_PRIMARY)); rx_times(p, s, 80, 258, 200);
    rx_place(p->text[0], LV_ALIGN_TOP_MID, 0, 12, 0, NULL);
    rx_rows(p, s, (const int[8]){ 190, 222, 222, 258, 66, 154, 216, 238 }, (const lv_font_t *const[3]){ TF(HEADER), TF(USER_16), TF(HEADER) });
    for(int i = 0; i < 5; i++) if(lv_obj_get_style_text_align(p->text[i], 0) != (i == 4 ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER)) lv_obj_set_style_text_align(p->text[i], i == 4 ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER, 0);
    rx_place(p->text[4], LV_ALIGN_TOP_LEFT, 80, 258, 200, NULL);
    rx_transport(p, 280, 44, 66);
    rx_box(p->key[1], 0, 280, 56, 44);
}
