/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "screens.h"
#include "touch_scroll.h"
#include "i18n.h"
#include "theme.h"
#include "theme_kit.h"
#include "ui_dialog.h"
#include "anim.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include "appicon.h"
#include "cardapps.h"
#include "custom_saver_overlay.h"
#include "sdio.h"
#include "storelink.h"

/* Homebrew app launcher. Lists /usr/data/apps/<name>/ entries; each may carry an
 * app.conf ("name=...", "exec=..."), else defaults to dir name + .../app. Tapping
 * a row asks main.c to fork/exec it (app owns fb0 + touch while running). */

#define APPS_DIR "/usr/data/apps"
#define MAX_APPS (24 + CAPP_MAX)

LV_FONT_DECLARE(font_icons_28)          /* FontAwesome 28px: play-mode + app-tile glyphs */
#define LFM_ICON "\xEF\x88\x82"         /* f202 lastfm    -> Last.fm */
#define STORE_ICON "\xEF\x95\x8E"       /* f54e store */
#define GAME_ICON "\xEF\x84\x9B"        /* f11b gamepad */
#define TOOL_ICON "\xEF\x82\xAD"        /* f0ad wrench */
/* Settings/File reuse LV_SYMBOL_SETTINGS (f013) / LV_SYMBOL_FILE (f15b), now in this font */

typedef struct { char name[320]; char exec[528]; const lv_image_dsc_t *picture; } app_t;
static app_t g_apps[MAX_APPS];
static int g_napps;
static lv_obj_t *g_list;

static void scan_apps(void){
    g_napps = 0;
    DIR *d = opendir(APPS_DIR);
    if(!d) return;
    struct dirent *de;
    while((de = readdir(d)) && g_napps < MAX_APPS){
        if(de->d_name[0] == '.') continue;
        app_t *a = &g_apps[g_napps];
        a->picture = NULL;
        snprintf(a->name, sizeof a->name, "%s", de->d_name);
        snprintf(a->exec, sizeof a->exec, APPS_DIR "/%s/app", de->d_name);
        char conf[320]; snprintf(conf, sizeof conf, APPS_DIR "/%s/app.conf", de->d_name);
        FILE *f = fopen(conf, "r");
        if(f){
            char line[320];
            while(fgets(line, sizeof line, f)){
                char *nl = strpbrk(line, "\r\n"); if(nl) *nl = 0;   /* strip CRLF too (Windows-edited app.conf) */
                if(!strncmp(line, "name=", 5)) snprintf(a->name, sizeof a->name, "%s", line+5);
                else if(!strncmp(line, "exec=", 5)) snprintf(a->exec, sizeof a->exec, "%s", line+5);
            }
            fclose(f);
        }
        g_napps++;
    }
    closedir(d);
}

/* The pictures of the apps on the card, read once: a list, because an app may come, go or change. Only while no tile shows one. */
#define PIC_PX 40                            /* on a tile */
typedef struct pic { struct pic *next; char path[512]; off_t size; time_t at; int used; lv_image_dsc_t d; unsigned char px[PIC_PX * PIC_PX * 4]; } pic_t;
static pic_t *g_pics;
static const lv_image_dsc_t *picture_of(const capp_t *a){
    const char *s = strrchr(a->path, '/'); struct stat st; pic_t *p;
    if(!a->icon[0] || !s || strncmp(a->icon, a->path, (size_t)(s - a->path) + 1) || stat(a->icon, &st)) return NULL;   /* its own folder only */
    for(p = g_pics; p; p = p->next) if(!strcmp(p->path, a->icon) && p->size == st.st_size && p->at == st.st_mtime) break;
    if(!p && (p = calloc(1, sizeof *p))){
        snprintf(p->path, sizeof p->path, "%s", a->icon);
        p->size = st.st_size; p->at = st.st_mtime;
        if(!appicon_read(p->path, PIC_PX, p->px)) p->d = (lv_image_dsc_t){ .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888,
            .w = PIC_PX, .h = PIC_PX, .stride = PIC_PX * 4 }, .data_size = sizeof p->px, .data = p->px };
        p->next = g_pics; g_pics = p;
    }
    if(!p) return NULL;
    p->used = 1;
    return p->d.data ? &p->d : NULL;
}
static void pictures_sweep(void){                            /* what no app has any more */
    for(pic_t **at = &g_pics, *p; (p = *at); ){
        if(p->used){ p->used = 0; at = &p->next; continue; }
        *at = p->next;
        lv_image_cache_drop(&p->d);
        free(p);
    }
}

