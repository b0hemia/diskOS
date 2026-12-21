/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "touch_scroll.h"
#include "indic.h"
#include "rowpool.h"
#include "screens.h"
#include "theme.h"
#include "theme_kit.h"
#include "theme_engine.h"
#include "folderbrowser.h"
#include "books.h"
#include "musicdb.h"
#include "fwcaps.h"
#include "artcache.h"
#include <stdint.h>
#include <stddef.h>
#include "anim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "config.h"
#include "i18n.h"

#ifdef DISKOS_HOST
/* Outstanding allocations made by this translation unit. All realloc sizes here are positive. */
static int model_blocks;
static void *model_malloc(size_t n){
    void *p = malloc(n);
    if(p) model_blocks++;
    return p;
}
static void *model_calloc(size_t n, size_t size){
    void *p = calloc(n, size);
    if(p) model_blocks++;
    return p;
}
static void *model_realloc(void *old, size_t size){
    bool fresh = old == NULL;
    void *p = realloc(old, size);
    if(fresh && p) model_blocks++;
    return p;
}
static void model_free(void *p){
    if(p) model_blocks--;
    free(p);
}
#define malloc model_malloc
#define calloc model_calloc
#define realloc model_realloc
#define free model_free
#endif

enum { VIEW_MENU, VIEW_SONGS, VIEW_ALBUMS, VIEW_ARTISTS, VIEW_PLAYLISTS, VIEW_FAVS, VIEW_GENRES, VIEW_GROUP, VIEW_MOSTPLAYED, VIEW_RECENT, VIEW_HISTORY, VIEW_COUNT };
#define CAT_FOLDERS 1000   /* menu sentinel: opens the folder browser (a screen, not a library view) */
#define CAT_BOOKS   1001   /* menu sentinel: opens the Books (audiobook) screen */

#define LIST_Y 70
#define LIST_H 252
#define ROW_HEIGHT 52

typedef struct { int view, kind, lvl, from; char drill[MDB_STR], album[MDB_STR]; } lib_ctx_t;
typedef struct { int valid, named, idx, off, y; lib_ctx_t ctx; char a[2*MDB_STR + 2]; } lib_place_t;
typedef struct {
    uint32_t name, artist;
    int count;
    char letter;
} lib_group_row_t;

typedef struct {
    uint64_t generation;
    unsigned refs;
    int size, row_height, two_line, scope_total, artist_mode;
    lib_group_row_t rows[];
} lib_groups_t;

typedef struct {
    lv_obj_t *root, *list, *title, *az_btn;
    int row_height;
    int view, drill_kind, scope_lvl, scope_from_albums, scope_total, deeplink;
    int has_header, hdr_extra_px;
    char scope_album[MDB_STR], drill[MDB_STR];
    int alloc_n, fav_cap, grp_cap, first_cap, count;
    char *first;
    char (*gnames)[MDB_STR], (*gartists)[MDB_STR];
    int *gcounts;
    mdb_song_t *favs;
    char (*plnames)[MDB_STR];
    long *plids;
    int *plcounts, plcap;
    const mdb_song_t **buf;
    row_pool_t rows;
    int jump_idx, jump_dy, jump_rest;
    lib_place_t rest;
    lib_groups_t *groups;
    bool preparing, build_failed;
    bool built_deep;
    lib_ctx_t built;
} library_page_t;

static library_page_t *g_active;
static lv_obj_t *g_root;
static lv_obj_t *g_grid;
static lv_obj_t *g_lhint, *g_lhint_lbl;
static uint32_t g_lhint_tick;
static lv_timer_t *g_lhint_timer;
static char g_lhint_ch;
static library_song_click_cb_t g_song_cb;

static void lib_alloc_buffers(library_page_t *page, int songs);
static void lib_ensure_first_cap(library_page_t *page, int need);
static void lib_ensure_group_cap(library_page_t *page, int need);
static void lib_ensure_fav_cap(library_page_t *page, int need);

static void library_reload(void);
static void place_forget(void);

static char first_letter(const char *s){
    while(*s==' ') s++;
    char c = toupper((unsigned char)*s);
    return (c>='A'&&c<='Z') ? c : '#';
}
static void fmt_dur(char *b, size_t n, int ms){
    if(ms<=0){ b[0]=0; return; }
    long long t=((long long)ms+500)/1000; snprintf(b,n,"%lld:%02lld", t/60, t%60);   /* no int overflow near INT32_MAX */
}

/* ---- rows --------------------------------------------------------------- */
static lv_obj_t *base_row(lv_obj_t *list, int height){
    lv_obj_t *r = lv_obj_create(list);
    kit_tag(r, KIT_ROW);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 268, height);
    lv_obj_set_style_radius(r, 10, 0);
    lv_obj_set_style_bg_color(r, TC(LIST_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    return r;
}
static void row_two(lv_obj_t *r, const char *top, const char *sub, const char *right, kit_value_kind_t kind){
    lv_obj_t *t = indic_label_create(r);
    kit_tag(t, KIT_ROW_TEXT);
    lv_label_set_text(t, top);
    lv_obj_set_pos(t, 12, sub&&sub[0]?6:16); lv_obj_set_width(t, right&&right[0]?186:242); theme_label_one_line(t);
    lv_obj_set_style_text_font(t, TF(USER_16), 0);   /* CJK titles render via Source Han Sans fallback */
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    lv_obj_t *s = NULL;
    if(sub && sub[0]){
        s = indic_label_create(r);
        kit_tag(s, KIT_ROW_SUB);
        lv_label_set_text(s, sub);
        lv_obj_set_pos(s, 12, 28); lv_obj_set_width(s, right&&right[0]?186:242); theme_label_one_line(s);   /* stops before the duration, as the title does */
        lv_obj_set_style_text_font(s, TF(USER_14), 0);
        lv_obj_set_style_text_color(s, TC(TEXT_SECONDARY), 0);
    }
    indic_row_fit(r, t, s);
    if(right && right[0]){
        lv_obj_t *rl = indic_label_create(r);
        kit_tag(rl, KIT_ROW_SUB);
        lv_label_set_text(rl, right);
        lv_obj_set_pos(rl, 204, 17); lv_obj_set_width(rl, 52); theme_label_one_line(rl);
        lv_obj_set_style_text_align(rl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_font(rl, TF(UI_14), 0);
        lv_obj_set_style_text_color(rl, TC(TEXT_MUTED), 0);
        kit_row_value(r, t, s, rl, kind);
    }
}

static const char *group_name(const library_page_t *page, int i){
    if(!page->groups) return page->gnames[i];
    return (const char *)(page->groups->rows + page->groups->size) + page->groups->rows[i].name;
}
static const char *group_artist(const library_page_t *page, int i){
    if(!page->groups) return page->gartists[i];
    return (const char *)(page->groups->rows + page->groups->size) + page->groups->rows[i].artist;
}
static int group_count(const library_page_t *page, int i){
    return page->groups ? page->groups->rows[i].count : page->gcounts[i];
}
static char row_letter(const library_page_t *page, int i){
    if(!page->groups) return page->first[i];
    bool prefix = page->view == VIEW_GROUP;
    return prefix && i == 0 ? '#' : page->groups->rows[i - prefix].letter;
}
static void groups_release(lib_groups_t **groups){
    if(*groups && !--(*groups)->refs) free(*groups);
    *groups = NULL;
}

/* ---- callbacks ---------------------------------------------------------- */
static int missing_artist_play(int id){
    mdb_plan_t plan;
    if(!mdb_artist_plan("", &plan)){ ui_toast("Couldn't play that list"); return 0; }
    if(id < 0) id = plan.ids[id == -2 ? rand() % plan.count : 0];
    int ok = ui_play_plan(&plan, id);
    mdb_plan_free(&plan);
    return ok;
}
/* Play a Genres row's songs (the split-genre membership the drill shows) through the genre plan: song_id -1 = from the
 * first, -2 = a random one (Shuffle). The plan is the player's genre queue only when it matches, else the exact queue. */
static int genre_play(const char *genre, int song_id){
    mdb_plan_t plan;
    if(!mdb_genre_plan(genre, &plan)){ ui_toast("Couldn't play that list"); return 0; }
    if(song_id < 0) song_id = plan.ids[song_id == -2 ? rand() % plan.count : 0];
    int ok = ui_play_plan(&plan, song_id);
    mdb_plan_free(&plan);
    return ok;
}
static void song_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int i = row_slot_index(lv_event_get_user_data(e));
    if(i < 0) return;
    int id = (g_active->view==VIEW_MOSTPLAYED || g_active->view==VIEW_RECENT) ? g_active->favs[i].id : g_active->buf[i]->id;
    if(g_active->view==VIEW_GROUP && g_active->drill_kind==2 && !g_active->drill[0]){
        if(!missing_artist_play(id)) return;
    } else if(!g_song_cb || !g_song_cb(id)) return;   /* refused / not sent: already toasted, stay on the list */
    screen_show(SCR_NOWPLAYING);
}
static void reload_async(void *p){ (void)p; library_reload(); }

/* ---- "Remove from Favourites?" confirm (long-press is easy to trigger by
 * accident, so removal needs an explicit confirm). ------------------------ */
static lv_obj_t *g_fav_modal;
static int       g_fav_pending_id;
static unsigned  g_fav_pending_generation;
static void fav_modal_close(void){
    if(g_fav_modal){ lv_obj_delete_async(g_fav_modal); g_fav_modal = NULL; }
}
static void fav_cancel_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED) fav_modal_close(); }
static void fav_confirm_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    if(g_fav_pending_generation!=g_active->rows.generation || g_active->view!=VIEW_FAVS){ fav_modal_close(); return; }
    if(!mdb_unfavorite(g_fav_pending_id)){
        ui_toast("Couldn't remove favourite - try again"); return;
    }
    fav_modal_close();
    lv_async_call(reload_async, NULL);
}
static void fav_modal_pill(lv_obj_t *card, int x, const char *txt, theme_color_role_t col, lv_event_cb_t cb){
    lv_obj_t *b = lv_button_create(card);
    kit_tag_fill(b, KIT_BUTTON, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 108, 42); lv_obj_align(b, LV_ALIGN_BOTTOM_MID, x, -16);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE_RAISED), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    ui_on(b, cb, LV_EVENT_CLICKED, NULL, "library.cb", UI_CORE);
    lv_obj_t *l = indic_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_color(l, theme_color(col), 0);
    lv_obj_center(l);
}
static void fav_confirm(int i){   /* i = the row's index into g_active->favs */
    g_fav_pending_generation=g_active->rows.generation;
    g_fav_pending_id = g_active->favs[i].love_id;   /* MY_LOVE.ID: removes exactly this row, even if its song left SONG */
    const char *title = g_active->favs[i].title[0] ? g_active->favs[i].title : tr("this song");
    fav_modal_close();
    g_fav_modal = lv_obj_create(lv_layer_top());
    kit_tag(g_fav_modal, KIT_SCRIM);
    lv_obj_remove_style_all(g_fav_modal);
    lv_obj_set_size(g_fav_modal, 360, 360); lv_obj_center(g_fav_modal);
    lv_obj_set_style_bg_color(g_fav_modal, TC(SCRIM), 0);
    lv_obj_set_style_bg_opa(g_fav_modal, LV_OPA_70, 0);
    lv_obj_clear_flag(g_fav_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_fav_modal, LV_OBJ_FLAG_CLICKABLE);             /* absorb taps */
    ui_on(g_fav_modal, fav_cancel_cb, LV_EVENT_CLICKED, NULL, "library.fav_cancel", UI_CORE); /* tap outside = cancel */
    lv_obj_t *card = lv_obj_create(g_fav_modal);
    kit_tag_fill(card, KIT_POPUP, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 264, 168); lv_obj_center(card);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_bg_color(card, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *t = indic_label_create(card);
    lv_label_set_text(t, tr("Remove from Favourites?"));
    lv_obj_set_style_text_font(t, TF(UI_16), 0);
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_t *s = indic_label_create(card);
    lv_label_set_text(s, title);
    theme_label_one_line(s);
    lv_obj_set_width(s, 224);
    lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s, TF(USER_14), 0);   /* song title is user data: Cyrillic/CJK-capable (issue #3) */
    lv_obj_set_style_text_color(s, TC(TEXT_MUTED), 0);
    lv_obj_align(s, LV_ALIGN_TOP_MID, 0, 52);
    fav_modal_pill(card, -58, tr("Cancel"), THEME_CLR_TEXT_SECONDARY, fav_cancel_cb);
    fav_modal_pill(card,  58, tr("Remove"), THEME_CLR_STATUS_DANGER, fav_confirm_cb);
}

