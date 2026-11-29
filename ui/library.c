/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "indic.h"
#include "rowpool.h"
#include "screens.h"
#include "theme.h"
#include "theme_kit.h"
#include "folderbrowser.h"
#include "books.h"
#include "musicdb.h"
#include "fwcaps.h"
#include "artcache.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "config.h"
#include "i18n.h"

enum { VIEW_MENU, VIEW_SONGS, VIEW_ALBUMS, VIEW_ARTISTS, VIEW_PLAYLISTS, VIEW_FAVS, VIEW_GENRES, VIEW_GROUP, VIEW_MOSTPLAYED, VIEW_RECENT, VIEW_HISTORY, VIEW_COUNT };
#define CAT_FOLDERS 1000   /* menu sentinel: opens the folder browser (a screen, not a library view) */
#define CAT_BOOKS   1001   /* menu sentinel: opens the Books (audiobook) screen */

static int g_row_height = 52;
#define ROW_H g_row_height
#define LIST_Y 70
#define LIST_H 252

static lv_obj_t *g_list;
static lv_obj_t *g_title;
static lv_obj_t *g_az_btn;    /* "A-Z" button -> opens the letter grid */
static lv_obj_t *g_grid;      /* full alphabet grid overlay */
static lv_obj_t *g_lhint = NULL, *g_lhint_lbl = NULL;  /* rim-scroll A-Z position hint */
static uint32_t  g_lhint_tick = 0;
static lv_timer_t *g_lhint_timer;
static char      g_lhint_ch = 0;
static int g_view = VIEW_MENU;
static int g_drill_kind = 0;  /* 1 album, 2 artist, 3 genre */
/* Artist / Genre drills open on their ALBUMS (parity L23): level 1 = the album list (an "All Songs" row first), level 2 =
 * one album's songs by that artist / in that genre, level 0 = the flat all-songs drill (the old view; also a deep link). */
static int  g_scope_lvl = 0;
static int  g_scope_from_albums = 0;   /* the flat list was opened from the albums list ("All Songs"): Back returns there */
static char g_scope_album[MDB_STR];
static int  g_scope_total = 0;   /* songs in the whole scope (the "All Songs" row's count) */
static int g_deeplink = 0;    /* drill opened from the NP hub -> back leaves the Library */
static int g_has_header = 0;   /* a Play All / Shuffle row is the first list child */
static int g_hdr_extra_px = 0; /* extra leading height above the rows (the album cover header), for scroll math */
static char g_drill[MDB_STR];
static library_song_click_cb_t g_song_cb;

/* Scratch grows on entry, independently for songs, copied rows, groups and A-Z. */
static int  g_alloc_n = 0;
static int  g_fav_cap = 0;
static int  g_grp_cap = 0;
static int  g_first_cap = 0;
static char *g_first = NULL;            /* per-row first letter for the A-Z scrubber */
static int  g_count;

/* group scratch (album/artist/genre views) */
static char (*g_gnames)[MDB_STR]  = NULL;
static char (*g_gartists)[MDB_STR] = NULL;
static int  *g_gcounts = NULL;
static void lib_alloc_buffers(int songs);
static void lib_ensure_first_cap(int need);
static void lib_ensure_group_cap(int need);   /* grow group buffers to an exact count (artist view) */
static void lib_ensure_fav_cap(int need);     /* copied rows can outnumber songs */
static mdb_song_t *g_favs = NULL;
static char (*g_plnames)[MDB_STR] = NULL;   /* dynamic: grown to the real playlist count (no 64 cap) */
static long *g_plids = NULL;
static int  *g_plcounts = NULL;
static int   g_plcap = 0;                    /* allocated slots in g_plnames/g_plids/g_plcounts */

/* Streamed list fill: building all song rows at once froze the UI for seconds, so
 * we render the first screenful immediately and stream the rest in via a timer
 * (non-blocking). g_buf holds the song pointers for SONGS/GROUP. */
static const mdb_song_t **g_buf = NULL;
static row_pool_t g_rows;
static int g_jump_idx = -1;
static int g_jump_dy, g_jump_rest;   /* the pending jump keeps its row dy px below the list top; rest = it is a Back restore */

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
static lv_obj_t *base_row(void){
    lv_obj_t *r = lv_obj_create(g_list);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 268, ROW_H);
    lv_obj_set_style_radius(r, 10, 0);
    lv_obj_set_style_bg_color(r, TC(LIST_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    return r;
}
static void row_two(lv_obj_t *r, const char *top, const char *sub, const char *right, kit_value_kind_t kind){
    lv_obj_t *t = indic_label_create(r);
    lv_label_set_text(t, top); lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(t, 12, sub&&sub[0]?6:16); lv_obj_set_size(t, right&&right[0]?186:242, 21);
    lv_obj_set_style_text_font(t, TF(USER_16), 0);   /* CJK titles render via Source Han Sans fallback */
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    lv_obj_t *s = NULL;
    if(sub && sub[0]){
        s = indic_label_create(r);
        lv_label_set_text(s, sub); lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(s, 12, 28); lv_obj_set_size(s, right&&right[0]?186:242, 17);   /* stops before the duration, as the title does */
        lv_obj_set_style_text_font(s, TF(USER_14), 0);
        lv_obj_set_style_text_color(s, TC(TEXT_SECONDARY), 0);
    }
    indic_row_fit(r, t, s);
    if(right && right[0]){
        lv_obj_t *rl = indic_label_create(r);
        lv_label_set_text(rl, right);
        lv_obj_set_pos(rl, 204, 17); lv_obj_set_size(rl, 52, 18);
        lv_obj_set_style_text_align(rl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_font(rl, TF(UI_14), 0);
        lv_obj_set_style_text_color(rl, TC(TEXT_MUTED), 0);
        kit_row_value(r, t, s, rl, kind);
    }
}

/* ---- callbacks ---------------------------------------------------------- */
static int missing_artist_play(int id){
    mdb_plan_t plan;
    if(!mdb_artist_plan("", &plan)){ ui_toast(tr("Couldn't play that list")); return 0; }
    if(id < 0) id = plan.ids[id == -2 ? rand() % plan.count : 0];
    int ok = ui_play_plan(&plan, id);
    mdb_plan_free(&plan);
    return ok;
}
static void song_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int i = row_slot_index(lv_event_get_user_data(e));
    if(i < 0) return;
    int id = (g_view==VIEW_MOSTPLAYED || g_view==VIEW_RECENT) ? g_favs[i].id : g_buf[i]->id;
    if(g_view==VIEW_GROUP && g_drill_kind==2 && !g_drill[0]){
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
    if(g_fav_pending_generation!=g_rows.generation || g_view!=VIEW_FAVS){ fav_modal_close(); return; }
    if(!mdb_unfavorite(g_fav_pending_id)){
        ui_toast(tr("Couldn't remove favourite - try again")); return;
    }
    fav_modal_close();
    lv_async_call(reload_async, NULL);
}
static void fav_modal_pill(lv_obj_t *card, int x, const char *txt, theme_color_role_t col, lv_event_cb_t cb){
    lv_obj_t *b = lv_button_create(card);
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
static void fav_confirm(int i){   /* i = the row's index into g_favs */
    g_fav_pending_generation=g_rows.generation;
    g_fav_pending_id = g_favs[i].love_id;   /* MY_LOVE.ID: removes exactly this row, even if its song left SONG */
    const char *title = g_favs[i].title[0] ? g_favs[i].title : "this song";
    fav_modal_close();
    g_fav_modal = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_fav_modal);
    lv_obj_set_size(g_fav_modal, 360, 360); lv_obj_center(g_fav_modal);
    lv_obj_set_style_bg_color(g_fav_modal, TC(SCRIM), 0);
    lv_obj_set_style_bg_opa(g_fav_modal, LV_OPA_70, 0);
    lv_obj_clear_flag(g_fav_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_fav_modal, LV_OBJ_FLAG_CLICKABLE);             /* absorb taps */
    ui_on(g_fav_modal, fav_cancel_cb, LV_EVENT_CLICKED, NULL, "library.fav_cancel", UI_CORE); /* tap outside = cancel */
    lv_obj_t *card = lv_obj_create(g_fav_modal);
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
    lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s, 224);
    lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s, TF(USER_14), 0);   /* song title is user data: Cyrillic/CJK-capable (issue #3) */
    lv_obj_set_style_text_color(s, TC(TEXT_MUTED), 0);
    lv_obj_align(s, LV_ALIGN_TOP_MID, 0, 52);
    fav_modal_pill(card, -58, "Cancel", THEME_CLR_TEXT_SECONDARY, fav_cancel_cb);
    fav_modal_pill(card,  58, "Remove", THEME_CLR_STATUS_DANGER, fav_confirm_cb);
}