/* Apps on the SD card that are in the installed list and really there. */
static void scan_card(void){
    capp_t *v = malloc(sizeof *v * CAPP_MAX);
    int n = v && sd_io_begin() ? capp_list(v, CAPP_MAX) : -2;
    for(int i = 0; i < n && g_napps < MAX_APPS; i++){
        app_t *a = &g_apps[g_napps];
        char *s = strrchr(v[i].path, '/');
        if(!s) continue;
        *s = 0;
        snprintf(a->name, sizeof a->name, "%s", v[i].name);
        snprintf(a->exec, sizeof a->exec, "%s/app.json", v[i].path);
        a->picture = NULL;
        if(!access(a->exec, F_OK)){ a->picture = picture_of(&v[i]); g_napps++; }
    }
    if(n > -2){ pictures_sweep(); sd_io_end(); }
    free(v);
}
static const char *app_icon(const char *exec){
    char dir[512]; const char *s = strrchr(exec, '/');
    if(!s || strcmp(s, "/app.json")) return LV_SYMBOL_FILE;
    snprintf(dir, sizeof dir, "%.*s", (int)(s - exec), exec);
    int kind = storelink_kind(dir);
    return kind == 'g' ? GAME_ICON : kind == 't' ? TOOL_ICON : LV_SYMBOL_FILE;
}

/* ---- the order of the tiles: a key per line, saved when one was moved ---- */
#define ORDER_FILE "/usr/data/apps_order"
#define ORDER_MOST (2 * MAX_APPS)
typedef struct { char *text, *key[ORDER_MOST]; int n; } order_t;
static void order_read(order_t *o){                          /* free o->text */
    struct stat st; FILE *f = fopen(ORDER_FILE, "r");
    memset(o, 0, sizeof *o);
    if(!f) return;
    if(!fstat(fileno(f), &st) && st.st_size > 0 && st.st_size < 65536 && (o->text = calloc(1, (size_t)st.st_size + 1)) &&
       fread(o->text, 1, (size_t)st.st_size, f) == (size_t)st.st_size)
        for(char *save, *s = strtok_r(o->text, "\n", &save); s && o->n < ORDER_MOST; s = strtok_r(NULL, "\n", &save)) o->key[o->n++] = s;
    fclose(f);
}
static lv_obj_t *tile_of(const char *key){
    for(uint32_t i = 0; i < lv_obj_get_child_count(g_list); i++){
        lv_obj_t *o = lv_obj_get_child(g_list, (int32_t)i);
        const char *k = lv_obj_get_user_data(o);
        if(k && !strcmp(k, key)) return o;
    }
    return NULL;
}
static void order_apply(void){                               /* tiles it does not know stay behind the others */
    order_t o; int at = 0;
    order_read(&o);
    for(int i = 0; i < o.n; i++){
        lv_obj_t *t = tile_of(o.key[i]);
        if(t && (int)lv_obj_get_index(t) >= at) lv_obj_move_to_index(t, at++);
    }
    free(o.text);
}
static void order_save(void){                                /* an app that is not here now (another card) keeps its place */
    order_t o; uint32_t next = 0, n = lv_obj_get_child_count(g_list);
    order_read(&o);
    int gone = ORDER_MOST - (int)n;                          /* room for those not here, so that every app here is read again */
    FILE *f = fopen(ORDER_FILE ".new", "w");
    if(f){
        for(int i = 0; i < o.n; i++){
            int here = tile_of(o.key[i]) != NULL;
            if(!here && gone-- <= 0) continue;
            const char *k = !here ? o.key[i] : next < n ? lv_obj_get_user_data(lv_obj_get_child(g_list, (int32_t)next++)) : NULL;
            if(k && !strchr(k, '\n')) fprintf(f, "%s\n", k);
        }
        while(next < n){
            const char *k = lv_obj_get_user_data(lv_obj_get_child(g_list, (int32_t)next++));
            if(k && !strchr(k, '\n')) fprintf(f, "%s\n", k);
        }
        int bad = fflush(f) || fsync(fileno(f)) || ferror(f);
        if(fclose(f) || bad || rename(ORDER_FILE ".new", ORDER_FILE)){ unlink(ORDER_FILE ".new"); ui_toast("Something went wrong."); }
    } else ui_toast("Something went wrong.");
    free(o.text);
}