/* Favourites rows: short tap plays, long-press asks to remove. (SHORT_CLICKED
 * so a long-press doesn't also fire a play on release.) */
/* Rows carry their index into g_active->favs: the MY_LOVE.ID removes it and (with the row) starts the V2.57 favourites
 * queue; the SONG.ID plays it on firmware without the stock favourites queue. */
static void fav_row_cb(lv_event_t *e){
    lv_event_code_t c = lv_event_get_code(e);
    int i = row_slot_index(lv_event_get_user_data(e));
    if(g_active->view != VIEW_FAVS || i < 0 || i >= g_active->count) return;
    if(c == LV_EVENT_SHORT_CLICKED){
        int ok = fw_fav_play_by_love_id() ? ui_play_favorite(g_active->favs[i].love_id, i + 1)
                                          : (g_song_cb && g_song_cb(g_active->favs[i].id));
        if(ok) screen_show(SCR_NOWPLAYING);   /* refused / not sent: already toasted, stay on the list */
    } else if(c == LV_EVENT_LONG_PRESSED){
        fav_confirm(i);
    }
}
static void playlist_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int i = row_slot_index(lv_event_get_user_data(e));
    if(i < 0 || i >= g_active->count) return;
    plview_open(g_active->plids[i], g_active->plnames[i]);   /* open the playlist (don't auto-play) */
}
static const char *pl_new_save(const char *name){
    if(!name || !name[0]) return N_("Enter a name");
    if(mdb_playlist_create(name)<=0){
        ui_toast("Couldn't create playlist - try again");
        return N_("Try saving again");
    }
    return NULL;
}
static void pl_new_done(const char *name){   /* persistence succeeded before closing the keyboard */
    if(name && name[0]) library_reload();
}
static void pl_new_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    kbinput_open_validated("Playlist name", "", pl_new_done, pl_new_save);   /* create an empty playlist */
}
static void group_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_SHORT_CLICKED) return;
    int gi = row_slot_index(lv_event_get_user_data(e));
    if(gi < 0) return;
    g_active->drill_kind = (g_active->view==VIEW_ALBUMS)?1:(g_active->view==VIEW_GENRES)?3:2;
    snprintf(g_active->drill, MDB_STR, "%s", group_name(g_active, gi));
    g_active->scope_from_albums = 0;
    g_active->scope_lvl = g_active->drill_kind != 1;
    int keep=g_active->view; g_active->view=VIEW_GROUP; (void)keep;
    g_active->deeplink=0;   /* normal in-library drill: back returns to the category list */
    library_reload();
}
/* Long-press an album/artist/genre row -> play the whole group right away
 * (saves drilling in + tapping Play All). Short tap still drills in. */
static void group_play_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_LONG_PRESSED) return;
    int gi = row_slot_index(lv_event_get_user_data(e));
    if(gi < 0) return;
    int kind = (g_active->view==VIEW_ALBUMS)?1:(g_active->view==VIEW_GENRES)?3:2;
    int lt   = (kind==1)?3:(kind==3)?10:2;   /* 3=album, 10=genre, 2=artist */
    ui_set_workmode(ui_inorder_mode());        /* the saved mode (Repeat All stays), Shuffle -> Sequential */
    if(lt == 2 && !group_name(g_active, gi)[0]){
        if(!missing_artist_play(-1)) return;
    } else if(lt == 2 && mdb_artist_mode()){          /* Artists by album artist: through the artist plan, or nothing */
        mdb_plan_t plan; int ok = 0;
        if(!mdb_artist_plan(group_name(g_active, gi), &plan)){ ui_toast("Couldn't play that list"); return; }
        ok = ui_play_plan(&plan, plan.ids[0]); mdb_plan_free(&plan);
        if(!ok) return;                        /* refused or not sent: ui_play_plan already said why; stay on the list */
    } else if(lt == 10){                              /* a genre: exactly the songs its drill shows */
        if(!genre_play(group_name(g_active, gi), -1)) return;
    } else if(!ui_play_list(lt, group_name(g_active, gi), 1)) return;
    screen_show(SCR_NOWPLAYING);
}
static void menu_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int v=(int)(uintptr_t)lv_event_get_user_data(e);
    if(v==CAT_FOLDERS){ folderbrowser_open(); return; }   /* opens a screen, not a library view */
    if(v==CAT_BOOKS){ books_open(); return; }             /* audiobooks: a screen, not a library view */
    if(v==VIEW_ALBUMS && cfg_get_int("album_view", 0)==1){ screen_show(SCR_ALBUMWALL); return; }  /* cover flow */
    g_active->view=v;
    g_active->drill_kind=0; library_reload();
}
int library_at_menu(void){ return g_active && g_active->view == VIEW_MENU && !g_active->deeplink; }
int library_grid_open(void){ return g_grid && !lv_obj_has_flag(g_grid, LV_OBJ_FLAG_HIDDEN); }

static lib_ctx_t page_context(const library_page_t *page);
static void page_context_set(library_page_t *page, const lib_ctx_t *ctx, bool deep);

static enum library_back_route back_resolve(lib_ctx_t *parent){
    if(!g_active) return LIB_BACK_SCREEN;
    if(library_grid_open()) return LIB_BACK_GRID;
    const library_page_t *page = g_active;
    lib_ctx_t ctx = page_context(page);
    if(ctx.view == VIEW_GROUP && ctx.kind != 1 &&
       (ctx.lvl == 2 || (ctx.lvl == 0 && ctx.from))){
        ctx.lvl = 1;
        ctx.from = 0;
        ctx.album[0] = 0;
    } else if(page->deeplink && (ctx.view == VIEW_GROUP || ctx.view == VIEW_ARTISTS)){
        return LIB_BACK_DEEP;
    } else if(ctx.view == VIEW_GROUP){
        ctx = (lib_ctx_t){.view = ctx.kind == 1 ? VIEW_ALBUMS : ctx.kind == 3 ? VIEW_GENRES : VIEW_ARTISTS};
    } else if(ctx.view == VIEW_MOSTPLAYED || ctx.view == VIEW_RECENT){
        ctx = (lib_ctx_t){.view = VIEW_HISTORY};
    } else if(ctx.view != VIEW_MENU){
        ctx = (lib_ctx_t){.view = VIEW_MENU};
    } else return LIB_BACK_SCREEN;
    if(parent) *parent = ctx;
    return LIB_BACK_PAGE;
}

enum library_back_route library_back_route(void){ return back_resolve(NULL); }

int library_back(void){
    lib_ctx_t parent;
    switch(back_resolve(&parent)){
    case LIB_BACK_GRID:
        lv_obj_add_flag(g_grid, LV_OBJ_FLAG_HIDDEN);
        return 1;
    case LIB_BACK_PAGE:
        page_context_set(g_active, &parent, g_active->deeplink);
        library_reload();
        return 1;
    case LIB_BACK_DEEP:
        page_context_set(g_active, &(lib_ctx_t){.view = VIEW_MENU}, false);
        place_forget();
        library_reload();
        return 0;
    case LIB_BACK_SCREEN:
        return 0;
    }
    return 0;
}

static void back_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    if(!library_back()) screen_back();
}

/* ---- artist / genre -> albums -> songs ---------------------------------------------------------------------------- */
static int scope_kind_for(const library_page_t *page){ return page->drill_kind==3 ? MDB_SCOPE_GENRE : MDB_SCOPE_ARTIST; }
static void scope_all_cb(lv_event_t *e){          /* "All Songs": the flat list (Play All / Shuffle on the whole artist / genre) */
    if(lv_event_get_code(e)!=LV_EVENT_SHORT_CLICKED) return;
    g_active->scope_lvl = 0; g_active->scope_from_albums = 1; library_reload();
}
static void scope_album_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_SHORT_CLICKED) return;
    int ai = row_slot_index(lv_event_get_user_data(e));
    if(g_active->view!=VIEW_GROUP || g_active->scope_lvl!=1 || ai<0 || ai>=g_active->count-1) return;
    snprintf(g_active->scope_album, MDB_STR, "%s", group_name(g_active, ai));
    g_active->scope_lvl = 2; library_reload();
}
/* Play one album of the current artist / genre: song_id < 0 = from the start, -2 = a random song (Shuffle) */
static int scope_play_album(const char *album, int song_id){
    mdb_plan_t plan;
    if(!mdb_scope_album_plan(scope_kind_for(g_active), g_active->drill, album, &plan)){ ui_toast("Couldn't play that list"); return 0; }
    if(song_id == -2 && plan.count > 1) song_id = plan.ids[rand() % plan.count];
    else if(song_id < 0) song_id = plan.ids[0];
    int ok = ui_play_plan(&plan, song_id);   /* types 7/8 (stock) and 5 (exact) */
    mdb_plan_free(&plan);
    return ok;
}
static void scope_song_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int i = row_slot_index(lv_event_get_user_data(e));
    if(i < 0) return;
    int id = (g_active->view==VIEW_MOSTPLAYED || g_active->view==VIEW_RECENT) ? g_active->favs[i].id : g_active->buf[i]->id;
    if(!scope_play_album(g_active->scope_album, id)) return;   /* refused / not sent: already toasted, stay on the list */
    screen_show(SCR_NOWPLAYING);
}
static void scope_album_play_cb(lv_event_t *e){   /* long-press an album row: play it now (as the Albums list does) */
    if(lv_event_get_code(e)!=LV_EVENT_LONG_PRESSED) return;
    int ai = row_slot_index(lv_event_get_user_data(e));
    if(g_active->view!=VIEW_GROUP || g_active->scope_lvl!=1 || ai<0 || ai>=g_active->count-1) return;
    ui_set_workmode(ui_inorder_mode());        /* the saved mode (Repeat All stays), Shuffle -> Sequential */
    if(!scope_play_album(group_name(g_active, ai), -1)) return;
    screen_show(SCR_NOWPLAYING);
}

