/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "storeapp.h"
#include "appicon.h"
#include "storewire.h"
#include "jsread.h"
#include "screens.h"
#include "i18n.h"
#include "indic.h"
#include "theme.h"
#include "theme_kit.h"
#include "ui_dialog.h"
#include <stdio.h>
#include <stdlib.h>

LV_FONT_DECLARE(font_icons_28)
#define ICON_STORE "\xEF\x95\x8E"       /* f54e */
#define ICON_GAME  "\xEF\x84\x9B"       /* f11b */
#define ICON_TOOL  "\xEF\x82\xAD"       /* f0ad */

enum { MAX_APPS = 500, TEXT = 2048 };
typedef struct { char id[40]; char *line; int tried; } app_t;   /* line: as it came, read when it is shown */
typedef enum { P_LOAD, P_LIST, P_APP, P_JOB, P_ERROR } page_t;

static void (*g_send)(const char *), (*g_leave)(void);
static app_t sets[2][MAX_APPS], *A = sets[0]; static int g_n, g_official, g_filled;
static int g_new = -1, g_new_official;       /* a list on its way, kept apart until it is whole; -1 = none */
static page_t g_page; static lv_obj_t *g_root, *g_scroll, *g_bar, *g_amount, *g_cancel, *g_dialog;
static int g_stale;                      /* the app's page under the question is out of date */
static char g_id[40]; static int g_list_y, g_from_list, g_all;   /* the app shown; g_all: update all is running */
typedef enum { GET, UPDATE, REMOVE } job_t;
static job_t g_job; static char g_job_id[40];
static char g_why[24]; static long long g_need;

/* ---- what is known of an app ---- */
static app_t *find(const char *id){
    for(int i = 0; i < g_n; i++) if(!strcmp(A[i].id, id)) return &A[i];
    return NULL;
}
/* One of a few buffers, so that several can be used in one call. "" when it is not there or is not clean text. */
static const char *text(const app_t *a, const char *key){
    static char b[6][TEXT]; static int at;
    char *s = b[at = (at + 1) % 6];
    if(!a || !wire_text(a->line, key, s, TEXT) || !js_text_ok(s)) s[0] = 0;
    return s;
}
static int flag(const app_t *a, const char *key){ return a && wire_int(a->line, key) == 1; }
static const char *name(const app_t *a){ const char *s = text(a, "name"); return *s ? s : a ? a->id : ""; }
static const char *icon(const app_t *a){ return !strcmp(text(a, "category"), "game") ? ICON_GAME : ICON_TOOL; }
static void megabytes(char *out, size_t cap, long long bytes){
    long long tenth = bytes < 0 ? 0 : (bytes + 99999) / 100000;
    if(tenth < 100) snprintf(out, cap, "%lld.%lld", tenth / 10, tenth % 10);
    else snprintf(out, cap, "%lld", (tenth + 9) / 10);
}
static int updates(void){ int n = 0; for(int i = 0; i < g_n; i++) n += flag(&A[i], "update"); return n; }
static app_t *other(void){ return A == sets[0] ? sets[1] : sets[0]; }
static void forget(app_t *v, int *n){ while(*n > 0) free(v[--*n].line); }
static void list_begins(int official){ if(g_new > 0) forget(other(), &g_new); g_new = 0; g_new_official = official; }
static void list_whole(void){
    if(g_new < 0) return;
    forget(A, &g_n);
    A = other(); g_n = g_new; g_official = g_new_official; g_new = -1; g_filled = 1;
}
static void keep(const char *line){
    char id[40];
    if(!wire_text(line, "id", id, sizeof id) || !js_text_ok(id)) return;
    char *copy = strdup(line);
    app_t *v = g_new < 0 ? A : other(), *a = NULL; int *n = g_new < 0 ? &g_n : &g_new;
    if(!copy) return;
    for(int i = 0; i < *n; i++) if(!strcmp(v[i].id, id)) a = &v[i];
    if(a) free(a->line);
    else {
        if(*n == MAX_APPS){ free(copy); return; }
        a = &v[(*n)++];
        strcpy(a->id, id); a->tried = 0;
    }
    a->line = copy;
}
static void drop(const char *id){
    app_t *a = find(id);
    if(!a) return;
    free(a->line);
    memmove(a, a + 1, (size_t)(&A[--g_n] - a) * sizeof *a);
}