/* ---- held: the tile follows the finger; let go where it was, an app asks what to do with it ---- */
#define MOVE_FROM 8                          /* px: less is a finger that only holds */
#define EDGE 30                              /* px at the top and bottom of the list where it scrolls */
static struct { lv_obj_t *tile; lv_indev_t *in; lv_point_t from; int dx, dy, moved, again; lv_timer_t *timer; uint32_t over; int held; } M;
static void tile_question(int i);
static int held(void){ return M.held; }                       /* LVGL sends CLICKED after a hold too */
int apps_moving(void){ return M.tile || (M.over && lv_tick_elaps(M.over) < 200); }
static void move_step(void){
    lv_point_t p; lv_area_t a, l;
    if(!M.tile || !M.in) return;
    lv_indev_get_point(M.in, &p);
    if(!M.moved && LV_ABS(p.x - M.from.x) < MOVE_FROM && LV_ABS(p.y - M.from.y) < MOVE_FROM) return;
    M.moved = 1;
    lv_obj_get_coords(g_list, &l);
    if(p.y > l.y2 - EDGE && lv_obj_get_scroll_bottom(g_list) > 0) lv_obj_scroll_by(g_list, 0, -LV_MIN(6, lv_obj_get_scroll_bottom(g_list)), LV_ANIM_OFF);
    else if(p.y < l.y1 + EDGE && lv_obj_get_scroll_top(g_list) > 0) lv_obj_scroll_by(g_list, 0, LV_MIN(6, lv_obj_get_scroll_top(g_list)), LV_ANIM_OFF);
    for(uint32_t i = 0; i < lv_obj_get_child_count(g_list); i++){
        lv_obj_t *o = lv_obj_get_child(g_list, (int32_t)i);
        lv_obj_get_coords(o, &a);
        if(o == M.tile || p.x < a.x1 || p.x > a.x2 || p.y < a.y1 || p.y > a.y2) continue;
        lv_obj_move_to_index(M.tile, (int32_t)i);
        lv_obj_update_layout(g_list);
        break;
    }
    lv_obj_get_coords(M.tile, &a);
    int x = p.x - M.dx - (a.x1 - lv_obj_get_style_translate_x(M.tile, 0)), y = p.y - M.dy - (a.y1 - lv_obj_get_style_translate_y(M.tile, 0));
    lv_obj_set_style_translate_x(M.tile, x, 0); lv_obj_set_style_translate_y(M.tile, y, 0);
    lv_obj_update_layout(g_list);
}
static void move_tick(lv_timer_t *t){ (void)t; move_step(); }
static void move_done(void *x){ (void)x; apps_reload(); }
static void move_end(int keep){
    lv_obj_t *t = M.tile;
    if(!t) return;
    lv_timer_delete(M.timer);
    M.tile = NULL; M.in = NULL; M.timer = NULL; M.over = lv_tick_get() | 1;
    lv_obj_add_flag(g_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(t, LV_OPA_TRANSP, 0);
    if(M.moved && keep) order_save();
    if(M.moved || M.again) lv_async_call(move_done, NULL);      /* not from inside the tile's own event */
    M.again = 0;
}
static void tile_hold_cb(lv_event_t *e){
    lv_obj_t *t = lv_event_get_current_target(e); lv_area_t a;
    if(M.tile) return;
    memset(&M, 0, sizeof M);
    M.tile = t; M.in = lv_indev_active(); M.held = 1;
    if(M.in) lv_indev_get_point(M.in, &M.from);
    lv_obj_get_coords(t, &a);
    M.dx = M.from.x - a.x1; M.dy = M.from.y - a.y1;
    lv_obj_remove_flag(g_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(t, TC(SURFACE_PRESSED), 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    M.timer = lv_timer_create(move_tick, 30, NULL);
}
static void tile_touch_cb(lv_event_t *e){
    lv_event_code_t c = lv_event_get_code(e);
    if(c == LV_EVENT_PRESSED) M.held = 0;
    if(!M.tile || lv_event_get_current_target(e) != M.tile) return;
    if(c == LV_EVENT_PRESSING) move_step();
    else if(c == LV_EVENT_DELETE){ lv_timer_delete(M.timer); M.tile = NULL; M.timer = NULL; }     /* the whole page goes */
    else if(c == LV_EVENT_PRESS_LOST) move_end(0);
    else if(c == LV_EVENT_RELEASED){
        const char *key = lv_obj_get_user_data(M.tile);
        int moved = M.moved;
        move_end(1);
        for(int i = 0; !moved && i < g_napps; i++) if(key == g_apps[i].exec){ tile_question(i); break; }
    }
}

static void store_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED && !held()) app_launch(STORELINK_EXEC); }
static void app_row_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED || held()) return;
    int i = (int)(uintptr_t)lv_event_get_user_data(e);
    if(i>=0 && i<g_napps) app_launch(g_apps[i].exec);
}
/* Held: an app that runs in the background can be stopped without opening it. */
static lv_obj_t *g_stop_modal; static char g_stop_exec[sizeof g_apps[0].exec];
static void stop_close(void){ if(g_stop_modal){ lv_obj_delete_async(g_stop_modal); g_stop_modal = NULL; } }
static void stop_cancel_cb(lv_event_t *e){ if(lv_event_get_code(e) == LV_EVENT_CLICKED) stop_close(); }
static void stop_open_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED || !g_stop_modal) return;
    stop_close();
    app_launch(g_stop_exec);
}
static void stop_stop_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED || !g_stop_modal) return;
    stop_close();
    capp_bg_stop(g_stop_exec, lv_tick_get());   /* the tile is drawn again when it has ended */
}