/* ---- A-Z grid ----------------------------------------------------------- */
/* Display metadata is independent of the viewport and owns no glyph buffers. */
static void row_text(library_page_t *page, int i, const char **top, const char **sub, char *right, size_t cap,
                     char *number, size_t numcap, kit_value_kind_t *kind){
    *top = ""; *sub = NULL; right[0] = 0; *kind = KIT_VALUE_COUNT;
    if(page->view==VIEW_GROUP && page->drill_kind!=1 && page->scope_lvl==1){
        if(!i){ *top = tr("All Songs"); snprintf(right, cap, "%d", page->scope_total); }
        else { *top = group_name(page, i-1); *sub = page->drill_kind==3 ? group_artist(page, i-1) : NULL;
               snprintf(right, cap, "%d", group_count(page, i-1)); }
        return;
    }
    if(page->view==VIEW_PLAYLISTS){
        if(!i) *top = tr_sym(LV_SYMBOL_PLUS, "New Playlist");
        else { *top = page->plnames[i-1]; snprintf(right, cap, "%d", page->plcounts[i-1]); }
        return;
    }
    if(page->view==VIEW_ALBUMS || page->view==VIEW_ARTISTS || page->view==VIEW_GENRES){
        *top = group_name(page, i)[0] ? group_name(page, i) : tr("Unknown artist");
        if(page->view==VIEW_ALBUMS) *sub = mdb_artist_missing(group_artist(page, i)) ? tr("Unknown artist") : group_artist(page, i);
        if(page->view!=VIEW_ARTISTS) snprintf(right, cap, "%d", group_count(page, i));
        return;
    }
    const mdb_song_t *song = page->view==VIEW_FAVS || page->view==VIEW_MOSTPLAYED || page->view==VIEW_RECENT ? &page->favs[i] : page->buf[i];
    *top = song->title[0] || page->view==VIEW_FAVS ? song->title : tr("Untitled");
    *sub = song->artist; *kind = KIT_VALUE_DURATION;
    fmt_dur(right, cap, song->dur_ms);
    if(page->view==VIEW_GROUP && (page->drill_kind==1 || page->scope_lvl==2) && song->track>0 && cfg_get_int("track_numbers",0)){
        snprintf(number, numcap, "%d %s", song->track, *top); *top = number;
    }
}
static void bind_row(row_slot_t *slot, int fresh){
    library_page_t *page = (library_page_t *)((char *)slot->pool - offsetof(library_page_t, rows));
    int prefix = page->view==VIEW_PLAYLISTS || (page->view==VIEW_GROUP && page->drill_kind!=1 && page->scope_lvl==1);
    int i = slot->index+prefix;
    if(fresh){
        slot->row = base_row(page->list, page->row_height);
        for(int j=0;j<3;j++) slot->label[j] = indic_label_create(slot->row);
        lv_obj_t *r = slot->row;
        if(page->view==VIEW_GROUP && page->drill_kind!=1 && page->scope_lvl==1){
            ui_on(r, scope_album_cb, LV_EVENT_SHORT_CLICKED, slot, "library.scope_album", UI_CORE);
            ui_on(r, scope_album_play_cb, LV_EVENT_LONG_PRESSED, slot, "library.scope_album_play.long", UI_CORE);
        } else if(page->view==VIEW_PLAYLISTS){
            ui_on(r, playlist_cb, LV_EVENT_CLICKED, slot, "library.playlist", UI_CORE);
        } else if(page->view==VIEW_ALBUMS || page->view==VIEW_ARTISTS || page->view==VIEW_GENRES){
            ui_on(r, group_cb, LV_EVENT_SHORT_CLICKED, slot, "library.group", UI_CORE);
            ui_on(r, group_play_cb, LV_EVENT_LONG_PRESSED, slot, "library.group_play.long", UI_CORE);
        } else if(page->view==VIEW_FAVS){
            ui_on(r, fav_row_cb, LV_EVENT_SHORT_CLICKED, slot, "library.fav_row", UI_CORE);
            ui_on(r, fav_row_cb, LV_EVENT_LONG_PRESSED, slot, "library.fav_row.long", UI_CORE);
        } else if(page->view==VIEW_GROUP && page->drill_kind!=1 && page->scope_lvl==2)
            ui_on(r, scope_song_cb, LV_EVENT_CLICKED, slot, "library.scope_song", UI_CORE);
        else ui_on(r, song_cb, LV_EVENT_CLICKED, slot, "library.song", UI_CORE);
    }
    row_slot_reset(slot);
    lv_obj_t *r=slot->row, *t=slot->label[0], *a=slot->label[1], *d=slot->label[2];
    kit_tag(t, KIT_ROW_TEXT);
    kit_tag(a, KIT_ROW_SUB);
    kit_tag(d, KIT_ROW_SUB);
    lv_obj_set_size(r,268,page->row_height);
    lv_obj_set_style_radius(r,10,0);
    lv_obj_set_style_bg_color(r,TC(LIST_PRESSED),LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r,LV_OPA_70,LV_STATE_PRESSED);
    const char *top, *sub; char right[16], number[MDB_STR+16]; kit_value_kind_t kind;
    row_text(page, i,&top,&sub,right,sizeof right,number,sizeof number,&kind);
    int has_sub=sub && sub[0], has_right=right[0]!=0;
    lv_label_set_text(t,top);
    lv_obj_set_pos(t,12,has_sub?6:16); lv_obj_set_width(t, has_right?186:242); theme_label_one_line(t);
    lv_obj_set_style_text_font(t,TF(USER_16),0); lv_obj_set_style_text_color(t,TC(TEXT_PRIMARY),0);
    lv_label_set_text(a,has_sub?sub:"");
    lv_obj_set_pos(a,12,28); lv_obj_set_width(a, has_right?186:242); theme_label_one_line(a);
    lv_obj_set_style_text_font(a,TF(USER_14),0); lv_obj_set_style_text_color(a,TC(TEXT_SECONDARY),0);
    if(!has_sub) lv_obj_add_flag(a,LV_OBJ_FLAG_HIDDEN);
    indic_row_fit(r,t,has_sub?a:NULL);
    lv_label_set_text(d,right); lv_obj_set_pos(d,204,17); lv_obj_set_width(d, 52); theme_label_one_line(d);
    lv_obj_set_style_text_align(d,LV_TEXT_ALIGN_RIGHT,0); lv_obj_set_style_text_font(d,TF(UI_14),0);
    lv_obj_set_style_text_color(d,TC(TEXT_MUTED),0);
    if(has_right) kit_row_value(r,t,has_sub?a:NULL,d,kind);
    else lv_obj_add_flag(d,LV_OBJ_FLAG_HIDDEN);
    theme_list_row(r);
}
static void fill_stop(library_page_t *page){ page->jump_idx = -1; row_pool_clear(&page->rows); }
static void jump_finish(library_page_t *page){
    if(page->jump_idx < 0) return;
    int idx = page->jump_idx, dy = page->jump_dy;
    page->jump_idx = -1; page->jump_dy = page->jump_rest = 0;
    lv_obj_scroll_to_y(page->list,(idx+page->has_header)*(page->row_height+4)-dy,LV_ANIM_OFF);
    row_pool_update(&page->rows);
}
void library_jump_cancel(void){ if(g_active) g_active->jump_idx = -1; }
static void list_scroll_cb(lv_event_t *e){ library_page_t *page = lv_event_get_user_data(e); page->jump_idx = -1; }
static void fill_start(library_page_t *page, int n){
    int two_line=0;
    unsigned scripts=0;
    if(page->groups){
        page->row_height = page->groups->row_height;
        two_line = page->groups->two_line;
    } else {
        for(int i=0;i<n;i++){
            const char *top,*sub; char right[16],number[MDB_STR+16]; kit_value_kind_t kind;
            row_text(page, i,&top,&sub,right,sizeof right,number,sizeof number,&kind);
            if(top[0] && sub && sub[0]) two_line=1;
            scripts |= indic_scripts(top) | indic_scripts(sub);
        }
        /* The playlist registry keeps its one-line row envelope. */
        if(scripts && page->view!=VIEW_PLAYLISTS)
            page->row_height=LV_MAX(page->row_height, 6+indic_font_height_scripts(TF(USER_16),scripts)+
                1+indic_font_height_scripts(TF(USER_14),scripts)+7);
    }
    /* Headers remain flex children; pooled rows and extent ignore that layout. */
    for(uint32_t j=page->hdr_extra_px?1:0;j<lv_obj_get_child_count(page->list);j++)
        lv_obj_set_height(lv_obj_get_child(page->list,j),page->row_height);
    int prefix=page->view==VIEW_PLAYLISTS || (page->view==VIEW_GROUP && page->drill_kind!=1 && page->scope_lvl==1);
    if(prefix){
        lv_obj_t *r=base_row(page->list, page->row_height);
        const char *top,*sub; char right[16],number[MDB_STR+16]; kit_value_kind_t kind;
        row_text(page, 0,&top,&sub,right,sizeof right,number,sizeof number,&kind);
        if(page->view==VIEW_PLAYLISTS){
            kit_row_layout(r,KIT_ROW_SYMBOL);
            ui_on(r,pl_new_cb,LV_EVENT_CLICKED,NULL,"library.pl_new",UI_CORE);
        } else ui_on(r,scope_all_cb,LV_EVENT_SHORT_CLICKED,NULL,"library.scope_all",UI_CORE);
        row_two(r,top,NULL,right,kind); theme_list_row(r);
    }
    int x = 9;
    if(!row_pool_start(&page->rows,page->list,n-prefix,page->row_height,4,page->hdr_extra_px+(page->has_header+prefix)*(page->row_height+4),x,
                       page->has_header+prefix+(page->hdr_extra_px!=0),prefix,two_line,bind_row)){
        page->build_failed = true;
        if(!page->preparing) ui_toast("Out of memory");
    }
}