/* Favourites rows: short tap plays, long-press asks to remove. (SHORT_CLICKED
 * so a long-press doesn't also fire a play on release.) */
/* Rows carry their index into g_favs: the MY_LOVE.ID removes it and (with the row) starts the V2.57 favourites
 * queue; the SONG.ID plays it on firmware without the stock favourites queue. */
static void fav_row_cb(lv_event_t *e){
    lv_event_code_t c = lv_event_get_code(e);
    int i = row_slot_index(lv_event_get_user_data(e));
    if(g_view != VIEW_FAVS || i < 0 || i >= g_count) return;
    if(c == LV_EVENT_SHORT_CLICKED){
        int ok = fw_fav_play_by_love_id() ? ui_play_favorite(g_favs[i].love_id, i + 1)
                                          : (g_song_cb && g_song_cb(g_favs[i].id));
        if(ok) screen_show(SCR_NOWPLAYING);   /* refused / not sent: already toasted, stay on the list */
    } else if(c == LV_EVENT_LONG_PRESSED){
        fav_confirm(i);
    }
}
static void playlist_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int i = row_slot_index(lv_event_get_user_data(e));
    if(i < 0 || i >= g_count) return;
    plview_open(g_plids[i], g_plnames[i]);   /* open the playlist (don't auto-play) */
}
static const char *pl_new_save(const char *name){
    if(!name || !name[0]) return "Enter a name";
    if(mdb_playlist_create(name)<=0){
        ui_toast(tr("Couldn't create playlist - try again"));
        return "Try saving again";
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
    g_drill_kind = (g_view==VIEW_ALBUMS)?1:(g_view==VIEW_GENRES)?3:2;
    snprintf(g_drill, MDB_STR, "%s", g_gnames[gi]);
    g_scope_from_albums = 0;
    g_scope_lvl = (g_drill_kind != 1 && mdb_scope_albums(g_drill_kind==3 ? MDB_SCOPE_GENRE : MDB_SCOPE_ARTIST, g_drill, NULL, NULL, NULL, 0) > 0) ? 1 : 0;
    int keep=g_view; g_view=VIEW_GROUP; (void)keep;
    g_deeplink=0;   /* normal in-library drill: back returns to the category list */
    library_reload();
}
/* Long-press an album/artist/genre row -> play the whole group right away
 * (saves drilling in + tapping Play All). Short tap still drills in. */
static void group_play_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_LONG_PRESSED) return;
    int gi = row_slot_index(lv_event_get_user_data(e));
    if(gi < 0) return;
    int kind = (g_view==VIEW_ALBUMS)?1:(g_view==VIEW_GENRES)?3:2;
    int lt   = (kind==1)?3:(kind==3)?10:2;   /* 3=album, 10=genre, 2=artist */
    ui_set_workmode(0);                        /* sequential */
    if(lt == 2 && !g_gnames[gi][0]){
        if(!missing_artist_play(-1)) return;
    } else if(lt == 2 && mdb_artist_mode()){          /* Artists by album artist: through the artist plan, or nothing */
        mdb_plan_t plan; int ok = 0;
        if(!mdb_artist_plan(g_gnames[gi], &plan)){ ui_toast(tr("Couldn't play that list")); return; }
        ok = ui_play_plan(&plan, plan.ids[0]); mdb_plan_free(&plan);
        if(!ok) return;                        /* refused or not sent: ui_play_plan already said why; stay on the list */
    } else if(!ui_play_list(lt, g_gnames[gi], 1)) return;
    screen_show(SCR_NOWPLAYING);
}
static void menu_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int v=(int)(uintptr_t)lv_event_get_user_data(e);
    if(v==CAT_FOLDERS){ folderbrowser_open(); return; }   /* opens a screen, not a library view */
    if(v==CAT_BOOKS){ books_open(); return; }             /* audiobooks: a screen, not a library view */
    if(v==VIEW_ALBUMS && cfg_get_int("album_view", 0)==1){ screen_show(SCR_ALBUMWALL); return; }  /* cover flow */
    g_view=v;
    g_drill_kind=0; library_reload();
}
/* Step one level back WITHIN the library (drill-in -> its category list -> the
 * category menu). Returns 1 if it handled an internal step, 0 if already at the
 * top menu (so the caller should leave the Library screen). */
int library_back(void){
    if(g_view==VIEW_GROUP){
        if(g_drill_kind!=1 && g_scope_lvl==2){ g_scope_lvl=1; library_reload(); return 1; }   /* album songs -> that scope's albums */
        if(g_drill_kind!=1 && g_scope_lvl==0 && g_scope_from_albums){ g_scope_from_albums=0; g_scope_lvl=1; library_reload(); return 1; }   /* All Songs -> albums */
        if(g_deeplink){  /* opened from the hub -> leave Library entirely (back to hub) */
            g_deeplink=0; g_view=VIEW_MENU; g_drill_kind=0; place_forget(); library_reload(); return 0;
        }
        g_view=(g_drill_kind==1)?VIEW_ALBUMS:(g_drill_kind==3)?VIEW_GENRES:VIEW_ARTISTS;
        g_drill_kind=0; library_reload(); return 1;
    }
    if(g_deeplink && g_view==VIEW_ARTISTS){   /* a deep-linked artist drill moved to Artists by the Artist setting: Back still leaves to the hub */
        g_deeplink=0; g_view=VIEW_MENU; g_drill_kind=0; place_forget(); library_reload(); return 0;
    }
    if(g_view==VIEW_MOSTPLAYED || g_view==VIEW_RECENT){ g_view=VIEW_HISTORY; library_reload(); return 1; }  /* stats -> History */
    if(g_view!=VIEW_MENU){ g_view=VIEW_MENU; library_reload(); return 1; }
    return 0;
}
static void back_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    if(!library_back()) screen_back();
}

/* ---- artist / genre -> albums -> songs ---------------------------------------------------------------------------- */
static int scope_kind(void){ return g_drill_kind==3 ? MDB_SCOPE_GENRE : MDB_SCOPE_ARTIST; }
static void scope_all_cb(lv_event_t *e){          /* "All Songs": the flat list (Play All / Shuffle on the whole artist / genre) */
    if(lv_event_get_code(e)!=LV_EVENT_SHORT_CLICKED) return;
    g_scope_lvl = 0; g_scope_from_albums = 1; library_reload();
}
static void scope_album_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_SHORT_CLICKED) return;
    int ai = row_slot_index(lv_event_get_user_data(e));
    if(g_view!=VIEW_GROUP || g_scope_lvl!=1 || ai<0 || ai>=g_count-1) return;
    snprintf(g_scope_album, MDB_STR, "%s", g_gnames[ai]);
    g_scope_lvl = 2; library_reload();
}
/* Play song_id through an album plan. Types 2/3/5/7 go through ui_play_plan; the genre+album queue (8) is the same frame
 * and jump sent straight through ui_play_list (ui_play_plan only knows 2/3/5/7). */