/* ---- apps copied to the card by hand: Add App, and Remove when the tile is held ---- */
static capp_t g_ask;                                         /* the one a dialog is about */
static lv_obj_t *g_add;                                      /* the Add App list */
static capp_t *g_found; static int g_nfound;

static ui_dialog_t ask_begin(const char *title){
    ui_dialog_cfg_t cfg = { .width = 284, .margin = 4, .scrim = 1, .actions = 1, .fit_width = 1 };
    stop_close();
    ui_dialog_t d = ui_dialog_create(lv_layer_top(), &cfg);
    g_stop_modal = d.scrim;
    ui_on(g_stop_modal, stop_cancel_cb, LV_EVENT_CLICKED, NULL, "apps.ask_cancel", UI_CORE);    /* tap outside = cancel */
    lv_obj_t *t = ui_dialog_label(&d, title);
    lv_obj_set_style_text_font(t, TF(USER_18), 0);
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    return d;
}
static void ask_line(ui_dialog_t *d, const char *s, theme_font_role_t font, lv_color_t c){
    lv_obj_t *l = ui_dialog_label(d, s);
    lv_obj_set_style_text_font(l, theme_font(font), 0);
    lv_obj_set_style_text_color(l, c, 0);
}
static void ask_maker(ui_dialog_t *d){                       /* who made it and which version; said too when it is not known */
    char s[2 * CAPP_TEXT + 64];
    int who = g_ask.author[0] != 0, which = g_ask.version[0] != 0;
    if(who && which) snprintf(s, sizeof s, tr("by %s, version %s"), g_ask.author, g_ask.version);
    else if(who) snprintf(s, sizeof s, tr("by %s"), g_ask.author);
    else snprintf(s, sizeof s, "%s", tr(which ? "Unknown author" : "Unknown author, no version"));
    ask_line(d, s, THEME_FONT_USER_14, who ? TC(TEXT_SECONDARY) : TC(ACCENT_EMPHASIS));
    if(who == which) return;
    if(which) snprintf(s, sizeof s, tr("Version %s"), g_ask.version);
    ask_line(d, which ? s : tr("No version"), THEME_FONT_USER_14, which ? TC(TEXT_SECONDARY) : TC(ACCENT_EMPHASIS));
}
static int ask_read(const char *json){                       /* g_ask is what is on the card now: 1 = copied by hand, 2 = from a store */
    char dir[sizeof g_ask.path]; const char *s = strrchr(json, '/');
    if(!s || strcmp(s, "/app.json") || snprintf(dir, sizeof dir, "%.*s", (int)(s - json), json) >= (int)sizeof dir || !sd_io_begin()) return 0;
    int from = capp_read(json, &g_ask) != CAPP_OK ? 0 : capp_by_hand(dir) ? 1 : 2;
    sd_io_end();
    return from;
}
static void where(const char *path, char *out, size_t cap){  /* "Apps/doom" */
    const char *from = strncmp(path, CAPP_CARD, sizeof CAPP_CARD - 1) ? path : path + sizeof CAPP_CARD - 1, *end = strrchr(from, '/');
    snprintf(out, cap, "%.*s", end ? (int)(end - from) : (int)strlen(from), from);
}
static void remove_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED || !g_stop_modal) return;
    stop_close();
    if(capp_list_remove(g_ask.path)) ui_toast("Something went wrong.");
    apps_reload();
}
static void to_store_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED || !g_stop_modal) return;
    stop_close();
    app_launch(STORELINK_EXEC);
}
static int hold_ask(const char *json){
    char s[sizeof g_ask.path];
    int from = ask_read(json);
    if(!from) return 0;
    ui_dialog_t d = ask_begin(g_ask.name);
    ask_maker(&d);
    snprintf(g_stop_exec, sizeof g_stop_exec, "%s", json);
    if(from == 1){
        where(g_ask.path, s, sizeof s);
        ask_line(&d, s, THEME_FONT_USER_14, TC(TEXT_MUTED));
        ask_line(&d, tr("The files stay on the card."), THEME_FONT_UI_14, TC(TEXT_MUTED));
        ui_dialog_button(&d, tr("Remove"), THEME_CLR_TEXT_SECONDARY, remove_cb, "apps.remove");
    } else if(storelink_exists())                            /* the store removes what it brought */
        ui_dialog_button(&d, tr("App Store"), THEME_CLR_TEXT_SECONDARY, to_store_cb, "apps.to_store");
    ui_dialog_button(&d, tr("Open app"), THEME_CLR_ACCENT_EMPHASIS, stop_open_cb, "apps.remove_open");
    ui_dialog_finalize(&d);
    return 1;
}
static void add_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED || !g_stop_modal) return;
    stop_close();
    if(capp_list_add(&g_ask)){ ui_toast("Couldn't add - try again"); return; }
    apps_reload();
    screen_back();
    for(int i = 0; i < g_napps; i++){                        /* its tile is in sight when the page comes back */
        size_t n = strlen(g_apps[i].exec) - strlen("app.json");
        if(strncmp(g_apps[i].exec, g_ask.path, n) || strchr(g_ask.path + n, '/')) continue;
        lv_obj_t *t = tile_of(g_apps[i].exec);
        lv_obj_update_layout(g_list);
        if(t) lv_obj_scroll_to_view(t, LV_ANIM_OFF);
        break;
    }
}
static void found_cb(lv_event_t *e){
    int i = (int)(uintptr_t)lv_event_get_user_data(e);
    char s[sizeof g_ask.path + 16];
    if(lv_event_get_code(e) != LV_EVENT_CLICKED || i < 0 || i >= g_nfound) return;
    where(g_found[i].path, s, sizeof s - 16);
    char json[sizeof s + sizeof CAPP_CARD + sizeof "/app.json"];
    snprintf(json, sizeof json, CAPP_CARD "%s/app.json", s);
    if(ask_read(json) != 1){ ui_toast("Couldn't add - try again"); return; }
    snprintf(s, sizeof s, tr("Add %s?"), g_ask.name);
    ui_dialog_t d = ask_begin(g_ask.silent ? s : g_ask.name);
    ask_maker(&d);
    if(!g_ask.silent){                                       /* it may open the sound output, which the player holds */
        ask_line(&d, tr("diskOS can't open apps with sound yet."), THEME_FONT_UI_14, TC(TEXT_PRIMARY));
        ui_dialog_button(&d, tr("OK"), THEME_CLR_ACCENT_EMPHASIS, stop_cancel_cb, "apps.sound_ok");
    } else {
        ask_line(&d, tr("Only add apps you trust."), THEME_FONT_UI_14, TC(ACCENT_EMPHASIS));   /* first: a longer text may need a scroll */
        ask_line(&d, tr("Apps get full control of your Disc. diskOS hasn't checked this one. A bad app can damage the Disc or read your Wi-Fi password."), THEME_FONT_UI_14, TC(TEXT_PRIMARY));
        ui_dialog_button(&d, tr("Cancel"), THEME_CLR_TEXT_SECONDARY, stop_cancel_cb, "apps.add_cancel");
        ui_dialog_button(&d, tr("Add"), THEME_CLR_ACCENT_EMPHASIS, add_cb, "apps.add");
    }
    ui_dialog_finalize(&d);
}
static lv_obj_t *add_text(const char *s, theme_font_role_t font, lv_color_t c){
    lv_obj_t *l = lv_label_create(g_add);
    lv_label_set_text(l, s);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, 244);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(l, theme_font(font), 0);
    lv_obj_set_style_text_color(l, c, 0);
    return l;
}
static void found_row(int i){
    char s[sizeof g_found[i].path];
    lv_obj_t *r = lv_button_create(g_add);
    kit_tag(r, KIT_ROW);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 268, 58);
    lv_obj_set_style_radius(r, 10, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    ui_on(r, found_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)i, "apps.found", UI_CORE);
    where(g_found[i].path, s, sizeof s);
    for(int k = 0; k < 2; k++){
        lv_obj_t *l = lv_label_create(r);
        lv_label_set_text(l, k ? s : g_found[i].name);
        lv_obj_set_pos(l, 14, k ? 32 : 8); lv_obj_set_width(l, 206); theme_label_one_line(l);
        lv_obj_set_style_text_font(l, k ? TF(USER_14) : TF(USER_16), 0);
        lv_obj_set_style_text_color(l, k ? TC(TEXT_MUTED) : TC(TEXT_PRIMARY), 0);
    }
    lv_obj_t *p = lv_label_create(r);
    lv_label_set_text(p, LV_SYMBOL_PLUS);
    lv_obj_set_style_text_font(p, TF(UI_20), 0);
    lv_obj_set_style_text_color(p, TC(ACCENT_EMPHASIS), 0);
    lv_obj_align(p, LV_ALIGN_RIGHT_MID, -14, 0);
}
void addapp_open(void){
    touch_scroll_model_reset(g_add);
    lv_obj_clean(g_add);
    free(g_found);
    g_found = malloc(sizeof *g_found * CAPP_MAX); g_nfound = 0;
    int n = -1, card = sd_io_begin();
    if(card){ if(g_found) n = capp_found(g_found, CAPP_MAX); sd_io_end(); }
    if(n > 0){
        capp_t *less = realloc(g_found, sizeof *g_found * (size_t)n);
        if(less) g_found = less;
        g_nfound = n;
        for(int i = 0; i < n; i++) found_row(i);
        add_text(tr("Apps found on the SD card"), THEME_FONT_UI_14, TC(TEXT_MUTED));
    } else {
        lv_obj_set_style_margin_top(add_text(LV_SYMBOL_SD_CARD, THEME_FONT_UI_28, TC(TEXT_SECONDARY)), 22, 0);
        add_text(tr(!card ? "No SD card" : n ? "Something went wrong." : "No new apps on the card"), THEME_FONT_UI_16, TC(TEXT_PRIMARY));
        if(!n) add_text(tr("Copy the app's folder into Apps on the SD card, then come back here."), THEME_FONT_UI_14, TC(TEXT_MUTED));
    }
    lv_obj_scroll_to_y(g_add, 0, LV_ANIM_OFF);
    screen_show(SCR_ADDAPP);
}
static void add_tile_cb(lv_event_t *e){ if(lv_event_get_code(e) == LV_EVENT_CLICKED && !held()) addapp_open(); }
void addapp_create(lv_obj_t *root){
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    ui_header(root, "Add App");
    g_add = lv_obj_create(root);
    lv_obj_remove_style_all(g_add);
    lv_obj_set_pos(g_add, 30, 72); lv_obj_set_size(g_add, 300, 272);
    lv_obj_set_style_pad_bottom(g_add, 44, 0);               /* the last line clears the round edge */
    lv_obj_set_flex_flow(g_add, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_add, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(g_add, 6, 0);
    lv_obj_set_scroll_dir(g_add, LV_DIR_VER);
    touch_scroll_attach(g_add);
    lv_obj_set_scrollbar_mode(g_add, LV_SCROLLBAR_MODE_OFF);
}

static void tile_question(int i){
    if(!capp_bg_running(g_apps[i].exec)){ (void)hold_ask(g_apps[i].exec); return; }
    stop_close();
    snprintf(g_stop_exec, sizeof g_stop_exec, "%s", g_apps[i].exec);
    ui_dialog_cfg_t cfg = { .width = 296, .margin = 4, .scrim = 1, .actions = 1, .fit_width = 1 };
    ui_dialog_t d = ui_dialog_create(lv_layer_top(), &cfg);
    g_stop_modal = d.scrim;
    ui_on(g_stop_modal, stop_cancel_cb, LV_EVENT_CLICKED, NULL, "apps.stop_cancel", UI_CORE);   /* tap outside = cancel */
    lv_obj_t *t = ui_dialog_label(&d, g_apps[i].name);
    lv_obj_set_style_text_font(t, TF(USER_16), 0);
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    lv_obj_t *s = ui_dialog_label(&d, tr("Running in the background"));
    lv_obj_set_style_text_font(s, TF(UI_14), 0);
    lv_obj_set_style_text_color(s, TC(TEXT_MUTED), 0);
    ui_dialog_button(&d, tr("Stop"), THEME_CLR_TEXT_SECONDARY, stop_stop_cb, "apps.stop");
    ui_dialog_button(&d, tr("Open app"), THEME_CLR_ACCENT_EMPHASIS, stop_open_cb, "apps.stop_open");
    ui_dialog_finalize(&d);
}
static void lastfm_row_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED && !held()) lastfm_open(); }
static void settings_row_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED && !held()) screen_show(SCR_SETTINGS); }