static void jump_to_letter(char L){
    if(g_active->count<=0) return;
    int idx=-1;
    for(int i=0;i<g_active->count;i++) if(row_letter(g_active, i)==L){ idx=i; break; }
    if(idx<0) for(int i=0;i<g_active->count;i++) if(row_letter(g_active, i)>=L){ idx=i; break; } /* nearest after */
    if(idx<0) idx=g_active->count-1;
    /* row pitch = g_active->row_height + the list's 4px flex pad_row, so idx*g_active->row_height alone lands
     * progressively short for later letters. */
    g_active->jump_idx = idx; g_active->jump_dy = 0; g_active->jump_rest = 0;
    jump_finish(g_active);
}
static void letter_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    jump_to_letter((char)(intptr_t)lv_event_get_user_data(e));
    lv_obj_add_flag(g_grid, LV_OBJ_FLAG_HIDDEN);
}
static void grid_bg_cb(lv_event_t *e){    /* tap outside closes */
    if(lv_event_get_code(e)==LV_EVENT_CLICKED) lv_obj_add_flag(g_grid, LV_OBJ_FLAG_HIDDEN);
}
static void az_btn_cb(lv_event_t *e){
    if(lv_event_get_code(e)==LV_EVENT_CLICKED) lv_obj_clear_flag(g_grid, LV_OBJ_FLAG_HIDDEN);
}
static void az_show(library_page_t *page, int on){
    if(on) lv_obj_clear_flag(page->az_btn, LV_OBJ_FLAG_HIDDEN);
    else {
        lv_obj_add_flag(page->az_btn, LV_OBJ_FLAG_HIDDEN);
        if(!page->preparing) lv_obj_add_flag(g_grid, LV_OBJ_FLAG_HIDDEN);
    }
    /* the list sits on the centre line, except when the A-Z button needs the right edge: then it steps left for it */
    if(page->list){
        lv_obj_set_x(page->list, on ? 30 : 37);
        page->rows.x = 9;
        for(int j=0;j<page->rows.capacity;j++) if(page->rows.slots[j].row)
            lv_obj_set_x(page->rows.slots[j].row,page->rows.x);
        lv_obj_set_flex_align(page->list, LV_FLEX_ALIGN_START, on ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
}

/* ---- populate ----------------------------------------------------------- */
static lv_obj_t *empty_label(library_page_t *page, const char *txt){
    lv_obj_t *l = indic_label_create(page->list);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_color(l, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(l, 268);
    theme_kit()->empty_state(KIT_EMPTY_LIBRARY, l);
    return l;
}
/* empty music view: the message + a tappable "Scan Library" so a new user isn't dead-ended */
#ifdef DISKOS_HOST
void kit_stone_empty_scan(lv_obj_t *message, lv_obj_t *button);
#endif
static void scan_action_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    ui_rescan_library();
}
static void empty_scan(library_page_t *page, const char *txt){
    lv_obj_t *message = empty_label(page, txt);
    lv_obj_t *b = lv_button_create(page->list);
    kit_tag_fill(b, KIT_BUTTON, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 200, 46);
    lv_obj_set_style_radius(b, 23, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    ui_on(b, scan_action_cb, LV_EVENT_CLICKED, NULL, "library.scan_action", UI_CORE);
    const theme_engine_t *engine = theme_engine_active();
    if((engine && !engine->stacked_scan && !engine->flow_scan) || !strcmp(theme_kit()->id, "default")){
        int centre = engine ? engine->scan_y : 216;
        lv_obj_update_layout(b);
        lv_area_t a; lv_obj_get_coords(b, &a);
        lv_obj_set_style_margin_top(b, centre - (a.y1 + a.y2) / 2, 0);
    }
    lv_obj_t *l = indic_label_create(b);
    lv_label_set_text(l, tr_sym(LV_SYMBOL_REFRESH, "Scan Library"));
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_color(l, TC(TEXT_PRIMARY), 0);
    /* the button grows with a long translation ("Analyser la bibliotheque") up to what fits the round screen */
    lv_obj_update_layout(l);
    int lw = lv_obj_get_width(l);
    if(lw > 250){                                  /* too wide: one size smaller first */
        lv_obj_set_style_text_font(l, TF(UI_14), 0);
        lv_obj_update_layout(l);
        lw = lv_obj_get_width(l);
    }
    if(lw > 250){                                  /* still past the list's width: one line ending in "..." */
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_set_size(l, 250, lv_font_get_line_height(TF(UI_14)));
        lw = 250;
    }
    if(lw + 36 > 200) lv_obj_set_width(b, lw + 36);
    lv_obj_center(l);
    if(engine && engine->stacked_scan) theme_engine_empty_scan(message, b);
#ifdef DISKOS_HOST
    if(!engine) kit_stone_empty_scan(message, b);
#endif
}

/* ---- Play All / Shuffle All header for song lists ----------------------- */
/* list_type + filter name for the current song view (0100 jump-table types:
 * 1=all, 2=artist, 3=album, 6=favourites, 10=genre). Returns 1 if playable. */
static int current_list_context(int *lt, char *name, int cap){
    if(g_active->view==VIEW_SONGS){ if(lt)*lt=1; if(name&&cap>0)name[0]=0; return 1; }
    if(g_active->view==VIEW_FAVS){  if(lt)*lt=6; if(name&&cap>0)name[0]=0; return 1; }
    if(g_active->view==VIEW_GROUP)  return library_drill_context(lt, name, cap);
    return 0;
}
/* Play the current list, setting the play-mode first: Shuffle = 1, Play All = the saved mode in order
 * (ui_inorder_mode: Repeat All / Repeat One / Single stay, Shuffle -> Sequential).
 * Play-mode = 0102 (ground-truth captured 2026-06-25); ui_set_workmode applies it. */
static void play_list_mode(int mode){
    if(mode != 1) mode = ui_inorder_mode();
    if(g_active->view==VIEW_GROUP && g_active->drill_kind!=1 && g_active->scope_lvl==2){     /* one album of an artist / genre: its own stock queue */
        ui_set_workmode(mode);
        if(scope_play_album(g_active->scope_album, mode == 1 ? -2 : -1)) screen_show(SCR_NOWPLAYING);
        return;
    }
    int lt; char nm[160];
    if(!current_list_context(&lt, nm, sizeof nm)) return;
    ui_set_workmode(mode);
    int pos = 1;
    /* shuffle: start on a random track (not always the first). Skip artist lists (lt==2):
     * the UI's split-artist count can exceed the player's exact ARTIST=? list -> out-of-range pos. */
    if(mode == 1 && g_active->count > 1 && lt != 2) pos = 1 + (rand() % g_active->count);
    /* V2.57 favourites start from a MY_LOVE.ID, not a position (index 0 is refused) */
    if(lt == 6 && fw_fav_play_by_love_id()){ if(pos > g_active->count || !ui_play_favorite(g_active->favs[pos-1].love_id, pos)) return; }
    else if(lt == 2 && !nm[0]){
        if(!missing_artist_play(mode == 1 ? -2 : -1)) return;
    }
    else if(lt == 2 && mdb_artist_mode()){          /* Artists by album artist: through the artist plan, or nothing */
        mdb_plan_t plan; int ok = 0;
        if(!mdb_artist_plan(nm, &plan)){ ui_toast("Couldn't play that list"); return; }
        int i = (mode == 1 && plan.count > 1) ? rand() % plan.count : 0;
        ok = ui_play_plan(&plan, plan.ids[i]);
        mdb_plan_free(&plan);
        if(!ok) return;                        /* refused or not sent: ui_play_plan already said why; stay on the list */
    }
    else if(lt == 10){                              /* a genre: exactly the songs shown (split genres) */
        if(!genre_play(nm, mode == 1 ? -2 : -1)) return;
    }
    else if(!ui_play_list(lt, nm, pos)) return;
    screen_show(SCR_NOWPLAYING);
}
static void play_all_cb(lv_event_t *e){    if(lv_event_get_code(e)==LV_EVENT_CLICKED) play_list_mode(0); } /* in order, the saved mode */
static void shuffle_all_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED) play_list_mode(1); } /* shuffle */

static void hdr_btn(lv_obj_t *row, int x, const char *txt, lv_event_cb_t cb){
    lv_obj_t *b = lv_button_create(row);
    kit_tag_fill(b, KIT_BUTTON, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 128, 44); lv_obj_set_pos(b, x, 4);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    ui_on(b, cb, LV_EVENT_CLICKED, NULL, "library.cb", UI_CORE);
    lv_obj_t *l = indic_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, TF(UI_14), 0);
    lv_obj_set_style_text_color(l, TC(TEXT_PRIMARY), 0);
    lv_obj_center(l);
}
/* Album detail header: the album cover on top (from the art cache) with the artist beneath it, shown
 * above the Play All / Shuffle row for an album drill - from EITHER the list view or the cover flow. */
static int g_hdr_cover_ctr;
static void add_album_cover_header(library_page_t *page, const char *album, const char *artist){
    lv_obj_t *r = lv_obj_create(page->list);
    lv_obj_remove_style_all(r);
    artist = mdb_artist_missing(artist) ? tr("Unknown artist") : artist;
    int has_artist = 1;
    int hdr_h = has_artist ? 196 : 172;
    lv_obj_set_size(r, 286, hdr_h);   /* full list width so the cover screen-centres */
    page->hdr_extra_px = hdr_h + 4;        /* +flex pad_row: the A-Z scroll math subtracts this leading height */
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    const int CX = 7;   /* the list sits at x30/w286 (centre 173); +7 puts TOP_MID content at screen-centre 180 */

    /* Resolve the album's cached 148px cover (first track that has one) into a ROTATING /tmp file so
     * LVGL's image cache can't serve a previous album's bitmap for a reused filename. */
    char src[64]; src[0] = 0;
    int ids[6]; int n = mdb_album_track_ids(album, ids, 6);
    for(int i=0;i<n;i++){
        char track[TRACK_PATH_MAX]; track[0]=0;
        char tmp[48]; snprintf(tmp, sizeof tmp, "/tmp/album_hdr%d.bmp", g_hdr_cover_ctr & 3);
        if(mdb_song_path(ids[i], track, sizeof track)>0 && track[0] && artcache_get_cover(track, tmp)==0){
            snprintf(src, sizeof src, "A:%s", tmp); g_hdr_cover_ctr++;
            break;
        }
    }
    if(src[0]){
        lv_obj_t *img = lv_image_create(r);
        lv_image_set_src(img, src);                         /* native 148x148 BMP (no scale/rotate: SW renderer) */
        lv_obj_align(img, LV_ALIGN_TOP_MID, CX, 10);
    } else {                                                /* art-less album -> dark tile with its initial */
        lv_obj_t *ph = lv_obj_create(r);
        kit_tag_fill(ph, KIT_CARD, KIT_FILL_NEUTRAL);
        lv_obj_remove_style_all(ph);
        lv_obj_set_size(ph, 148, 148); lv_obj_align(ph, LV_ALIGN_TOP_MID, CX, 10);
        lv_obj_set_style_bg_color(ph, TC(SURFACE_RAISED), 0);
        lv_obj_set_style_bg_opa(ph, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(ph, 12, 0);
        lv_obj_t *in = indic_label_create(ph);
        char init[MDB_STR]={0};   /* Keep the first safe Indic cluster intact. */
        if(album && album[0]){ unsigned char c0=(unsigned char)album[0];
            int len=(c0<0x80)?1:((c0>>5)==0x6)?2:((c0>>4)==0xE)?3:((c0>>3)==0x1E)?4:1;
            if(indic_text(album)) {
                len = 1;
                while(album[len] && len < (int)sizeof init - 1 && !indic_boundary(album, len, TF(USER_20))) len++;
            }
            for(int i=0;i<len && album[i];i++) init[i]=album[i];
            if(len==1 && init[0]>='a'&&init[0]<='z') init[0]-=32;
        } else init[0]='?';
        lv_label_set_text(in, init);
        /* ui_text_font tops out at 20 (would silently shrink a 28 request to 16): use the big latin face
         * for an ASCII initial, else the largest CJK-capable size so a non-Latin initial still renders. */
        lv_obj_set_style_text_font(in, (unsigned char)init[0] < 0x80 ? TF(UI_28) : TF(USER_20), 0);
        lv_obj_set_style_text_color(in, TC(TEXT_MUTED), 0);
        lv_obj_center(in);
    }
    if(has_artist){
        lv_obj_t *a = indic_label_create(r);
        theme_label_one_line(a); lv_obj_set_width(a, 240);
        lv_obj_set_style_text_align(a, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(a, artist);
        lv_obj_set_style_text_font(a, TF(USER_16), 0);
        lv_obj_set_style_text_color(a, TC(TEXT_MUTED), 0);
        lv_obj_align(a, LV_ALIGN_TOP_MID, CX, 166);
    }
}

/* the first row of a song list: [ Play All ] [ Shuffle ]. centered=1 screen-centres the pair (used under
 * the album cover card, so it lines up with the centred cover instead of the left-aligned list rows). */
static void play_header(lv_obj_t *list, int centered, int height){
    lv_obj_t *r = lv_obj_create(list);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, centered ? 286 : 268, height);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    int base = centered ? 16 : 0;                 /* r-local 16 => screen-centre (list is at x30/w286) */
    hdr_btn(r, base,       tr_sym(LV_SYMBOL_PLAY, "Play All"), play_all_cb);
    hdr_btn(r, base + 140, tr_sym(LV_SYMBOL_SHUFFLE, "Shuffle"), shuffle_all_cb);
}

static void add_play_header(library_page_t *page, int centered){
    play_header(page->list, centered, page->row_height);
    page->has_header = 1;
}

/* "Playlist" button under Play All / Shuffle on an album, artist or genre song list: opens the add-to-playlist picker with
 * exactly the songs this list shows (g_active->buf, i.e. the same membership the view uses: first-artist split / Album Artist
 * setting / one album of an artist), so each CUE/ISO track is added as its own row. */
static void add_plist_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    if(!g_active->buf || g_active->count <= 0 || (g_active->view!=VIEW_GROUP)){ ui_toast("Nothing to add"); return; }
    int *ids = malloc((size_t)g_active->count * sizeof *ids);
    if(!ids){ ui_toast("Out of memory"); return; }
    for(int i=0;i<g_active->count;i++) ids[i] = g_active->buf[i]->id;
    plpick_set_ids(ids, g_active->count);
    free(ids);
    screen_show(SCR_PLPICK);
}
static void add_plist_row(library_page_t *page, int centered){
    lv_obj_t *r = lv_obj_create(page->list);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, centered ? 286 : 268, page->row_height);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    hdr_btn(r, (centered ? 16 : 0) + 70, tr_sym(LV_SYMBOL_PLUS, "Playlist"), add_plist_cb);   /* centred under the pair above */
    page->has_header = 2;                            /* Play All / Shuffle + this row */
}