static int scope_play_plan(mdb_plan_t *plan, int song_id){
    if(plan->list_type == 8){
        int pos = mdb_plan_pos(plan, song_id);
        if(pos < 1){ ui_toast(tr("Couldn't find that song")); return 0; }
        return ui_play_list(8, plan->name, pos);
    }
    return ui_play_plan(plan, song_id);
}
/* Play one album of the current artist / genre: song_id < 0 = from the start, -2 = a random song (Shuffle) */
static int scope_play_album(const char *album, int song_id){
    mdb_plan_t plan;
    if(!mdb_scope_album_plan(scope_kind(), g_drill, album, &plan)){ ui_toast(tr("Couldn't play that list")); return 0; }
    if(song_id == -2 && plan.count > 1) song_id = plan.ids[rand() % plan.count];
    else if(song_id < 0) song_id = plan.ids[0];
    int ok = scope_play_plan(&plan, song_id);
    mdb_plan_free(&plan);
    return ok;
}
static void scope_song_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int i = row_slot_index(lv_event_get_user_data(e));
    if(i < 0) return;
    int id = (g_view==VIEW_MOSTPLAYED || g_view==VIEW_RECENT) ? g_favs[i].id : g_buf[i]->id;
    if(!scope_play_album(g_scope_album, id)) return;   /* refused / not sent: already toasted, stay on the list */
    screen_show(SCR_NOWPLAYING);
}
static void scope_album_play_cb(lv_event_t *e){   /* long-press an album row: play it now (as the Albums list does) */
    if(lv_event_get_code(e)!=LV_EVENT_LONG_PRESSED) return;
    int ai = row_slot_index(lv_event_get_user_data(e));
    if(g_view!=VIEW_GROUP || g_scope_lvl!=1 || ai<0 || ai>=g_count-1) return;
    ui_set_workmode(0);                        /* sequential */
    if(!scope_play_album(g_gnames[ai], -1)) return;
    screen_show(SCR_NOWPLAYING);
}

/* ---- A-Z grid ----------------------------------------------------------- */
/* Display metadata is independent of the viewport and owns no glyph buffers. */
static void row_text(int i, const char **top, const char **sub, char *right, size_t cap,
                     char *number, size_t numcap, kit_value_kind_t *kind){
    *top = ""; *sub = NULL; right[0] = 0; *kind = KIT_VALUE_COUNT;
    if(g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==1){
        if(!i){ *top = tr("All Songs"); snprintf(right, cap, "%d", g_scope_total); }
        else { *top = g_gnames[i-1]; *sub = g_drill_kind==3 ? g_gartists[i-1] : NULL;
               snprintf(right, cap, "%d", g_gcounts[i-1]); }
        return;
    }
    if(g_view==VIEW_PLAYLISTS){
        if(!i) *top = tr_sym(LV_SYMBOL_PLUS, "New Playlist");
        else { *top = g_plnames[i-1]; snprintf(right, cap, "%d", g_plcounts[i-1]); }
        return;
    }
    if(g_view==VIEW_ALBUMS || g_view==VIEW_ARTISTS || g_view==VIEW_GENRES){
        *top = g_gnames[i][0] ? g_gnames[i] : "Unknown artist";
        if(g_view==VIEW_ALBUMS) *sub = mdb_artist_missing(g_gartists[i]) ? "Unknown artist" : g_gartists[i];
        if(g_view!=VIEW_ARTISTS) snprintf(right, cap, "%d", g_gcounts[i]);
        return;
    }
    const mdb_song_t *song = g_view==VIEW_FAVS || g_view==VIEW_MOSTPLAYED || g_view==VIEW_RECENT ? &g_favs[i] : g_buf[i];
    *top = song->title[0] || g_view==VIEW_FAVS ? song->title : "Untitled";
    *sub = song->artist; *kind = KIT_VALUE_DURATION;
    fmt_dur(right, cap, song->dur_ms);
    if(g_view==VIEW_GROUP && (g_drill_kind==1 || g_scope_lvl==2) && song->track>0 && cfg_get_int("track_numbers",0)){
        snprintf(number, numcap, "%d %s", song->track, *top); *top = number;
    }
}
static void bind_row(row_slot_t *slot, int fresh){
    int prefix = g_view==VIEW_PLAYLISTS || (g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==1);
    int i = slot->index+prefix;
    if(fresh){
        slot->row = base_row();
        for(int j=0;j<3;j++) slot->label[j] = indic_label_create(slot->row);
        lv_obj_t *r = slot->row;
        if(g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==1){
            ui_on(r, scope_album_cb, LV_EVENT_SHORT_CLICKED, slot, "library.scope_album", UI_CORE);
            ui_on(r, scope_album_play_cb, LV_EVENT_LONG_PRESSED, slot, "library.scope_album_play.long", UI_CORE);
        } else if(g_view==VIEW_PLAYLISTS){
            ui_on(r, playlist_cb, LV_EVENT_CLICKED, slot, "library.playlist", UI_CORE);
        } else if(g_view==VIEW_ALBUMS || g_view==VIEW_ARTISTS || g_view==VIEW_GENRES){
            ui_on(r, group_cb, LV_EVENT_SHORT_CLICKED, slot, "library.group", UI_CORE);
            ui_on(r, group_play_cb, LV_EVENT_LONG_PRESSED, slot, "library.group_play.long", UI_CORE);
        } else if(g_view==VIEW_FAVS){
            ui_on(r, fav_row_cb, LV_EVENT_SHORT_CLICKED, slot, "library.fav_row", UI_CORE);
            ui_on(r, fav_row_cb, LV_EVENT_LONG_PRESSED, slot, "library.fav_row.long", UI_CORE);
        } else if(g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==2)
            ui_on(r, scope_song_cb, LV_EVENT_CLICKED, slot, "library.scope_song", UI_CORE);
        else ui_on(r, song_cb, LV_EVENT_CLICKED, slot, "library.song", UI_CORE);
    }
    row_slot_reset(slot);
    lv_obj_t *r=slot->row, *t=slot->label[0], *a=slot->label[1], *d=slot->label[2];
    lv_obj_set_size(r,268,ROW_H);
    lv_obj_set_style_radius(r,10,0);
    lv_obj_set_style_bg_color(r,TC(LIST_PRESSED),LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r,LV_OPA_70,LV_STATE_PRESSED);
    const char *top, *sub; char right[16], number[MDB_STR+16]; kit_value_kind_t kind;
    row_text(i,&top,&sub,right,sizeof right,number,sizeof number,&kind);
    int has_sub=sub && sub[0], has_right=right[0]!=0;
    lv_label_set_text(t,top); lv_label_set_long_mode(t,LV_LABEL_LONG_DOT);
    lv_obj_set_pos(t,12,has_sub?6:16); lv_obj_set_size(t,has_right?186:242,21);
    lv_obj_set_style_text_font(t,TF(USER_16),0); lv_obj_set_style_text_color(t,TC(TEXT_PRIMARY),0);
    lv_label_set_text(a,has_sub?sub:""); lv_label_set_long_mode(a,LV_LABEL_LONG_DOT);
    lv_obj_set_pos(a,12,28); lv_obj_set_size(a,has_right?186:242,17);
    lv_obj_set_style_text_font(a,TF(USER_14),0); lv_obj_set_style_text_color(a,TC(TEXT_SECONDARY),0);
    if(!has_sub) lv_obj_add_flag(a,LV_OBJ_FLAG_HIDDEN);
    indic_row_fit(r,t,has_sub?a:NULL);
    lv_label_set_text(d,right); lv_obj_set_pos(d,204,17); lv_obj_set_size(d,52,18);
    lv_obj_set_style_text_align(d,LV_TEXT_ALIGN_RIGHT,0); lv_obj_set_style_text_font(d,TF(UI_14),0);
    lv_obj_set_style_text_color(d,TC(TEXT_MUTED),0);
    if(has_right) kit_row_value(r,t,has_sub?a:NULL,d,kind);
    else lv_obj_add_flag(d,LV_OBJ_FLAG_HIDDEN);
    theme_list_row(r);
}
static void fill_stop(void){ g_jump_idx = -1; row_pool_clear(&g_rows); }
static void jump_finish(void){
    if(g_jump_idx < 0) return;
    int idx = g_jump_idx, dy = g_jump_dy;
    g_jump_idx = -1; g_jump_dy = g_jump_rest = 0;
    lv_obj_scroll_to_y(g_list,(idx+g_has_header)*(ROW_H+4)-dy,LV_ANIM_OFF);
    row_pool_update(&g_rows);
}
void library_jump_cancel(void){ g_jump_idx = -1; }
static void list_scroll_cb(lv_event_t *e){ (void)e; library_jump_cancel(); }
static void fill_start(int n){
    int two_line=0;
    unsigned scripts=0;
    for(int i=0;i<n;i++){
        const char *top,*sub; char right[16],number[MDB_STR+16]; kit_value_kind_t kind;
        row_text(i,&top,&sub,right,sizeof right,number,sizeof number,&kind);
        if(top[0] && sub && sub[0]) two_line=1;
        scripts |= indic_scripts(top) | indic_scripts(sub);
    }
    /* The playlist registry used one-line rows on main, without the shared
     * two-line envelope used by streamed Library views. Keep that geometry. */
    if(scripts && g_view!=VIEW_PLAYLISTS) g_row_height=LV_MAX(ROW_H,6+indic_font_height_scripts(TF(USER_16),scripts)+
        1+indic_font_height_scripts(TF(USER_14),scripts)+7);
    /* Headers remain flex children; pooled rows and extent ignore that layout. */
    for(uint32_t j=g_hdr_extra_px?1:0;j<lv_obj_get_child_count(g_list);j++)
        lv_obj_set_height(lv_obj_get_child(g_list,j),ROW_H);
    int prefix=g_view==VIEW_PLAYLISTS || (g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==1);
    if(prefix){
        lv_obj_t *r=base_row();
        const char *top,*sub; char right[16],number[MDB_STR+16]; kit_value_kind_t kind;
        row_text(0,&top,&sub,right,sizeof right,number,sizeof number,&kind);
        if(g_view==VIEW_PLAYLISTS){
            kit_row_layout(r,KIT_ROW_SYMBOL);
            ui_on(r,pl_new_cb,LV_EVENT_CLICKED,NULL,"library.pl_new",UI_CORE);
        } else ui_on(r,scope_all_cb,LV_EVENT_SHORT_CLICKED,NULL,"library.scope_all",UI_CORE);
        row_two(r,top,NULL,right,kind); theme_list_row(r);
    }
    int x = 9;
    if(!row_pool_start(&g_rows,g_list,n-prefix,ROW_H,4,g_hdr_extra_px+(g_has_header+prefix)*(ROW_H+4),x,
                       g_has_header+prefix+(g_hdr_extra_px!=0),prefix,two_line,bind_row)) ui_toast(tr("Out of memory"));
}