/* one app in the 3-wide grid (g_list is ROW_WRAP), without a tile behind it; three rows fit the round screen: a big glyph over a small caption */
static lv_obj_t *make_tile(const char *key, const char *icon, const lv_font_t *ifont, const char *name, lv_event_cb_t cb, void *ud){
    lv_obj_t *r = lv_button_create(g_list);
    lv_obj_set_user_data(r, (void *)key);                    /* for the saved order; first, so the theme keeps its own mark elsewhere */
    kit_tag(r, KIT_ICON_BUTTON);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 84, 78);
    lv_obj_set_style_radius(r, 14, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(r, 2);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(r, tile_touch_cb, LV_EVENT_ALL, NULL);
    ui_on(r, cb, LV_EVENT_CLICKED, ud, "apps.cb", UI_CORE);
    ui_on(r, tile_hold_cb, LV_EVENT_LONG_PRESSED, NULL, "apps.hold", UI_CORE);
    lv_obj_t *ic = lv_label_create(r);
    lv_label_set_text(ic, icon);
    lv_obj_set_style_text_font(ic, ifont, 0);
    lv_obj_set_style_text_color(ic, TC(TEXT_PRIMARY), 0);
    lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 13);
    lv_obj_t *l = lv_label_create(r);
    lv_label_set_text(l, name);   /* a tile name: a translated label or an app's own name */
    /* small enough for some eleven letters, smaller for a long name; other scripts are in the larger face only */
    const lv_font_t *face = custom_ov_font_covers(TF(UI_12), name) ? TF(UI_12) : TF(USER_14); lv_point_t w;
    lv_text_get_size(&w, name, face, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if(w.x > 80 && face == TF(UI_12) && custom_ov_font_covers(TF(UI_10), name)) face = TF(UI_10);
    lv_obj_set_style_text_font(l, face, 0);
    lv_obj_set_style_text_color(l, TC(TEXT_SECONDARY), 0);
    lv_obj_set_width(l, 80); lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    theme_label_one_line(l);
    lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -7);
    if(cb == app_row_cb){
        if(capp_bg_running(g_apps[(uintptr_t)ud].exec)){
            lv_obj_t *dot = lv_obj_create(r);
            lv_obj_remove_style_all(dot);
            lv_obj_set_size(dot, 10, 10); lv_obj_align(dot, LV_ALIGN_TOP_RIGHT, -7, 7);
            lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_radius(dot, 5, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0); lv_obj_set_style_bg_color(dot, TC(STATUS_SUCCESS), 0);
            kit_keep(dot);
        }
    }
    return r;
}
static void store_tile(void){
    lv_obj_t *r = make_tile("store", STORE_ICON, TF(ICON_28), tr("App Store"), store_cb, NULL);
    lv_obj_set_style_text_color(lv_obj_get_child(r, 0), ui_current_accent(), 0);
    int n = storelink_updates(); char s[8];
    if(!n) return;
    lv_obj_t *b = lv_obj_create(r), *l = lv_label_create(b);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 24, 24); lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -4, 3);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0); lv_obj_set_style_bg_color(b, ui_current_accent(), 0);
    snprintf(s, sizeof s, n > 9 ? "9+" : "%d", n);
    lv_label_set_text(l, s); lv_obj_center(l);
    lv_obj_set_style_text_font(l, TF(UI_14), 0); lv_obj_set_style_text_color(l, TC(ON_ACCENT), 0);
    kit_keep(b); kit_keep(l);
}

