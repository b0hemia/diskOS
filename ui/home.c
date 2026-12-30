/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "indic.h"
#include "screens.h"
#include "i18n.h"
#include "theme.h"
#include "theme_kit.h"
#include "theme_engine.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int ui_label_input_changed(lv_obj_t *obj, const char *txt);   /* ui.c: a label's text only when its input changes */
int ui_label_set_changed(lv_obj_t *obj, const char *txt);

LV_FONT_DECLARE(font_weather16)
enum { NP_GEOM_N = 17 };

typedef struct {
    lv_font_t weather_font, weather_icons;
    lv_obj_t *clock;
    lv_obj_t *clock_sub;
    lv_obj_t *home_bg;
    lv_obj_t *home_scrim;
    lv_obj_t *status;
    lv_obj_t *weather;
    lv_obj_t *status_arc;
    lv_obj_t *np_capsule;
    lv_obj_t *np_thumb;
    lv_obj_t *np_art_img;
    lv_obj_t *np_thumb_glyph;
    lv_obj_t *np_title;
    lv_obj_t *np_artist;
    lv_obj_t *np_state;
    int art_on, home_bg_on, progress, has_track, rx_owned, np_fit_settled;
    intptr_t np_fit_geom[4][NP_GEOM_N];
    lv_color_t accent;
} home_view_t;

static home_view_t live_home = {.art_on = 1, .home_bg_on = 1};
static home_view_t *home = &live_home;

void home_set_art_enabled(int on){
    home->art_on = on;
    if(!on && home->np_art_img) lv_obj_add_flag(home->np_art_img, LV_OBJ_FLAG_HIDDEN);
}
#ifdef DISKOS_HOST
static kit_matrix_clock_t g_mc[2];
#define g_mclock (g_mc[0].canvas)

/* The colon is steady: it is shown exactly while its clock's canvas is shown (mclock_place sets both). This only
 * re-asserts that after navigation and backlight changes, and touches a flag only when it is wrong, so a settled
 * clock costs no invalidation. */