static const char *VIEW_TITLE[] = { "Library","Songs","Albums","Artists","Playlists","Favourites","Genres","","Most Played","Recently Played","History" };
/* keep VIEW_TITLE[] in lockstep with the view enum so VIEW_TITLE[g_active->view] can't read out of bounds */
_Static_assert(sizeof(VIEW_TITLE)/sizeof(VIEW_TITLE[0]) == VIEW_COUNT, "VIEW_TITLE must have one entry per view");

static void library_reload_read(library_page_t *page){
    if(!page->list) return;
    if(!page->preparing && g_lhint){
        lv_obj_add_flag(g_lhint, LV_OBJ_FLAG_HIDDEN);
        g_lhint_ch = 0;
        if(g_lhint_timer) lv_timer_pause(g_lhint_timer);
    }
    touch_scroll_model_reset(page->list);
    fill_stop(page);              /* cancel any in-flight stream before wiping rows */
    lv_obj_clean(page->list);
    page->count = 0;
    page->build_failed = false;
    page->has_header = 0;
    page->hdr_extra_px = 0;
    page->row_height = ROW_HEIGHT;
    lv_obj_scroll_to_y(page->list, 0, LV_ANIM_OFF);

    const char *ttl = (page->view==VIEW_GROUP) ? ((page->drill_kind!=1 && page->scope_lvl==2) ? page->scope_album : page->drill) : VIEW_TITLE[page->view];
    if(page->view==VIEW_GROUP && page->drill_kind==2 && page->scope_lvl!=2 && !page->drill[0]) ttl = tr("Unknown artist");
    theme_title_text(page->title, (page->view==VIEW_GROUP) ? ttl : tr(ttl));
    az_show(page, 0);

    /* one-time discoverability hints for the invisible long-press actions */
    static int s_group_hold_hint=0, s_fav_hold_hint=0;
    if(!page->preparing && (page->view==VIEW_ALBUMS || page->view==VIEW_ARTISTS || page->view==VIEW_GENRES) && !s_group_hold_hint){
        s_group_hold_hint=1; ui_toast("Hold an item to play all");
    } else if(!page->preparing && page->view==VIEW_FAVS && !s_fav_hold_hint){
        s_fav_hold_hint=1; ui_toast("Hold to remove");
    }

    if(page->view==VIEW_MENU){
        /* "Most Played" + "Recently Played" are play STATS, not catalog axes -> grouped under History */
        static const char *CATS[] = { "Songs","Albums","Artists","Genres","Playlists","Favourites","Folders","Books","History" };
        static const int   CATV[] = { VIEW_SONGS,VIEW_ALBUMS,VIEW_ARTISTS,VIEW_GENRES,VIEW_PLAYLISTS,VIEW_FAVS,CAT_FOLDERS,CAT_BOOKS,VIEW_HISTORY };
        for(int i=0;i<(int)(sizeof CATS/sizeof CATS[0]);i++){
            if(!DISKOS_AUDIOBOOKS && CATV[i]==CAT_BOOKS) continue;   /* compile-time gate (DISKOS_AUDIOBOOKS, currently 1): hides the Books row when the audiobook feature is built out */
            lv_obj_t *r = base_row(page->list, page->row_height);
            ui_on(r, menu_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)CATV[i], "library.menu", UI_CORE);
            row_two(r, tr(CATS[i]), NULL, NULL, KIT_VALUE_COUNT);
            lv_obj_t *ch = indic_label_create(r);
            kit_tag(ch, KIT_ROW_CHEVRON);
            lv_label_set_text(ch, LV_SYMBOL_RIGHT);
            lv_obj_set_pos(ch, 240, 17);
            lv_obj_set_style_text_color(ch, TC(TEXT_DISABLED), 0);
            theme_list_row(r);
        }
        return;
    }
    if(page->view==VIEW_HISTORY){          /* sub-menu: the two play-stats views */
        static const char *HCATS[] = { "Most Played","Recently Played" };
        static const int   HCATV[] = { VIEW_MOSTPLAYED, VIEW_RECENT };
        for(int i=0;i<2;i++){
            lv_obj_t *r = base_row(page->list, page->row_height);
            ui_on(r, menu_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)HCATV[i], "library.menu", UI_CORE);
            row_two(r, tr(HCATS[i]), NULL, NULL, KIT_VALUE_COUNT);
            lv_obj_t *ch = indic_label_create(r);
            kit_tag(ch, KIT_ROW_CHEVRON);
            lv_label_set_text(ch, LV_SYMBOL_RIGHT);
            lv_obj_set_pos(ch, 240, 17);
            lv_obj_set_style_text_color(ch, TC(TEXT_DISABLED), 0);
            theme_list_row(r);
        }
        return;
    }

    if(page->groups){
        bool scope = page->view == VIEW_GROUP;
        page->scope_total = page->groups->scope_total;
        page->count = page->groups->size + scope;
        fill_start(page, page->count);
        az_show(page, !scope || page->groups->size > 12);
        return;
    }
    if(page->view==VIEW_SONGS || page->view==VIEW_GROUP){
        lib_alloc_buffers(page, mdb_song_count());
    }
    if(page->view==VIEW_GROUP && page->drill_kind!=1 && page->scope_lvl==1){       /* artist / genre -> its albums */
        int total = mdb_scope_albums(scope_kind_for(page), page->drill, NULL, NULL, NULL, 0);
        lib_ensure_group_cap(page, total < 0 ? -1 : total + 1);
        int cap = page->grp_cap < page->first_cap ? page->grp_cap : page->first_cap;
        int n = mdb_scope_albums_buckets(scope_kind_for(page), page->drill, page->gnames, page->gartists, page->gcounts,
                                        cap > 0 ? cap - 1 : 0, page->first ? page->first + 1 : NULL);
        if(n < 0) page->build_failed = true;
        if(page->build_failed){
            if(!page->preparing) empty_label(page, tr("Out of memory"));
            return;
        }
        if(n > cap - 1) n = cap - 1;
        if(n <= 0) page->scope_lvl = 0;                                     /* the albums went away (rescan): show the flat list */
        else {
            page->scope_total = (page->drill_kind==3) ? mdb_genre_songs(page->drill, page->buf, page->alloc_n) : mdb_artist_songs(page->drill, page->buf, page->alloc_n);
            page->first[0] = '#';
            page->count = n + 1; fill_start(page, n + 1);
            if(n > 12) az_show(page, 1);
            return;
        }
    }
    if(page->view==VIEW_SONGS || page->view==VIEW_GROUP){
        lib_ensure_first_cap(page, page->alloc_n);
        int cap = page->alloc_n < page->first_cap ? page->alloc_n : page->first_cap;
        int n;
        if(page->view==VIEW_GROUP && page->drill_kind!=1 && page->scope_lvl==2) n=mdb_scope_album_songs(scope_kind_for(page),page->drill,page->scope_album,page->buf,cap);
        else if(page->view==VIEW_GROUP) n=(page->drill_kind==1)?mdb_album_songs(page->drill,page->buf,cap):(page->drill_kind==3)?mdb_genre_songs(page->drill,page->buf,cap):mdb_artist_songs(page->drill,page->buf,cap);
        else { n=mdb_song_count(); if(n>cap) n=cap; for(int i=0;i<n;i++) page->buf[i]=mdb_song(i); }
        if(n<=0){ empty_scan(page, tr("No songs found")); return; }
        int is_album = (page->view==VIEW_GROUP && (page->drill_kind==1 || page->scope_lvl==2));
        if(is_album) add_album_cover_header(page, page->scope_lvl==2 && page->drill_kind!=1 ? page->scope_album : page->drill, n>0 ? page->buf[0]->artist : NULL);  /* album drill: cover on top */
        add_play_header(page, is_album);                                       /* centre the pair under the album cover */
        if(page->view==VIEW_GROUP) add_plist_row(page, is_album);                  /* album / artist / genre: add these songs to a playlist */
        for(int i=0;i<n;i++) page->first[i]=first_letter(page->buf[i]->title);
        page->count=n; fill_start(page, n);
        if(page->view==VIEW_SONGS) az_show(page, 1);
    } else if(page->view==VIEW_ALBUMS){
        lib_ensure_group_cap(page, mdb_album_count());
        int cap = page->grp_cap < page->first_cap ? page->grp_cap : page->first_cap;
        int n=mdb_albums(page->gnames,page->gartists,page->gcounts,cap);
        if(n<=0){ empty_scan(page, tr("No albums found")); return; }
        for(int i=0;i<n;i++) page->first[i]=mdb_album_bucket(i);
        page->count=n; fill_start(page, n); az_show(page, 1);
    } else if(page->view==VIEW_ARTISTS){
        lib_ensure_group_cap(page, mdb_artist_count());
        if(page->build_failed){
            if(!page->preparing) empty_label(page, tr("Out of memory"));
            return;
        }
        int cap = page->grp_cap < page->first_cap ? page->grp_cap : page->first_cap;
        int n=mdb_artists(page->gnames,cap);
        if(n<=0){ empty_scan(page, tr("No artists found")); return; }
        for(int i=0;i<n;i++) page->first[i]=mdb_browse_bucket(1,page->gnames[i]);
        page->count=n; fill_start(page, n); az_show(page, 1);
    } else if(page->view==VIEW_GENRES){
        lib_ensure_group_cap(page, mdb_genre_count());
        int cap = page->grp_cap < page->first_cap ? page->grp_cap : page->first_cap;
        int n=mdb_genres(page->gnames,page->gcounts,cap);
        if(n<=0){ empty_scan(page, tr("No genres found")); return; }
        for(int i=0;i<n;i++) page->first[i]=first_letter(page->gnames[i]);
        page->count=n; fill_start(page, n); az_show(page, 1);
    } else if(page->view==VIEW_FAVS){
        /* favourites can outnumber SONG (a favourite whose song left the library stays in MY_LOVE - and in the V2.57
         * queue), so the song-sized buffers must grow to show every one. The rows were cleaned above. */
        int need = mdb_favorite_count();
        if(need < 0){ empty_label(page, tr("Couldn't read Favourites - try again")); return; }
        if(need == 0){ empty_label(page, tr("No Favourites yet")); return; }
        lib_ensure_fav_cap(page, need);
        lib_ensure_first_cap(page, need);
        int n=mdb_favorites(page->favs, page->fav_cap < page->first_cap ? page->fav_cap : page->first_cap, fw_fav_play_by_love_id());
        if(n<0){ empty_label(page, tr("Couldn't read Favourites - try again")); return; }
        if(n==0){ empty_label(page, tr("No Favourites yet")); return; }
        add_play_header(page, 0);
        for(int i=0;i<n;i++) page->first[i]=first_letter(page->favs[i].title);
        page->count=n; fill_start(page, n); az_show(page, 1);
    } else if(page->view==VIEW_MOSTPLAYED || page->view==VIEW_RECENT){
        int need = mdb_stats_count(page->view==VIEW_RECENT);
        if(need < 0) need = mdb_total_song_count();
        if(need < 0) need = mdb_song_count() > 256 ? mdb_song_count() : 256;
        lib_ensure_fav_cap(page, need);
        int n = (page->view==VIEW_MOSTPLAYED) ? mdb_mostplayed(page->favs, page->fav_cap) : mdb_recent(page->favs, page->fav_cap);
        if(n<=0){ empty_label(page, tr("Nothing played yet")); return; }
        page->count=n; fill_start(page, n);   /* ordered by plays / recency -> no Play-All header, no A-Z */
    } else { /* VIEW_PLAYLISTS */
        /* grow the buffers to the real playlist count (kept file-scope: playlist_cb reads
         * page->plids[i]/page->plnames[i] after this returns). A partial realloc keeps the old cap. */
        int num = mdb_playlist_num();
        /* overflow-guard the size_t multiply on 32-bit: MDB_STR is the larger stride so it
         * bounds both arrays. A pathological count just keeps the old capacity. */
        if(num > page->plcap && (size_t)num <= ((size_t)-1) / MDB_STR){
            char (*nn)[MDB_STR] = realloc(page->plnames, (size_t)num*MDB_STR);
            long  *ni           = realloc(page->plids,   (size_t)num*sizeof(long));
            int   *nc           = realloc(page->plcounts, (size_t)num*sizeof(int));
            if(nc) page->plcounts = nc;
            if(nn) page->plnames = nn;
            if(ni) page->plids   = ni;
            if(nn && ni && nc) page->plcap = num;
        }
        int n = (page->plcap > 0 && page->plnames && page->plids && page->plcounts) ? mdb_playlists_counted(page->plnames, page->plids, page->plcounts, page->plcap) : 0;
        page->count = n + 1;
        fill_start(page, page->count);

    }
}
/* ---- Back returns to where the level was -------------------------------------------------------------------------
 * A reload that goes one level deeper remembers the list it leaves (its first visible row: a name where rows have one,
 * else the row number, plus how far that row sits above/below the list top). A reload that comes back up to a level
 * restores that place through the pending jump (jump_finish), which waits until the streamed fill has built enough
 * rows. A reload of the same level (refresh, return from a screen) keeps its own place the same way. A newer scroll
 * or A-Z jump cancels a pending restore (library_jump_cancel); a fresh start, a deep link and the Artist setting forget
 * every place. A row that is gone falls back to the nearest valid row. */