void apps_reload(void){
    if(!g_list) return;
    if(M.tile){ M.again = 1; return; }                       /* when the finger lets go */
    touch_scroll_model_reset(g_list);
    lv_obj_clean(g_list);
    scan_apps();
    scan_card();
    /* Weather is not a tile here anymore - it opens by tapping the home weather glance (glance->detail). */
    /* built-in: Last.fm scrobbling (the FA lastfm brand glyph) */
    make_tile("lastfm", LFM_ICON, TF(ICON_28), "Last.fm", lastfm_row_cb, NULL);
    if(storelink_exists()) store_tile();
    /* homebrew apps from /usr/data/apps, then those on the card */
    for(int i=0;i<g_napps;i++){
        lv_obj_t *r = make_tile(g_apps[i].exec, app_icon(g_apps[i].exec), TF(ICON_28), g_apps[i].name, app_row_cb, (void*)(uintptr_t)i);
        if(!g_apps[i].picture) continue;
        lv_obj_t *p = lv_image_create(r);                    /* its own picture in place of the glyph */
        lv_image_set_src(p, g_apps[i].picture);
        lv_obj_align(p, LV_ALIGN_TOP_MID, 0, 8);
        lv_obj_delete(lv_obj_get_child(r, 0));
        lv_obj_move_to_index(p, 0);
    }
    /* built-in: Settings */
    make_tile("settings", LV_SYMBOL_SETTINGS, TF(ICON_28), tr("Settings"), settings_row_cb, NULL);
    if(!storelink_exists()) make_tile("add", LV_SYMBOL_PLUS, TF(UI_28), tr("Add App"), add_tile_cb, NULL);     /* else: the sign in the store */
    order_apply();
    /* one row sits in the middle; more start at the top, or the first would be out of reach */
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, lv_obj_get_child_count(g_list) > 3 ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER);
}

void apps_prepare_landing(void){
    if(g_list && lv_obj_get_scroll_y(g_list)) lv_obj_scroll_to_y(g_list, 0, LV_ANIM_OFF);
}

void apps_create(lv_obj_t *root){
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    ui_header(root, "Apps");   /* shared standard header */

    g_list = lv_obj_create(root);
    lv_obj_remove_style_all(g_list);
    lv_obj_set_pos(g_list, 44, 72); lv_obj_set_size(g_list, 272, 254);
    lv_obj_set_style_pad_bottom(g_list, 44, 0);   /* bottom tile row scrolls clear of the round bezel */
    lv_obj_set_style_bg_opa(g_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_row(g_list, 4, 0);
    lv_obj_set_style_pad_column(g_list, 4, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_ROW_WRAP);   /* 3-wide tile grid (84px tiles + 4 gap) */
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_OFF);

    apps_reload();
}

lv_obj_t *apps_scroller(void){ return g_list; }