void mclock_sync(int backlight_on){
    (void)backlight_on;
    for(int h = 0; h < 2; h++){
        if(!g_mc[h].canvas) continue;
        int hide = lv_obj_has_flag(g_mc[h].canvas, LV_OBJ_FLAG_HIDDEN);
        for(int k = 0; k < 2; k++){
            if(lv_obj_has_flag(g_mc[h].colon[k], LV_OBJ_FLAG_HIDDEN) == hide) continue;
            if(hide) lv_obj_add_flag(g_mc[h].colon[k], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_remove_flag(g_mc[h].colon[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
}
int mclock_new(int h, lv_obj_t *parent, int y){
    if(h < 0 || h > 1) return -1;
    return kit_matrix_clock_create(&g_mc[h], parent, y, TC(TEXT_PRIMARY), TC(ACCENT_PRIMARY)) ? 0 : -1;
}
void mclock_set(int h, const char *text){
    if(h >= 0 && h < 2) kit_matrix_clock_set(&g_mc[h], text);
}
void mclock_place(int h, int y, int shown){
    if(h >= 0 && h < 2) kit_matrix_clock_place(&g_mc[h], y, shown);
}
int mclock_host_colons_shown(int h){
    int n = 0;
    if(h >= 0 && h < 2 && g_mc[h].canvas) for(int k = 0; k < 2; k++) n += !lv_obj_has_flag(g_mc[h].colon[k], LV_OBJ_FLAG_HIDDEN);
    return n;
}
#else
void mclock_sync(int backlight_on){ (void)backlight_on; }
#endif
static home_settings_click_cb_t g_settings_cb;

#define HOME_TAP_SLOP 16   /* a press that moved further was a swipe (Home -> Apps), not a tap */
static void nav_event_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (ui_press_travel() > HOME_TAP_SLOP) return;
    screen_show((int)(uintptr_t)lv_event_get_user_data(e));
}

/* Tap the home weather glance -> open the full weather app (the natural glance->detail flow, so the
 * app no longer needs a buried Apps entry). No-op when the line is empty (weather off). */
static void weather_event_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (ui_press_travel() > HOME_TAP_SLOP) return;   /* the line spans the screen: a swipe usually starts on it */
    const char *t = home->weather ? lv_label_get_text(home->weather) : NULL;
    if (t && t[0]) weather_app_open();
}

static void pp_event_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED){
        if(ui_press_travel() > HOME_TAP_SLOP) return;   /* a swipe across the key must not pause the music */
        if(ui_transport_command("0201000C0000") < 0) return;
        if (home->np_state) ui_pp_glyph(home->np_state, ui_pp_icon_playing(ui_transport_playing()));
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text,
                            const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    return label;
}

/* A wide rounded "pill" button: icon + label, left-aligned, vertically centered. */
static lv_obj_t *make_pill(lv_obj_t *parent, int x, int y, int w, int h,
                           const char *symbol, const char *text,
                           lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, h / 2, 0);
    lv_obj_set_style_bg_color(btn, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(btn, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, TC(OUTLINE_BRIGHT), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_10, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    ui_on(btn, cb, LV_EVENT_CLICKED, user_data, "home.library", UI_CORE);   /* the only pill: Library */

    lv_obj_t *ic = lv_label_create(btn);
    lv_label_set_text(ic, symbol);
    lv_obj_set_style_text_font(ic, TF(UI_24), 0);
    lv_obj_set_style_text_color(ic, TC(TEXT_PRIMARY), 0);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 30, 0);

    lv_obj_t *title = lv_label_create(btn);
    theme_label_fit(title, text, TF(UI_18), w - 76 - 14);   /* "Biblioteca" ran past the pill's end in monospace */
    lv_obj_set_style_text_color(title, TC(TEXT_PRIMARY), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 76, 0);
    return btn;
}

void home_set_settings_click_cb(home_settings_click_cb_t cb)
{
    g_settings_cb = cb;
}

void home_set_clock(const char *time_text, const char *sub_text)
{
    /* minute-resolution text on a 10 s tick: a theme's clock drawing follows from the time text alone */
    const char *time = time_text ? time_text : "--:--";
    if (ui_label_set_changed(home->clock, time)) {
        const theme_engine_t *engine = theme_engine_active();
        if (engine && (engine->home_clock.stepped || engine->home_clock.ghost || engine->home_clock.matrix || engine->home_clock.framed)) theme_engine_clock_update(home->clock, time);
        else if (theme_kit()->home_clock_for) theme_kit()->home_clock_for(home->clock, time);
#ifdef DISKOS_HOST
        else if (theme_kit()->home_clock) theme_kit()->home_clock(time);
#endif
    }
    if (ui_label_input_changed(home->clock_sub, sub_text)){
        theme_case_text(home->clock_sub, sub_text);            /* the theme's case (Default: as given) */
    }
#ifdef DISKOS_HOST
    if (home == &live_home && g_mclock) mclock_set(0, time_text);
#endif
}

void home_set_weather(const char *text)
{
    if (!home->weather) return;
    const char *t = text ? text : "";
    /* weather.c writes "<icon>  <temp>  <condition>". A line too narrow for all of it (a theme's side column) drops the
     * icon before it cuts the words: "5 C Overcast" reads, "5 C Over..." does not. The icon is one private-use glyph
     * (3-byte UTF-8, lead 0xEF). */
    if ((unsigned char)t[0] == 0xEF && t[1] && t[2]) {
        int32_t room = lv_obj_get_style_width(home->weather, 0);
        if (room > 0 && room != LV_SIZE_CONTENT && !LV_COORD_IS_PCT(room)) {
            room -= lv_obj_get_style_pad_left(home->weather, 0) + lv_obj_get_style_pad_right(home->weather, 0);
            lv_point_t sz;
            lv_text_get_size(&sz, t, lv_obj_get_style_text_font(home->weather, 0),
                             lv_obj_get_style_text_letter_space(home->weather, 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (sz.x > room) { t += 3; while (*t == ' ') t++; }
        }
    }
    if (!strcmp(lv_label_get_text(home->weather), t)) return;   /* unchanged fallback: no redraw every poll */
    lv_label_set_text(home->weather, t);
}

/* Update the top status row. batt 0-100, charging/wifi/bt are booleans. */
void home_set_status(int batt, int charging, int wifi, int bt)
{
    if (!home->status) return;
    char buf[80]; char *p = buf; *p = 0;
    if (wifi) { p += sprintf(p, LV_SYMBOL_WIFI "  "); }
    if (bt)   { p += sprintf(p, LV_SYMBOL_BLUETOOTH "  "); }
    const char *bs = batt >= 90 ? LV_SYMBOL_BATTERY_FULL :
                     batt >= 65 ? LV_SYMBOL_BATTERY_3 :
                     batt >= 40 ? LV_SYMBOL_BATTERY_2 :
                     batt >= 15 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
    /* while charging show just the bolt + % (the % gives the level); a bolt jammed against the
     * battery glyph looked mashed. Not charging -> the battery-level glyph. */
    if (batt >= 0) p += sprintf(p, "%s %d%%", charging ? LV_SYMBOL_CHARGE : bs, batt);
    ui_label_set_changed(home->status, buf);
}

/* At least one line of its text's height; a plain set height would be put back by the one-line helper (theme.c). */
static void np_line_room(lv_obj_t *l, int32_t h){
    h += lv_obj_get_style_space_top(l, 0) + lv_obj_get_style_space_bottom(l, 0);
    if(lv_obj_get_style_min_height(l, 0) != h) lv_obj_set_style_min_height(l, h, 0);
}
/* Fit the now-playing text in its box, whatever the theme did to the box or the fonts: the title + artist pair is
 * centred vertically as one block (each line exactly its font's height), and both lines run up to the play key. Each
 * theme sets its own box height and faces, and fixed y offsets left taller faces sitting low (the owner's Disc, hi-fi:
 * the artist line touched the bottom edge) and stopped the title well short of the key. */
static void np_fit_run(void){
    lv_obj_update_layout(home->np_capsule);
    int32_t h = lv_obj_get_content_height(home->np_capsule);
    /* keep the theme's own line spacing (fonts carry different leading); move the pair so the space above the title
     * equals the space below the artist's line, and give each line at least its font's height (no clipped descenders) */
    int32_t lt = indic_line_height(lv_label_get_text(home->np_title), lv_obj_get_style_text_font(home->np_title, 0));
    int32_t la = indic_line_height(lv_label_get_text(home->np_artist), lv_obj_get_style_text_font(home->np_artist, 0));
    int32_t gap = lv_obj_get_y(home->np_artist) - lv_obj_get_y(home->np_title);
    if(gap < lt * 3 / 4 || gap > lt + 8) gap = lt;    /* a theme that stacked them oddly: plain line spacing */
    /* centre the INK, not the line boxes (those include descender room, which centred the text low): from the top of a
     * capital in the title to the artist's baseline */
    const lv_font_t *ft = lv_obj_get_style_text_font(home->np_title, 0), *fa = lv_obj_get_style_text_font(home->np_artist, 0);
    gap = theme_stack_y(ft, 0, fa, gap);
    int32_t cap_top = 0;   /* line top -> top of 'H' in the title face */
    lv_font_glyph_dsc_t g;
    if(lv_font_get_glyph_dsc(ft, &g, 'H', 0)) cap_top = (lt - ft->base_line) - (g.ofs_y + g.box_h);
    int32_t a_base = la - fa->base_line;   /* line top -> baseline in the artist face */
    int32_t top = (h - (gap + a_base - cap_top)) / 2 - cap_top; if(top < 0) top = 0;
    lv_obj_set_y(home->np_title, top);
    lv_obj_set_y(home->np_artist, top + gap);
    np_line_room(home->np_title, lt);
    np_line_room(home->np_artist, la);
    lv_obj_t *pp = home->np_state ? lv_obj_get_parent(home->np_state) : NULL;
    if(pp && lv_obj_get_parent(pp) == home->np_capsule && !lv_obj_has_flag(pp, LV_OBJ_FLAG_HIDDEN)){
        int32_t w = lv_obj_get_x(pp) - 8 - lv_obj_get_x(home->np_title);
        if(w > 40){ lv_obj_set_width(home->np_title, w); lv_obj_set_width(home->np_artist, w); }
    }
}
/* What the fit reads, as requested (styles and flags): a value set after a layout pass is already here, while
 * coordinates still show the old one until the next refresh. New text refits as well (np_fit's force). */
static void np_geom(intptr_t g[4][NP_GEOM_N]){
    lv_obj_t *o[4] = { home->np_capsule, home->np_title, home->np_artist, home->np_state ? lv_obj_get_parent(home->np_state) : NULL };
    memset(g, 0, sizeof(intptr_t) * 4 * NP_GEOM_N);
    for(int i = 0; i < 4; i++){
        if(!o[i]) continue;
        intptr_t *v = g[i];
        v[0] = (intptr_t)lv_obj_get_parent(o[i]); v[1] = lv_obj_has_flag(o[i], LV_OBJ_FLAG_HIDDEN);
        v[2] = lv_obj_get_style_x(o[i], 0); v[3] = lv_obj_get_style_y(o[i], 0);
        v[4] = lv_obj_get_style_width(o[i], 0); v[5] = lv_obj_get_style_height(o[i], 0);
        v[6] = lv_obj_get_style_align(o[i], 0);
        v[7] = lv_obj_get_style_pad_left(o[i], 0); v[8] = lv_obj_get_style_pad_right(o[i], 0);
        v[9] = lv_obj_get_style_pad_top(o[i], 0); v[10] = lv_obj_get_style_pad_bottom(o[i], 0);
        v[11] = lv_obj_get_style_border_width(o[i], 0);
        v[12] = lv_obj_get_style_translate_x(o[i], 0); v[13] = lv_obj_get_style_translate_y(o[i], 0);
        v[14] = (intptr_t)lv_obj_get_style_text_font(o[i], 0);
        v[15] = lv_obj_get_style_text_letter_space(o[i], 0); v[16] = lv_obj_get_style_text_line_space(o[i], 0);
    }
}
/* The fit reads what it last set (the two lines' y and width), so a run that changed them runs once more; once a run
 * leaves them as it found them, the same geometry gives the same fit and an update (a position tick) skips it. */
static void np_fit(int force){
    if(!home->np_capsule || !home->np_title || !home->np_artist) return;
    intptr_t before[4][NP_GEOM_N];
    np_geom(before);
    if(!force && home->np_fit_settled && !memcmp(before, home->np_fit_geom, sizeof before)) return;
    np_fit_run();
    np_geom(home->np_fit_geom);
    home->np_fit_settled = !memcmp(before, home->np_fit_geom, sizeof before);
}
static void np_fit_async(void *p){ (void)p; np_fit(1); }

static void home_play_accent(lv_color_t color)
{
    const theme_engine_t *engine = theme_engine_active();
    if(home->np_state && engine && engine->home_play_role == THEME_ENGINE_ACCENT &&
       !lv_color_eq(lv_obj_get_style_text_color(home->np_state, 0), color))
        lv_obj_set_style_text_color(home->np_state, color, 0);
}

static void home_thumb_accent(void)
{
    if(!home->np_thumb) return;
    const theme_engine_t *engine = theme_engine_active();
    lv_color_t color = engine && (engine->home_stepped || engine->thumb_indicator) && engine->fixed_accent &&
                       !home->has_track && !home->rx_owned && !ui_accent_is_static() ? TC(ACCENT_IDLE) : home->accent;
    lv_obj_set_style_bg_color(home->np_thumb, color, 0);
}

static void now_playing_apply(const char *title, const char *artist, lv_color_t accent, bool playing)
{
    home->accent = accent;
    home_play_accent(accent);

    int changed = ui_label_set_changed(home->np_title, title ? title : tr("Not Playing"));
    changed |= ui_label_set_changed(home->np_artist, artist ? artist : tr("Library"));
    if (home->np_state) ui_pp_glyph(home->np_state, ui_pp_icon_playing(playing));
    np_fit(changed);

    home_thumb_accent();
    if (home->status_arc) lv_obj_set_style_arc_color(home->status_arc, accent, LV_PART_INDICATOR);
}

void home_set_now_playing(const char *title, const char *artist, lv_color_t accent, bool playing)
{
    if (!home->rx_owned) now_playing_apply(title, artist, accent, playing);
}

static void progress_apply(int progress, int have_track){
    home->progress = progress;
    if(home->has_track != have_track){
        home->has_track = have_track;
        const theme_engine_t *engine = theme_engine_active();
        if(engine && (engine->home_stepped || engine->thumb_indicator) && engine->fixed_accent) home_thumb_accent();
    }
    theme_kit()->home_progress(home->np_capsule, progress, have_track, home->accent);
}
void home_set_progress(int progress, int have_track){ if (!home->rx_owned) progress_apply(progress, have_track); }

/* A receiver's title/artist/state, no ring (the local progress is frozen); home_release_receiver() hands the capsule back. */
void home_set_receiver(const char *title, const char *artist, lv_color_t accent, bool playing)
{
    home->rx_owned = 1;
    now_playing_apply(title, artist, accent, playing);
    progress_apply(0, 0);
}
void home_release_receiver(void){ home->rx_owned = 0; }

/* repaint the now-playing capsule with the live accent (called from ui.c apply_accent so
 * Home tracks the same colour as Now Playing - static or album-dynamic). */
void home_set_accent(lv_color_t accent)
{
    home->accent = accent;
    home_play_accent(accent);
    home_thumb_accent();
    if (home->status_arc) lv_obj_set_style_arc_color(home->status_arc, accent, LV_PART_INDICATOR);
    if(home->np_capsule) theme_kit()->home_progress(home->np_capsule, home->progress, home->has_track, accent);
}

/* full-screen blurred backdrop (the 360px gblur'd cover), or NULL to clear -> black */
void home_set_backdrop_enabled(int on){ home->home_bg_on = on; if (!on) home_set_backdrop(NULL); }
void home_set_backdrop(const char *src)
{
    if (!home->home_bg || !home->home_scrim) return;
    if (src && home->home_bg_on) {
        lv_image_set_src(home->home_bg, src);
        lv_obj_clear_flag(home->home_bg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(home->home_scrim, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(home->home_bg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(home->home_scrim, LV_OBJ_FLAG_HIDDEN);
    }
}

void home_set_art_src(const void *src)
{
    if (!home->np_art_img || !home->np_thumb_glyph) return;
    if (!home->art_on) return;
#ifdef DISKOS_HOST
    if (g_mclock) return;                                      /* the compiled matrix layout shows no art */
#endif

    if (src) {
        /* src is a native-size 42px thumb (decoded by ui.c) - display 1:1, no
         * runtime scaling. The 42px circular thumb clips it to a disc. */
        lv_image_set_src(home->np_art_img, src);
        lv_obj_center(home->np_art_img);
        lv_obj_clear_flag(home->np_art_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(home->np_thumb_glyph, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(home->np_art_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(home->np_thumb_glyph, LV_OBJ_FLAG_HIDDEN);
    }
}

void home_create(lv_obj_t *root)
{
    if (theme_screen_plain(THEME_PLAIN_HOME)) theme_screen_solid(root);   /* the theme draws Home plain */
    home->accent = TC(ACCENT_EMPHASIS);

    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    /* full-screen blurred album backdrop (same image Now Playing uses), behind everything;
     * a dark scrim over it keeps the clock/text readable. Both created first = lowest z. */
    home->home_bg = lv_image_create(root);
    lv_obj_remove_style_all(home->home_bg);
    lv_obj_set_pos(home->home_bg, 0, 0); lv_obj_set_size(home->home_bg, 360, 360);
    lv_obj_clear_flag(home->home_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(home->home_bg, LV_OBJ_FLAG_HIDDEN);
    home->home_scrim = lv_obj_create(root);
    lv_obj_remove_style_all(home->home_scrim);
    lv_obj_set_pos(home->home_scrim, 0, 0); lv_obj_set_size(home->home_scrim, 360, 360);
    lv_obj_set_style_bg_color(home->home_scrim, TC(IMAGE_TINT), 0);   /* readability veil over the art */
    lv_obj_set_style_bg_opa(home->home_scrim, LV_OPA_50, 0);
    lv_obj_clear_flag(home->home_scrim, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(home->home_scrim, LV_OBJ_FLAG_HIDDEN);

    const theme_engine_t *engine = theme_engine_active();
    if(engine) home_set_backdrop_enabled(engine->home_backdrop);
    home->status_arc = NULL;   /* decorative status arc removed (read as a stray progress line) */

    /* Top status row: wifi / bt / battery (populated by main.c poll). */
    home->status = make_label(root, "", TF(UI_14), TC(TEXT_SECONDARY));
    lv_obj_set_pos(home->status, 0, 18);
    lv_obj_set_width(home->status, 360);

    home->clock = make_label(root, "--:--", TF(CLOCK),
                         TC(TEXT_PRIMARY));
    lv_obj_set_pos(home->clock, 0, 52);
    lv_obj_set_width(home->clock, 360);

    home->clock_sub = make_label(root, "diskOS", TF(UI_14),
                             TC(TEXT_MUTED));
    lv_obj_set_pos(home->clock_sub, 0, 88);
    lv_obj_set_width(home->clock_sub, 360);

    /* Weather line (populated by weather.c via wttr.in). Uses montserrat_14 with
     * the FA weather-icon font chained as fallback so the icon glyph renders. */
    home->weather_font = *TF(UI_14);
    home->weather_icons = font_weather16;
    home->weather_icons.fallback = home->weather_font.fallback;   /* "Weather unavailable" is translated: keep the CJK chain */
    home->weather_font.fallback = &home->weather_icons;
    home->weather = make_label(root, "", &home->weather_font, TC(TEXT_SECONDARY));
    lv_obj_set_pos(home->weather, 0, 120);
    lv_obj_set_width(home->weather, 360);
    theme_label_one_line(home->weather);
    lv_obj_add_flag(home->weather, LV_OBJ_FLAG_CLICKABLE);       /* glance -> tap opens the weather app */
    lv_obj_set_ext_click_area(home->weather, 12);                /* thin line: enlarge the touch target */
    ui_on(home->weather, weather_event_cb, LV_EVENT_CLICKED, NULL, "home.weather", UI_CORE);

    /* search button (top-right) with a drawn magnifier glyph */
    lv_obj_t *sbtn = lv_button_create(root);
    lv_obj_remove_style_all(sbtn);
    lv_obj_set_pos(sbtn, 244, 40);         /* nudged in from the round top-right bezel */
    lv_obj_set_size(sbtn, 44, 44);
    lv_obj_set_ext_click_area(sbtn, 8);
    lv_obj_set_style_radius(sbtn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(sbtn, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(sbtn, LV_OPA_COVER, LV_STATE_PRESSED);
    ui_on(sbtn, nav_event_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)SCR_SEARCH, "home.search", UI_CORE);
    lv_obj_t *ring = lv_obj_create(sbtn);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, 16, 16);
    lv_obj_set_pos(ring, 11, 9);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ring, 2, 0);
    lv_obj_set_style_border_color(ring, TC(TEXT_SECONDARY), 0);
    lv_obj_t *handle = lv_obj_create(sbtn);
    lv_obj_remove_style_all(handle);
    lv_obj_set_size(handle, 8, 2);
    lv_obj_set_pos(handle, 25, 25);
    lv_obj_set_style_bg_color(handle, TC(TEXT_SECONDARY), 0);
    lv_obj_set_style_bg_opa(handle, LV_OPA_COVER, 0);
    lv_obj_set_style_transform_rotation(handle, 450, 0);
    /* decorative: a tap on the glass itself must reach the button (a clickable child swallowed it - only the
     * button's edge opened Search) */
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(handle, LV_OBJ_FLAG_CLICKABLE);

    /* Library is the primary action: a full-width pill. Apps + Settings live on
     * the swipe-left panel (SCR_APPS). */
    lv_obj_t *lib_pill = make_pill(root, 80, 162, 200, 52, LV_SYMBOL_DIRECTORY, tr("Library"),
              nav_event_cb, (void *)(uintptr_t)SCR_LIBRARY);

    /* subtle hint that swiping left reveals more */
    lv_obj_t *hint = make_label(root, LV_SYMBOL_RIGHT, TF(UI_14),
                                TC(TEXT_HINT));
    lv_obj_align(hint, LV_ALIGN_RIGHT_MID, -6, 0);

    home->np_capsule = lv_button_create(root);
    lv_obj_remove_style_all(home->np_capsule);
    lv_obj_set_pos(home->np_capsule, 48, 246);
    lv_obj_set_size(home->np_capsule, 264, 58);
    lv_obj_set_style_radius(home->np_capsule, 29, 0);
    lv_obj_set_style_bg_color(home->np_capsule, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(home->np_capsule, LV_OPA_80, 0);
    lv_obj_set_style_bg_color(home->np_capsule, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(home->np_capsule, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(home->np_capsule, TC(OUTLINE_BRIGHT), 0);
    lv_obj_set_style_border_opa(home->np_capsule, LV_OPA_10, 0);
    lv_obj_set_style_border_width(home->np_capsule, 1, 0);
    lv_obj_clear_flag(home->np_capsule, LV_OBJ_FLAG_SCROLLABLE);
    ui_on(home->np_capsule, nav_event_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)SCR_NOWPLAYING, "home.nowplaying", UI_CORE);

    home->np_thumb = lv_obj_create(home->np_capsule);
    kit_tag(home->np_thumb, KIT_CARD);
    lv_obj_remove_style_all(home->np_thumb);
    lv_obj_set_pos(home->np_thumb, 9, 8);
    lv_obj_set_size(home->np_thumb, 42, 42);
    lv_obj_set_style_radius(home->np_thumb, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(home->np_thumb, true, 0);
    lv_obj_set_style_bg_color(home->np_thumb, home->accent, 0);
    lv_obj_set_style_bg_opa(home->np_thumb, LV_OPA_COVER, 0);
    lv_obj_clear_flag(home->np_thumb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(home->np_thumb, LV_OBJ_FLAG_CLICKABLE);   /* a tap on the cover opens Now Playing like the rest of the card */

    home->np_art_img = lv_image_create(home->np_thumb);
    lv_obj_set_size(home->np_art_img, 42, 42);
    lv_obj_center(home->np_art_img);
    lv_obj_add_flag(home->np_art_img, LV_OBJ_FLAG_HIDDEN);

    home->np_thumb_glyph = make_label(home->np_thumb, LV_SYMBOL_AUDIO, TF(UI_20),
                                  TC(TEXT_PRIMARY));
    lv_obj_center(home->np_thumb_glyph);

    home->np_title = indic_label_create(home->np_capsule);
    kit_tag(home->np_title, KIT_ROW_TEXT);
    lv_label_set_text(home->np_title, tr("Not Playing"));
    lv_obj_set_pos(home->np_title, 62, 10);
    lv_obj_set_width(home->np_title, 148);
    theme_label_one_line(home->np_title);
    lv_obj_set_style_text_font(home->np_title, TF(USER_16), 0);   /* CJK/long titles render (was tofu) */
    lv_obj_set_style_text_color(home->np_title, TC(TEXT_PRIMARY), 0);

    home->np_artist = indic_label_create(home->np_capsule);
    lv_label_set_text(home->np_artist, tr("Library"));
    lv_obj_set_pos(home->np_artist, 62, 31);
    lv_obj_set_width(home->np_artist, 148);
    theme_label_one_line(home->np_artist);
    lv_obj_set_style_text_font(home->np_artist, TF(USER_14), 0);   /* CJK artist names render */
    lv_obj_set_style_text_color(home->np_artist, TC(TEXT_SECONDARY), 0);

    lv_obj_t *pp_btn = lv_button_create(home->np_capsule);
    kit_tag(pp_btn, KIT_ICON_BUTTON);
    lv_obj_remove_style_all(pp_btn);
    lv_obj_set_pos(pp_btn, 208, 7);
    lv_obj_set_size(pp_btn, 48, 44);
    lv_obj_set_style_radius(pp_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pp_btn, TC(RAISED_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(pp_btn, LV_OPA_COVER, LV_STATE_PRESSED);
    ui_on(pp_btn, pp_event_cb, LV_EVENT_CLICKED, NULL, "home.pp", UI_CORE);

    home->np_state = make_label(pp_btn, LV_SYMBOL_PLAY, TF(UI_20),
                            TC(TEXT_PRIMARY));
    lv_obj_center(home->np_state);
    if(engine){
        lv_obj_set_style_text_color(home->status, theme_engine_ink(engine->home_status_role, home->accent), 0);
        lv_obj_set_style_text_color(home->clock, theme_engine_ink(engine->home_clock_role, home->accent), 0);
        lv_obj_set_style_text_color(home->clock_sub, theme_engine_ink(engine->home_date_role, home->accent), 0);
        lv_obj_set_style_text_letter_space(home->clock_sub, engine->home_date_tracking, 0);
        lv_obj_set_style_text_color(home->np_state, theme_engine_ink(engine->home_play_role, ui_current_accent()), 0);
    }
    bool matrix_reference = false;
#ifdef DISKOS_HOST
    matrix_reference = theme_trait(THEME_TRAIT_MATRIX_CLOCK);
#endif
    if (matrix_reference || theme_kit()->home){
        home_parts_t hp = { root, home->status, home->clock, home->clock_sub, home->weather, sbtn, lib_pill, hint, home->np_capsule,
                            home->np_thumb, home->np_art_img, home->np_thumb_glyph, home->np_title, home->np_artist, pp_btn, home->np_state };
#ifdef DISKOS_HOST
        if(matrix_reference){
            home_set_backdrop_enabled(0);
            if(mclock_new(0, root, 50) == 0) lv_obj_add_flag(home->clock, LV_OBJ_FLAG_HIDDEN);
            home_matrix_layout(&hp);
            kit_waveform_thumb(&hp, TC(ACCENT_PRIMARY), TC(TEXT_PRIMARY));
            lv_obj_set_style_text_color(home->clock_sub, TC(TEXT_SECONDARY), 0);
            lv_obj_set_style_text_color(home->np_state, TC(ACCENT_PRIMARY), 0);
        } else
#endif
        theme_kit()->home(&hp);
    }
    if(home == &live_home) lv_async_call(np_fit_async, NULL);   /* after the theme pass has set the final faces */
}

void home_theme_sample(lv_obj_t *root){
    home_view_t sample = {.art_on = 1, .home_bg_on = 1};
    home = &sample;
    home_create(root);
    kit_pass(root);
    home_set_clock("11:33", "Thu 14 Nov");
    home_set_status(85, 0, 1, 1);
    home_set_weather("6\xC2\xB0" "C Overcast");
    home_set_now_playing("Glass Harbour", "The Lanterns", ui_current_accent(), true);
    home_set_progress(500, 1);
    /* The weather label borrows the view's font until the snapshot is taken. */
    lv_obj_set_style_text_font(sample.weather, TF(UI_14), 0);
    home = &live_home;
}

void home_matrix_layout(const home_parts_t *p){
    kit_tag(p->np, KIT_ROW);
    lv_obj_set_pos(p->date, 0, 124);
    lv_obj_set_style_text_font(p->date, TF(DATE), 0);     /* dot-matrix face */
    lv_obj_set_pos(p->weather, 0, 152);
    lv_obj_add_flag(p->library, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->search, LV_OBJ_FLAG_HIDDEN);
    /* the pill: dark capsule with a hairline, accent ring + waveform instead of the art thumb, and its play key */
    lv_obj_set_pos(p->np, 44, 190);
    lv_obj_set_size(p->np, 272, 64);
    lv_obj_set_style_radius(p->np, 32, 0);
    lv_obj_set_style_bg_opa(p->np, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(p->np, TC(BORDER), 0);
    lv_obj_set_style_border_opa(p->np, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(p->np, 1, 0);
    lv_obj_set_pos(p->np_title, 70, 12); lv_obj_set_width(p->np_title, 142);
    lv_obj_set_pos(p->np_artist, 70, 35); lv_obj_set_width(p->np_artist, 142);
    lv_obj_t *pp = p->pp;          /* play / pause stays on the pill (rule 1: CORE) */
    lv_obj_set_pos(pp, 216, 10); lv_obj_set_size(pp, 44, 44);
    /* two round buttons: Library (folder) and Search (magnifier) */
    static const struct { int dx; int scr; const char *glyph; int icon; const char *act; } RB[2] = {
        { -40, SCR_LIBRARY, LV_SYMBOL_DIRECTORY, 0, "home.library" },
        {  40, SCR_SEARCH,  "\xEF\x80\x82",       1, "home.search" } };
    for(int i = 0; i < 2; i++){
        lv_obj_t *b = lv_button_create(p->root);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 60, 60);
        lv_obj_align(b, LV_ALIGN_TOP_MID, RB[i].dx, 268);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(b, TC(SURFACE), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_border_color(b, TC(BORDER_STRONG), 0);
        lv_obj_set_style_border_width(b, 1, 0);
        ui_on(b, nav_event_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)RB[i].scr, RB[i].act, UI_CORE);
        lv_obj_t *ic = make_label(b, RB[i].glyph, RB[i].icon ? TF(ICON_20) : TF(UI_20), TC(TEXT_PRIMARY));
        lv_obj_center(ic);
    }
}