static void jump_to_letter(char L){
    if(g_count<=0) return;
    int idx=-1;
    for(int i=0;i<g_count;i++) if(g_first[i]==L){ idx=i; break; }
    if(idx<0) for(int i=0;i<g_count;i++) if(g_first[i]>=L){ idx=i; break; } /* nearest after */
    if(idx<0) idx=g_count-1;
    /* row pitch = ROW_H + the list's 4px flex pad_row, so idx*ROW_H alone lands
     * progressively short for later letters. */
    g_jump_idx = idx; g_jump_dy = 0; g_jump_rest = 0;
    jump_finish();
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
static void az_show(int on){
    if(on) lv_obj_clear_flag(g_az_btn, LV_OBJ_FLAG_HIDDEN);
    else { lv_obj_add_flag(g_az_btn, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(g_grid, LV_OBJ_FLAG_HIDDEN); }
    /* the list sits on the centre line, except when the A-Z button needs the right edge: then it steps left for it */
    if(g_list){
        lv_obj_set_x(g_list, on ? 30 : 37);
        g_rows.x = 9;
        for(int j=0;j<g_rows.capacity;j++) if(g_rows.slots[j].row)
            lv_obj_set_x(g_rows.slots[j].row,g_rows.x);
        lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, on ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
}

/* ---- populate ----------------------------------------------------------- */
static lv_obj_t *empty_label(const char *txt){
    lv_obj_t *l = indic_label_create(g_list);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_color(l, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(l, 268);
    theme_kit()->empty_state(KIT_EMPTY_LIBRARY, l);
    return l;
}
/* empty music view: the message + a tappable "Scan Library" so a new user isn't dead-ended */
void kit_stone_empty_scan(lv_obj_t *message, lv_obj_t *button);
static void scan_action_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    ui_rescan_library();
}
static void empty_scan(const char *txt){
    lv_obj_t *message = empty_label(txt);
    lv_obj_t *b = lv_button_create(g_list);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 200, 46);
    lv_obj_set_style_radius(b, 23, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    ui_on(b, scan_action_cb, LV_EVENT_CLICKED, NULL, "library.scan_action", UI_CORE);
    if(!strcmp(theme_kit()->id, "default")){
        lv_obj_update_layout(b);
        lv_area_t a; lv_obj_get_coords(b, &a);
        lv_obj_set_style_translate_y(b, 216 - (a.y1 + a.y2) / 2, 0);
    }
    lv_obj_t *l = indic_label_create(b);
    lv_label_set_text(l, tr_sym(LV_SYMBOL_REFRESH, tr("Scan Library")));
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
    kit_stone_empty_scan(message, b);
}

/* ---- Play All / Shuffle All header for song lists ----------------------- */
/* list_type + filter name for the current song view (0100 jump-table types:
 * 1=all, 2=artist, 3=album, 6=favourites, 10=genre). Returns 1 if playable. */
static int current_list_context(int *lt, char *name, int cap){
    if(g_view==VIEW_SONGS){ if(lt)*lt=1; if(name&&cap>0)name[0]=0; return 1; }
    if(g_view==VIEW_FAVS){  if(lt)*lt=6; if(name&&cap>0)name[0]=0; return 1; }
    if(g_view==VIEW_GROUP)  return library_drill_context(lt, name, cap);
    return 0;
}
/* Play the current list, setting the play-mode first (0=Sequential, 1=Shuffle).
 * Play-mode = 0102 (ground-truth captured 2026-06-25); ui_set_workmode applies it. */
static void play_list_mode(int mode){
    if(g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==2){     /* one album of an artist / genre: its own stock queue */
        ui_set_workmode(mode);
        if(scope_play_album(g_scope_album, mode == 1 ? -2 : -1)) screen_show(SCR_NOWPLAYING);
        return;
    }
    int lt; char nm[160];
    if(!current_list_context(&lt, nm, sizeof nm)) return;
    ui_set_workmode(mode);
    int pos = 1;
    /* shuffle: start on a random track (not always the first). Skip artist lists (lt==2):
     * the UI's split-artist count can exceed the player's exact ARTIST=? list -> out-of-range pos. */
    if(mode == 1 && g_count > 1 && lt != 2) pos = 1 + (rand() % g_count);
    /* V2.57 favourites start from a MY_LOVE.ID, not a position (index 0 is refused) */
    if(lt == 6 && fw_fav_play_by_love_id()){ if(pos > g_count || !ui_play_favorite(g_favs[pos-1].love_id, pos)) return; }
    else if(lt == 2 && !nm[0]){
        if(!missing_artist_play(mode == 1 ? -2 : -1)) return;
    }
    else if(lt == 2 && mdb_artist_mode()){          /* Artists by album artist: through the artist plan, or nothing */
        mdb_plan_t plan; int ok = 0;
        if(!mdb_artist_plan(nm, &plan)){ ui_toast(tr("Couldn't play that list")); return; }
        int i = (mode == 1 && plan.count > 1) ? rand() % plan.count : 0;
        ok = ui_play_plan(&plan, plan.ids[i]);
        mdb_plan_free(&plan);
        if(!ok) return;                        /* refused or not sent: ui_play_plan already said why; stay on the list */
    }
    else if(!ui_play_list(lt, nm, pos)) return;
    screen_show(SCR_NOWPLAYING);
}
static void play_all_cb(lv_event_t *e){    if(lv_event_get_code(e)==LV_EVENT_CLICKED) play_list_mode(0); } /* sequential */
static void shuffle_all_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED) play_list_mode(1); } /* shuffle */

static void hdr_btn(lv_obj_t *row, int x, const char *txt, lv_event_cb_t cb){
    lv_obj_t *b = lv_button_create(row);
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
static void add_album_cover_header(const char *album, const char *artist){
    lv_obj_t *r = lv_obj_create(g_list);
    lv_obj_remove_style_all(r);
    artist = mdb_artist_missing(artist) ? "Unknown artist" : artist;
    int has_artist = 1;
    int hdr_h = has_artist ? 196 : 172;
    lv_obj_set_size(r, 286, hdr_h);   /* full list width so the cover screen-centres */
    g_hdr_extra_px = hdr_h + 4;        /* +flex pad_row: the A-Z scroll math subtracts this leading height */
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
        lv_label_set_long_mode(a, LV_LABEL_LONG_DOT); lv_obj_set_width(a, 240);
        lv_obj_set_style_text_align(a, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(a, artist);
        lv_obj_set_style_text_font(a, TF(USER_16), 0);
        lv_obj_set_style_text_color(a, TC(TEXT_MUTED), 0);
        lv_obj_align(a, LV_ALIGN_TOP_MID, CX, 166);
    }
}

/* the first row of a song list: [ Play All ] [ Shuffle ]. centered=1 screen-centres the pair (used under
 * the album cover card, so it lines up with the centred cover instead of the left-aligned list rows). */
static void add_play_header(int centered){
    lv_obj_t *r = lv_obj_create(g_list);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, centered ? 286 : 268, ROW_H);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    int base = centered ? 16 : 0;                 /* r-local 16 => screen-centre (list is at x30/w286) */
    hdr_btn(r, base,       tr_sym(LV_SYMBOL_PLAY, "Play All"), play_all_cb);
    hdr_btn(r, base + 140, tr_sym(LV_SYMBOL_SHUFFLE, "Shuffle"), shuffle_all_cb);
    g_has_header = 1;
}

/* "Playlist" button under Play All / Shuffle on an album, artist or genre song list: opens the add-to-playlist picker with
 * exactly the songs this list shows (g_buf, i.e. the same membership the view uses: first-artist split / Album Artist
 * setting / one album of an artist), so each CUE/ISO track is added as its own row. */
static void add_plist_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    if(!g_buf || g_count <= 0 || (g_view!=VIEW_GROUP)){ ui_toast(tr("Nothing to add")); return; }
    int *ids = malloc((size_t)g_count * sizeof *ids);
    if(!ids){ ui_toast(tr("Out of memory")); return; }
    for(int i=0;i<g_count;i++) ids[i] = g_buf[i]->id;
    plpick_set_ids(ids, g_count);
    free(ids);
    screen_show(SCR_PLPICK);
}
static void add_plist_row(int centered){
    lv_obj_t *r = lv_obj_create(g_list);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, centered ? 286 : 268, ROW_H);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    hdr_btn(r, (centered ? 16 : 0) + 70, tr_sym(LV_SYMBOL_PLUS, "Playlist"), add_plist_cb);   /* centred under the pair above */
    g_has_header = 2;                            /* Play All / Shuffle + this row */
}