#define PLACE_DEPTH 4
static lib_groups_t *g_keep_groups[PLACE_DEPTH];
static lib_place_t g_keep[PLACE_DEPTH];   /* [d] = where depth d was when the user drilled below it */
static int g_keep_skip;                   /* the next reload neither keeps nor restores a place */

static void ctx_make(lib_ctx_t *c, int view, int kind, int lvl, int from, const char *drill, const char *album){
    memset(c, 0, sizeof *c);
    c->view = view;
    if(view != VIEW_GROUP) return;           /* the drill fields are stale outside a drill */
    c->kind = kind;
    if(kind != 1){ c->lvl = lvl; c->from = lvl == 0 ? from : 0; }
    snprintf(c->drill, sizeof c->drill, "%s", drill);
    if(kind != 1 && lvl == 2) snprintf(c->album, sizeof c->album, "%s", album);
}
static int ctx_same(const lib_ctx_t *a, const lib_ctx_t *b){
    return a->view == b->view && a->kind == b->kind && a->lvl == b->lvl && a->from == b->from &&
           !strcmp(a->drill, b->drill) && !strcmp(a->album, b->album);
}
static int ctx_depth(const lib_ctx_t *c){
    switch(c->view){
        case VIEW_MENU: return 0;
        case VIEW_MOSTPLAYED: case VIEW_RECENT: return 2;
        case VIEW_GROUP:
            if(c->kind == 1) return 2;
            if(c->lvl == 2) return 3;
            if(c->lvl == 1) return 2;
            return c->from ? 3 : 2;
        default: return 1;
    }
}
static int place_rows(library_page_t *page, const lib_ctx_t *c){
    if(c->view == VIEW_MENU || c->view == VIEW_HISTORY)
        return page->list ? (int)lv_obj_get_child_count(page->list) : 0;     /* built at once, every child is a row */
    return page->count;
}
/* The name of row i where rows have one (a list of names), so a changed list still finds it. Returns 0 for rows known by number only. */
static int place_key(library_page_t *page, const lib_ctx_t *c, int i, char *a, size_t cap){
    a[0] = 0;
    if(i < 0) return 0;
    if(c->view == VIEW_ARTISTS || c->view == VIEW_GENRES || c->view == VIEW_ALBUMS){
        if(i >= page->count || (!page->groups && !page->gnames)) return 0;
        snprintf(a, cap, "%s", group_name(page, i));
        /* The album name is the key; its representative artist only breaks ties between copied names. */
        if(c->view == VIEW_ALBUMS && cap > MDB_STR)
            snprintf(a + MDB_STR, cap - MDB_STR, "%s", group_artist(page, i));
        return 1;
    }
    if(c->view == VIEW_GROUP && c->kind != 1 && c->lvl == 1){
        if(i == 0){ snprintf(a, cap, "%c", 1); return 1; }             /* the All Songs row */
        if(i >= page->count || (!page->groups && !page->gnames)) return 0;
        snprintf(a, cap, "%s", group_name(page, i - 1));
        return 1;
    }
    if(c->view == VIEW_PLAYLISTS){
        if(i == 0){ snprintf(a, cap, "%c", 1); return 1; }             /* the New Playlist row */
        if(!page->plids || i - 1 >= page->plcap) return 0;
        snprintf(a, cap, "%ld", page->plids[i - 1]);
        return 1;
    }
    return 0;
}
/* Keep ordered group rows in a compact string store while browsing the child.
 * Copies contain no catalogue pointers and the generation qualifies their use. */
static lib_groups_t *groups_capture(const library_page_t *page, const lib_ctx_t *ctx){
    bool scope = ctx->view == VIEW_GROUP && ctx->kind != 1 && ctx->lvl == 1;
    if(!(scope || ctx->view == VIEW_ALBUMS || ctx->view == VIEW_ARTISTS || ctx->view == VIEW_GENRES)) return NULL;
    if(page->build_failed) return NULL;
    if(page->groups){ page->groups->refs++; return page->groups; }
    int n = page->count - scope;
    if(n <= 0) return NULL;
    if((size_t)n > (SIZE_MAX - sizeof(lib_groups_t)) / (sizeof(lib_group_row_t) + 2 * MDB_STR)) return NULL;
    bool artists = scope || ctx->view == VIEW_ALBUMS;
    size_t text_bytes = 1;
    for(int i = 0; i < n; i++){
        text_bytes += strlen(group_name(page, i)) + 1;
        if(artists) text_bytes += strlen(group_artist(page, i)) + 1;
    }
    if(text_bytes > UINT32_MAX) return NULL;
    lib_groups_t *groups = malloc(sizeof *groups + (size_t)n * sizeof groups->rows[0] + text_bytes);
    if(!groups) return NULL;
    *groups = (lib_groups_t){.generation = mdb_catalog_generation(), .refs = 1, .size = n,
        .row_height = page->row_height, .two_line = page->rows.two_line, .scope_total = page->scope_total,
        .artist_mode = mdb_artist_mode()};
    char *text = (char *)(groups->rows + n);
    text[0] = 0;
    size_t next = 1;
    for(int i = 0; i < n; i++){
        lib_group_row_t *row = &groups->rows[i];
        row->name = next;
        const char *name = group_name(page, i);
        size_t bytes = strlen(name) + 1;
        memcpy(text + next, name, bytes);
        next += bytes;
        row->artist = 0;
        if(artists){
            row->artist = next;
            const char *artist = group_artist(page, i);
            bytes = strlen(artist) + 1;
            memcpy(text + next, artist, bytes);
            next += bytes;
        }
        row->count = ctx->view == VIEW_ARTISTS ? 0 : group_count(page, i);
        row->letter = row_letter(page, i + scope);
    }
    return groups;
}

static void place_drop(int depth){
    g_keep[depth].valid = 0;
    groups_release(&g_keep_groups[depth]);
}

static void place_forget(void){
    for(int d = 0; d < PLACE_DEPTH; d++) place_drop(d);
    g_keep_skip = 1;
}
/* Note where the list shown for c is scrolled to. Call before the rows are rebuilt. */
static void place_capture(library_page_t *page, const lib_ctx_t *c, lib_place_t *p){
    memset(p, 0, sizeof *p);
    if(!page->list) return;
    if(page->jump_idx >= 0 && page->jump_rest){ *p = page->rest; return; }       /* a restore still on its way is where the user is going */
    int n = place_rows(page, c);
    if(n <= 0) return;
    const int pitch = page->row_height + 4;
    int y = lv_obj_get_scroll_y(page->list), pos = y - page->hdr_extra_px, k = -1;
    p->ctx = *c; p->valid = 1; p->y = y; p->idx = -1;
    if(pos >= 0) k = pos / pitch - page->has_header;
    if(k < 0) return;                                              /* still in the cover / Play All area: keep the offset */
    if(k >= n) k = n - 1;
    p->idx = k;
    p->off = page->hdr_extra_px + (k + page->has_header) * pitch - y;      /* where that row's top sits against the list top */
    p->named = place_key(page, c, k, p->a, sizeof p->a);
}
/* Scroll the rebuilt list (context c, already built) back to p. */
static void place_apply(library_page_t *page, const lib_place_t *p, const lib_ctx_t *c){
    if(!p->valid || !page->list || !ctx_same(&p->ctx, c)) return;
    int n = place_rows(page, c);
    if(n <= 0) return;
    lv_obj_update_layout(page->list);
    if(p->idx < 0){ lv_obj_scroll_to_y(page->list, p->y, LV_ANIM_OFF); return; }
    int j = p->idx < n ? p->idx : n - 1;
    if(p->named && !page->groups){
        char a[2*MDB_STR + 2];
        int found = -1, names = 0, exact = -1, matches = 0;
        for(int i = 0; i < n; i++){
            if(!place_key(page, c, i, a, sizeof a) || strcmp(a, p->a)) continue;
            found = i; names++;
            if(c->view != VIEW_ALBUMS || !strcmp(a + MDB_STR, p->a + MDB_STR)){
                exact = i; matches++;
            }
        }
        if(names == 1) j = found;             /* the same album can acquire a different representative artist */
        else if(matches == 1) j = exact;      /* use the artist only when it disambiguates copied album names */
        /* Missing or ambiguous keys keep the bounded row index instead of choosing an arbitrary first match. */
    }
    page->rest = *p;
    page->jump_idx = j; page->jump_dy = p->off - page->hdr_extra_px; page->jump_rest = 1;
    jump_finish(page);
}
/* What the reload from context was to context now should remember / restore. Returns 1 when out is a place to restore. */
static int place_plan(const lib_ctx_t *was, const lib_ctx_t *now, lib_place_t *out){
    if(g_keep_skip){ g_keep_skip = 0; return 0; }
    if(ctx_same(was, now)){ place_capture(g_active, was, out); return out->valid; }
    int dw = ctx_depth(was), dn = ctx_depth(now);
    if(dn > dw){
        for(int d = dn; d < PLACE_DEPTH; d++) place_drop(d);
        if(dw < PLACE_DEPTH){
            place_drop(dw);
            place_capture(g_active, was, &g_keep[dw]);
            g_keep_groups[dw] = groups_capture(g_active, was);
        }
    } else if(dn < dw && dn < PLACE_DEPTH){
        lib_place_t *s = &g_keep[dn];
        if(s->valid && ctx_same(&s->ctx, now)){ *out = *s; place_drop(dn); return 1; }
    }
    return 0;
}
static lib_ctx_t page_context(const library_page_t *page){
    lib_ctx_t ctx;
    ctx_make(&ctx, page->view, page->drill_kind, page->scope_lvl, page->scope_from_albums,
             page->drill, page->scope_album);
    return ctx;
}

static void page_context_set(library_page_t *page, const lib_ctx_t *ctx, bool deep){
    page->view = ctx->view;
    page->drill_kind = ctx->kind;
    page->scope_lvl = ctx->lvl;
    page->scope_from_albums = ctx->from;
    page->deeplink = deep;
    snprintf(page->drill, sizeof page->drill, "%s", ctx->drill);
    snprintf(page->scope_album, sizeof page->scope_album, "%s", ctx->album);
}

static unsigned g_revision;

