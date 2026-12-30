/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Settings > Network > App Stores (SCR_APPSTORES): the stores this Disc reads, and the QR code of the page for the phone
 * (storepage.h). A new store counts only after the yes here. */
#include "screens.h"
#include "appstore.h"
#include "i18n.h"
#include "storelink.h"
#include "storepage.h"
#include "theme.h"
#include "theme_kit.h"
#include "touch_scroll.h"
#include "ui_dialog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static lv_obj_t *g_root, *g_list, *g_ask; static lv_timer_t *g_timer;
static int g_edit;                           /* the QR code is shown */
static appsrc_t *g_v; static int g_n; static appsrc_t g_new; static char g_drop[65];
static uint32_t g_since;
static void build(void);
static void tick(lv_timer_t *t);
#define AWAKE_MS (10u * 60u * 1000u)          /* the screen stays on this long for somebody who types on the phone */

static void leave_edit(void){ storepage_stop(); g_edit = 0; }
static void back_cb(lv_event_t *e){
    (void)e;
    if(!g_edit){ screen_back(); return; }
    leave_edit(); build();
}
static void ask_gone(lv_event_t *e){ if(lv_event_get_target(e) == g_ask){ g_ask = NULL; g_new.key[0] = 0; } }
static void ask_close(void){ lv_obj_t *a = g_ask; g_ask = NULL; g_new.key[0] = 0; if(a) lv_obj_delete_async(a); }
static ui_dialog_t ask(const char *title){
    ui_dialog_cfg_t cfg = { .width = 284, .margin = 4, .scrim = 1, .actions = 1, .fit_width = 1 };
    ui_dialog_t d = ui_dialog_create(lv_layer_top(), &cfg);
    g_ask = d.scrim;
    lv_obj_add_event_cb(g_ask, ask_gone, LV_EVENT_DELETE, NULL);
    lv_obj_t *t = ui_dialog_label(&d, title);
    lv_obj_set_style_text_font(t, TF(USER_18), 0);
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    return d;
}
static void line(ui_dialog_t *d, const char *s, const lv_font_t *font, lv_color_t c){
    lv_obj_t *l = ui_dialog_label(d, s);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, c, 0);
}
static void no_cb(lv_event_t *e){ (void)e; ask_close(); }

/* ---- adding: what the phone page found ---- */
static void add_cb(lv_event_t *e){
    (void)e;
    if(!g_ask || !g_new.key[0]) return;
    int r = appsrc_add(&g_new);
    ask_close();
    if(r && r != APPST_OTHER){ ui_toast("Something went wrong."); return; }
    leave_edit(); build();
}
static void ask_add(void){
    char s[320]; const char *at = g_new.address + 8;             /* all of it: one server can hold stores of many people */
    snprintf(s, sizeof s, "%.*s", (int)strlen(at) - 1, at);
    ui_dialog_t d = ask(tr("Add this store?"));
    line(&d, g_new.name, TF(USER_16), TC(TEXT_PRIMARY));
    line(&d, s, TF(UI_14), TC(ACCENT_EMPHASIS));
    line(&d, tr("Only add stores you trust."), TF(UI_14), TC(ACCENT_EMPHASIS));
    line(&d, tr("diskOS hasn't checked its apps. Apps get full control of your Disc."), TF(UI_14), TC(TEXT_PRIMARY));
    ui_dialog_button(&d, tr("Cancel"), THEME_CLR_TEXT_SECONDARY, no_cb, "appstores.add_cancel");
    ui_dialog_button(&d, tr("Add"), THEME_CLR_ACCENT_EMPHASIS, add_cb, "appstores.add");
    ui_dialog_finalize(&d);
}

/* ---- removing, without the phone too ---- */
static void drop_cb(lv_event_t *e){
    (void)e;
    if(!g_ask) return;
    ask_close();
    if(appsrc_remove(g_drop)) ui_toast("Something went wrong.");
    build();
}
static void row_cb(lv_event_t *e){
    int i = (int)(intptr_t)lv_event_get_user_data(e); char s[200], host[304];
    if(g_ask || i < 0 || i >= g_n) return;
    snprintf(g_drop, sizeof g_drop, "%s", g_v[i].key);
    snprintf(s, sizeof s, tr("Remove %s?"), g_v[i].name);
    ui_dialog_t d = ask(s);
    line(&d, appsrc_host(g_v[i].address, host, sizeof host), TF(UI_14), TC(TEXT_MUTED));
    line(&d, tr("Its apps stay on the card, without updates."), TF(UI_14), TC(TEXT_PRIMARY));
    ui_dialog_button(&d, tr("Cancel"), THEME_CLR_TEXT_SECONDARY, no_cb, "appstores.drop_cancel");
    ui_dialog_button(&d, tr("Remove"), THEME_CLR_STATUS_DANGER, drop_cb, "appstores.drop");
    ui_dialog_finalize(&d);
}