static const char *VIEW_TITLE[] = { "Library","Songs","Albums","Artists","Playlists","Favourites","Genres","","Most Played","Recently Played","History" };
/* keep VIEW_TITLE[] in lockstep with the view enum so VIEW_TITLE[g_view] can't read out of bounds */
_Static_assert(sizeof(VIEW_TITLE)/sizeof(VIEW_TITLE[0]) == VIEW_COUNT, "VIEW_TITLE must have one entry per view");

static void library_reload_read(void){
    if(!g_list) return;
    if(g_lhint){ lv_obj_add_flag(g_lhint, LV_OBJ_FLAG_HIDDEN); g_lhint_ch = 0; if(g_lhint_timer) lv_timer_pause(g_lhint_timer); }  /* don't leave a stale A-Z hint across views */
    fill_stop();              /* cancel any in-flight stream before wiping rows */
    lv_obj_clean(g_list);
    g_count = 0;
    g_has_header = 0;
    g_hdr_extra_px = 0;
    g_row_height = 52;
    lv_obj_scroll_to_y(g_list, 0, LV_ANIM_OFF);

    const char *ttl = (g_view==VIEW_GROUP) ? ((g_drill_kind!=1 && g_scope_lvl==2) ? g_scope_album : g_drill) : VIEW_TITLE[g_view];
    if(g_view==VIEW_GROUP && g_drill_kind==2 && g_scope_lvl!=2 && !g_drill[0]) ttl = "Unknown artist";
    theme_title_text(g_title, (g_view==VIEW_GROUP) ? ttl : tr(ttl));
    az_show(0);

    /* one-time discoverability hints for the invisible long-press actions */
    static int s_group_hold_hint=0, s_fav_hold_hint=0;
    if((g_view==VIEW_ALBUMS || g_view==VIEW_ARTISTS || g_view==VIEW_GENRES) && !s_group_hold_hint){
        s_group_hold_hint=1; ui_toast(tr("Hold an item to play all"));
    } else if(g_view==VIEW_FAVS && !s_fav_hold_hint){
        s_fav_hold_hint=1; ui_toast(tr("Hold to remove"));
    }

    char dur[12];

    if(g_view==VIEW_MENU){
        /* "Most Played" + "Recently Played" are play STATS, not catalog axes -> grouped under History */
        static const char *CATS[] = { "Songs","Albums","Artists","Genres","Playlists","Favourites","Folders","Books","History" };
        static const int   CATV[] = { VIEW_SONGS,VIEW_ALBUMS,VIEW_ARTISTS,VIEW_GENRES,VIEW_PLAYLISTS,VIEW_FAVS,CAT_FOLDERS,CAT_BOOKS,VIEW_HISTORY };
        for(int i=0;i<(int)(sizeof CATS/sizeof CATS[0]);i++){
            if(!DISKOS_AUDIOBOOKS && CATV[i]==CAT_BOOKS) continue;   /* compile-time gate (DISKOS_AUDIOBOOKS, currently 1): hides the Books row when the audiobook feature is built out */
            lv_obj_t *r = base_row();
            ui_on(r, menu_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)CATV[i], "library.menu", UI_CORE);
            row_two(r, tr(CATS[i]), NULL, NULL, KIT_VALUE_COUNT);
            lv_obj_t *ch = indic_label_create(r);
            lv_label_set_text(ch, LV_SYMBOL_RIGHT);
            lv_obj_set_pos(ch, 240, 17);
            lv_obj_set_style_text_color(ch, TC(TEXT_DISABLED), 0);
            theme_list_row(r);
        }
        return;
    }
    if(g_view==VIEW_HISTORY){          /* sub-menu: the two play-stats views */
        static const char *HCATS[] = { "Most Played","Recently Played" };
        static const int   HCATV[] = { VIEW_MOSTPLAYED, VIEW_RECENT };
        for(int i=0;i<2;i++){
            lv_obj_t *r = base_row();
            ui_on(r, menu_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)HCATV[i], "library.menu", UI_CORE);
            row_two(r, tr(HCATS[i]), NULL, NULL, KIT_VALUE_COUNT);
            lv_obj_t *ch = indic_label_create(r);
            lv_label_set_text(ch, LV_SYMBOL_RIGHT);
            lv_obj_set_pos(ch, 240, 17);
            lv_obj_set_style_text_color(ch, TC(TEXT_DISABLED), 0);
            theme_list_row(r);
        }
        return;
    }

    (void)dur;
    if(g_view==VIEW_SONGS || g_view==VIEW_GROUP){
        lib_alloc_buffers(mdb_song_count());
    }
    if(g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==1){       /* artist / genre -> its albums */
        lib_ensure_group_cap(mdb_scope_albums(scope_kind(), g_drill, NULL, NULL, NULL, 0) + 1);
        int cap = g_grp_cap < g_first_cap ? g_grp_cap : g_first_cap;
        int n = mdb_scope_albums_buckets(scope_kind(), g_drill, g_gnames, g_gartists, g_gcounts,
                                        cap > 0 ? cap - 1 : 0, g_first ? g_first + 1 : NULL);
        if(n > cap - 1) n = cap - 1;
        if(n <= 0) g_scope_lvl = 0;                                     /* the albums went away (rescan): show the flat list */
        else {
            g_scope_total = (g_drill_kind==3) ? mdb_genre_songs(g_drill, g_buf, g_alloc_n) : mdb_artist_songs(g_drill, g_buf, g_alloc_n);
            g_first[0] = '#';
            g_count = n + 1; fill_start(n + 1);
            if(n > 12) az_show(1);
            return;
        }
    }
    if(g_view==VIEW_SONGS || g_view==VIEW_GROUP){
        lib_ensure_first_cap(g_alloc_n);
        int cap = g_alloc_n < g_first_cap ? g_alloc_n : g_first_cap;
        int n;
        if(g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==2) n=mdb_scope_album_songs(scope_kind(),g_drill,g_scope_album,g_buf,cap);
        else if(g_view==VIEW_GROUP) n=(g_drill_kind==1)?mdb_album_songs(g_drill,g_buf,cap):(g_drill_kind==3)?mdb_genre_songs(g_drill,g_buf,cap):mdb_artist_songs(g_drill,g_buf,cap);
        else { n=mdb_song_count(); if(n>cap) n=cap; for(int i=0;i<n;i++) g_buf[i]=mdb_song(i); }
        if(n<=0){ empty_scan(tr("No songs found")); return; }
        int is_album = (g_view==VIEW_GROUP && (g_drill_kind==1 || g_scope_lvl==2));
        if(is_album) add_album_cover_header(g_scope_lvl==2 && g_drill_kind!=1 ? g_scope_album : g_drill, n>0 ? g_buf[0]->artist : NULL);  /* album drill: cover on top */
        add_play_header(is_album);                                       /* centre the pair under the album cover */
        if(g_view==VIEW_GROUP) add_plist_row(is_album);                  /* album / artist / genre: add these songs to a playlist */
        for(int i=0;i<n;i++) g_first[i]=first_letter(g_buf[i]->title);
        g_count=n; fill_start(n);
        if(g_view==VIEW_SONGS) az_show(1);
    } else if(g_view==VIEW_ALBUMS){
        lib_ensure_group_cap(mdb_album_count());
        int cap = g_grp_cap < g_first_cap ? g_grp_cap : g_first_cap;
        int n=mdb_albums(g_gnames,g_gartists,g_gcounts,cap);
        if(n<=0){ empty_scan(tr("No albums found")); return; }
        for(int i=0;i<n;i++) g_first[i]=mdb_album_bucket(i);
        g_count=n; fill_start(n); az_show(1);
    } else if(g_view==VIEW_ARTISTS){
        lib_ensure_group_cap(mdb_artist_count());
        int cap = g_grp_cap < g_first_cap ? g_grp_cap : g_first_cap;
        int n=mdb_artists(g_gnames,cap);
        if(n<=0){ empty_scan(tr("No artists found")); return; }
        for(int i=0;i<n;i++) g_first[i]=mdb_browse_bucket(1,g_gnames[i]);
        g_count=n; fill_start(n); az_show(1);
    } else if(g_view==VIEW_GENRES){
        lib_ensure_group_cap(mdb_genre_count());
        int cap = g_grp_cap < g_first_cap ? g_grp_cap : g_first_cap;
        int n=mdb_genres(g_gnames,g_gcounts,cap);
        if(n<=0){ empty_scan(tr("No genres found")); return; }
        for(int i=0;i<n;i++) g_first[i]=first_letter(g_gnames[i]);
        g_count=n; fill_start(n); az_show(1);
    } else if(g_view==VIEW_FAVS){
        /* favourites can outnumber SONG (a favourite whose song left the library stays in MY_LOVE - and in the V2.57
         * queue), so the song-sized buffers must grow to show every one. The rows were cleaned above. */
        int need = mdb_favorite_count();
        if(need < 0) need = mdb_total_song_count();
        if(need < 0) need = mdb_song_count() > 256 ? mdb_song_count() : 256;
        lib_ensure_fav_cap(need);
        lib_ensure_first_cap(need);
        int n=mdb_favorites(g_favs, g_fav_cap < g_first_cap ? g_fav_cap : g_first_cap, fw_fav_play_by_love_id());
        if(n<=0){ empty_label(tr("No Favourites yet")); return; }
        add_play_header(0);
        for(int i=0;i<n;i++) g_first[i]=first_letter(g_favs[i].title);
        g_count=n; fill_start(n); az_show(1);
    } else if(g_view==VIEW_MOSTPLAYED || g_view==VIEW_RECENT){
        int need = mdb_stats_count(g_view==VIEW_RECENT);
        if(need < 0) need = mdb_total_song_count();
        if(need < 0) need = mdb_song_count() > 256 ? mdb_song_count() : 256;
        lib_ensure_fav_cap(need);
        int n = (g_view==VIEW_MOSTPLAYED) ? mdb_mostplayed(g_favs, g_fav_cap) : mdb_recent(g_favs, g_fav_cap);
        if(n<=0){ empty_label(tr("Nothing played yet")); return; }
        g_count=n; fill_start(n);   /* ordered by plays / recency -> no Play-All header, no A-Z */
    } else { /* VIEW_PLAYLISTS */
        /* grow the buffers to the real playlist count (kept file-scope: playlist_cb reads
         * g_plids[i]/g_plnames[i] after this returns). A partial realloc keeps the old cap. */
        int num = mdb_playlist_num();
        /* overflow-guard the size_t multiply on 32-bit: MDB_STR is the larger stride so it
         * bounds both arrays. A pathological count just keeps the old capacity. */
        if(num > g_plcap && (size_t)num <= ((size_t)-1) / MDB_STR){
            char (*nn)[MDB_STR] = realloc(g_plnames, (size_t)num*MDB_STR);
            long  *ni           = realloc(g_plids,   (size_t)num*sizeof(long));
            int   *nc           = realloc(g_plcounts, (size_t)num*sizeof(int));
            if(nc) g_plcounts = nc;
            if(nn) g_plnames = nn;
            if(ni) g_plids   = ni;
            if(nn && ni && nc) g_plcap = num;
        }
        int n = (g_plcap > 0 && g_plnames && g_plids && g_plcounts) ? mdb_playlists_counted(g_plnames, g_plids, g_plcounts, g_plcap) : 0;
        g_count = n + 1;
        fill_start(g_count);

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
typedef struct { int view, kind, lvl, from; char drill[MDB_STR], album[MDB_STR]; } lib_ctx_t;
typedef struct { int valid, named, idx, off, y; lib_ctx_t ctx; char a[2*MDB_STR + 2]; } lib_place_t;
static lib_place_t g_keep[PLACE_DEPTH];   /* [d] = where depth d was when the user drilled below it */
static lib_place_t g_rest;                 /* the place the pending restore jump is heading for */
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
static int place_rows(const lib_ctx_t *c){
    if(c->view == VIEW_MENU || c->view == VIEW_HISTORY)
        return g_list ? (int)lv_obj_get_child_count(g_list) : 0;     /* built at once, every child is a row */
    return g_count;
}
/* The name of row i where rows have one (a list of names), so a changed list still finds it. Returns 0 for rows known by number only. */
static int place_key(const lib_ctx_t *c, int i, char *a, size_t cap){
    a[0] = 0;
    if(i < 0) return 0;
    if(c->view == VIEW_ARTISTS || c->view == VIEW_GENRES || c->view == VIEW_ALBUMS){
        if(!g_gnames || i >= g_grp_cap) return 0;
        snprintf(a, cap, "%s", g_gnames[i]);
        /* The album name is the key; its representative artist only breaks ties between copied names. */
        if(c->view == VIEW_ALBUMS && cap > MDB_STR)
            snprintf(a + MDB_STR, cap - MDB_STR, "%s", g_gartists ? g_gartists[i] : "");
        return 1;
    }
    if(c->view == VIEW_GROUP && c->kind != 1 && c->lvl == 1){
        if(i == 0){ snprintf(a, cap, "%c", 1); return 1; }             /* the All Songs row */
        if(!g_gnames || i - 1 >= g_grp_cap) return 0;
        snprintf(a, cap, "%s", g_gnames[i - 1]);
        return 1;
    }
    if(c->view == VIEW_PLAYLISTS){
        if(i == 0){ snprintf(a, cap, "%c", 1); return 1; }             /* the New Playlist row */
        if(!g_plids || i - 1 >= g_plcap) return 0;
        snprintf(a, cap, "%ld", g_plids[i - 1]);
        return 1;
    }
    return 0;
}
static void place_forget(void){
    memset(g_keep, 0, sizeof g_keep);
    g_keep_skip = 1;
}
/* Note where the list shown for c is scrolled to. Call before the rows are rebuilt. */
static void place_capture(const lib_ctx_t *c, lib_place_t *p){
    memset(p, 0, sizeof *p);
    if(!g_list) return;
    if(g_jump_idx >= 0 && g_jump_rest){ *p = g_rest; return; }       /* a restore still on its way is where the user is going */
    int n = place_rows(c);
    if(n <= 0) return;
    const int pitch = ROW_H + 4;
    int y = lv_obj_get_scroll_y(g_list), pos = y - g_hdr_extra_px, k = -1;
    p->ctx = *c; p->valid = 1; p->y = y; p->idx = -1;
    if(pos >= 0) k = pos / pitch - g_has_header;
    if(k < 0) return;                                              /* still in the cover / Play All area: keep the offset */
    if(k >= n) k = n - 1;
    p->idx = k;
    p->off = g_hdr_extra_px + (k + g_has_header) * pitch - y;      /* where that row's top sits against the list top */
    p->named = place_key(c, k, p->a, sizeof p->a);
}
/* Scroll the rebuilt list (context c, already built) back to p. */
static void place_apply(const lib_place_t *p, const lib_ctx_t *c){
    if(!p->valid || !g_list || !ctx_same(&p->ctx, c)) return;
    int n = place_rows(c);
    if(n <= 0) return;
    lv_obj_update_layout(g_list);
    if(p->idx < 0){ lv_obj_scroll_to_y(g_list, p->y, LV_ANIM_OFF); return; }
    int j = p->idx < n ? p->idx : n - 1;
    if(p->named){
        char a[2*MDB_STR + 2];
        int found = -1, names = 0, exact = -1, matches = 0;
        for(int i = 0; i < n; i++){
            if(!place_key(c, i, a, sizeof a) || strcmp(a, p->a)) continue;
            found = i; names++;
            if(c->view != VIEW_ALBUMS || !strcmp(a + MDB_STR, p->a + MDB_STR)){
                exact = i; matches++;
            }
        }
        if(names == 1) j = found;             /* the same album can acquire a different representative artist */
        else if(matches == 1) j = exact;      /* use the artist only when it disambiguates copied album names */
        /* Missing or ambiguous keys keep the bounded row index instead of choosing an arbitrary first match. */
    }
    g_rest = *p;
    g_jump_idx = j; g_jump_dy = p->off - g_hdr_extra_px; g_jump_rest = 1;
    jump_finish();
}
/* What the reload from context was to context now should remember / restore. Returns 1 when out is a place to restore. */
static int place_plan(const lib_ctx_t *was, const lib_ctx_t *now, lib_place_t *out){
    if(g_keep_skip){ g_keep_skip = 0; return 0; }
    if(ctx_same(was, now)){ place_capture(was, out); return out->valid; }
    int dw = ctx_depth(was), dn = ctx_depth(now);
    if(dn > dw){
        for(int d = dn; d < PLACE_DEPTH; d++) g_keep[d].valid = 0;   /* levels below the new one are stale */
        if(dw < PLACE_DEPTH) place_capture(was, &g_keep[dw]);
    } else if(dn < dw && dn < PLACE_DEPTH){
        lib_place_t *s = &g_keep[dn];
        if(s->valid && ctx_same(&s->ctx, now)){ *out = *s; s->valid = 0; return 1; }
    }
    return 0;
}
static void library_reload(void){
    static int view=VIEW_MENU, kind, level, from, deep;
    static char drill[MDB_STR], album[MDB_STR];
    int needs_db=g_view==VIEW_GROUP || g_view==VIEW_FAVS || g_view==VIEW_PLAYLISTS ||
                 g_view==VIEW_MOSTPLAYED || g_view==VIEW_RECENT;
    if(needs_db && !mdb_ui_read_begin()){
        /* Old row callbacks must keep the context of the rows still on screen. */
        g_view=view; g_drill_kind=kind; g_scope_lvl=level; g_scope_from_albums=from; g_deeplink=deep;
        snprintf(g_drill,sizeof g_drill,"%s",drill); snprintf(g_scope_album,sizeof g_scope_album,"%s",album);
        ui_toast(tr("Library busy - reopen to refresh")); return;
    }
    lib_ctx_t was, now, rest_ctx; lib_place_t rest;
    ctx_make(&was, view, kind, level, from, drill, album);
    ctx_make(&now, g_view, g_drill_kind, g_scope_lvl, g_scope_from_albums, g_drill, g_scope_album);
    int restore = g_list ? place_plan(&was, &now, &rest) : 0;   /* before the rows are rebuilt */
    library_reload_read();
    view=g_view; kind=g_drill_kind; level=g_scope_lvl; from=g_scope_from_albums; deep=g_deeplink;
    snprintf(drill,sizeof drill,"%s",g_drill); snprintf(album,sizeof album,"%s",g_scope_album);
    if(restore){   /* the drill may have fallen back to the flat list: compare with what was built */
        ctx_make(&rest_ctx, g_view, g_drill_kind, g_scope_lvl, g_scope_from_albums, g_drill, g_scope_album);
        place_apply(&rest, &rest_ctx);
    }
    if(needs_db) mdb_ui_read_end();
}

void library_set_song_click_cb(library_song_click_cb_t cb){ g_song_cb=cb; }

/* Rebuild the current Library view from the DB - used after an external change
 * (e.g. a playlist deleted from the playlist view) so the list isn't stale. */
void library_refresh(void){ if(g_list) library_reload(); }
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
    extern void ui_library_check(void) __attribute__((weak));
    if(ui_library_check) ui_library_check();
    if(!g_jump_rest) g_jump_idx = -1;       /* a return must keep a restore waiting on the streamed fill */
    if(g_reset_top){
        g_reset_top = 0;
        g_view = VIEW_MENU; g_drill_kind = 0; g_scope_lvl = 0; g_scope_from_albums = 0; g_deeplink = 0;
        g_drill[0] = 0; g_scope_album[0] = 0;
        place_forget();                      /* a fresh start: no level remembers where it was */
        if(g_list) library_reload();         /* the menu needs no database read; it stops any fill, scrolls to the top */
        return;
    }
    if(g_view == VIEW_GROUP || g_view == VIEW_PLAYLISTS || g_view == VIEW_FAVS ||
       g_view == VIEW_MOSTPLAYED || g_view == VIEW_RECENT) library_refresh();
    else {
        /* The rows are kept, so the list stays where it was left (Songs -> Now Playing -> Back); a fresh start from Home
         * took the reset_top branch above. Keep the dismissal of the rim-scroll hint. */
        if(g_lhint){ lv_obj_add_flag(g_lhint, LV_OBJ_FLAG_HIDDEN); g_lhint_ch = 0; if(g_lhint_timer) lv_timer_pause(g_lhint_timer); }
    }
    row_pool_update(&g_rows);
}
/* The Artists grouping changed (Settings): an open artist drill's key may not exist in the new grouping, so step back
 * to the Artists list; whatever Library shows is rebuilt from the new keys. */