/* ---- the pictures of the apps: kept until the store ends, so a page never shows one that is gone ---- */
enum { SMALL = 36 };
typedef struct pic { struct pic *next; char id[40]; char *png; lv_image_dsc_t big, small; unsigned char px[APPICON_BYTES + SMALL * SMALL * 4]; } pic_t;
static pic_t *g_pics; static int g_npics;
static int unbase64(const char *s, unsigned char *out){
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned v = 0; int bits = 0, n = 0; const char *at;
    for(; *s && *s != '='; s++){
        if(!(at = strchr(set, *s))) return 0;
        v = v << 6 | (unsigned)(at - set);
        if((bits += 6) >= 8) out[n++] = (unsigned char)(v >> (bits -= 8));
    }
    return n;
}
static void side(lv_image_dsc_t *d, int px, unsigned char *at){
    *d = (lv_image_dsc_t){ .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = px, .h = px, .stride = px * 4 },
        .data_size = px * px * 4, .data = at };
}
static void keep_picture(const char *line){
    static char png[5472]; static unsigned char raw[4104]; char id[40]; pic_t *p; int n;
    if(!wire_text(line, "id", id, sizeof id) || !wire_text(line, "png", png, sizeof png)) return;
    for(p = g_pics; p && strcmp(p->id, id); p = p->next){}
    if((p && !strcmp(p->png, png)) || g_npics == 2 * MAX_APPS || !(n = unbase64(png, raw)) || !(p = calloc(1, sizeof *p))) return;
    if(appicon_make(raw, n, APPICON_PX, p->px) || appicon_make(raw, n, SMALL, p->px + APPICON_BYTES) || !(p->png = strdup(png))){ free(p); return; }
    strcpy(p->id, id);
    side(&p->big, APPICON_PX, p->px); side(&p->small, SMALL, p->px + APPICON_BYTES);
    p->next = g_pics; g_pics = p; g_npics++;               /* a newer one of the same app is found first */
}
static const pic_t *picture_of(const app_t *a){
    const pic_t *p = g_pics;
    while(p && a && strcmp(p->id, a->id)) p = p->next;
    return a ? p : NULL;
}