/* ---- the page ---- */
static lv_obj_t *text(const char *s, const lv_font_t *font, lv_color_t c){
    lv_obj_t *l = lv_label_create(g_list);
    lv_label_set_text(l, s);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, 236);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, c, 0);
    return l;
}
static void row(int i, const char *name, const char *sub, const char *right){
    lv_obj_t *r = lv_button_create(g_list); lv_point_t w = { 0, 0 };
    kit_tag(r, KIT_ROW);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 276, 58);
    lv_obj_set_style_radius(r, 10, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    if(i >= 0) ui_on(r, row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i, "appstores.row", UI_CORE);
    else lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_text_get_size(&w, right, i >= 0 ? TF(UI_14) : TF(UI_18), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if(w.x > 116) w.x = 116;
    for(int k = 0; k < 2; k++){
        lv_obj_t *l = lv_label_create(r);
        kit_tag(l, k ? KIT_ROW_SUB : KIT_ROW_TEXT);
        lv_label_set_text(l, k ? sub : name);
        lv_obj_set_pos(l, 14, k ? 32 : 8); lv_obj_set_width(l, 276 - 14 - 12 - 10 - w.x); theme_label_one_line(l);
        lv_obj_set_style_text_font(l, k ? TF(UI_14) : TF(USER_16), 0);
        lv_obj_set_style_text_color(l, k ? TC(TEXT_MUTED) : TC(TEXT_PRIMARY), 0);
    }
    lv_obj_t *l = lv_label_create(r);
    if(i < 0) kit_tag(l, KIT_ICON);
    lv_label_set_text(l, right);
    lv_obj_set_style_text_font(l, i >= 0 ? TF(UI_14) : TF(UI_18), 0);
    lv_obj_set_style_text_color(l, i >= 0 ? TC(TEXT_SECONDARY) : TC(STATUS_SUCCESS), 0);
    if(i >= 0){ lv_obj_set_width(l, w.x + 1); theme_label_one_line(l); }
    lv_obj_align(l, LV_ALIGN_RIGHT_MID, -12, 0);
}
static void edit_cb(lv_event_t *e){
    (void)e;
    if(storepage_start(storelink_address(), storelink_key(), storelink_firmware())){ ui_toast("Connect to Wi-Fi first (Settings > Network)"); return; }
    g_edit = 1; g_since = lv_tick_get(); build();
    if(!g_timer) g_timer = lv_timer_create(tick, 300, NULL);
}
static void build(void){
    char host[304];
    if(!g_root) return;
    if(g_list) touch_scroll_model_reset(g_list);
    lv_obj_clean(g_root);
    lv_obj_set_style_bg_color(g_root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    ui_header_cb(g_root, "App Stores", back_cb);
    g_list = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_list);
    lv_obj_set_pos(g_list, 30, 72); lv_obj_set_size(g_list, 300, 272);
    lv_obj_set_style_pad_bottom(g_list, 44, 0);              /* the last line clears the round edge */
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(g_list, 6, 0);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    touch_scroll_attach(g_list);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_OFF);
    if(g_edit){
        lv_obj_t *q = lv_qrcode_create(g_list);
        lv_qrcode_set_size(q, 136);                      /* the whole page fits below a title of two lines */
        lv_qrcode_set_dark_color(q, TC(FIXED_QR_DARK));
        lv_qrcode_set_light_color(q, TC(FIXED_QR_LIGHT));
        lv_qrcode_update(q, storepage_url(), (uint32_t)strlen(storepage_url()));
        lv_obj_set_style_border_width(q, 6, 0);
        lv_obj_set_style_border_color(q, TC(FIXED_QR_LIGHT), 0);
        text(tr("Scan with your phone."), TF(UI_16), TC(TEXT_PRIMARY));
        text(tr("Same Wi-Fi as this player"), TF(UI_14), TC(TEXT_MUTED));
        return;
    }
    if(!g_v) g_v = malloc(sizeof *g_v * APPSRC_MAX);
    g_n = g_v ? appsrc_load(g_v) : 0;
    row(-1, "diskOS", tr("Built in, checked apps"), LV_SYMBOL_OK);
    for(int i = 0; i < g_n; i++) row(i, g_v[i].name, appsrc_host(g_v[i].address, host, sizeof host), tr("Not checked"));
    lv_obj_t *b = lv_button_create(g_list), *l = lv_label_create(b);
    lv_obj_remove_style_all(b);
    kit_tag_fill(b, KIT_BUTTON, KIT_FILL_PRIMARY);
    lv_obj_set_size(b, 210, 44);
    lv_obj_set_style_margin_top(b, 8, 0);
    lv_obj_set_style_radius(b, 16, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, ui_current_accent(), 0);
    lv_obj_set_style_bg_color(b, TC(RAISED_PRESSED), LV_STATE_PRESSED);
    ui_on(b, edit_cb, LV_EVENT_CLICKED, NULL, "appstores.edit", UI_CORE);
    lv_label_set_text(l, tr("Edit on phone"));
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_color(l, TC(ON_ACCENT), 0);
    lv_obj_center(l);
    text(tr("Add or remove store links"), TF(UI_14), TC(TEXT_MUTED));
}
static void tick(lv_timer_t *t){
    (void)t;
    if(g_edit && (screen_current() != SCR_APPSTORES || (!g_ask && !appstores_awake()))){   /* left by a swipe, Home or the screensaver, or forgotten */
        ask_close(); leave_edit(); build();
    }
    if(!g_edit){ lv_timer_delete(g_timer); g_timer = NULL; return; }
    if(!g_ask && storepage_found(&g_new)) ask_add();
    (void)storepage_removed();                               /* the list is read again when the code goes away */
}
int appstores_awake(void){ return g_edit && lv_tick_elaps(g_since) < AWAKE_MS; }
void appstores_create(lv_obj_t *root){ g_root = root; }
void appstores_open(void){
    ask_close();                                             /* a question about the last link does not come back with the page */
    if(g_edit) leave_edit();
    build();
    screen_show(SCR_APPSTORES);
}