void library_artist_mode_changed(void){
    if(g_view == VIEW_GROUP && g_drill_kind == 2){ g_view = VIEW_ARTISTS; g_drill_kind = 0; }
    place_forget();                          /* the keys changed: start at the top */
    if(g_list) library_reload();
}
lv_obj_t *library_scroller(void){ return g_list; }

/* If the user is inside an album/artist/genre drill-in, report the player
 * list_type (3=album,2=artist,10=genre) + name so a song tap plays the exact
 * track within that list. Returns 0 when in a flat view (Songs/Search/Favs),
 * where the caller falls back to the song's own album. */
int library_drill_context(int *list_type, char *name, int cap){
    if(g_view != VIEW_GROUP) return 0;
    int lt = (g_drill_kind==1)?3 : (g_drill_kind==3)?10 : 2;
    if(list_type) *list_type = lt;
    if(name && cap>0) snprintf(name, cap, "%s", g_drill);
    return 1;
}

/* deep-link from the Now Playing 3-dot menu: jump straight to an album/artist */
void library_open_album(const char *name){
    g_reset_top=0; g_view=VIEW_GROUP; g_drill_kind=1; g_scope_lvl=0; g_scope_from_albums=0; g_deeplink=1; snprintf(g_drill, MDB_STR, "%s", name); place_forget(); library_reload();
}
void library_open_artist(const char *name){
    g_reset_top=0; g_view=VIEW_GROUP; g_drill_kind=2; g_scope_lvl=0; g_scope_from_albums=0; g_deeplink=1; snprintf(g_drill, MDB_STR, "%s", name); place_forget(); library_reload();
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
    if(!g_list || !g_lhint || g_count <= 0) return;
    /* Only the views that actually fill g_first[] (alphabetical lists) get the A-Z scrubber hint.
     * MostPlayed/Recent/History (and Menu/Playlists) never populate g_first, so reading it there
     * showed stale letters from a prior view. Allowlist, so any new view defaults to no hint. */
    if(!(g_view==VIEW_SONGS || g_view==VIEW_GROUP || g_view==VIEW_ALBUMS ||
         g_view==VIEW_ARTISTS || g_view==VIEW_GENRES || g_view==VIEW_FAVS)) return;
    int pitch = ROW_H + 4;
    int idx = (lv_obj_get_scroll_y(g_list) - g_hdr_extra_px)/pitch - g_has_header;
    if(idx < 0) idx = 0; else if(idx >= g_count) idx = g_count - 1;
    char ch = g_first[idx];
    if(ch && ch != g_lhint_ch){ g_lhint_ch = ch; char b[2]={ch,0}; lv_label_set_text(g_lhint_lbl, b); }
    if(g_lhint_timer) lv_timer_resume(g_lhint_timer);
    g_lhint_tick = lv_tick_get();
    lv_obj_clear_flag(g_lhint, LV_OBJ_FLAG_HIDDEN);
}