/* ---- pieces ---- */
static void show(page_t page);
static void back_cb(lv_event_t *e){ (void)e; storeapp_back(); }
static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h){
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y); lv_obj_set_size(o, w, h);
    return o;
}
/* A centred column that scrolls when it is too long; centred in height too when mid. */
static lv_obj_t *column(int mid){
    lv_obj_t *c = g_scroll = box(g_root, 0, 0, 360, mid ? 360 : 344);   /* the glass below is for the Home swipe */
    lv_obj_set_style_pad_ver(c, 52, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(c, mid ? LV_FLEX_ALIGN_CENTER : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(c, 4, 0);
    lv_obj_set_scroll_dir(c, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(c, LV_SCROLLBAR_MODE_OFF);
    return c;
}
static lv_obj_t *say(lv_obj_t *parent, const char *s, const lv_font_t *font, lv_color_t ink, int gap){
    lv_obj_t *l = indic_label_create(parent);
    lv_label_set_text(l, s);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, 256);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, ink, 0);
    lv_obj_set_style_margin_top(l, gap, 0);
    return l;
}
static void picture(lv_obj_t *parent, const char *glyph, const lv_font_t *font, lv_color_t ink){
    lv_obj_t *l = lv_label_create(parent);
    kit_tag(l, KIT_ICON);
    lv_label_set_text(l, glyph);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, ink, 0);
}
static lv_obj_t *button(lv_obj_t *parent, const char *s, int primary, int h, lv_event_cb_t cb, void *data, const char *action){
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    kit_tag_fill(b, KIT_BUTTON, primary ? KIT_FILL_PRIMARY : KIT_FILL_NEUTRAL);
    lv_obj_t *l = lv_label_create(b);
    const lv_font_t *font = h > 30 ? TF(UI_16) : TF(UI_14);
    lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, primary ? TC(ON_ACCENT) : TC(TEXT_PRIMARY), 0);
    lv_obj_center(l);
    lv_point_t size;
    lv_text_get_size(&size, s, font, lv_obj_get_style_text_letter_space(l, 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int w = size.x + (h > 30 ? 44 : 24);
    lv_obj_set_size(b, h > 30 && w < 110 ? 110 : w, h);
    lv_obj_set_style_radius(b, h > 30 ? 20 : 14, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, primary ? ui_current_accent() : TC(SURFACE_RAISED), 0);
    lv_obj_set_style_bg_color(b, TC(RAISED_PRESSED), LV_STATE_PRESSED);
    ui_on(b, cb, LV_EVENT_CLICKED, data, action, UI_CORE);
    return b;
}

/* ---- asking for work ---- */
static void send_id(const char *word, const char *id){
    char s[64]; snprintf(s, sizeof s, "%s\tid=%s", word, id);
    g_send(s);
}
static void begin(job_t job, const char *id){
    g_job = job;
    if(id != g_job_id) snprintf(g_job_id, sizeof g_job_id, "%s", id);
    send_id(job == GET ? "get" : job == UPDATE ? "update" : "remove", g_job_id);
    show(P_JOB);
}
static int next_update(void){
    for(int i = 0; i < g_n; i++) if(flag(&A[i], "update") && !A[i].tried){
        A[i].tried = 1;
        begin(UPDATE, A[i].id);
        return 1;
    }
    return 0;
}
static void after_job(void){ g_all = 0; show(!g_from_list && find(g_id) ? P_APP : P_LIST); }
static void reload(void){ g_send("list"); show(P_LOAD); }

static void get_cb(lv_event_t *e){ (void)e; g_from_list = 0; begin(GET, g_id); }
static void update_cb(lv_event_t *e){ (void)e; g_from_list = 0; begin(UPDATE, g_id); }
static void pill_cb(lv_event_t *e){ int i = (int)(intptr_t)lv_event_get_user_data(e); if(i < g_n){ g_from_list = 1; begin(UPDATE, A[i].id); } }
static void all_cb(lv_event_t *e){
    (void)e;
    for(int i = 0; i < g_n; i++) A[i].tried = 0;
    g_from_list = g_all = 1;
    if(!next_update()) after_job();
}
static void row_cb(lv_event_t *e){
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if(i >= g_n) return;
    memcpy(g_id, A[i].id, sizeof g_id);
    show(P_APP);
}
static void cancel_cb(lv_event_t *e){ (void)e; g_all = 0; g_send("cancel"); lv_obj_add_state(g_cancel, LV_STATE_DISABLED); lv_obj_set_style_opa(g_cancel, LV_OPA_50, 0); }
/* Apps that are on the card already need no store and no network, so the sign is there without them too. */
static void add_cb(lv_event_t *e){ (void)e; g_send("add"); g_leave(); }
static void add_sign(lv_obj_t *title){
    int x = 266, y = 44; lv_color_t color = TC(ACCENT_EMPHASIS);      /* across from where a theme has its back arrow */
    if(title){                                               /* a wide title moves it on, and it stands in the title's line */
        lv_point_t w; lv_area_t a;
        lv_obj_update_layout(g_root);
        lv_text_get_size(&w, lv_label_get_text(title), lv_obj_get_style_text_font(title, 0), lv_obj_get_style_text_letter_space(title, 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        lv_obj_get_content_coords(title, &a);
        x = LV_MAX(x, (a.x1 + a.x2 + w.x) / 2 + 20);
        y = (a.y1 + a.y2) / 2;
        if(lv_obj_get_style_bg_opa(title, 0) == LV_OPA_COVER && lv_obj_get_width(title) == 360) color = lv_obj_get_style_text_color(title, 0);   /* on a coloured top */
    }
    lv_obj_t *b = lv_button_create(g_root), *l = lv_label_create(b);
    lv_obj_remove_style_all(b);
    lv_obj_set_pos(b, x - 22, y - 20); lv_obj_set_size(b, 44, 40);
    lv_obj_set_ext_click_area(b, 8);
    lv_obj_set_style_radius(b, 20, 0);
    lv_obj_set_style_bg_color(b, TC(LIST_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_70, LV_STATE_PRESSED);
    ui_on(b, add_cb, LV_EVENT_CLICKED, NULL, "store.add", UI_CORE);
    kit_tag(l, KIT_ICON);
    lv_label_set_text(l, LV_SYMBOL_PLUS);
    lv_obj_set_style_text_font(l, TF(UI_20), 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_center(l);
    kit_keep(l);
}
static void close_cb(lv_event_t *e){ (void)e; storeapp_back(); }
static void again_cb(lv_event_t *e){ (void)e; if(!g_job_id[0]) reload(); else begin(g_job, g_job_id); }

static void dialog_gone(lv_event_t *e){ if(lv_event_get_target(e) == g_dialog) g_dialog = NULL; }
static void dialog_close(void){ if(g_dialog) lv_obj_delete_async(g_dialog); g_dialog = NULL; }
static void keep_app(void){ dialog_close(); if(g_stale) show(P_APP); }
static void no_cb(lv_event_t *e){ (void)e; keep_app(); }
static void yes_cb(lv_event_t *e){ (void)e; dialog_close(); g_from_list = 0; begin(REMOVE, g_id); }
static void remove_cb(lv_event_t *e){
    (void)e;
    const app_t *a = find(g_id); char s[TEXT + 64];
    if(!a || g_dialog) return;
    ui_dialog_cfg_t cfg = { .width = 280, .margin = 4, .scrim = 1, .actions = 1, .fit_width = 1 };
    ui_dialog_t d = ui_dialog_create(lv_layer_top(), &cfg);
    g_dialog = d.scrim;
    lv_obj_add_event_cb(g_dialog, dialog_gone, LV_EVENT_DELETE, NULL);
    snprintf(s, sizeof s, tr("Remove %s?"), name(a));
    lv_obj_t *l = ui_dialog_label(&d, s);
    lv_obj_set_style_text_font(l, TF(USER_20), 0);
    lv_obj_set_style_text_color(l, TC(TEXT_PRIMARY), 0);
    if(!strcmp(text(a, "category"), "game")){
        l = ui_dialog_label(&d, tr("Your saved games stay."));
        lv_obj_set_style_text_font(l, TF(UI_14), 0);
        lv_obj_set_style_text_color(l, TC(TEXT_SECONDARY), 0);
    }
    ui_dialog_button(&d, tr("Cancel"), THEME_CLR_TEXT_SECONDARY, no_cb, "store.keep");
    ui_dialog_button(&d, tr("Remove"), THEME_CLR_STATUS_DANGER, yes_cb, "store.remove_go");
    ui_dialog_finalize(&d);
}

/* ---- the pages ---- */
static lv_obj_t *row(lv_obj_t *list, int y, const char *glyph, const lv_font_t *font, const char *title, const char *sub, int right){
    lv_obj_t *r = lv_button_create(list), *l;
    kit_tag(r, KIT_ROW);
    kit_row_layout(r, KIT_ROW_PLAIN);          /* the picture leads the row: no mark of the theme before it */
    lv_obj_remove_style_all(r);
    lv_obj_set_pos(r, 0, y); lv_obj_set_size(r, 286, 56);
    lv_obj_set_style_radius(r, 12, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    l = lv_label_create(r);
    kit_tag(l, KIT_ICON);
    lv_label_set_text(l, glyph);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, TC(TEXT_PRIMARY), 0);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_t *t[2];
    for(int i = 0; i < 2; i++){
        t[i] = l = indic_label_create(r);
        kit_tag(l, i ? KIT_ROW_SUB : KIT_ROW_TEXT);
        lv_label_set_text(l, i ? sub : title);
        lv_obj_set_pos(l, 48, i ? 31 : 7); lv_obj_set_width(l, 286 - 48 - 8 - right);
        theme_label_one_line(l);
        lv_obj_set_style_text_font(l, i ? TF(USER_14) : TF(USER_16), 0);
        lv_obj_set_style_text_color(l, i ? TC(TEXT_MUTED) : TC(TEXT_PRIMARY), 0);
    }
    indic_row_fit(r, t[0], t[1]);
    return r;
}
static int pill(lv_obj_t *r, const char *s, lv_event_cb_t cb, void *data, const char *action){
    lv_obj_t *b = button(r, s, 1, 28, cb, data, action);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_ext_click_area(b, 10);
    return lv_obj_get_style_width(b, 0) + 12;
}
static int width_of(const char *s){
    lv_point_t p;
    lv_text_get_size(&p, s, TF(UI_14), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return p.x + 24 + 12;
}
static lv_obj_t *page_list(void){
    int y = 0, up = updates(); char s[TEXT * 2 + 64];
    lv_obj_t *title = ui_header_cb(g_root, "App Store", back_cb);
    lv_obj_t *l = g_scroll = box(g_root, 37, 72, 286, 272);           /* the glass below it is for the Home swipe */
    lv_obj_set_style_pad_bottom(l, 54, 0);                   /* the last row scrolls clear of the round edge */
    lv_obj_set_scroll_dir(l, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(l, LV_SCROLLBAR_MODE_OFF);
    if(up > 1){
        size_t n = 0;
        for(int i = 0; i < g_n && n < 200; i++) if(flag(&A[i], "update")) n += (size_t)snprintf(s + n, sizeof s - n, "%s%.120s", n ? ", " : "", name(&A[i]));
        char many[96]; snprintf(many, sizeof many, tr("%d updates"), up);
        lv_obj_t *r = row(l, y, LV_SYMBOL_DOWNLOAD, TF(UI_20), many, s, width_of(tr("Update all")));
        lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
        pill(r, tr("Update all"), all_cb, NULL, "store.update_all");
        y += 60;
    }
    for(int turn = 0; turn < 2; turn++) for(int i = 0; i < g_n; i++){           /* updates first */
        const app_t *a = &A[i]; void *data = (void *)(intptr_t)i;
        int new = flag(a, "update"), on = *text(a, "installed") != 0;
        if(new == turn) continue;
        if(new) snprintf(s, sizeof s, tr("%s to %s"), text(a, "installed"), text(a, "version"));
        else {
            const char *by = text(a, "author");
            snprintf(s, sizeof s, "%s%s%s", by, *by ? ", " : "", on ? text(a, "installed") : text(a, "version"));
        }
        lv_obj_t *r = row(l, y, icon(a), TF(ICON_20), name(a), s, new ? width_of(tr("Update")) : on ? 32 : 0);
        const pic_t *p = picture_of(a);
        if(p){                                                /* its own picture in place of the glyph */
            lv_obj_t *o = lv_image_create(r);
            lv_image_set_src(o, &p->small);
            lv_obj_align(o, LV_ALIGN_LEFT_MID, 6, 0);
            lv_obj_delete(lv_obj_get_child(r, 0));
            lv_obj_move_to_index(o, 0);
        }
        ui_on(r, row_cb, LV_EVENT_CLICKED, data, "store.row", UI_CORE);
        if(new) pill(r, tr("Update"), pill_cb, data, "store.update");
        else if(on){
            lv_obj_t *c = lv_label_create(r);
            kit_tag(c, KIT_ICON);
            int bad = flag(a, "broken") || flag(a, "stopped");
            lv_label_set_text(c, bad ? LV_SYMBOL_WARNING : LV_SYMBOL_OK);
            lv_obj_set_style_text_font(c, TF(UI_18), 0);
            lv_obj_set_style_text_color(c, bad ? TC(STATUS_WARNING) : TC(STATUS_SUCCESS), 0);
            lv_obj_align(c, LV_ALIGN_RIGHT_MID, -12, 0);
        }
        y += 60;
    }
    if(!g_n){
        lv_obj_t *t = say(l, tr("No apps yet"), TF(UI_16), TC(TEXT_MUTED), 0);
        lv_obj_set_pos(t, 15, 90);
    }
    lv_obj_update_layout(l);
    lv_obj_scroll_to_y(l, g_list_y, LV_ANIM_OFF);
    return title;
}
static void page_app(void){
    const app_t *a = find(g_id); char s[TEXT * 2 + 64], size[32];
    lv_obj_t *c = column(0);
    int on = *text(a, "installed") != 0, new = flag(a, "update"), stopped = flag(a, "stopped"), broken = flag(a, "broken");
    int news = new && *text(a, "whats_new"), summary = *text(a, "summary") != 0;
    const pic_t *p = picture_of(a);
    if(p) lv_image_set_src(lv_image_create(c), &p->big);
    else picture(c, icon(a), TF(ICON_28), ui_current_accent());
    say(c, name(a), TF(USER_20), TC(TEXT_PRIMARY), 0);
    if(*text(a, "author")){ snprintf(s, sizeof s, tr("by %s"), text(a, "author")); say(c, s, TF(USER_14), TC(TEXT_PRIMARY), -2); }
    if(new) snprintf(s, sizeof s, tr("Version %s to %s"), text(a, "installed"), text(a, "version"));
    else snprintf(s, sizeof s, tr("Version %s"), on ? text(a, "installed") : text(a, "version"));
    say(c, s, TF(UI_14), TC(TEXT_MUTED), -2);
    if(news){
        snprintf(s, sizeof s, tr("New: %s"), text(a, "whats_new"));
        say(c, s, TF(USER_14), TC(TEXT_PRIMARY), 8);
        if(!strcmp(text(a, "category"), "game")) say(c, tr("Your saved games stay."), TF(UI_14), TC(TEXT_MUTED), 0);
    } else if(summary) say(c, text(a, "summary"), TF(USER_14), TC(TEXT_PRIMARY), 8);
    const char *bad = stopped ? "The store has stopped this app" : broken ? "This app is damaged" :
                      flag(a, "unlisted") ? "No longer in the store" : flag(a, "other_firmware") && !on ? "Not for this firmware" : NULL;
    if(bad) say(c, tr(bad), TF(UI_14), TC(STATUS_WARNING), 0);
    else if(*text(a, "store")){                              /* from a store the user added */
        say(c, text(a, "store"), TF(USER_14), TC(TEXT_MUTED), 0);
        say(c, tr("Not checked by diskOS"), TF(UI_14), TC(STATUS_WARNING), -4);
    }
    else if(g_official && !new) say(c, tr("Checked by diskOS"), TF(UI_14), TC(STATUS_SUCCESS), 0);
    if(flag(a, "own_sound") && !new) say(c, tr("Pauses your music"), TF(UI_14), TC(TEXT_MUTED), -4);
    megabytes(size, sizeof size, wire_int(a->line, "size"));
    lv_obj_t *b = NULL;
    if(new || ((!on || broken) && !stopped && !flag(a, "unlisted") && !flag(a, "other_firmware"))){
        snprintf(s, sizeof s, tr("%s, %s MB"), tr(new ? "Update" : "Get"), size);
        b = button(c, s, 1, 44, new ? update_cb : get_cb, NULL, "store.get");
        lv_obj_set_style_margin_top(b, 8, 0);
    }
    if(on) lv_obj_set_style_margin_top(button(c, tr("Remove"), 0, 44, remove_cb, NULL, "store.remove"), b ? 4 : 8, 0);
    if(news && summary) say(c, text(a, "summary"), TF(USER_14), TC(TEXT_PRIMARY), 12);
    if(*text(a, "about")) say(c, text(a, "about"), TF(USER_14), TC(TEXT_SECONDARY), 12);
    if(*text(a, "licence")) say(c, text(a, "licence"), TF(UI_12), TC(TEXT_MUTED), 8);
    lv_obj_t *title = ui_header_cb(g_root, "", back_cb);
    lv_obj_add_flag(title, LV_OBJ_FLAG_HIDDEN); kit_keep(title);   /* the page starts with the picture and the name */
}
static void progress(long long done, long long total, int final){
    char now[32], all[32], s[128];
    if(!g_bar || total <= 0) return;
    if(done > total) done = total;
    lv_obj_remove_flag(g_bar, LV_OBJ_FLAG_HIDDEN);
    lv_bar_set_value(g_bar, (int)(done * 1000 / total), LV_ANIM_OFF);
    megabytes(now, sizeof now, done); megabytes(all, sizeof all, total);
    snprintf(s, sizeof s, tr("%s of %s MB"), now, all);
    lv_label_set_text(g_amount, s);
    if(final) lv_obj_add_flag(g_cancel, LV_OBJ_FLAG_HIDDEN);
}
static void page_job(void){
    static const char *const doing[] = { N_("Getting %s"), N_("Updating %s"), N_("Removing %s") };
    lv_obj_t *c = column(1); char s[TEXT + 64];
    snprintf(s, sizeof s, tr(doing[g_job]), name(find(g_job_id)));
    say(c, s, TF(USER_20), TC(TEXT_PRIMARY), 0);
    if(g_job == REMOVE) return;
    g_amount = say(c, tr("Checking..."), TF(UI_14), TC(TEXT_MUTED), 0);
    g_bar = lv_bar_create(c);
    lv_obj_remove_style_all(g_bar);
    lv_obj_set_size(g_bar, 200, 8);
    lv_obj_set_style_margin_ver(g_bar, 12, 0);
    lv_obj_set_style_radius(g_bar, 4, 0); lv_obj_set_style_radius(g_bar, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(g_bar, LV_OPA_COVER, 0); lv_obj_set_style_bg_opa(g_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(g_bar, TC(SURFACE_RAISED), 0);
    lv_obj_set_style_bg_color(g_bar, ui_current_accent(), LV_PART_INDICATOR);
    lv_bar_set_range(g_bar, 0, 1000);
    g_cancel = button(c, tr("Cancel"), 0, 44, cancel_cb, NULL, "store.cancel");
}
/* Plain words for a result (storewire.h). "space" has a %s for the MB. */
static const char *reason(const char *result, int job){
    static const struct { const char *result, *text; } why[] = {
        { "offline",  N_("No Wi-Fi") },
        { "network",  N_("Couldn't reach the store.") },
        { "clock",    N_("The date is wrong. Set it in Settings.") },
        { "store",    N_("The store could not be checked.") },
        { "newer",    N_("Update diskOS to use this store.") },
        { "damaged",  N_("The download was damaged.") },
        { "card",     N_("SD card is not ready") },
        { "stopped",  N_("The store has stopped this app") },
        { "firmware", N_("Not for this firmware") },
    };
    if(job && g_need > 0 && !strcmp(result, "space")) return N_("The SD card needs %s MB more.");
    for(size_t i = 0; i < sizeof why / sizeof *why; i++) if(!strcmp(result, why[i].result)) return why[i].text;
    return N_("Something went wrong.");
}
static void page_error(void){
    static const char *const failed[] = { N_("%s wasn't installed"), N_("%s wasn't updated"), N_("%s wasn't removed") };
    const app_t *a = find(g_job_id); char s[TEXT + 64], mb[32];
    const char *t = reason(g_why, g_job_id[0]);
    lv_obj_t *c = column(1);
    picture(c, LV_SYMBOL_WARNING, TF(UI_28), ui_current_accent());
    if(g_job_id[0]){
        snprintf(s, sizeof s, tr(failed[g_job]), name(a));
        say(c, s, TF(USER_18), TC(TEXT_PRIMARY), 4);
    }
    megabytes(mb, sizeof mb, g_need);
    snprintf(s, sizeof s, tr(t), mb);                        /* only the one for space uses it */
    say(c, s, TF(UI_14), TC(TEXT_PRIMARY), 4);
    if(g_job_id[0] && g_job != REMOVE && *text(a, "installed") && !flag(a, "broken")){
        snprintf(s, sizeof s, tr("You still have version %s."), text(a, "installed"));
        say(c, s, TF(UI_14), TC(TEXT_PRIMARY), -2);
    }
    lv_obj_t *r = box(c, 0, 0, 300, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(r, 10, 0);
    lv_obj_set_style_margin_top(r, 12, 0);
    lv_obj_set_style_pad_bottom(r, 4, 0);                    /* a theme may draw a little below its buttons */
    button(r, tr("Close"), 0, 44, close_cb, NULL, "store.close");
    button(r, tr("Try again"), 1, 44, again_cb, NULL, "store.again");
}
static void show(page_t page){
    if(g_page == P_LIST && g_scroll) g_list_y = lv_obj_get_scroll_y(g_scroll);
    dialog_close();
    if(g_root) lv_obj_delete_async(g_root);                  /* this can be a tap on something in it */
    g_scroll = g_bar = g_amount = g_cancel = NULL;
    g_page = page; g_stale = 0;
    g_root = box(lv_screen_active(), 0, 0, 360, 360);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(g_root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_t *title = NULL;
    if(page == P_LOAD){
        title = ui_header_cb(g_root, "App Store", back_cb);
        lv_obj_center(say(g_root, tr("Checking..."), TF(UI_16), TC(TEXT_MUTED), 0));
    }
    else if(page == P_LIST) title = page_list();
    else if(page == P_APP) page_app();
    else if(page == P_JOB) page_job();
    else page_error();
    kit_pass(g_root);
    if(page == P_LOAD || page == P_LIST || (page == P_ERROR && !g_job_id[0])) add_sign(title);    /* after the theme has set the title */
}

/* ---- in and out ---- */
void storeapp_start(void (*send)(const char *), void (*leave)(void)){
    g_send = send; g_leave = leave;
    g_list_y = g_all = g_job_id[0] = 0;
    reload();
}
void storeapp_back(void){
    if(g_dialog) keep_app();
    else if(g_page == P_APP) show(P_LIST);
    else if(g_page == P_ERROR && g_job_id[0]) after_job();
    else if(g_page != P_JOB) g_leave();
}
void storeapp_home(void){
    if(g_dialog || g_page == P_JOB) return;
    g_send("home");
    g_leave();
}
int storeapp_scrolls_at(lv_point_t p){
    if(!g_scroll || (lv_obj_get_scroll_top(g_scroll) <= 0 && lv_obj_get_scroll_bottom(g_scroll) <= 0)) return 0;
    lv_area_t a; lv_obj_get_coords(g_scroll, &a);
    return p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2;
}
static void result(const char *word){
    snprintf(g_why, sizeof g_why, "%s", word);
    g_all = 0;
    show(P_ERROR);
}
void storeapp_line(char *line){
    char s[40];
    if(wire_is(line, "list")){
        list_begins(wire_int(line, "official") == 1);
    } else if(wire_is(line, "app")) keep(line);
    else if(wire_is(line, "icon")) keep_picture(line);
    else if(wire_is(line, "gone")){ if(wire_text(line, "id", s, sizeof s)) drop(s); }
    else if(wire_is(line, "end")){
        if(!wire_text(line, "result", s, sizeof s)) return;
        list_whole();
        if(g_page == P_JOB || g_page == P_ERROR) return;     /* it is read again when that is over */
        int ok = !strcmp(s, "ok") || !strcmp(s, "saved") || !strcmp(s, "cancelled");
        if(!ok && !g_filled){ g_job_id[0] = 0; result(s); return; }
        if(!ok){                                             /* the list we had is still shown */
            char of[128], b[400];
            if(wire_text(line, "store", of, sizeof of) && js_text_ok(of)){ snprintf(b, sizeof b, "%s: %s", of, reason(s, 0)); ui_toast(b); }
            else ui_toast(reason(s, 0));
        }
        if(g_page == P_LOAD || g_page == P_LIST) show(P_LIST);
        else if(!find(g_id)) show(P_LIST);
        else if(g_page == P_APP && g_dialog) g_stale = 1;
        else if(g_page == P_APP) show(P_APP);
    } else if(wire_is(line, "progress")){
        if(g_page == P_JOB && wire_text(line, "id", s, sizeof s) && !strcmp(s, g_job_id))
            progress(wire_int(line, "done"), wire_int(line, "total"), wire_int(line, "final") == 1);
    } else if(wire_is(line, "done")){
        if(g_page != P_JOB || !wire_text(line, "id", s, sizeof s) || strcmp(s, g_job_id) || !wire_text(line, "result", s, sizeof s)) return;
        g_need = wire_int(line, "need");
        if(!strcmp(s, "ok")){ if(!g_all || !next_update()) after_job(); }
        else if(!strcmp(s, "cancelled")) after_job();
        else result(s);
    }
}