static void library_reload(void){
    library_page_t *page = g_active;
    int needs_db = page->view == VIEW_GROUP || page->view == VIEW_FAVS || page->view == VIEW_PLAYLISTS ||
                   page->view == VIEW_MOSTPLAYED || page->view == VIEW_RECENT;
    if(screen_current() == SCR_LIBRARY) screen_backdrag_abort();
    if(needs_db && !mdb_ui_read_begin()){
        page_context_set(page, &page->built, page->built_deep);
        ui_toast("Library busy - reopen to refresh");
        return;
    }
    lib_ctx_t now = page_context(page);
    lib_place_t rest;
    int restore = place_plan(&page->built, &now, &rest);
    groups_release(&page->groups);
    library_reload_read(page);
    page->built = page_context(page);
    page->built_deep = page->deeplink;
    if(restore) place_apply(page, &rest, &page->built);
    if(needs_db) mdb_ui_read_end();
    g_revision++;
}

void library_set_song_click_cb(library_song_click_cb_t cb){ g_song_cb=cb; }

/* Rebuild the current Library view from the DB - used after an external change
 * (e.g. a playlist deleted from the playlist view) so the list isn't stale. */
void library_refresh(void){ if(g_active) library_reload(); }
/* Home swipe: Library reopens at its top-level menu next time, as a fresh start leaves it. Applied on the next
 * entry, not now: when Library itself is the screen leaving, its rows stay as they were while it slides away. A deep
 * link (library_open_album / _artist) sets its own view and drops the pending reset. */
static int g_reset_top = 0;
void library_reset_top(void){ g_reset_top = 1; }
/* Catalog rows change only on an explicit refresh (scan/settings) or a new drill.
 * Keep the rows and any in-flight fill on back navigation.
 * DB-backed views can change elsewhere while hidden; drills also re-resolve their
 * album cover after NP has populated the artwork cache. */
void library_enter(void){
    if(!g_active) return;
    extern void ui_library_check(void) __attribute__((weak));
    if(ui_library_check) ui_library_check();
    if(!g_active->jump_rest) g_active->jump_idx = -1;       /* a return must keep a restore waiting on the streamed fill */
    if(g_reset_top){
        g_reset_top = 0;
        g_active->view = VIEW_MENU; g_active->drill_kind = 0; g_active->scope_lvl = 0; g_active->scope_from_albums = 0; g_active->deeplink = 0;
        g_active->drill[0] = 0; g_active->scope_album[0] = 0;
        place_forget();                      /* a fresh start: no level remembers where it was */
        if(g_active && g_active->list) library_reload();         /* the menu needs no database read; it stops any fill, scrolls to the top */
        return;
    }
    if(g_active->view == VIEW_GROUP || g_active->view == VIEW_PLAYLISTS || g_active->view == VIEW_FAVS ||
       g_active->view == VIEW_MOSTPLAYED || g_active->view == VIEW_RECENT) library_refresh();
    else {
        /* The rows are kept, so the list stays where it was left (Songs -> Now Playing -> Back); a fresh start from Home
         * took the reset_top branch above. Keep the dismissal of the rim-scroll hint. */
        if(g_lhint){ lv_obj_add_flag(g_lhint, LV_OBJ_FLAG_HIDDEN); g_lhint_ch = 0; if(g_lhint_timer) lv_timer_pause(g_lhint_timer); }
    }
    row_pool_update(&g_active->rows);
}
/* The Artists grouping changed (Settings): an open artist drill's key may not exist in the new grouping, so step back
 * to the Artists list; whatever Library shows is rebuilt from the new keys. */
void library_artist_mode_changed(void){
    if(!g_active) return;
    if(g_active->view == VIEW_GROUP && g_active->drill_kind == 2){ g_active->view = VIEW_ARTISTS; g_active->drill_kind = 0; }
    place_forget();                          /* the keys changed: start at the top */
    if(g_active && g_active->list) library_reload();
}
lv_obj_t *library_scroller(void){ return g_active ? g_active->list : NULL; }

/* If the user is inside an album/artist/genre drill-in, report the player
 * list_type (3=album,2=artist,10=genre) + name so a song tap plays the exact
 * track within that list. Returns 0 when in a flat view (Songs/Search/Favs),
 * where the caller falls back to the song's own album. */
int library_drill_context(int *list_type, char *name, int cap){
    if(!g_active || g_active->view != VIEW_GROUP) return 0;
    int lt = (g_active->drill_kind==1)?3 : (g_active->drill_kind==3)?10 : 2;
    if(list_type) *list_type = lt;
    if(name && cap>0) snprintf(name, cap, "%s", g_active->drill);
    return 1;
}

/* deep-link from the Now Playing 3-dot menu: jump straight to an album/artist */
void library_open_album(const char *name){
    if(!g_active) return;
    g_reset_top=0; g_active->view=VIEW_GROUP; g_active->drill_kind=1; g_active->scope_lvl=0; g_active->scope_from_albums=0; g_active->deeplink=1; snprintf(g_active->drill, MDB_STR, "%s", name); place_forget(); library_reload();
}
void library_open_artist(const char *name){
    if(!g_active) return;
    g_reset_top=0; g_active->view=VIEW_GROUP; g_active->drill_kind=2; g_active->scope_lvl=0; g_active->scope_from_albums=0; g_active->deeplink=1; snprintf(g_active->drill, MDB_STR, "%s", name); place_forget(); library_reload();
}

/* ---- rim-scroll alphabet hint: a big centred letter shown while flying through
 * an alphabetical list, auto-hidden ~650ms after scrolling stops. -------------- */
static void lhint_timer_cb(lv_timer_t *t){
    if(!g_lhint || lv_obj_has_flag(g_lhint, LV_OBJ_FLAG_HIDDEN)){ lv_timer_pause(t); return; }
    if(lv_tick_elaps(g_lhint_tick) > 650){
        lv_obj_add_flag(g_lhint, LV_OBJ_FLAG_HIDDEN);
        lv_timer_pause(t);
    }
}
/* called from the rim-scroll handler while the Library list is the one scrolling */
void library_scroll_letter_tick(void){
    if(!g_active || !g_lhint || g_active->count <= 0) return;
    /* Only the views that actually fill g_active->first[] (alphabetical lists) get the A-Z scrubber hint.
     * MostPlayed/Recent/History (and Menu/Playlists) never populate g_active->first, so reading it there
     * showed stale letters from a prior view. Allowlist, so any new view defaults to no hint. */
    if(!(g_active->view==VIEW_SONGS || g_active->view==VIEW_GROUP || g_active->view==VIEW_ALBUMS ||
         g_active->view==VIEW_ARTISTS || g_active->view==VIEW_GENRES || g_active->view==VIEW_FAVS)) return;
    int pitch = g_active->row_height + 4;
    int idx = (lv_obj_get_scroll_y(g_active->list) - g_active->hdr_extra_px)/pitch - g_active->has_header;
    if(idx < 0) idx = 0; else if(idx >= g_active->count) idx = g_active->count - 1;
    char ch = row_letter(g_active, idx);
    if(ch && ch != g_lhint_ch){ g_lhint_ch = ch; char b[2]={ch,0}; lv_label_set_text(g_lhint_lbl, b); }
    if(g_lhint_timer) lv_timer_resume(g_lhint_timer);
    g_lhint_tick = lv_tick_get();
    lv_obj_clear_flag(g_lhint, LV_OBJ_FLAG_HIDDEN);
}

/* Rows and the fill timer must be cleared before growing scratch. */
static void lib_alloc_buffers(library_page_t *page, int songs){
    if(songs <= page->alloc_n) return;
    const mdb_song_t **buf = realloc(page->buf, (size_t)songs * sizeof *buf);
    if(buf){ page->buf = buf; page->alloc_n = songs; }
    else page->build_failed = true;
}
void library_ensure_capacity(void){
    /* The next reload sizes only the active view, after stopping its fill. */
}
static void lib_ensure_first_cap(library_page_t *page, int need){
    if(need <= page->first_cap) return;
    char *f = realloc(page->first, (size_t)need);
    if(f){ page->first = f; page->first_cap = need; }
    else page->build_failed = true;
}
static void lib_ensure_group_cap(library_page_t *page, int need){
    if(need < 0){ page->build_failed = true; return; }
    if(need > page->grp_cap){
        char (*a)[MDB_STR] = realloc(page->gnames, (size_t)need * sizeof *a);
        if(!a){ page->build_failed = true; return; }
        page->gnames = a;
        char (*b)[MDB_STR] = realloc(page->gartists, (size_t)need * sizeof *b);
        if(!b){ page->build_failed = true; return; }
        page->gartists = b;
        int *c = realloc(page->gcounts, (size_t)need * sizeof *c);
        if(!c){ page->build_failed = true; return; }
        page->gcounts = c;
        page->grp_cap = need;
    }
    lib_ensure_first_cap(page, need);
}
static void lib_ensure_fav_cap(library_page_t *page, int need){
    if(need > page->fav_cap){
        mdb_song_t *f = realloc(page->favs, (size_t)need * sizeof *f);
        if(f){ page->favs = f; page->fav_cap = need; }
    else page->build_failed = true;
    }
}

static lv_obj_t *library_list(lv_obj_t *root){
    lv_obj_t *list = lv_obj_create(root);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 30, LIST_Y); lv_obj_set_size(list, 286, LIST_H);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_bottom(list, 44, 0);   /* round bottom bezel */
    lv_obj_set_style_pad_row(list, 4, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    return list;
}

static lv_obj_t *library_az_button(lv_obj_t *root){
    /* "A-Z" button (bottom-right) opens the alphabet grid */
    lv_obj_t *button = lv_button_create(root);
    kit_tag_fill(button, KIT_BUTTON, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, 302, 158); lv_obj_set_size(button, 44, 44);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, TC(SURFACE_RAISED), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_90, 0);
    ui_on(button, az_btn_cb, LV_EVENT_CLICKED, NULL, "library.az_btn", UI_CORE);
    lv_obj_t *azl=indic_label_create(button); lv_label_set_text(azl,"A-Z");
    lv_obj_set_style_text_font(azl,TF(UI_14),0);
    lv_obj_set_style_text_color(azl,TC(TEXT_PRIMARY),0); lv_obj_center(azl);
    lv_obj_add_flag(button, LV_OBJ_FLAG_HIDDEN);

    return button;
}

void library_theme_sample(lv_obj_t *root){
    if(theme_screen_plain(THEME_PLAIN_LIBRARY)) theme_screen_solid(root);
    ui_header_cb(root, "Songs", NULL);
    lv_obj_t *list = library_list(root);
    play_header(list, 0, ROW_HEIGHT);
    static const char *const songs[][2] = {
        {"Harbour Lights", "5:15"}, {"Salt Air", "3:47"},
        {"Glass Harbour", "5:52"}, {"Undertow", "2:56"}
    };
    for(unsigned i = 0; i < sizeof songs / sizeof *songs; ++i){
        lv_obj_t *row = base_row(list, ROW_HEIGHT);
        row_two(row, songs[i][0], "The Lanterns", songs[i][1], KIT_VALUE_DURATION);
        theme_list_row(row);
    }
    lv_obj_remove_flag(library_az_button(root), LV_OBJ_FLAG_HIDDEN);
    kit_pass(root);
}