/* Rows and the fill timer must be cleared before growing scratch. */
static void lib_alloc_buffers(int songs){
    if(songs <= g_alloc_n) return;
    const mdb_song_t **buf = realloc(g_buf, (size_t)songs * sizeof *buf);
    if(buf){ g_buf = buf; g_alloc_n = songs; }
}
void library_ensure_capacity(void){
    /* The next reload sizes only the active view, after stopping its fill. */
}
static void lib_ensure_first_cap(int need){
    if(need <= g_first_cap) return;
    char *f = realloc(g_first, (size_t)need);
    if(f){ g_first = f; g_first_cap = need; }
}
static void lib_ensure_group_cap(int need){
    if(need > g_grp_cap){
        char (*a)[MDB_STR] = realloc(g_gnames, (size_t)need * sizeof *a);
        if(!a) return;
        g_gnames = a;
        char (*b)[MDB_STR] = realloc(g_gartists, (size_t)need * sizeof *b);
        if(!b) return;
        g_gartists = b;
        int *c = realloc(g_gcounts, (size_t)need * sizeof *c);
        if(!c) return;
        g_gcounts = c;
        g_grp_cap = need;
    }
    lib_ensure_first_cap(need);
}
static void lib_ensure_fav_cap(int need){
    if(need > g_fav_cap){
        mdb_song_t *f = realloc(g_favs, (size_t)need * sizeof *f);
        if(f){ g_favs = f; g_fav_cap = need; }
    }
}