static library_page_t *page_create(lv_obj_t *parent){
    library_page_t *page = calloc(1, sizeof *page);
    if(!page) return NULL;
    page->root = lv_obj_create(parent);
    if(!page->root){ free(page); return NULL; }
    lv_obj_remove_style_all(page->root);
    lv_obj_set_size(page->root, 360, 360);
    lv_obj_remove_flag(page->root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    kit_keep(page->root);
    page->row_height = ROW_HEIGHT;
    page->jump_idx = -1;
    page->title = ui_header_cb(page->root, "Library", back_cb);
    page->list = library_list(page->root);
    touch_scroll_attach(page->list);
    lv_obj_add_event_cb(page->list, list_scroll_cb, LV_EVENT_SCROLL_BEGIN, page);
    page->az_btn = library_az_button(page->root);
    return page;
}

static void page_delete(library_page_t *page){
    if(!page) return;
    touch_scroll_model_reset(page->list);
    row_pool_detach(&page->rows);
    lv_obj_delete(page->root);
    groups_release(&page->groups);
    free(page->buf);
    free(page->first);
    free(page->gnames);
    free(page->gartists);
    free(page->gcounts);
    free(page->favs);
    free(page->plnames);
    free(page->plcounts);
    free(page->plids);
    free(page);
}

static void page_ground(library_page_t *page, bool visible){
    if(visible){
        theme_screen_bg(page->root);
        if(theme_screen_plain(THEME_PLAIN_LIBRARY)) theme_screen_solid(page->root);
    } else {
        theme_screen_solid(page->root);
        lv_obj_set_style_bg_opa(page->root, LV_OPA_TRANSP, 0);
    }
}

static struct {
    bool live;
    enum library_back_route route;
    library_page_t *parent, *child;
    lib_ctx_t source;
    lib_place_t place;
    uint64_t generation;
    unsigned revision;
    int artist_mode, depth;
} g_preview;

bool library_back_preview_begin(lv_obj_t **moving, lv_obj_t **stationary){
    lib_ctx_t target;
    enum library_back_route route = back_resolve(&target);
    if(!g_active || g_preview.live) return false;
    g_preview = (typeof(g_preview)){.live = true, .route = route, .child = g_active,
        .source = page_context(g_active), .generation = mdb_catalog_generation(),
        .revision = g_revision, .artist_mode = mdb_artist_mode()};
    if(route == LIB_BACK_GRID){
        lv_obj_set_parent(g_grid, g_root);
        *moving = g_grid;
        *stationary = g_active->root;
    } else if(route == LIB_BACK_PAGE){
        int depth = ctx_depth(&target);
        g_preview.depth = depth;
        if(!g_keep_skip && g_keep[depth].valid && ctx_same(&g_keep[depth].ctx, &target))
            g_preview.place = g_keep[depth];
        if(target.view != VIEW_MENU && target.view != VIEW_HISTORY && mdb_load_failed()) goto failed;
        library_page_t *parent = g_preview.parent = page_create(g_root);
        if(!parent) goto failed;
        parent->preparing = true;
        page_context_set(parent, &target, g_active->deeplink);
        lib_groups_t *groups = g_keep_groups[depth];
        if(groups && g_preview.place.valid && groups->generation == g_preview.generation &&
           groups->artist_mode == g_preview.artist_mode){
            groups->refs++;
            parent->groups = groups;
        }
        lv_obj_move_background(parent->root);
        page_ground(parent, true);
        library_reload_read(parent);
        if(parent->build_failed) goto failed;
        parent->built = page_context(parent);
        parent->built_deep = parent->deeplink;
        kit_pass(parent->root);
        place_apply(parent, &g_preview.place, &parent->built);
        lv_obj_update_layout(parent->root);
        row_pool_update(&parent->rows);
        page_ground(g_active, true);
        anim_panel_shadow(g_active->root);
        *moving = g_active->root;
        *stationary = parent->root;
    }
    return true;

failed:
    page_delete(g_preview.parent);
    g_preview.live = false;
    return false;
}

bool library_back_preview_valid(void){
    if(!g_preview.live || g_active != g_preview.child || g_revision != g_preview.revision ||
       mdb_catalog_generation() != g_preview.generation || mdb_artist_mode() != g_preview.artist_mode ||
       library_back_route() != g_preview.route) return false;
    lib_ctx_t ctx = page_context(g_active);
    return ctx_same(&ctx, &g_preview.source);
}

void library_back_preview_end(bool commit){
    if(!g_preview.live) return;
    g_preview.live = false;
    if(!commit || g_preview.route == LIB_BACK_GRID) touch_scroll_resume();
    if(g_preview.route == LIB_BACK_GRID){
        if(commit) lv_obj_add_flag(g_grid, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_parent(g_grid, g_active->root);
        ui_headers_fit(g_active->root);
        lv_obj_move_background(g_active->root);
    } else if(g_preview.route == LIB_BACK_PAGE){
        library_page_t *child = g_preview.child, *parent = g_preview.parent;
        library_page_t *kept = commit ? parent : child;
        page_ground(kept, false);
        lv_obj_set_style_border_opa(kept->root, LV_OPA_TRANSP, 0);
        if(commit){
            g_active = parent;
            parent->preparing = false;
            lv_obj_set_parent(g_grid, parent->root);
            lv_obj_set_parent(g_lhint, parent->root);
            if(g_preview.place.valid) place_drop(g_preview.depth);
            g_keep_skip = 0;
            g_revision++;
            lv_obj_add_flag(g_lhint, LV_OBJ_FLAG_HIDDEN);
            g_lhint_ch = 0;
            if(g_lhint_timer) lv_timer_pause(g_lhint_timer);
            ui_headers_fit(parent->root);
        }
        lv_obj_move_background(kept->root);
        page_delete(commit ? child : parent);
    } else if(commit && g_preview.route == LIB_BACK_DEEP){
        library_back();
    }
}

static void catalog_replacing(void){
    if(screen_current() == SCR_LIBRARY) screen_backdrag_abort();
}

void library_create(lv_obj_t *root){
    if(theme_screen_plain(THEME_PLAIN_LIBRARY)) theme_screen_solid(root);
    g_root = root;
    g_active = page_create(root);
    if(!g_active) return;

    /* alphabet grid overlay */
    g_grid = lv_obj_create(g_active->root);
    lv_obj_remove_style_all(g_grid);
    kit_keep(g_grid);   /* canvas overlay; its letters still take the theme */
    lv_obj_set_size(g_grid, 360, 360); lv_obj_set_pos(g_grid, 0, 0);
    lv_obj_set_style_bg_color(g_grid, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(g_grid, LV_OPA_80, 0);
    lv_obj_add_flag(g_grid, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(g_grid, LV_OBJ_FLAG_SCROLLABLE);
    ui_on(g_grid, grid_bg_cb, LV_EVENT_CLICKED, NULL, "library.grid_bg", UI_CORE);
    lv_obj_add_flag(g_grid, LV_OBJ_FLAG_HIDDEN);
    {   /* "Jump to" title disambiguates the grid as navigation, not a sort control (grid starts y0=48) */
        lv_obj_t *gt = indic_label_create(g_grid);
        lv_label_set_text(gt, tr("Jump to"));
        lv_obj_align(gt, LV_ALIGN_TOP_MID, 0, 20);
        lv_obj_set_style_text_font(gt, TF(UI_14), 0);
        lv_obj_set_style_text_color(gt, TC(TEXT_MUTED), 0);
    }
    {
        static const char *AZ="ABCDEFGHIJKLMNOPQRSTUVWXYZ#";
        int cols=5, cw=52, ch=48, n=27;      /* taller cells (48x44); last partial row centered */
        int gw=cols*cw, x0=(360-gw)/2;
        int rows=(n+cols-1)/cols;
        int y0=48;   /* anchor top at the original grid top; taller cells grow downward (centering would clip the top row's outer corners) */
        for(int i=0;i<n;i++){
            int r=i/cols, c=i%cols;
            int cells_in_row = (r==rows-1) ? (n - r*cols) : cols;  /* last row may be partial */
            int row_x0 = x0 + ((cols - cells_in_row)*cw)/2;        /* centre it so Z/# avoid the clipped bottom-left corner */
            lv_obj_t *cell=lv_button_create(g_grid);
            kit_tag(cell, KIT_BUTTON);
            lv_obj_remove_style_all(cell);
            lv_obj_set_pos(cell, row_x0+c*cw, y0+r*ch); lv_obj_set_size(cell, cw-4, ch-4);
            lv_obj_set_style_radius(cell, 8, 0);
            lv_obj_set_style_bg_color(cell, TC(ACCENT_PRIMARY), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, LV_STATE_PRESSED);
            lv_obj_set_style_text_color(cell, TC(TEXT_PRIMARY), 0);           /* the letter inherits these */
            lv_obj_set_style_text_color(cell, TC(ON_ACCENT), LV_STATE_PRESSED);
            ui_on(cell, letter_cb, LV_EVENT_CLICKED, (void*)(intptr_t)AZ[i], "library.letter", UI_CORE);
            lv_obj_t *l=indic_label_create(cell);
            char b[2]={AZ[i],0}; lv_label_set_text(l,b);
            lv_obj_set_style_text_font(l,TF(UI_20),0);
            lv_obj_center(l);
        }
    }

    /* alphabet hint overlay (rim-scroll position indicator) - centred, hidden */
    g_lhint = lv_obj_create(g_active->root);
    lv_obj_remove_style_all(g_lhint);
    lv_obj_set_size(g_lhint, 96, 96);
    lv_obj_center(g_lhint);
    lv_obj_set_style_radius(g_lhint, 22, 0);
    lv_obj_set_style_bg_color(g_lhint, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(g_lhint, LV_OPA_80, 0);
    lv_obj_clear_flag(g_lhint, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_lhint, LV_OBJ_FLAG_HIDDEN);
    g_lhint_lbl = indic_label_create(g_lhint);
    lv_obj_set_style_text_font(g_lhint_lbl, TF(UI_40), 0);
    lv_obj_set_style_text_color(g_lhint_lbl, TC(TEXT_PRIMARY), 0);
    lv_label_set_text(g_lhint_lbl, "A");
    lv_obj_center(g_lhint_lbl);
    g_lhint_timer = lv_timer_create(lhint_timer_cb, 150, NULL);
    if(g_lhint_timer) lv_timer_pause(g_lhint_timer);

    mdb_set_before_catalog_replace(catalog_replacing);
    mdb_load();
    library_reload();
}

#ifdef DISKOS_HOST
/* At rest in the album child each retained group belongs to one bookmark. */
int library_host_child_blocks(void){
    for(int i = 0; i < PLACE_DEPTH; i++)
        if(g_keep_groups[i] && g_keep_groups[i]->refs != 1) return -1;
    return model_blocks;
}
/* Logical access for behaviour probes; inspecting a name must not scroll. */
int library_host_rows(void){
    return g_active->rows.extent ? g_active->rows.count+g_active->rows.phase : (int)lv_obj_get_child_count(g_active->list);
}
int library_host_top(int logical){
    if(g_active->rows.extent && logical>=g_active->rows.phase)
        return g_active->rows.start+(logical-g_active->rows.phase)*g_active->rows.pitch-lv_obj_get_scroll_y(g_active->list);
    lv_obj_t *r=lv_obj_get_child(g_active->list,logical);
    return r ? lv_obj_get_y(r)-lv_obj_get_scroll_y(g_active->list) : 0;
}
const char *library_host_text(int logical, int subtitle){
    static char text[MDB_STR+16];
    if(g_active->rows.extent && logical>=g_active->rows.phase){
        int i=logical-g_active->rows.phase;
        if(i>=g_active->rows.count) return "";
        const char *top,*sub; char right[16],number[MDB_STR+16]; kit_value_kind_t kind;
        int prefix=g_active->view==VIEW_PLAYLISTS || (g_active->view==VIEW_GROUP && g_active->drill_kind!=1 && g_active->scope_lvl==1);
        row_text(g_active, i+prefix,&top,&sub,right,sizeof right,number,sizeof number,&kind);
        snprintf(text,sizeof text,"%s",subtitle ? (sub?sub:"") : top); return text;
    }
    lv_obj_t *r=lv_obj_get_child(g_active->list,logical),*t=r?lv_obj_get_child(r,subtitle):NULL;
    return t && lv_obj_check_type(t,&lv_label_class) ? lv_label_get_text(t) : "";
}
lv_obj_t *library_host_row(int logical){
    if(g_active->rows.extent && logical>=g_active->rows.phase) return row_pool_host_bind(&g_active->rows,logical-g_active->rows.phase);
    return lv_obj_get_child(g_active->list,logical);
}
#endif