void library_create(lv_obj_t *root){
    if(theme_screen_plain(THEME_PLAIN_LIBRARY)) theme_screen_solid(root);   /* the theme draws Library plain */
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    g_title = ui_header_cb(root, "Library", back_cb);   /* shared header; back_cb pops the internal view stack */

    g_list = lv_obj_create(root);
    lv_obj_remove_style_all(g_list);
    lv_obj_set_pos(g_list, 30, LIST_Y); lv_obj_set_size(g_list, 286, LIST_H);
    lv_obj_set_style_bg_opa(g_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_bottom(g_list, 44, 0);   /* round bottom bezel */
    lv_obj_set_style_pad_row(g_list, 4, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(g_list, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_add_event_cb(g_list, list_scroll_cb, LV_EVENT_SCROLL_BEGIN, NULL);

    /* "A-Z" button (bottom-right) opens the alphabet grid */
    g_az_btn = lv_button_create(root);
    lv_obj_remove_style_all(g_az_btn);
    lv_obj_set_pos(g_az_btn, 302, 158); lv_obj_set_size(g_az_btn, 44, 44);
    lv_obj_set_style_radius(g_az_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(g_az_btn, TC(SURFACE_RAISED), 0);
    lv_obj_set_style_bg_opa(g_az_btn, LV_OPA_90, 0);
    ui_on(g_az_btn, az_btn_cb, LV_EVENT_CLICKED, NULL, "library.az_btn", UI_CORE);
    lv_obj_t *azl=indic_label_create(g_az_btn); lv_label_set_text(azl,"A-Z");
    lv_obj_set_style_text_font(azl,TF(UI_14),0);
    lv_obj_set_style_text_color(azl,TC(TEXT_PRIMARY),0); lv_obj_center(azl);
    lv_obj_add_flag(g_az_btn, LV_OBJ_FLAG_HIDDEN);

    /* alphabet grid overlay */
    g_grid = lv_obj_create(root);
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
    g_lhint = lv_obj_create(root);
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

    mdb_load();
    library_reload();
}

#ifdef DISKOS_HOST
/* Logical access for behaviour probes; inspecting a name must not scroll. */
int library_host_rows(void){
    return g_rows.extent ? g_rows.count+g_rows.phase : (int)lv_obj_get_child_count(g_list);
}
int library_host_top(int logical){
    if(g_rows.extent && logical>=g_rows.phase)
        return g_rows.start+(logical-g_rows.phase)*g_rows.pitch-lv_obj_get_scroll_y(g_list);
    lv_obj_t *r=lv_obj_get_child(g_list,logical);
    return r ? lv_obj_get_y(r)-lv_obj_get_scroll_y(g_list) : 0;
}
const char *library_host_text(int logical, int subtitle){
    static char text[MDB_STR+16];
    if(g_rows.extent && logical>=g_rows.phase){
        int i=logical-g_rows.phase;
        if(i>=g_rows.count) return "";
        const char *top,*sub; char right[16],number[MDB_STR+16]; kit_value_kind_t kind;
        int prefix=g_view==VIEW_PLAYLISTS || (g_view==VIEW_GROUP && g_drill_kind!=1 && g_scope_lvl==1);
        row_text(i+prefix,&top,&sub,right,sizeof right,number,sizeof number,&kind);
        snprintf(text,sizeof text,"%s",subtitle ? (sub?sub:"") : top); return text;
    }
    lv_obj_t *r=lv_obj_get_child(g_list,logical),*t=r?lv_obj_get_child(r,subtitle):NULL;
    return t && lv_obj_check_type(t,&lv_label_class) ? lv_label_get_text(t) : "";
}
lv_obj_t *library_host_row(int logical){
    if(g_rows.extent && logical>=g_rows.phase) return row_pool_host_bind(&g_rows,logical-g_rows.phase);
    return lv_obj_get_child(g_list,logical);
}
#endif
