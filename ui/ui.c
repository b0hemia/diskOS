/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ui_wake.h"
/* Copyright (C) 2026 diskOS contributors */
#include "indic.h"
#include "ui.h"
#include "ui_dialog.h"
#include "theme.h"
#include "theme_kit.h"
#include "theme_engine.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/indev/lv_indev_private.h"
#include "lvgl/src/widgets/arc/lv_arc_private.h"
#include "lvgl/src/misc/lv_text_private.h"
#include <hb.h>
#include "art.h"
#include "netart.h"
#include "ipc.h"
#include "power.h"
#include "receiver.h"
#include "receiver_progress.h"
#include "wifi.h"
#include "playback.h"
#include "musicdb.h"   /* persistent per-song accent cache */
#include "bookmeta.h"
#include "books.h"
#include "artcache.h"   /* persistent decoded-cover cache on SD */
#include "config.h"
#include "i18n.h"
#include "screens.h"
#include "cast_ui.h"
#include "modes.h"
#include "sdio.h"
#include "anim.h"
#include "fonts_intl.h"   /* Cyrillic/Greek/Latin-ext fallback (issue #3) */
#include "fontft.h"
int screen_figure_number(int which);
int ui_screen_backlight_on(void);

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>


LV_FONT_DECLARE(font_icons_28)
#define HEART_FILLED  "\xEF\x80\x84"   /* FA f004 solid heart */
#define HEART_OUTLINE "\xEF\x82\x8A"   /* FA f08a outline heart */
#define MOON_ICON     "\xEF\x86\x86"   /* FA f186 moon (audiobook sleep timer) */
#define MODE_ARROW    "\xEF\x85\xB8"   /* FA f178 long-arrow-right (sequential) */

#define ARC_D        332
#define ARC_SWEEP    286
#define ARC_ROT      127

#define COVER_D      148

static receiver_art_key g_receiver_cover_key;
static lv_obj_t *ring;
static lv_obj_t *cover;
static lv_obj_t *cover_img;
static lv_obj_t *cover_note;
static lv_obj_t *spindle;       /* vinyl-style centre label (hidden in Cover mode) */
/* full-screen album-art view - reuses the stock player's /usr/data/fiio/cover.png (364px sharp,
 * incl. its online-fetched art). Tap the cover to open, tap again to close. Overlay on the NP root. */
static lv_obj_t *fsart, *fsart_img, *fsart_title, *fsart_artist;
static int fsart_on, fsart_fading;
static lv_obj_t *title;
static lv_obj_t *artist;
static lv_obj_t *album;   /* also hosts the track position: "N / M" or "Album [U+00B7] N/M" */
static lv_obj_t *album_pos;   /* the position on its own line, for a theme that shows it (hidden otherwise) */
static lv_obj_t *btn_pp;
static lv_obj_t *btn_prev;
static lv_obj_t *btn_next;
static lv_obj_t *btn_fav;
static lv_obj_t *fav_icon;
static lv_obj_t *btn_sleep;    /* audiobook sleep-timer moon (occupies the heart slot for books) */
static lv_obj_t *sleep_icon;
static int g_np_fav, g_np_have, g_fav_px, g_fav_py;
/* Optimistic-favourite hold: a heart tap flips the widget + sends 0104 before the player
 * confirms via a2. Position (a1) frames trigger a full NP refresh from the OLD is_favorite,
 * which would flip the heart back. We hold the tapped value for this exact track until the
 * player confirms it, the track changes, or a timeout - so the heart doesn't visibly bounce. */
static char g_np_curpath[TRACK_PATH_MAX];
static int  g_favp_active = 0, g_favp_val = 0;
static uint32_t g_favp_set = 0;
static char g_favp_path[TRACK_PATH_MAX];
static lv_obj_t *btn_mode;
static lv_obj_t *mode_icon;
static lv_obj_t *mode_one;
static int g_np_mode = -1, g_mode_px, g_mode_py;
static lv_obj_t *btn_beam, *beam_icon;   /* 18: the Beam button, always shown; it opens the picker and nothing else */
static int g_beam_px, g_beam_py, g_album_hid;   /* g_album_hid: the theme hid the album line (it is shown while beaming) */
static lv_obj_t *t_elapsed;
static lv_obj_t *t_remain;

static lv_color_t accent;
static _Atomic int g_accent_mode = 0;   /* read by art worker/prewarm threads -> atomic */
static uint32_t    g_accent_color = 0xF23260;   /* UI-thread only */

static char last_path[TRACK_PATH_MAX];
static char g_stat_path[TRACK_PATH_MAX];   /* last track counted in play history (count once per new track) */
static int g_cast_played;       /* 15c: main.c's receiver confirmation (PLAYING on the facade track's own media); the play-history gate while casting */
void ui_set_cast_played(int on){ g_cast_played = on != 0; }
/* Art cache key = album title + the track's PARENT DIRECTORY (not artist). This reuses art
 * within a real album AND within a compilation/various-artists album (same folder), but does
 * NOT reuse across two genuinely-different albums that merely share a title in different
 * folders. For a flat library it degrades to album-only - no worse than before. */
static char last_art_key[TRACK_PATH_MAX + 96];  /* key of the art currently shown */
static char want_art_key[TRACK_PATH_MAX + 96];  /* key the CURRENT track wants; a finished decode applies only if it matches */
static char last_seed_a[IPC_TITLE_CAPACITY];
static char last_seed_b[160];
static char cover_src[48];
static int  cover_valid;     /* 1 when cover_src points at a freshly decoded cover */
static int  coverdsc_valid;  /* 1 only when g_coverdsc holds THIS track's RAM decode (else stale) */
static char thumb_src[48]; /* tiny 42px thumb for the Home pill */
static int  thumb_valid;
static char backdrop_src[48]; /* full-screen blurred backdrop */
static int  backdrop_valid;
static int displayed_idx;   /* art buffer (0/1) currently shown; new decodes target ^1 */
static int32_t shown_progress;
static int  g_scrubbing;     /* finger on the seek arc - don't fight it */
static long g_track_dur;     /* current track duration (ms) for seek math */
static int g_seek_available = 1, g_seek_blocked;
static long g_seek_lo, g_seek_hi;  /* the ms window the ring spans + seeks within: a chapter for a book, the whole track otherwise */
/* After releasing a seek, the player keeps streaming the OLD position for a
 * beat before it processes the jump, which makes the arc snap back then jump
 * forward. Hold the display at the seeked target and ignore stale echoes until
 * the player's stream reaches it (or the window lapses). */
static uint32_t g_seek_hold_until = 0;
static long     g_seek_target_ms = -1;   /* ABSOLUTE ms we seeked to - window-independent, so a seek that lands on a chapter boundary (window flips) isn't mistaken for a stale echo */
static long     g_scrub_lo, g_scrub_hi;  /* the ms window LATCHED when a ring press starts - playback advancing under the finger (a chapter boundary crossed mid-drag) must not reinterpret the arc */
/* Playback identity belongs to the displayed context, including same-path replay. */
typedef struct {
    char path[sizeof(((track_state_t *)0)->path)];
    uint64_t token, library, media, book_wake;
    unsigned generation;
    int have;
    pb_source source;
} np_identity;
static np_identity g_np_identity, g_scrub_identity;
static uint64_t g_book_wake_generation;
static np_identity np_identity_of(const track_state_t *st){
    np_identity id = {.source = playback_source()};
    if(st){
        snprintf(id.path, sizeof id.path, "%s", st->path);
        id.token = st->playback_token; id.generation = st->player_generation;
        id.have = st->have_track;
        if(mdb_is_book_path(st->path)){
            id.library = ipc_library_epoch(); id.media = sd_io_generation();
            id.book_wake = g_book_wake_generation;
        }
    }
    return id;
}
static int np_identity_equal(const np_identity *a, const np_identity *b){
    return a->source == b->source && a->have == b->have && a->token == b->token &&
           a->library == b->library && a->media == b->media && a->book_wake == b->book_wake &&
           a->generation == b->generation && !strcmp(a->path, b->path);
}
static int np_identity_current(const np_identity *id){
    track_state_t raw, st; ipc_get_state(&raw);
    playback_display_state(&st, &raw);
    np_identity fresh = np_identity_of(&st);
    return np_identity_equal(id, &fresh);
}
static int g_seek_sx, g_seek_sy;   /* seek gesture press origin */
static int g_seek_cand;            /* press landed on the ring band (seek candidate) */
static enum { SEEK_RING_NONE, SEEK_RING_PENDING, SEEK_RING_DRAG } g_seek_ring_press;
static int g_seek_on;              /* seek confirmed & actively scrubbing */

static void mmss(long ms, char *buf, size_t len)
{
    if(ms < 0) ms = 0;
    long total = ms / 1000;
    long sec = total % 60;
    long hr  = total / 3600;
    if(hr > 0){                                  /* audiobook-length: H:MM:SS (music tracks stay M:SS) */
        long min = (total / 60) % 60;
        if(hr > 999) hr = 999;
        snprintf(buf, len, "%ld:%02ld:%02ld", hr, min, sec);
    } else {
        snprintf(buf, len, "%ld:%02ld", total / 60, sec);
    }
}

static void copy_cstr(char *dst, size_t dst_len, const char *src)
{
    if(dst_len == 0) return;
    if(src == NULL) src = "";
    strncpy(dst, src, dst_len - 1);
    dst[dst_len - 1] = '\0';
}

/* The play/pause glyph. A play triangle's weight is on its flat side, so a centred box looks left of centre:
 * its text sits right by a tenth of the glyph's width (padding, so a label that is itself the button keeps its box). */
/* where a glyph's ink sits inside its line: the offset that puts the ink's middle on the line box's middle (icon
 * glyphs sit high or low in their line; centring the line box leaves them visibly off) */
int ui_glyph_ink_dy(const lv_font_t *f, uint32_t cp)
{
    lv_font_glyph_dsc_t g;
    if(!f || !lv_font_get_glyph_dsc(f, &g, cp, 0)) return 0;
    int lh = lv_font_get_line_height(f);
    int ink_top = (lh - f->base_line) - (g.ofs_y + g.box_h);      /* from the line's top to the ink's top */
    return lh / 2 - (ink_top + g.box_h / 2);
}
/* a one-glyph label centred in its box by its ink (moved with translate_y, so its box and alignment stay) */
void ui_glyph_center_ink(lv_obj_t *label)
{
    if(!label || !lv_obj_check_type(label, &lv_label_class)) return;
    const unsigned char *t = (const unsigned char *)lv_label_get_text(label);
    /* the first character, decoded here (icon glyphs are 3-byte UTF-8: U+E000..U+FFFF) */
    if(!t || (t[0] & 0xF0) != 0xE0 || (t[1] & 0xC0) != 0x80 || (t[2] & 0xC0) != 0x80) return;   /* words keep their baseline */
    uint32_t cp = ((uint32_t)(t[0] & 0x0F) << 12) | ((uint32_t)(t[1] & 0x3F) << 6) | (t[2] & 0x3F);
    if(cp < 0xE000) return;                                       /* icon glyphs only */
    lv_obj_set_style_translate_y(label, ui_glyph_ink_dy(lv_obj_get_style_text_font(label, 0), cp), 0);
}
void ui_pp_glyph(lv_obj_t *label, int playing)
{
    if(label == NULL) return;
    const char *t = playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
    if(strcmp(lv_label_get_text(label), t) != 0) lv_label_set_text(label, t);
    const lv_font_t *f = lv_obj_get_style_text_font(label, 0);
    int dx = 0;
    lv_font_glyph_dsc_t g;
    if(!playing && lv_font_get_glyph_dsc(f, &g, 0xF04B, 0)) dx = (g.box_w + 5) / 10;
    if(lv_obj_get_style_pad_left(label, 0) != dx){
        lv_obj_set_style_pad_left(label, dx, 0);
        lv_obj_set_style_pad_right(label, -dx, 0);
    }
    /* a label that IS the button (a theme gave it a fixed height): its glyph's ink centred top to bottom too */
    int32_t sh = lv_obj_get_style_height(label, 0);
    if(sh != LV_SIZE_CONTENT && !LV_COORD_IS_PCT(sh) && sh > 0){
        int bw = lv_obj_get_style_border_width(label, 0), lh = lv_font_get_line_height(f);
        int pt = sh / 2 - bw - lh / 2 + ui_glyph_ink_dy(f, playing ? 0xF04C : 0xF04B);
        if(pt < 0) pt = 0;
        if(lv_obj_get_style_pad_top(label, 0) != pt) lv_obj_set_style_pad_top(label, pt, 0);
    }
}

/* The input a label was last given, kept beside it: a LONG_DOT label edits its own copy ("Long na..."), so comparing
 * with lv_label_get_text() never matched and every update set and fitted the text again. A new width, font or style
 * needs no new text: the label refits its kept original itself. Theme, font size and language change only with a
 * restart. Owned by the label (freed with it); UI thread only. The label's text is set only through these. */
typedef struct { char *text; } label_input_t;
static void label_input_free(lv_event_t *e)
{
    label_input_t *in = lv_event_get_user_data(e);
    if(in){ free(in->text); free(in); }
}
/* 1 when txt differs from the label's last input (or none is kept), and keeps txt as the new one */
int ui_label_input_changed(lv_obj_t *obj, const char *txt)
{
    if(obj == NULL) return 0;
    if(txt == NULL) txt = "";
    label_input_t *in = NULL;
    for(uint32_t i = 0; i < lv_obj_get_event_count(obj); i++){
        lv_event_dsc_t *d = lv_obj_get_event_dsc(obj, i);
        if(lv_event_dsc_get_cb(d) == label_input_free){ in = lv_event_dsc_get_user_data(d); break; }
    }
    if(in && in->text && strcmp(in->text, txt) == 0) return 0;
    if(!in){
        in = calloc(1, sizeof *in);
        if(!in) return 1;                                   /* nothing kept: always set, as before */
        if(!lv_obj_add_event_cb(obj, label_input_free, LV_EVENT_DELETE, in)){ free(in); return 1; }
    }
    free(in->text);
    in->text = strdup(txt);                                 /* NULL: compares unequal next time */
    return 1;
}
int ui_label_set_changed(lv_obj_t *obj, const char *txt)
{
    if(!ui_label_input_changed(obj, txt)) return 0;
    lv_label_set_text(obj, txt ? txt : "");
    return 1;
}
static const char *label_full_source(lv_obj_t *obj)
{
    for(uint32_t i = 0; i < lv_obj_get_event_count(obj); i++) {
        lv_event_dsc_t *event = lv_obj_get_event_dsc(obj, i);
        if(lv_event_dsc_get_cb(event) == label_input_free) {
            label_input_t *input = lv_event_dsc_get_user_data(event);
            if(input && input->text && indic_text(input->text)) return input->text;
        }
    }
    return lv_label_get_text(obj);
}
static int set_label_text_changed(lv_obj_t *obj, const char *txt)
{
    return ui_label_set_changed(obj, txt);
}

/* ---- Now Playing seek recognizer ---------------------------------------
 * The ring is DISPLAY-ONLY (not clickable); main.c feeds raw touch into these.
 * A press on the drawn arc takes priority, including where it crosses the top
 * drawer band. The wider grab band still yields to horizontal navigation. */
#define RING_CX  180
#define RING_CY  180
static int g_ring_d = ARC_D;      /* the drawn ring diameter; the seek band follows it ("something": at the bezel) */
#define RING_R   (g_ring_d / 2)

/* A theme may seek on a straight bar instead of the ring (ui_np_seek_line): the band is then the bar's box. */
static int g_np_backdrop_on = 1;       /* the blurred cover behind Now Playing (a theme may turn it off) */
static lv_obj_t *backdrop;
void ui_np_backdrop_enabled(int on){ if(theme_engine_previewing()) return; g_np_backdrop_on = on; if(!on && backdrop) lv_obj_add_flag(backdrop, LV_OBJ_FLAG_HIDDEN); }
static int g_pp_filled;               /* the theme's play key is an accent-filled button (ui_np_pp_filled) */
void ui_np_pp_filled(int on){ if(theme_engine_previewing()) return; g_pp_filled = on; }
static lv_obj_t *g_seek_bar;          /* the line-seek bar (lv_bar or lv_slider), NULL = ring */
static int32_t g_seek_shown;          /* the value last shown by seek_show() */
#ifdef DISKOS_HOST
#define SOME_RING_DOTS 112
static lv_obj_t *g_some_ring_dot[SOME_RING_DOTS];
static int g_some_ring_bucket;
static kit_bezel_ticks_t g_hifi_ticks;
static int hifi_np_active(void){ return !strcmp(theme_kit()->id, "hi-fi"); }
static void some_ring_show(int value){
    int bucket = (value * SOME_RING_DOTS + 500) / 1000;
    if(bucket < 0) bucket = 0;
    if(bucket > SOME_RING_DOTS) bucket = SOME_RING_DOTS;
    if(bucket == g_some_ring_bucket) return;
    int lo = bucket < g_some_ring_bucket ? bucket : g_some_ring_bucket;
    int hi = bucket > g_some_ring_bucket ? bucket : g_some_ring_bucket;
    for(int i = lo; i < hi; i++){
        lv_obj_t *dot = g_some_ring_dot[i];
        if(dot) lv_obj_set_style_bg_color(dot, i < bucket ? accent : TC(CONTROL_TRACK), 0);
    }
    g_some_ring_bucket = bucket;
}
static void some_ring_create(lv_obj_t *parent){
    int radius = g_ring_d / 2 - 3;
    for(int i = 0; i < SOME_RING_DOTS; i++){
        double a = (ARC_ROT + (double)ARC_SWEEP * i / (SOME_RING_DOTS - 1)) * 3.141592653589793 / 180.0;
        g_some_ring_dot[i] = kit_ring_dot(parent, RING_CX + (int)lround(radius * cos(a)) - 2,
                                         RING_CY + (int)lround(radius * sin(a)) - 2, TC(CONTROL_TRACK));
    }
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, LV_PART_KNOB);
}
#endif
static void seek_show(int32_t v){
    g_seek_shown = v;
    const theme_engine_t *engine = theme_engine_active();
#ifdef DISKOS_HOST
    int hifi = !engine && hifi_np_active();
    if(theme_trait(THEME_TRAIT_MATRIX_CLOCK)) some_ring_show(v);
    else if(!hifi && (!engine || (!engine->bezel_progress && !engine->dotted_progress))) lv_arc_set_value(ring, v);
    if(hifi) kit_bezel_update(&g_hifi_ticks, v, TC(DOT_GRID), TC(ACCENT_PRIMARY));
#else
    if(!engine || (!engine->bezel_progress && !engine->dotted_progress)) lv_arc_set_value(ring, v);
#endif
    if(engine && (engine->segmented_progress || engine->bezel_progress || engine->dotted_progress)) theme_engine_progress_update(ring, v);
#ifdef DISKOS_HOST
    else if(theme_kit()->np_progress) theme_kit()->np_progress(v);
#endif
    if(g_seek_bar){
        if(lv_obj_check_type(g_seek_bar, &lv_slider_class)) lv_slider_set_value(g_seek_bar, v, LV_ANIM_OFF);
        else lv_bar_set_value(g_seek_bar, v, LV_ANIM_OFF);
    }
}
static void seek_line_retire(void){
    if(!g_seek_cand) return;
    g_seek_blocked = 1;
    g_seek_on = g_scrubbing = 0;
}

static void seek_line_deleted(lv_event_t *e){
    if(lv_event_get_target(e) != g_seek_bar) return;
    seek_line_retire();
    g_seek_bar = NULL;
}

void ui_np_seek_line(lv_obj_t *bar){
    if(bar != g_seek_bar){
        if(bar && !lv_obj_add_event_cb(bar, seek_line_deleted, LV_EVENT_DELETE, NULL))
            return;
        if(g_seek_bar) lv_obj_remove_event_cb(g_seek_bar, seek_line_deleted);
        seek_line_retire();
        g_seek_bar = bar;
    }
    if(!bar) return;
    if(lv_obj_check_type(bar, &lv_slider_class)) lv_slider_set_range(bar, 0, 1000);
    else lv_bar_set_range(bar, 0, 1000);
    seek_show(g_seek_shown);
}
static int seek_on_band(int x, int y, int tol){
    if(g_seek_bar){
        lv_area_t a; lv_obj_get_coords(g_seek_bar, &a);
        return x >= a.x1 - 12 && x <= a.x2 + 12 && y >= a.y1 - tol && y <= a.y2 + tol;
    }
    int dx = x - RING_CX, dy = y - RING_CY;
    int d2 = dx*dx + dy*dy;
    int lo = RING_R - tol, hi = RING_R + tol;
    return d2 >= lo*lo && d2 <= hi*hi;
}
static double seek_rel_angle(int x, int y){
    double a = atan2((double)(y - RING_CY), (double)(x - RING_CX)) * 57.2957795;
    double rel = a - ARC_ROT;
    while(rel < 0) rel += 360.0;
    while(rel >= 360.0) rel -= 360.0;
    return rel;   /* degrees from the start of the sweep, clockwise */
}
static bool seek_hits_ring(int x, int y, bool in_sweep){
    int outer = RING_R;
    int inner = outer - lv_obj_get_style_arc_width(ring, LV_PART_MAIN);
    const theme_engine_t *engine = theme_engine_active();
    bool bezel = engine && engine->bezel_progress;
#ifdef DISKOS_HOST
    bezel |= !engine && hifi_np_active();
#endif
    if(bezel){                    /* the Hi-Fi ticks extend beyond the LVGL arc box */
        inner = 166;
        outer = 175;
    }
    inner--;                      /* include the antialiased edge of the stroke */
    outer++;
    int dx = x - RING_CX, dy = y - RING_CY;
    int dist_sq = dx*dx + dy*dy;
    if(in_sweep && dist_sq >= inner*inner && dist_sq <= outer*outer) return true;
    if(bezel || lv_obj_get_style_bg_opa(ring, LV_PART_KNOB) == LV_OPA_TRANSP) return false;

    /* The visible thumb extends past the stroke on both sides. */
    int half_width = lv_obj_get_style_arc_width(ring, LV_PART_INDICATOR) / 2;
    int radius = RING_R - half_width;
    int angle = lv_arc_get_rotation(ring) + (int)lv_arc_get_angle_end(ring) +
                lv_arc_get_knob_offset(ring);
    dx -= (radius * lv_trigo_sin(angle + 90)) >> LV_TRIGO_SHIFT;
    dy -= (radius * lv_trigo_sin(angle)) >> LV_TRIGO_SHIFT;
    int thumb_radius = half_width + lv_obj_get_style_pad_left(ring, LV_PART_KNOB);
    return dx*dx + dy*dy <= thumb_radius*thumb_radius;
}
static int32_t seek_pt_to_value(int x, int y){
    if(g_seek_bar){
        lv_area_t a; lv_obj_get_coords(g_seek_bar, &a);
        int w = a.x2 - a.x1; if(w < 1) w = 1;
        int32_t v = (int32_t)((x - a.x1) * 1000L / w);
        return v < 0 ? 0 : v > 1000 ? 1000 : v;
    }
    double rel = seek_rel_angle(x, y);
    if(rel > ARC_SWEEP) rel = (rel - ARC_SWEEP < 360.0 - rel) ? ARC_SWEEP : 0.0;
    int32_t v = (int32_t)(rel / ARC_SWEEP * 1000.0 + 0.5);
    if(v < 0) v = 0;
    if(v > 1000) v = 1000;
    return v;
}

/* press: returns 1 if this touch could be a seek (and arms the recognizer) */
int ui_np_seek_press(int x, int y){
    ui_np_seek_cancel();   /* also clears a stuck scrub from a missed release */
    lv_point_t p = { .x = x, .y = y };
    if(btn_beam && !lv_obj_has_flag(btn_beam, LV_OBJ_FLAG_HIDDEN) &&
       lv_obj_hit_test(btn_beam, &p)) return 0;
    if(btn_mode && !lv_obj_has_flag(btn_mode, LV_OBJ_FLAG_HIDDEN) &&
       lv_obj_hit_test(btn_mode, &p)) return 0;
    if(y >= HOME_SWIPE_Y) return 0;               /* bottom edge band: the Home swipe starts here, never a seek */
    if(ui_receiver_active()) return 0;                                    /* nothing to seek */
    if(g_track_dur <= 0 && g_seek_available) return 0;
    if(g_seek_bar){
        if(y < 40 || x < 64 || !seek_on_band(x, y, 34)) return 0;
    } else {
        bool in_sweep = seek_rel_angle(x, y) <= ARC_SWEEP;
        if(seek_hits_ring(x, y, in_sweep)) g_seek_ring_press = SEEK_RING_PENDING;
        else if(!in_sweep || y < 40 || !seek_on_band(x, y, 34)) return 0;
    }
    g_seek_sx = x; g_seek_sy = y; g_seek_cand = 1;
    g_seek_blocked = !g_seek_available || !np_identity_current(&g_np_identity);
    g_scrub_identity = g_np_identity;
    g_scrub_lo = g_seek_lo; g_scrub_hi = g_seek_hi;
    if(g_scrub_hi <= g_scrub_lo){ g_scrub_lo = 0; g_scrub_hi = g_track_dur; }
    return 1;
}
/* move: returns 1 while a seek owns the gesture (so main.c skips navigation) */
int ui_np_seek_move(int x, int y){
    if(!g_seek_cand) return 0;
    if(!np_identity_current(&g_scrub_identity)){
        g_seek_blocked = 1; g_seek_on = g_scrubbing = 0;
    }
    int dx = x - g_seek_sx, dy = y - g_seek_sy;
    int adx = dx<0?-dx:dx, ady = dy<0?-dy:dy;
    if(g_seek_ring_press == SEEK_RING_PENDING && g_seek_sy < 40 && dy > 2 * adx &&
       dy >= LV_MIN(26, ui_get_swipe_thresh())){
        ui_np_seek_cancel();  /* let the touch loop apply its usual shade threshold and timing */
        return 0;
    }
    /* A blocked top-edge ring press can still yield to the shade. */
    if(g_seek_blocked) return g_seek_ring_press != SEEK_RING_PENDING || g_seek_sy >= 40;
    if(!seek_on_band(x, y, 48)){                   /* wandered off the band -> cancel scrubbing */
        if(g_seek_on){ g_seek_on = 0; g_scrubbing = 0; seek_show(shown_progress); }
        if(g_seek_ring_press == SEEK_RING_PENDING) g_seek_ring_press = SEEK_RING_NONE;
        g_seek_cand = 0; return 0;
    }
    if(!g_seek_on){
        if(adx < 26 && ady < 26) return 0;            /* not enough travel to classify; hold the arc */
        if(!g_seek_bar && !g_seek_ring_press && adx > ady*2){ g_seek_cand = 0; return 0; }
        g_seek_on = 1; g_scrubbing = 1;               /* confirmed: a deliberate ring drag */
        if(!g_seek_bar) g_seek_ring_press = SEEK_RING_DRAG;
    }
    int32_t v = seek_pt_to_value(x, y);
    seek_show(v);
    shown_progress = v;   /* keep the render cache in sync with the direct arc write, else set_progress_changed() can skip a needed reset (e.g. drag to a chapter end -> next chapter's progress 0 == a stale cached 0 -> arc stuck at 100%) */
    {
        long lo = g_scrub_lo, hi = g_scrub_hi;   /* latched window (music: whole track) */
        if(hi > lo){
            long span = hi - lo;
            long rel  = (long)((int64_t)v * span / 1000);   /* preview is window-relative (chapter for a book) */
            char b[12]; mmss(rel, b, sizeof b); set_label_text_changed(t_elapsed, b);
            char r[12]; mmss(span - rel, r, sizeof r);
            char rr[14]; snprintf(rr, sizeof rr, "-%s", r); set_label_text_changed(t_remain, rr);
        }
    }
    return 1;
}
/* Returning from Beam: show the saved time while the reloaded track still reports its start. */
static char     g_ret_path[TRACK_PATH_MAX];
static long     g_ret_ms = -1;
static uint32_t g_ret_until = 0;
void ui_np_hold_return(const char *path, long ms){
    copy_cstr(g_ret_path, sizeof g_ret_path, path ? path : "");
    g_ret_ms = ms; g_ret_until = g_ret_path[0] && ms > 0 ? lv_tick_get() + 6000 : 0;
}
void ui_np_seek_refused(void){
    g_seek_target_ms = -1; g_seek_hold_until = 0;
    ui_toast("Couldn't seek - try again");
}
/* a dialog took the touch: drop the armed or running seek without committing it. The ring and times keep showing the
 * dragged spot until the next progress tick repaints the played position (the same as the wander-off path in
 * ui_np_seek_move); there is no cheap exact source for the played value here, so the shown value is left alone. */
void ui_np_seek_cancel(void){
    g_seek_cand = 0; g_seek_on = 0; g_scrubbing = 0; g_seek_ring_press = SEEK_RING_NONE;
}
/* release: commit the seek if one was active. returns 1 if it consumed the gesture */
int ui_np_seek_release(int x, int y){
    (void)x; (void)y;
    if(g_seek_cand && (g_seek_blocked || !np_identity_current(&g_scrub_identity))){
        ui_np_seek_cancel();
        g_seek_blocked = 0;
        return 1;
    }
    int consumed = g_seek_ring_press != SEEK_RING_NONE;
    if(g_seek_on && g_track_dur > 0){
        int32_t v = g_seek_shown;
        long lo = g_scrub_lo, hi = g_scrub_hi;   /* the window latched at drag start */
        if(hi <= lo){ lo = 0; hi = g_track_dur; }   /* fall back to the whole track */
        long ms = (hi > lo) ? lo + (long)((int64_t)v * (hi - lo) / 1000) : 0;   /* latched window-relative v -> absolute ms */
        g_seek_target_ms = ms;
        g_seek_hold_until = lv_tick_get() + 2500;   /* suppress stale echo ~2.5s */
        /* only hand control away from a pending book-resume if the seek actually goes out; a failed
         * send must leave the resume pending so the saved position isn't lost. */
        if(playback_seek(ms, ui_seek_to) == 0){
            if(playback_source() == PB_SRC_LOCAL) ui_book_user_seeked(ms);
        } else {
            ui_np_seek_refused();
        }
        consumed = 1;
    }
    ui_np_seek_cancel();
    return consumed;
}

static void set_progress_changed(int32_t value)
{
    if(g_scrubbing) return;   /* the finger owns the arc while scrubbing */
    if(value < 0) value = 0;
    if(value > 1000) value = 1000;

    if(ring && shown_progress != value) {
        seek_show(value);
        shown_progress = value;
    }
}
int ui_np_progress(void){ return shown_progress; }

static void style_text(lv_obj_t *obj, const lv_font_t *font, lv_color_t color)
{
    lv_obj_set_style_text_font(obj, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(obj, color, LV_PART_MAIN);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(obj, 0, LV_PART_MAIN);
}

/* Entry for play/pause/next/prev: the playback facade runs the local logic below unchanged while the source is LOCAL, and
 * routes to the Cast sink (never a /player frame) while it is CAST. */
static int transport_local(const char *cmd);
int ui_transport_command(const char *cmd)
{
    if(ui_receiver_active()) return transport_local(cmd);   /* the receiver's dispatch comes before Cast and local */
    int rc = playback_command(cmd, transport_local);
    if(rc == PB_E_NOSINK) ui_toast("Beam unavailable");
    return rc;
}
static int transport_local(const char *cmd)
{
    if(!cmd) return -1;
    int is_next = !strcmp(cmd, "0201000C0001");
    int is_prev = !strcmp(cmd, "0201000C0002");
    int is_toggle = !strcmp(cmd, "0201000C0000");
    if(!is_next && !is_prev && !is_toggle) return -1;
#ifdef DISKOS_TEST_OUTPUTS
    if(!modes_usb_playback_ready()) return -1;
#endif
    if(modes_output_busy()){ ui_toast("Switching output - try again"); return -1; }
    if(ui_receiver_active()){   /* the receiver owns playback: its frames only, never book seek or the local play hint */
        int rc = ui_receiver_transport(cmd);
        if(rc != 0) ui_toast("Player busy - try again");
        return rc;
    }
    if(!ui_local_playback_allowed()){
        ui_toast("Return to local playback first"); return -1;
    }
    ui_defer_sleep();
    if(is_next || is_prev){
        track_state_t st; ipc_get_state(&st);
        if(mdb_is_book_path(st.path)){
            long tgt = st.position_ms + (is_next ? 30000 : -15000);
            if(tgt < 0) tgt = 0;
            if(st.duration_ms > 0 && tgt > st.duration_ms) tgt = st.duration_ms;
            if(ui_seek_to(tgt) < 0){ ui_toast("Couldn't seek - try again"); return -1; }
            g_seek_target_ms = tgt;
            g_seek_hold_until = lv_tick_get() + 2500;
            ui_book_user_seeked(tgt);
            return 0;
        }
    }
    ui_note_transport_sent();
#ifdef DISKOS_TEST_OUTPUTS
    int usb_resume = is_toggle ? modes_usb_resume() : 0;
    if(usb_resume < 0) return -1;
    if(!usb_resume)
#endif
    if(ipc_send_cmd(cmd) < 0){ ui_toast("Player busy - try again"); return -1; }
    if(is_toggle){
        ui_pp_tap_hint();
        ui_pp_glyph(btn_pp, ui_pp_icon_playing(ui_is_playing()));
    } else {
        ui_cancel_book_resume();
        ui_disarm_book_eoc();
    }
    return 0;
}
/* Each control keeps its own press: a repaint cannot reinterpret a queued click. */
static struct {
    lv_obj_t *obj;
    np_identity identity;
    int pressed;
} g_np_control[5];
static int np_control_click(lv_event_t *e){
    lv_obj_t *obj = lv_event_get_current_target(e);
    int slot = -1;
    for(int i = 0; i < 5; i++){
        if(g_np_control[i].obj == obj){ slot = i; break; }
        if(!g_np_control[i].obj && slot < 0) slot = i;
    }
    if(slot < 0) return 0;
    g_np_control[slot].obj = obj;
    lv_event_code_t code = lv_event_get_code(e);
    if(code == LV_EVENT_PRESSED){
        g_np_control[slot].identity = g_np_identity;
        g_np_control[slot].pressed = 1;
    } else if(code == LV_EVENT_PRESS_LOST){
        g_np_control[slot].pressed = 0;
    } else if(code == LV_EVENT_CLICKED){
        int valid = g_np_control[slot].pressed;
        g_np_control[slot].pressed = 0;
        return valid && np_identity_current(&g_np_control[slot].identity);
    }
    return 0;
}
static void transport_cb(lv_event_t *e)
{
    if(np_control_click(e)) ui_transport_command((const char *)lv_event_get_user_data(e));
}

/* The cover opens Song Info on a TAP, but it is also where a horizontal
 * slide-to-the-side (-> Now Playing hub) often starts.  A clickable-but-not-
 * scrollable object still fires CLICKED after a slide, which used to open Song
 * Info instead of letting the swipe reach the hub.  So only treat it as a tap
 * when the finger barely moved; a slide is ignored here and handled by the
 * main-loop swipe gesture (-> SCR_NPHUB). */
static int g_cover_px, g_cover_py;
/* ---- full-screen album art (image choice: fsart_reload_img, below the art state) ---- */
static char fsart_path[TRACK_PATH_MAX];
static pb_source fsart_source;
static void fsart_reload_img(void);
void sharp_cover_release_unused(void);
static int fsart_local(void);
static void fsart_refresh_text(void){
    if(fsart_title)  ui_label_set_changed(fsart_title,  label_full_source(title));
    if(fsart_artist) ui_label_set_changed(fsart_artist, label_full_source(artist));
}
void ui_np_fsart_open(void){
    if(!fsart || fsart_on || !g_np_have) return;       /* nothing to show if no track */
    if(screen_current() != SCR_NOWPLAYING || !ui_screen_backlight_on()) return;   /* a deferred open after leaving NP */
    fsart_fading = 0;
    fsart_on = 1;                                      /* first: while open, the sharp cover is kept (saver.c sharp_retained) */
    fsart_path[0] = '\0';
    fsart_reload_img();
    if(fsart_local()) sharp_cover_request();           /* no-op when it is ready, already asked for, or there is no track */
    fsart_refresh_text();
    lv_obj_set_style_opa(fsart, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(fsart, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(fsart);
    anim_fade(fsart, LV_OPA_TRANSP, LV_OPA_COVER, 240, NULL);
}
static void fsart_hidden_cb(lv_anim_t *a){
    (void)a;
    fsart_fading = 0;
    if(fsart) lv_obj_add_flag(fsart, LV_OBJ_FLAG_HIDDEN);
    if(fsart_img) lv_image_set_src(fsart_img, NULL);
    sharp_cover_release_unused();
}

void ui_np_fsart_close(void){
    if(!fsart || !fsart_on) return;
    fsart_on = 0;
    fsart_fading = 1;
    anim_fade(fsart, LV_OPA_COVER, LV_OPA_TRANSP, 200, fsart_hidden_cb);
}

int ui_np_fsart_holds_sharp(void){
    if(fsart_on) return 1;
    const lv_image_dsc_t *sharp = sharp_cover_get();
    return fsart_fading && sharp && fsart_img &&
           lv_image_get_src(fsart_img) == sharp;
}

int ui_np_fsart_active(void){ return fsart_on; }
static void fsart_click_cb(lv_event_t *e){
    /* LVGL is the sole closer. The opening tap's CLICKED targets the cover (the press
     * target), not this overlay, so raising fsart mid-click can't retarget it here -
     * no timing guard needed. main.c only swallows the raw gesture; it never mutates fsart. */
    if(lv_event_get_code(e)==LV_EVENT_CLICKED) ui_np_fsart_close();
}

static void cover_click_cb(lv_event_t *e)
{
    if(ui_receiver_active()) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *id = lv_indev_active();
    if(code == LV_EVENT_PRESSED) {
        if(id){ lv_point_t p; lv_indev_get_point(id, &p); g_cover_px = p.x; g_cover_py = p.y; }
    }
    /* Cover-tap no longer opens full-screen art (removed per product decision - the
     * vinyl screensaver is the album-art showcase; full-screen art stays available via
     * Options -> Full-screen Art). The PRESSED tracking above + main.c's cover-tap
     * seek-skip remain so a tap on the cover can't accidentally seek. */
}
static void make_clickable(lv_obj_t *o, const char *cmd)
{
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(o, 18);
    char an[24];
    lv_obj_add_event_cb(o, transport_cb, LV_EVENT_PRESSED, (void *)cmd);
    lv_obj_add_event_cb(o, transport_cb, LV_EVENT_PRESS_LOST, (void *)cmd);
    ui_on(o, transport_cb, LV_EVENT_CLICKED, (void *)cmd, ui_transport_action(cmd, "np", an, sizeof an), UI_CORE);
}

static void apply_accent(void)
{
    const theme_engine_t *engine = theme_engine_active();
    if(ring) {
        lv_obj_set_style_arc_color(ring, engine ? theme_engine_ink(engine->arc_fill, accent) : accent, LV_PART_INDICATOR);
        if(engine && engine->dotted_progress)
            theme_engine_progress_update(ring, g_seek_shown);
    }

    if(cover_note) {
        lv_obj_set_style_text_color(cover_note, TC(TEXT_PRIMARY), LV_PART_MAIN);
    }

    if (btn_pp) {
        if (engine && engine->np_taped) {
            lv_obj_set_style_bg_color(btn_pp, theme_engine_ink(engine->play_role, accent), LV_PART_MAIN);
        } else if (theme_trait(THEME_TRAIT_NP_BIG_PLAY) || g_pp_filled) {
            lv_color_t fill = engine && engine->np_split_art ? theme_engine_ink(engine->play_role, accent) : accent;
            lv_obj_set_style_bg_color(btn_pp, fill, LV_PART_MAIN);
        } else {
            lv_obj_set_style_text_color(btn_pp,
                engine && !engine->ringed_play ? theme_engine_ink(engine->play_role, accent) : accent,
                LV_PART_MAIN);
        }
    }

    if(fav_icon && g_np_fav) {
        lv_obj_set_style_text_color(fav_icon, accent, LV_PART_MAIN);
    }

    if(mode_icon && g_np_mode > 0) {
        lv_obj_set_style_text_color(mode_icon, accent, LV_PART_MAIN);
    }

    if(spindle) {
        lv_obj_set_style_bg_color(spindle, accent, LV_PART_MAIN);
    }

    /* keep the other accent-bearing surfaces in lockstep so no screen shows a stale
     * (hardcoded-pink) accent: Home's now-playing capsule + the saver decorations. */
    home_set_accent(accent);
    saver_set_accent(accent);
    kit_accent_changed();
}

/* the live accent (user-picked static, or the album-derived dynamic colour). Other
 * modules paint with this instead of a hardcoded constant. */
lv_color_t ui_current_accent(void){
    if(!theme_engine_previewing()) return accent;
    return g_accent_mode == 1 ? theme_accent_from_rgb(g_accent_color) : TC(ACCENT_PRIMARY);
}

/* ---- shared standard header (back chevron + centred title) ------------------------------------- */
static void ui_header_back_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED) screen_back(); }
/* the edge Back sits where a screen's list starts: once the screen has built its body (after this call), raise Back
 * above it so its whole target takes taps. The object is checked first: the screen may have been rebuilt meanwhile. */
static void header_back_raise(void *o){ lv_obj_move_foreground((lv_obj_t *)o); }
/* a Back deleted before its raise ran (screen rebuilt) cancels it, so the address is never reused for another object */
static void header_back_deleted(lv_event_t *e){ lv_async_call_cancel(header_back_raise, lv_event_get_target(e)); }
/* full form: custom back handler (e.g. Library pops its view stack before leaving the screen). */
/* the width of the round screen at height y, less a margin each side (text wider than this leaves the glass) */
int ui_round_width(int y, int margin){
    int dy = y < 180 ? 180 - y : y - 180;
    if(dy >= 180) return 0;
    int w = 2 * (int)sqrtf((float)(180 * 180 - dy * dy)) - 2 * margin;
    return w > 0 ? w : 0;
}
/* Page headers share geometry after each kit has applied its appearance. */
typedef struct { int shift, shrink, height; } header_body_t;
static void header_body_deleted(lv_event_t *e){ free(lv_event_get_user_data(e)); }
static header_body_t *header_body(lv_obj_t *o, int create){
    for(uint32_t i = 0; i < lv_obj_get_event_count(o); i++){
        lv_event_dsc_t *d = lv_obj_get_event_dsc(o, i);
        if(lv_event_dsc_get_cb(d) == header_body_deleted) return lv_event_dsc_get_user_data(d);
    }
    if(!create) return NULL;
    header_body_t *b = calloc(1, sizeof *b);
    if(b) lv_obj_add_event_cb(o, header_body_deleted, LV_EVENT_DELETE, b);
    return b;
}
/* Wrap at words (or Terminal path separators), then clamp to two lines. A word is never broken across lines: one
 * that fits stays whole on one line, and one wider than the line ends with "..." (house rule). CJK and
 * kana (as LVGL breaks them) and the scripts written without spaces (Thai, Lao, Myanmar, Khmer) may break between
 * any two glyph clusters. */
static int header_boundary(const char *s, size_t i, int path){
    return s[i] == ' ' || (path && i && (s[i-1] == '_' || s[i-1] == '/'));
}
static int header_unspaced(uint32_t c){
    switch(hb_unicode_script(hb_unicode_funcs_get_default(), c)){
    case HB_SCRIPT_HAN: case HB_SCRIPT_HIRAGANA: case HB_SCRIPT_KATAKANA:
    case HB_SCRIPT_THAI: case HB_SCRIPT_LAO: case HB_SCRIPT_MYANMAR: case HB_SCRIPT_KHMER:
        return 1;
    default:
        return lv_text_is_a_word(c);
    }
}
static int header_cluster_extender(hb_unicode_funcs_t *uc, uint32_t c){
    hb_unicode_general_category_t category = hb_unicode_general_category(uc, c);
    return category == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK ||
           category == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
           category == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK ||
           c == 0x0e33 || c == 0x0eb3 || c == 0xff9e || c == 0xff9f ||
           c == 0x200c || c == 0x200d;
}
static int header_script_break(const char *s, size_t i){
    uint32_t before = (uint32_t)i, after = (uint32_t)i;
    uint32_t prev = lv_text_encoded_prev(s, &before);
    hb_unicode_funcs_t *uc = hb_unicode_funcs_get_default();
    while(before && header_cluster_extender(uc, prev)) prev = lv_text_encoded_prev(s, &before);
    return header_unspaced(prev) || header_unspaced(lv_text_encoded_next(s, &after));
}
static int header_cluster_boundary(const char *s, size_t i, const lv_font_t *font){
    if(!indic_boundary(s, i, font)) return 0;
    if(!s[i]) return 1;
    uint32_t before = (uint32_t)i, after = (uint32_t)i;
    uint32_t prev = lv_text_encoded_prev(s, &before), next = lv_text_encoded_next(s, &after);
    hb_unicode_funcs_t *uc = hb_unicode_funcs_get_default();
    return !header_cluster_extender(uc, next) && prev != 0x200d &&
           hb_unicode_combining_class(uc, prev) != HB_UNICODE_COMBINING_CLASS_VIRAMA;
}
static int header_width(const char *s, const lv_font_t *font, int tracking){
    lv_point_t size;
    indic_text_get_size(&size, s, font, tracking, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x;
}
static int header_line_width(const char *s, const lv_font_t *font, int tracking, int room){
    lv_point_t size;
    indic_text_get_size(&size, s, font, tracking, 0, room, LV_TEXT_FLAG_NONE);
    return size.y > indic_line_height(s, font) ? LV_COORD_MAX : size.x;
}
static int header_split(const char *text, char *out, size_t cap, const lv_font_t *font, int tracking, int room, int clamp){
    size_t len = strlen(text), script = 0, word = 0, balanced = 0, script_fit = 0;
    int balance = LV_COORD_MAX, path = theme_kit()->path_title;
    char buf[1024];
    /* Reserve newline, dots and terminator; stop only at complete glyphs. */
    for(size_t i = 1; i < len && i + 5 < sizeof buf; i++){
        if(!header_cluster_boundary(text, i, font)) continue;
        memcpy(buf, text, i); buf[i] = 0;
        int left = header_line_width(buf, font, tracking, room);
        if(left > room) break;
        int at_word = header_boundary(text, i, path);
        if(at_word) word = i;
        else if(header_script_break(text, i)) script = i;
        else continue;
        const char *rest = text + i;
        while(*rest == ' ') rest++;
        if(i + strlen(rest) + 2 > LV_MIN(cap, sizeof buf)) continue;
        int right = header_line_width(rest, font, tracking, room);
        if(right > room) continue;
        if(!at_word) script_fit = i;
        else if(abs(left - right) < balance){ balanced = i; balance = abs(left - right); }
    }
    if(!word && len < cap && header_line_width(text, font, tracking, room) <= room){
        memcpy(out, text, len + 1);
        return 1;
    }
    if(!word && !script){
        if(!clamp) return 0;   /* a wider chord may still hold it */
        size_t end = 0;
        for(size_t i = 1; i < len && i + 4 <= sizeof buf; i++){
            if(!header_cluster_boundary(text, i, font)) continue;
            memcpy(buf, text, i); strcpy(buf + i, "...");
            if(header_line_width(buf, font, tracking, room) > room) break;
            end = i;
        }
        if(end || header_line_width("...", font, tracking, room) <= room){
            memcpy(buf, text, end); strcpy(buf + end, "...");
            lv_snprintf(out, cap, "%s", buf);
            return 1;
        }
    }
    size_t full = balanced ? balanced : script_fit;
    size_t at = full ? full : word ? word : script;
    if(!at) return 0;
    const char *rest = text + at;
    while(*rest == ' ') rest++;
    if(full){
        memcpy(out, text, at); out[at] = '\n';
        strcpy(out + at + 1, rest);
        return 1;
    }
    if(!clamp) return 0;
    memcpy(buf, text, at); buf[at] = '\n';
    size_t start = at + 1, end = 0, last_word = 0;
    for(size_t i = 1; rest[i-1] && start + i + 4 <= sizeof buf; i++){
        if(!header_cluster_boundary(rest, i, font)) continue;
        memcpy(buf + start, rest, i);
        strcpy(buf + start + i, "...");
        if(header_line_width(buf + start, font, tracking, room) > room) break;
        end = i;
        if(header_boundary(rest, i, path)) last_word = i;
    }
    if(last_word) end = last_word;
    else {
        size_t token = 1;
        while(rest[token] && !header_boundary(rest, token, path)) token++;
        if(!indic_text(rest) && lv_text_get_width(rest, token, font, tracking) <= room) end = 0;
    }
    while(end && rest[end-1] == ' ') end--;
    memcpy(buf + start, rest, end);
    strcpy(buf + start + end, "...");
    lv_snprintf(out, cap, "%s", buf);
    return 1;
}
typedef struct {
    const lv_font_t *face;
    char *source, *shown;
} header_title_t;
static void header_face_mark(lv_event_t *e){
    header_title_t *h = lv_event_get_user_data(e);
    free(h->source); free(h->shown); free(h);
}
void ui_title_source_changed(lv_obj_t *t){
    for(uint32_t i = 0; i < lv_obj_get_event_count(t); i++){
        lv_event_dsc_t *d = lv_obj_get_event_dsc(t, i);
        if(lv_event_dsc_get_cb(d) == header_face_mark){
            header_title_t *h = lv_event_dsc_get_user_data(d);
            free(h->shown);
            h->shown = NULL;
            return;
        }
    }
}
/* Ad-hoc headings can retain their established fixed face while sharing page geometry. */
lv_obj_t *ui_title_label(lv_obj_t *root, const char *title, const lv_font_t *face){
    lv_obj_t *t = indic_label_create(root);
    lv_obj_set_user_data(t, (void *)&theme_title_tag);
    header_title_t *h = calloc(1, sizeof *h);
    if(h){ h->face = face; lv_obj_add_event_cb(t, header_face_mark, LV_EVENT_DELETE, h); }
    lv_obj_set_style_text_font(t, face, 0);
    const theme_engine_t *engine = theme_engine_active();
    lv_obj_set_style_text_color(t, engine && engine->other_title_role != THEME_ENGINE_SCREEN ?
                               theme_engine_ink(engine->other_title_role, accent) : TC(TEXT_PRIMARY), 0);
    if(engine) lv_obj_set_style_text_letter_space(t, engine->other_title_tracking, 0);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_label_set_text(t, tr(title));
    return t;
}
void ui_headers_fit(lv_obj_t *root){
    if(!root) return;
    if(root == screen_get_root(SCR_LIBRARY)){
        lv_obj_t *list = library_scroller();
        if(list) root = lv_obj_get_parent(list);
    }
    lv_obj_t *t = NULL, *back = NULL;
    uint32_t n = lv_obj_get_child_count(root);
    for(uint32_t i = 0; i < n; i++){
        lv_obj_t *o = lv_obj_get_child(root, i);
        if(lv_obj_get_user_data(o) == (void *)&theme_title_tag) t = o;
        for(uint32_t k = 0; k < lv_obj_get_event_count(o); k++){
            lv_event_dsc_t *d = lv_obj_get_event_dsc(o, k);
            if(lv_event_dsc_get_cb(d) == header_back_deleted) back = o;
        }
    }
    if(!t) return;
    header_title_t *heading = NULL;
    const lv_font_t *font = TF(HEADER);  /* never step down to fit a title */
    for(uint32_t i = 0; i < lv_obj_get_event_count(t); i++){
        lv_event_dsc_t *d = lv_obj_get_event_dsc(t, i);
        if(lv_event_dsc_get_cb(d) == header_face_mark){
            heading = lv_event_dsc_get_user_data(d); font = heading->face;
        }
    }
    /* Keep the full themed title across wrapping, truncation and later style passes.
     * Explicit setters invalidate shown even if their new text equals the fitted value. */
    if(heading){
        const char *text = lv_label_get_text(t);
        if(!heading->shown || strcmp(text, heading->shown)){
            char *source = strdup(text);
            if(source){
                for(char *p = source; *p; p++)
                    if(*p == '\n' || *p == '\r') *p = ' ';
                size_t begin = strspn(source, " "), end = strlen(source);
                while(end > begin && source[end-1] == ' ') end--;
                memmove(source, source + begin, end - begin);
                source[end - begin] = 0;
                free(heading->source); heading->source = source;
            }
        }
    }
    const char *text = heading && heading->source ? heading->source : lv_label_get_text(t);
    char fitted[1024];
    const char *fitted_text = text;
    /* Style setters invalidate even unchanged values; fitting an idle header must settle. */
    /* Arabic, Hebrew and Thai: the label wraps and cuts the title itself. Trying each letter of a Thai title below would
     * shape it hundreds of times before every redraw, which a slow processor never gets ahead of. */
    int label_wraps = (indic_scripts(text) & (12u | 16u)) != 0;
    int lh = indic_line_height(text, font), ls = lv_obj_get_style_text_letter_space(t, 0);
    const theme_engine_t *engine = theme_engine_active();
    bool compiled_figure = !engine && theme_reference_is("blueprint");
    if(compiled_figure) ls = 0;
    if(lv_obj_get_style_text_letter_space(t, 0) != ls) lv_obj_set_style_text_letter_space(t, ls, 0);
    int line_gap = 2, top = 32, pad = engine ? engine->title_pad_x : compiled_figure ? 10 : 0;
    int cap = theme_kit()->cap_header;
    int edge = !back || lv_obj_get_width(back) <= 30;
    int room = ui_round_width(top + 2, 12);
    if(!edge && back){
        int right = lv_obj_get_x(back) + lv_obj_get_width(back) + 12;
        if(room > 2 * (180 - right)) room = 2 * (180 - right);
    }
    if(header_line_width(text, font, ls, room - 2 * pad) > room - 2 * pad){
        /* Search the wider chord before omitting any library-name suffix. */
        top = edge ? 48 : 76;
        for(; top <= 84; top += 2){
            room = ui_round_width(top + 2, 12);
            if(room > 300) room = 300;
            if(label_wraps) {
                lv_point_t wrapped;
                indic_text_get_size(&wrapped,text,font,ls,line_gap,room-2*pad,LV_TEXT_FLAG_NONE);
                if(wrapped.y <= 2*lh+line_gap || top == 84) break;
            }
            else if(header_split(text, fitted, sizeof fitted, font, ls, room - 2 * pad, top == 84)){
                fitted_text = fitted;
                break;
            }
        }
    }
    if(lv_obj_get_style_align(t, 0) != (LV_ALIGN_TOP_LEFT)) lv_obj_set_style_align(t, LV_ALIGN_TOP_LEFT, 0);
    if(lv_obj_get_style_text_font(t, 0) != (font)) lv_obj_set_style_text_font(t, font, 0);
    if(lv_obj_get_style_text_line_space(t, 0) != (line_gap)) lv_obj_set_style_text_line_space(t, line_gap, 0);
    if(lv_obj_get_style_text_align(t, 0) != (LV_TEXT_ALIGN_CENTER)) lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    if(lv_obj_get_style_max_width(t, 0) != (LV_COORD_MAX)) lv_obj_set_style_max_width(t, LV_COORD_MAX, 0);
    lv_label_long_mode_t header_mode = label_wraps ? LV_LABEL_LONG_DOT : LV_LABEL_LONG_WRAP;
    if(lv_label_get_long_mode(t) != header_mode) lv_label_set_long_mode(t,header_mode);
    int headroom = engine ? engine->headroom : theme_trait(THEME_TRAIT_DOT_TITLES) ? 6 : 0;
    if(lv_obj_get_style_pad_top(t, 0) != (cap ? top : headroom)) lv_obj_set_style_pad_top(t, cap ? top : headroom, 0);
    if(lv_obj_get_style_pad_bottom(t, 0) != (3)) lv_obj_set_style_pad_bottom(t, 3, 0);
    if(cap){
        if(lv_obj_get_style_bg_opa(t, 0) != (LV_OPA_COVER)) lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
        if(lv_obj_get_style_pad_left(t, 0) != (360 - room) / 2 + pad ||
           lv_obj_get_style_pad_right(t, 0) != (360 - room) / 2 + pad) lv_obj_set_style_pad_hor(t, (360 - room) / 2 + pad, 0);
        lv_obj_set_pos(t, 0, 0); lv_obj_set_size(t, 360, LV_SIZE_CONTENT);
    } else {
        lv_obj_set_pos(t, 180 - room / 2, top - headroom);
        lv_obj_set_size(t, room, LV_SIZE_CONTENT);
    }
    if(label_wraps) {
        lv_point_t wrapped;
        indic_text_get_size(&wrapped,text,font,ls,line_gap,room-2*pad,LV_TEXT_FLAG_NONE);
        lv_obj_set_content_height(t,LV_MIN(wrapped.y,2*lh+line_gap));
    }
    if(strcmp(lv_label_get_text(t), fitted_text)) lv_label_set_text(t, fitted_text);
    if(heading && (!heading->shown || strcmp(heading->shown, fitted_text))){
        char *shown = strdup(fitted_text);
        if(shown){ free(heading->shown); heading->shown = shown; }
    }
    lv_obj_update_layout(root);
    if(theme_kit()->title_placed) theme_kit()->title_placed(t);
    int bottom = lv_obj_get_y(t) + lv_obj_get_height(t) + 8, first = 360;
    for(uint32_t i = 0; i < n; i++){
        lv_obj_t *o = lv_obj_get_child(root, i);
        if(o == t || o == back || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) continue;
        if(lv_obj_get_width(o) < 48 && lv_obj_get_height(o) < 48 &&
           !lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) && !lv_obj_check_type(o, &lv_label_class)) continue;
        header_body_t *b = header_body(o, 0);
        int y = lv_obj_get_y(o) - (b ? b->shift : 0);
        if(y >= 64 && y < 320 && lv_obj_get_width(o) < 350 && y < first) first = y;
    }
    int shift = bottom > first ? bottom - first : 0;
    for(uint32_t i = 0; i < n; i++){
        lv_obj_t *o = lv_obj_get_child(root, i);
        if(o == t || o == back) continue;
        if(lv_obj_get_width(o) < 48 && lv_obj_get_height(o) < 48 &&
           !lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) && !lv_obj_check_type(o, &lv_label_class)) continue;
        header_body_t *b = header_body(o, 0);
        int y = lv_obj_get_y(o) - (b ? b->shift : 0);
        if(y < 64 || y >= 320 || lv_obj_get_width(o) >= 350) continue;
        if(!shift && !b) continue;
        if(!b) b = header_body(o, 1);
        if(!b) continue;
        int ty = lv_obj_get_style_translate_y(o, 0) - b->shift + shift;
        if(lv_obj_get_style_translate_y(o, 0) != ty) lv_obj_set_style_translate_y(o, ty, 0);
        int seen_h = lv_obj_get_height(o);
        int h = seen_h + (seen_h == b->height ? b->shrink : 0);
        int shrink = lv_obj_has_flag(o, LV_OBJ_FLAG_SCROLLABLE) && lv_obj_get_scroll_dir(o) == LV_DIR_VER && h >= 150 ? shift : 0;
        if(seen_h != h - shrink) lv_obj_set_height(o, h - shrink);
        b->shift = shift; b->shrink = shrink; b->height = h - shrink;
    }
}
lv_obj_t *ui_header_cb(lv_obj_t *root, const char *title, lv_event_cb_t back_cb){
    lv_obj_t *t = theme_kit()->header(root, tr(title), back_cb);
    lv_obj_set_user_data(t, (void *)&theme_title_tag);
    ui_headers_fit(root);
    return t;
}
lv_obj_t *theme_corner_header(lv_obj_t *root, const char *title, lv_event_cb_t back_cb)
{
    lv_obj_t *back = lv_button_create(root);
    kit_tag(back, KIT_BACK);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 72, 24); lv_obj_set_size(back, 44, 40);   /* inset from the clipped corner */
    lv_obj_set_ext_click_area(back, 10);                            /* easier near the round bezel */
    lv_obj_set_style_radius(back, 20, 0);
    lv_obj_set_style_bg_color(back, TC(LIST_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_70, LV_STATE_PRESSED);
    ui_on(back, back_cb ? back_cb : ui_header_back_cb, LV_EVENT_CLICKED, NULL, "nav.back", UI_CORE);
    lv_obj_add_event_cb(back, header_back_deleted, LV_EVENT_DELETE, NULL);
    lv_obj_t *ic = lv_label_create(back);
    kit_tag(ic, KIT_ICON);
    lv_label_set_text(ic, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(ic, TF(UI_20), 0);
    lv_obj_set_style_text_color(ic, TC(TEXT_SECONDARY), 0);
    lv_obj_align(ic, LV_ALIGN_CENTER, 0, -2);

    lv_obj_t *t = ui_title_label(root, title, TF(HEADER));
    title = tr(title);
    if(theme_trait(THEME_TRAIT_DOT_TITLES)){
        /* dot-matrix title across the top, upper case; the back arrow moves to the left edge, mid-height */
        /* the dot face, or its smaller size when the title is too long for the top band; the box follows the face
         * with 6 px of headroom (the dot glyphs rise above the line box) so the caps never clip */
        lv_obj_set_style_text_font(t, TF(HEADER), 0);
        theme_title_text(t, title);
        lv_obj_set_pos(back, 0, 140); lv_obj_set_size(back, 30, 80);   /* the round screen's left edge, mid-height */
        lv_obj_set_ext_click_area(back, 0);                            /* stops where rows start: no stray Back */
        lv_async_call(header_back_raise, back);          /* above the body the screen builds after this header */
        lv_obj_add_event_cb(back, header_back_deleted, LV_EVENT_DELETE, NULL);
        lv_label_set_text(ic, "\xEF\x81\xA0");                /* f060 arrow-left */
        lv_obj_set_style_text_font(ic, TF(ICON_20), 0);
        lv_obj_set_style_text_color(ic, TC(TEXT_PRIMARY), 0);
        if(theme_trait(THEME_TRAIT_MATRIX_CLOCK)) kit_matrix_arrow(ic, 1, TC(ACCENT_PRIMARY));
    } else {
    theme_title_text(t, title);                     /* the theme's title case (Default: as given) */
    /* Initial geometry; ui_headers_fit measures the title against the back target and glass. */
    lv_obj_set_pos(t, 104, 30); lv_obj_set_size(t, 152, 26);
    }
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    if(!theme_trait(THEME_TRAIT_DOT_TITLES))
        lv_obj_set_style_text_font(t, TF(HEADER), 0);   /* headers show folder/album/playlist names: chain (issue #3) */
    const theme_engine_t *engine = theme_engine_active();
    if(engine && engine->matrix_back){
        lv_obj_set_size(ic, 14, 24);
        kit_matrix_arrow(ic, 1, theme_engine_ink(engine->back_role, accent));
    }
    lv_obj_set_style_text_color(t, engine ? theme_engine_ink(engine->title_role, accent) : TC(TEXT_PRIMARY), 0);
    if(engine) lv_obj_set_style_text_letter_space(t, engine->title_tracking, 0);
    return t;
}
lv_obj_t *kit_default_header(lv_obj_t *root, const char *title, lv_event_cb_t back_cb)
{
    return theme_corner_header(root, title, back_cb);
}
lv_obj_t *ui_header(lv_obj_t *root, const char *title){ return ui_header_cb(root, title, NULL); }
lv_obj_t *kit_edge_header(lv_obj_t *root, const char *title, lv_event_cb_t back_cb);
void ui_back_glyph(lv_obj_t *label){   /* the edge Back's face: the theme's text, else the arrow icon */
    const char *t = theme_kit()->back_text;
    lv_label_set_text(label, t ? t : "\xEF\x81\xA0");     /* f060 arrow-left */
    lv_obj_set_style_text_font(label, t ? TF(UI_20) : TF(ICON_20), 0);
    lv_obj_set_style_text_color(label, TC(TEXT_PRIMARY), 0);
}
int ui_edge_nav(void){   /* 1 = this theme puts Back on the screen's left edge (screens with their own headers follow) */
    const theme_engine_t *engine = theme_engine_active();
    if(engine) return engine->edge_header;
    return theme_kit()->header != theme_kit_default.header || theme_trait(THEME_TRAIT_DOT_TITLES);
}
/* The edge header (themes): the title across the top in the theme's header face and case, Back as an arrow on the
 * round screen's left edge at mid-height, raised above the body the screen builds after this call. */
lv_obj_t *kit_edge_header(lv_obj_t *root, const char *title, lv_event_cb_t back_cb)
{
    lv_obj_t *back = lv_button_create(root);
    lv_obj_remove_style_all(back);
    /* 30 px wide with no extra reach: it stops where the screen's rows and sliders start (x 31), so a tap on a row's
     * left edge never goes Back; 80 px tall keeps the target easy to hit along the rim */
    lv_obj_set_pos(back, 0, 140); lv_obj_set_size(back, 30, 80);
    lv_obj_set_style_radius(back, 20, 0);
    lv_obj_set_style_bg_color(back, TC(LIST_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_70, LV_STATE_PRESSED);
    ui_on(back, back_cb ? back_cb : ui_header_back_cb, LV_EVENT_CLICKED, NULL, "nav.back", UI_CORE);
    lv_async_call(header_back_raise, back);
    lv_obj_add_event_cb(back, header_back_deleted, LV_EVENT_DELETE, NULL);
    const theme_engine_t *engine = theme_engine_active();
    if(engine && (engine->controls.outline_button || engine->controls.bracket_button || engine->controls.block_button)) kit_tag(back, KIT_ICON_BUTTON);
    else if(engine) kit_keep(back);
    lv_obj_t *ic = lv_label_create(back);
    ui_back_glyph(ic);
    lv_obj_align(ic, LV_ALIGN_CENTER, 0, -2);
    lv_obj_t *t = ui_title_label(root, title, TF(HEADER));
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    if(engine){
        if(engine->matrix_back) kit_matrix_arrow(ic, 1, theme_engine_ink(engine->back_role, accent));
        lv_obj_set_style_text_color(t, theme_engine_ink(engine->title_role, accent), 0);
        lv_obj_set_style_text_letter_space(t, engine->title_tracking, 0);
    }
    theme_title_text(t, title);                       /* the theme's form first: that is the text that must fit */
    lv_obj_set_style_text_font(t, TF(HEADER), 0);
    return t;
}

/* Favorites heart on Now Playing: filled+accent when the current track is a
 * favorite, outline+grey otherwise. Tap toggles it (movement-guarded so a swipe
 * doesn't accidentally favorite). The 0104 command is sent via ui_set_favorite. */
static void fav_refresh(int on, int have)
{
    g_np_fav = on; g_np_have = have;
    if(!btn_fav || !fav_icon) return;
    /* every playback update lands here: change only what differs (each set marks the shared screen for layout) */
    if(have == lv_obj_has_flag(btn_fav, LV_OBJ_FLAG_HIDDEN)){
        if(have) lv_obj_remove_flag(btn_fav, LV_OBJ_FLAG_HIDDEN);
        else     lv_obj_add_flag(btn_fav, LV_OBJ_FLAG_HIDDEN);
    }
    /* Favourite is refused while casting (ui_set_favorite): the heart is shown dimmed like the QS tile and the menu row; a tap says why. Only a change touches it. */
    lv_opa_t want_opa = playback_source() != PB_SRC_LOCAL ? LV_OPA_50 : LV_OPA_COVER;
    if(lv_obj_get_style_opa(btn_fav, LV_PART_MAIN) != want_opa) lv_obj_set_style_opa(btn_fav, want_opa, 0);
    set_label_text_changed(fav_icon, on ? HEART_FILLED : HEART_OUTLINE);
    lv_color_t c = on ? accent : TC(TEXT_MUTED);
    if(!lv_color_eq(lv_obj_get_style_text_color(fav_icon, LV_PART_MAIN), c)) lv_obj_set_style_text_color(fav_icon, c, LV_PART_MAIN);
}

static void fav_click_cb(lv_event_t *e)
{
    if(ui_receiver_active()) return;
    int valid = np_control_click(e);
    if(lv_event_get_code(e) == LV_EVENT_CLICKED && !valid) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *id = lv_indev_active();
    if(code == LV_EVENT_PRESSED) {
        if(id) { lv_point_t p; lv_indev_get_point(id, &p); g_fav_px = p.x; g_fav_py = p.y; }
    } else if(code == LV_EVENT_CLICKED) {
        if(!g_np_have) return;
        if(id) {
            lv_point_t p; lv_indev_get_point(id, &p);
            int dx = p.x - g_fav_px, dy = p.y - g_fav_py;
            if((dx<0?-dx:dx) > 18 || (dy<0?-dy:dy) > 18) return;   /* was a swipe (cst816t wobble tolerance) */
        }
        if(!ui_set_favorite(!g_np_fav)) return;   /* refused while casting: no heart flip, no hold, no second toast */
        fav_refresh(!g_np_fav, 1);      /* g_np_fav now holds the NEW (toggled) value */
        /* hold this value for the current track until the player confirms via a2 */
        g_favp_active = 1; g_favp_val = g_np_fav; g_favp_set = lv_tick_get();
        snprintf(g_favp_path, sizeof g_favp_path, "%s", g_np_curpath);
        ui_toast(g_np_fav ? "Added to Favourites" : "Removed from Favourites");
    }
}

/* 18 (decision 84): the Beam button is on Now Playing with or without Wi-Fi or a track. A tap opens the Beam picker (its no-Wi-Fi state says why
 * Wi-Fi is needed); it sends no player frame and never seeks. Same swipe guard as the heart. The glyph is the accent while a session is up. */
static void beam_click_cb(lv_event_t *e)
{
    lv_indev_t *id = lv_indev_active();
    if(lv_event_get_code(e) == LV_EVENT_PRESSED){
        if(id){ lv_point_t p; lv_indev_get_point(id, &p); g_beam_px = p.x; g_beam_py = p.y; }
        return;
    }
    if(id){
        lv_point_t p; lv_indev_get_point(id, &p);
        int dx = p.x - g_beam_px, dy = p.y - g_beam_py;
        if((dx<0?-dx:dx) > 18 || (dy<0?-dy:dy) > 18) return;   /* was a swipe */
    }
    cast_ui_open();
}
static void beam_refresh(void)
{
    if(!beam_icon) return;
    lv_color_t c = ui_cast_phase() == 2 ? accent : TC(TEXT_MUTED);
    if(!lv_color_eq(lv_obj_get_style_text_color(beam_icon, LV_PART_MAIN), c)) lv_obj_set_style_text_color(beam_icon, c, LV_PART_MAIN);
}
/* The status line ("Beaming to X" / "Paused - X") sits in the album label: in the accent colour (a state style, so every theme's own colour comes
 * back when the session ends), and shown even where a theme hides the album line (the theme parks the label where the line fits). */
static void album_beam_style(int on, int book)
{
    if(!album) return;
    int visible = on || (book && lv_label_get_text(album)[0]);
    if(g_album_hid && visible == lv_obj_has_flag(album, LV_OBJ_FLAG_HIDDEN)){
        if(visible) lv_obj_remove_flag(album, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(album, LV_OBJ_FLAG_HIDDEN);
    }
    if(on != lv_obj_has_state(album, LV_STATE_USER_1)){
        if(on) lv_obj_add_state(album, LV_STATE_USER_1); else lv_obj_remove_state(album, LV_STATE_USER_1);
    }
    if(on && !lv_color_eq(lv_obj_get_style_text_color(album, LV_PART_MAIN), accent))
        lv_obj_set_style_text_color(album, accent, LV_PART_MAIN | LV_STATE_USER_1);
}

static bool album_line_fits(const char *text, const lv_font_t *font, int tracking, int width)
{
    lv_point_t size;
    indic_text_get_size(&size, text, font, tracking, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
    return size.x <= width;
}

/* Fit the album prefix and the complete queue suffix in the existing one-line box. */
static void album_fit_queue(char *line, size_t cap, const char *name, const char *suffix, const char *position)
{
    lv_obj_update_layout(album);
    int width = lv_obj_get_content_width(album);
    const lv_font_t *font = lv_obj_get_style_text_font(album, LV_PART_MAIN);
    int tracking = lv_obj_get_style_text_letter_space(album, LV_PART_MAIN);
    size_t end = strcspn(name, "\r\n");
    if(!name[end] && album_line_fits(line, font, tracking, width)) return;

    size_t lo = 1, hi = end, best = 0;
    while(lo <= hi){
        size_t mid = lo + (hi - lo) / 2;
        size_t cut = mid;
        while(cut && !header_cluster_boundary(name, cut, font)) cut--;
        while(cut && name[cut - 1] == ' ') cut--;
        snprintf(line, cap, "%.*s...%s", (int)cut, name, suffix);
        if(album_line_fits(line, font, tracking, width)){
            best = cut;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if(best) snprintf(line, cap, "%.*s...%s", (int)best, name, suffix);
    else copy_cstr(line, cap, position);
}

static void album_queue_position(const char *position)
{
    if(!ui_label_input_changed(album_pos, position)) return;
    lv_obj_update_layout(album_pos);
    int width = lv_obj_get_content_width(album_pos);
    const lv_font_t *font = TF(USER_14);
    int length = (int)strlen(position);            /* the queue number contains ASCII digits and a slash */
    int tracking = 0;
    if(lv_text_get_width(position, length, font, 0) > width){
        font = TF(UI_12);
        int excess = lv_text_get_width(position, length, font, 0) - width;
        int gaps = length - 1;
        if(excess > 0 && gaps > 0) tracking = -((excess + gaps - 1) / gaps);
    }
    lv_obj_set_style_text_font(album_pos, font, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(album_pos, tracking, LV_PART_MAIN);
    lv_label_set_text(album_pos, position);
}

/* Play-mode toggle on Now Playing: cycles work_mode 0..4 via 0102 (ui_set_workmode).
 * Stock order (ground-truth captured 2026-06-25): 0=Sequential, 1=Shuffle,
 * 2=Repeat One, 3=Repeat All, 4=Single (play one, stop). Icons (existing glyphs):
 *   0 arrow         (grey/inactive base)
 *   1 shuffle
 *   2 loop + "1"
 *   3 loop
 *   4 arrow + "1"   (single = play-one)
 * The "1" overlay (mode_one) is shown for Repeat One and Single. */
#define WORKMODE_COUNT 5
static void mode_refresh(int wm)
{
    if(!btn_mode || !mode_icon) return;
    if(wm == g_np_mode) return;
    g_np_mode = wm;
    const char *icon = (wm == 1) ? LV_SYMBOL_SHUFFLE
                     : (wm == 2 || wm == 3) ? LV_SYMBOL_LOOP
                     : MODE_ARROW;                       /* 0 and 4 use the arrow */
    lv_label_set_text(mode_icon, icon);
    lv_obj_set_style_text_color(mode_icon, wm ? accent : TC(TEXT_MUTED), LV_PART_MAIN);
    if(wm == 2 || wm == 4) lv_obj_remove_flag(mode_one, LV_OBJ_FLAG_HIDDEN);
    else                   lv_obj_add_flag(mode_one, LV_OBJ_FLAG_HIDDEN);
}

static void mode_click_cb(lv_event_t *e)
{
    if(ui_receiver_in_use()) return;
    int valid = np_control_click(e);
    if(lv_event_get_code(e) == LV_EVENT_CLICKED && !valid) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *id = lv_indev_active();
    if(code == LV_EVENT_PRESSED) {
        if(id) { lv_point_t p; lv_indev_get_point(id, &p); g_mode_px = p.x; g_mode_py = p.y; }
    } else if(code == LV_EVENT_CLICKED) {
        if(id) {
            lv_point_t p; lv_indev_get_point(id, &p);
            int dx = p.x - g_mode_px, dy = p.y - g_mode_py;
            if((dx<0?-dx:dx) > 18 || (dy<0?-dy:dy) > 18) return;   /* was a swipe (cst816t wobble tolerance) */
        }
        int wm = (cfg_get_int("work_mode", 0) + 1) % WORKMODE_COUNT;
        cfg_set_int("work_mode", wm);
        ui_set_workmode(wm);
        mode_refresh(wm);
        static const char *const MODE_NAMES[WORKMODE_COUNT] =
            { N_("Sequential"), N_("Shuffle"), N_("Repeat One"), N_("Repeat All"), N_("Single") };
        if(wm >= 0 && wm < WORKMODE_COUNT) ui_toast(MODE_NAMES[wm]);
    }
}

static lv_label_long_mode_t g_title_scroll_mode = LV_LABEL_LONG_CLIP;

/* Hidden metadata updates must not recreate the title animation. */
void ui_np_title_scroll(int visible)
{
    if(!title) return;
    lv_obj_t *local = lv_obj_get_parent(title);
    if(theme_kit()->sharp_art && screen_current() != SCR_NOWPLAYING &&
       lv_obj_has_flag(lv_obj_get_parent(local), LV_OBJ_FLAG_HIDDEN))
        sharp_cover_release_unused();
    visible = visible && !lv_obj_has_flag(local, LV_OBJ_FLAG_HIDDEN);
    lv_label_long_mode_t mode = lv_label_get_long_mode(title);
    if(visible){
        if(mode == LV_LABEL_LONG_CLIP && g_title_scroll_mode != LV_LABEL_LONG_CLIP)
            lv_label_set_long_mode(title, g_title_scroll_mode);
        g_title_scroll_mode = LV_LABEL_LONG_CLIP;
    } else if(mode == LV_LABEL_LONG_SCROLL || mode == LV_LABEL_LONG_SCROLL_CIRCULAR){
        g_title_scroll_mode = mode;
        lv_label_set_long_mode(title, LV_LABEL_LONG_CLIP);
    }
}

static int g_np_vinyl = 0;
static int g_spinning  = 0;
static bool g_cover_loading;
static void set_cover_fallback(bool show, bool loading);

/* Theme placeholders may reset radius or add a note. Vinyl owns the square
 * cover area's shape; the split-art and text-only layouts keep their design. */
static void np_cover_style(bool show, bool loading)
{
    int record = g_np_vinyl && !theme_kit()->square_vinyl &&
                 !lv_obj_has_flag(cover, LV_OBJ_FLAG_HIDDEN);
    theme_kit()->np_cover_state(cover, cover_note, show && !record, loading);
    if(record){
        lv_obj_set_style_radius(cover, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_add_flag(cover_note, LV_OBJ_FLAG_HIDDEN); /* the label replaces the note */
    }
}

static void spin_cb(void *var, int32_t v){ lv_image_set_rotation((lv_obj_t *)var, v % 3600); }

/* Start/stop the vinyl spin. Idempotent - main.c calls this every loop with the
 * live condition (vinyl style && playing && Now Playing visible && screen on),
 * so the disc only spins when you're actually watching it. On pause it FREEZES
 * at the current angle (no reset) and resumes from there. */
void ui_vinyl_spin(int want)
{
    want = want && g_np_vinyl && cover_img &&
           !lv_obj_has_flag(cover_img, LV_OBJ_FLAG_HIDDEN) && lv_image_get_src(cover_img);
    if(want == g_spinning) return;
    g_spinning = want;
    if(want){
        int32_t cur = lv_image_get_rotation(cover_img);   /* resume from here */
        lv_anim_t a; lv_anim_init(&a);
        lv_anim_set_var(&a, cover_img);
        lv_anim_set_exec_cb(&a, spin_cb);
        lv_anim_set_values(&a, cur, cur + 3600);   /* +one turn; spin_cb wraps %3600 */
        lv_anim_set_time(&a, 9000);                /* ~9s/rev - relaxed */
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    } else {
        lv_anim_delete(cover_img, spin_cb);        /* freeze at current angle */
    }
}

/* Now Playing style: 0 = album cover (rounded square), 1 = vinyl disc. */
void ui_set_np_style(int vinyl)
{
    if(!cover) return;
    g_np_vinyl = vinyl;
    const theme_engine_t *engine = theme_engine_active();
    int cover_radius = engine && !engine->pebble_placeholder ? engine->cover_radius : 14;
    lv_obj_set_style_radius(cover, theme_kit()->square_vinyl ? 0 : vinyl ? (COVER_D/2) : cover_radius, LV_PART_MAIN);
    if(spindle) {
        if(vinyl && !lv_obj_has_flag(cover, LV_OBJ_FLAG_HIDDEN)) lv_obj_remove_flag(spindle, LV_OBJ_FLAG_HIDDEN);
        else      lv_obj_add_flag(spindle, LV_OBJ_FLAG_HIDDEN);
        if(!theme_kit()->square_vinyl){
            lv_obj_set_size(spindle, 24, 24);
            lv_obj_set_size(lv_obj_get_child(spindle, 0), 6, 6);
        }
        lv_obj_update_layout(cover);
        lv_obj_align_to(spindle, cover, LV_ALIGN_CENTER, 0, 0);
    }
    set_cover_fallback(lv_obj_has_flag(cover_img, LV_OBJ_FLAG_HIDDEN), g_cover_loading);
    if(!vinyl){
        ui_vinyl_spin(0);                                  /* stop the spin */
        if(cover_img) lv_image_set_rotation(cover_img, 0); /* Cover must sit upright */
    }
}

static void set_cover_fallback(bool show, bool loading)
{
    if(show) {
        ui_vinyl_spin(0);
        if(cover_img) lv_obj_add_flag(cover_img, LV_OBJ_FLAG_HIDDEN);
        if(cover_note) lv_obj_remove_flag(cover_note, LV_OBJ_FLAG_HIDDEN);
    } else {
        if(cover_img) lv_obj_remove_flag(cover_img, LV_OBJ_FLAG_HIDDEN);
        if(cover_note) lv_obj_add_flag(cover_note, LV_OBJ_FLAG_HIDDEN);
    }
    g_cover_loading = loading;
    np_cover_style(show, loading);
}

#ifdef DISKOS_HOST
int ui_host_np_backdrop_suppressed(void){
    return backdrop && lv_obj_has_flag(backdrop, LV_OBJ_FLAG_HIDDEN) && !g_np_backdrop_on;
}
void ui_host_cover_state(int state){
    if(state == 0){
        enum { HOST_ART_SIZE = 148 };
        static uint32_t pixels[HOST_ART_SIZE * HOST_ART_SIZE];
        static lv_image_dsc_t art;
        for(int y = 0; y < HOST_ART_SIZE; y++) for(int x = 0; x < HOST_ART_SIZE; x++)
            pixels[y * HOST_ART_SIZE + x] = 0xff000000u | ((uint32_t)(30 + x) << 16) | ((uint32_t)(35 + y) << 8) | 90u;
        art.header.magic = LV_IMAGE_HEADER_MAGIC; art.header.cf = LV_COLOR_FORMAT_ARGB8888;
        art.header.w = HOST_ART_SIZE; art.header.h = HOST_ART_SIZE; art.header.stride = HOST_ART_SIZE * 4;
        art.data = (const uint8_t *)pixels; art.data_size = sizeof pixels;
        lv_image_set_src(cover_img, &art);
    }
    set_cover_fallback(state != 0, state == 1);
}
#endif

/* Decode the 148px cover BMP into a RAM ARGB8888 descriptor. A file-sourced
 * lv_bmp image can't be rotated by the SW renderer (renders black) because the
 * image cache is off; a true-colour RAM buffer transforms fine, so the vinyl
 * can spin. The BMP is 24-bit BGR, bottom-up, 148*3=444 bytes/row (no padding). */
#define CBMP 148
static uint8_t g_coverbuf[CBMP*CBMP*4];
static lv_image_dsc_t g_coverdsc;
static int load_cover_dsc(const char *path)
{
    FILE *f = fopen(path, "rb"); if(!f) return -1;
    uint8_t hdr[54];
    if(fread(hdr,1,54,f)!=54){ fclose(f); return -1; }
    uint32_t off = hdr[10]|(hdr[11]<<8)|(hdr[12]<<16)|((uint32_t)hdr[13]<<24);
    int w = hdr[18]|(hdr[19]<<8), h = hdr[22]|(hdr[23]<<8);
    int bpp = hdr[28]|(hdr[29]<<8);
    uint32_t comp = hdr[30]|(hdr[31]<<8)|(hdr[32]<<16)|((uint32_t)hdr[33]<<24);
    if(w!=CBMP || h!=CBMP || bpp!=24 || comp!=0){ fclose(f); return -1; }
    static uint8_t row[CBMP*3];
    if(fseek(f, off, SEEK_SET)!=0){ fclose(f); return -1; }
    for(int yy=0; yy<CBMP; yy++){
        if(fread(row,1,CBMP*3,f)!=(size_t)(CBMP*3)){ fclose(f); return -1; }
        uint8_t *d = g_coverbuf + (CBMP-1-yy)*CBMP*4;   /* bottom-up -> top-down */
        for(int x=0;x<CBMP;x++){
            d[x*4+0]=row[x*3+0]; d[x*4+1]=row[x*3+1];   /* B, G */
            d[x*4+2]=row[x*3+2]; d[x*4+3]=0xFF;          /* R, A */
        }
    }
    fclose(f);
    g_coverdsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    g_coverdsc.header.cf     = LV_COLOR_FORMAT_ARGB8888;
    g_coverdsc.header.w      = CBMP;
    g_coverdsc.header.h      = CBMP;
    g_coverdsc.header.stride = CBMP*4;
    g_coverdsc.data          = g_coverbuf;
    g_coverdsc.data_size     = sizeof g_coverbuf;
    return 0;
}

/* The accent path (OKLab helpers + read_cover_bmp + accent_from_buf) is compiled
 * at -O0: at -Os this float-heavy code SIGSEGVs on the worker/prewarm thread
 * (heisenbug - adding any logging hid it; bounds/indices verified clean by two
 * static-analysis passes). -O0 makes the codegen deterministic. It runs off the UI thread
 * so the speed cost is irrelevant. */
#pragma GCC push_options
#pragma GCC optimize ("O0")

/* ---- Apple-grade album accent: OKLab k-means clustering ->
 * Vibrant-on-dark swatch scoring -> tone-map -> WCAG contrast-lift vs the dark UI
 * -> neutral fallbacks. Runs once per cover decode. */
static float g_lin_lut[256]; static int g_lin_lut_init = 0;
static void lin_lut_init(void){
    for(int i=0;i<256;i++){ float x=i/255.0f; g_lin_lut[i]= x<=0.04045f ? x/12.92f : powf((x+0.055f)/1.055f, 2.4f); }
    g_lin_lut_init=1;
}
static float a_clamp01(float x){ return x<0?0:(x>1?1:x); }
static float a_smooth(float a,float b,float x){ if(b<=a) return x>=b?1.0f:0.0f; float t=a_clamp01((x-a)/(b-a)); return t*t*(3.0f-2.0f*t); }
static void rgb2oklab(int R,int G,int B, float *L,float *a,float *bb){
    float r=g_lin_lut[R], g=g_lin_lut[G], bl=g_lin_lut[B];
    float l=0.4122214708f*r+0.5363325363f*g+0.0514459929f*bl;
    float m=0.2119034982f*r+0.6806995451f*g+0.1073969566f*bl;
    float s=0.0883024619f*r+0.2817188376f*g+0.6299787005f*bl;
    float l_=cbrtf(l), m_=cbrtf(m), s_=cbrtf(s);
    *L =0.2104542553f*l_+0.7936177850f*m_-0.0040720468f*s_;
    *a =1.9779984951f*l_-2.4285922050f*m_+0.4505937099f*s_;
    *bb=0.0259040371f*l_+0.7827717662f*m_-0.8086757660f*s_;
}
/* OKLab -> sRGB (Ottosson inverse). Returns 1 if in gamut; always fills R/G/B (clamped). */
static int oklab2rgb(float L,float a,float b, int *R,int *G,int *B){
    float l_=L+0.3963377774f*a+0.2158037573f*b;
    float m_=L-0.1055613458f*a-0.0638541728f*b;
    float s_=L-0.0894841775f*a-1.2914855480f*b;
    float l=l_*l_*l_, m=m_*m_*m_, s=s_*s_*s_;
    float lin[3];
    lin[0]= 4.0767416621f*l-3.3077115913f*m+0.2309699292f*s;
    lin[1]=-1.2684380046f*l+2.6097574011f*m-0.3413193965f*s;
    lin[2]=-0.0041960863f*l-0.7034186147f*m+1.7076147010f*s;
    int in = 1; int *o[3]={R,G,B};
    for(int i=0;i<3;i++){
        float x=lin[i];
        if(x<-0.001f||x>1.001f) in=0;
        if(x<0)x=0;
        if(x>1)x=1;
        float v = x<=0.0031308f ? 12.92f*x : 1.055f*powf(x,1.0f/2.4f)-0.055f;
        *o[i] = (int)(v*255.0f+0.5f);
    }
    return in;
}
static float wcag_lum(int R,int G,int B){ return 0.2126f*g_lin_lut[R]+0.7152f*g_lin_lut[G]+0.0722f*g_lin_lut[B]; }

/* Read a 148x148 BGR24 BMP (as written by art_make_all) into a caller-owned
 * CBMP*CBMP*4 BGRA buffer. Thread-safe (no globals) so the art worker / prewarm
 * thread can compute accents off the UI thread. Returns 0 on success. */
static int read_cover_bmp(const char *path, uint8_t *buf)
{
    FILE *f = fopen(path, "rb"); if(!f) return -1;
    uint8_t hdr[54];
    if(fread(hdr,1,54,f)!=54){ fclose(f); return -1; }
    uint32_t off = hdr[10]|(hdr[11]<<8)|(hdr[12]<<16)|((uint32_t)hdr[13]<<24);
    int w = hdr[18]|(hdr[19]<<8), h = hdr[22]|(hdr[23]<<8);
    int bpp = hdr[28]|(hdr[29]<<8);
    uint32_t comp = hdr[30]|(hdr[31]<<8)|(hdr[32]<<16)|((uint32_t)hdr[33]<<24);
    if(w!=CBMP || h!=CBMP || bpp!=24 || comp!=0){ fclose(f); return -1; }   /* only the tightly-packed 24bpp BMPs we write */
    uint8_t row[CBMP*3];
    if(fseek(f, off, SEEK_SET)!=0){ fclose(f); return -1; }
    for(int yy=0; yy<CBMP; yy++){
        if(fread(row,1,CBMP*3,f)!=(size_t)(CBMP*3)){ fclose(f); return -1; }
        uint8_t *d = buf + (CBMP-1-yy)*CBMP*4;       /* bottom-up -> top-down */
        for(int x=0;x<CBMP;x++){
            d[x*4+0]=row[x*3+0]; d[x*4+1]=row[x*3+1];
            d[x*4+2]=row[x*3+2]; d[x*4+3]=0xFF;
        }
    }
    fclose(f);
    return 0;
}

/* Core accent computation from a 148x148 BGRA buffer. Reentrant: heap scratch,
 * reads only the passed buffer + the read-only g_lin_lut (seeded once at startup),
 * so the UI thread, art worker, and prewarm thread can all call it concurrently.
 * Returns 1 and fills *out, or 0 if no usable colour. */
static int accent_from_buf(const uint8_t *cbuf, uint32_t *out_rgb)
{
    if(!cbuf) return 0;
    float *pL=malloc(2025*sizeof(float)), *pA=malloc(2025*sizeof(float)),
          *pB=malloc(2025*sizeof(float)), *pW=malloc(2025*sizeof(float));
    if(!pL||!pA||!pB||!pW){ free(pL);free(pA);free(pB);free(pW); return 0; }
    int rc = 0;
    int n=0; float wsum=0,csum=0;
    for(int y=8;y<140;y+=3){
        const uint8_t *rp=cbuf+(size_t)y*CBMP*4;
        for(int x=8;x<140 && n<2025;x+=3){
            const uint8_t *p=rp+x*4; int B=p[0],G=p[1],R=p[2];   /* B,G,R,A */
            float L,a,b; rgb2oklab(R,G,B,&L,&a,&b);
            float C=sqrtf(a*a+b*b), w=1.0f;
            if(C<0.025f||L<0.08f||L>0.96f) w=0.35f;             /* de-weight near grey/black/white */
            pL[n]=L;pA[n]=a;pB[n]=b;pW[n]=w; wsum+=w; csum+=C*w; n++;
        }
    }
    if(n<32) goto done;
    if(wsum>0 && csum/wsum < 0.025f){ *out_rgb=0xAEB4BE; rc=1; goto done; }   /* greyscale -> soft cool neutral */

    /* k-means (k=8), farthest-point seeding (deterministic) */
    { const int K=8; float cL[8],cA[8],cB[8],pop[8];
    { int bi=0; float bc=-1; for(int i=0;i<n;i++){ float c=pA[i]*pA[i]+pB[i]*pB[i]; if(c>bc){bc=c;bi=i;} }
      cL[0]=pL[bi];cA[0]=pA[bi];cB[0]=pB[bi]; }
    for(int k=1;k<K;k++){ int bi=0; float bd=-1;
        for(int i=0;i<n;i++){ float md=1e9f;
            for(int j=0;j<k;j++){ float dL=pL[i]-cL[j],da=pA[i]-cA[j],db=pB[i]-cB[j]; float d=1.25f*dL*dL+da*da+db*db; if(d<md)md=d; }
            if(md>bd){bd=md;bi=i;} }
        cL[k]=pL[bi];cA[k]=pA[bi];cB[k]=pB[bi]; }
    for(int it=0;it<10;it++){
        float sL[8]={0},sA[8]={0},sB[8]={0},sw[8]={0};
        for(int i=0;i<n;i++){ int bj=0; float bd=1e9f;
            for(int j=0;j<K;j++){ float dL=pL[i]-cL[j],da=pA[i]-cA[j],db=pB[i]-cB[j]; float d=1.25f*dL*dL+da*da+db*db; if(d<bd){bd=d;bj=j;} }
            float w=pW[i]; sL[bj]+=pL[i]*w; sA[bj]+=pA[i]*w; sB[bj]+=pB[i]*w; sw[bj]+=w; }
        for(int j=0;j<K;j++){ if(sw[j]>0){cL[j]=sL[j]/sw[j];cA[j]=sA[j]/sw[j];cB[j]=sB[j]/sw[j];} pop[j]=sw[j]; }
    }
    /* score clusters against a Vibrant-on-dark target (L 0.72, C 0.16) */
    float best=-1; int bk=-1;
    for(int j=0;j<K;j++){
        float L=cL[j],a=cA[j],b=cB[j]; float C=sqrtf(a*a+b*b);
        float pf = wsum>0 ? pop[j]/wsum : 0;
        if(pf<0.008f||C<0.035f||L<0.18f||L>0.92f) continue;
        float popS=sqrtf(pf);
        float lS=1.0f-a_clamp01(fabsf(L-0.72f)/0.32f);
        float cS=1.0f-a_clamp01(fabsf(C-0.16f)/0.14f);
        float vivid=a_smooth(0.07f,0.18f,C);
        float darkP=a_smooth(0.18f,0.38f,L);
        float lightP=1.0f-a_smooth(0.88f,0.98f,L);
        float sc=(0.42f*popS+0.28f*cS+0.22f*lS+0.08f*vivid)*darkP*lightP;
        if(pf<0.02f && C<0.12f) sc*=0.5f;                  /* stability: distrust small low-chroma specks */
        if(sc>best){best=sc;bk=j;}
    }
    if(bk<0){ *out_rgb=0xAEB4BE; rc=1; goto done; }    /* no usable colour -> neutral */

    float L=cL[bk],a=cA[bk],b=cB[bk]; float C=sqrtf(a*a+b*b), H=atan2f(b,a);
    /* tone-map (preserve hue) */
    if(L<0.58f)L=0.58f; else if(L>0.84f)L=0.84f;
    if(C<0.075f)C=0.075f; else if(C>0.22f)C=0.22f;
    if(C>0.18f&&L>0.72f) C*=0.92f;
    if(C<0.10f) C=C+(0.10f-C)*0.35f;
    a=C*cosf(H); b=C*sinf(H);
    /* WCAG contrast lift vs #1C1C1E (>=4.5:1 for glyphs); shrink C only if out of gamut */
    float Ybg=wcag_lum(0x1C,0x1C,0x1E); int R=0,G=0,Bo=0;
    for(int iter=0;iter<48;iter++){
        a=C*cosf(H); b=C*sinf(H);
        int in=oklab2rgb(L,a,b,&R,&G,&Bo);
        if(!in && C>0.04f){ C*=0.94f; continue; }
        float Y=wcag_lum(R,G,Bo); float hi=Y>Ybg?Y:Ybg, lo=Y>Ybg?Ybg:Y;
        if((hi+0.05f)/(lo+0.05f) >= 4.5f || L>=0.88f) break;
        L+=0.015f;
    }
    a=C*cosf(H); b=C*sinf(H); oklab2rgb(L,a,b,&R,&G,&Bo);
    *out_rgb = ((uint32_t)R<<16)|((uint32_t)G<<8)|(uint32_t)Bo;
    rc=1;
    }
done:
    free(pL);free(pA);free(pB);free(pW);
    return rc;
}
#pragma GCC pop_options

static int g_accent_gray = 0;   /* currently showing the idle/no-track neutral */
/* Accent config, mirrored from settings (read on the UI thread + art workers).
 * mode 0 = dynamic (album-art OKLab); 1 = static (fixed user colour: no OKLab
 * compute, no SONG.ACCENT read/write). g_accent_color is 0xRRGGBB. */
static uint32_t    g_static_last  = 0xFFFFFFFFu; /* last static accent actually applied (skip redundant re-applies) */
int ui_accent_is_static(void){ return g_accent_mode == 1; }   /* worker/prewarm gate */

static void update_accent_seed(const track_state_t *st)
{
    if(g_accent_mode == 1){            /* static: fixed colour; repaint only when it actually changed -
                                        * the 332x332 arc invalidation is ~85% of the screen every tick */
        if(g_static_last != g_accent_color){
            accent = theme_accent_from_rgb(g_accent_color);
            apply_accent();
            g_static_last = g_accent_color;
        }
        return;
    }
    if(!st || !st->have_track){
        /* no track (idle, or the ~1s while playback is starting): show a neutral light
         * grey instead of a stale/weird accent from the last track. Apply once. */
        if(!g_accent_gray){
            const theme_engine_t *engine = theme_engine_active();
            accent = engine && engine->fixed_accent ? TC(ACCENT_PRIMARY) : TC(ACCENT_IDLE);
            g_accent_gray = 1;
            last_seed_a[0] = 0; last_seed_b[0] = 0;
            apply_accent();
        }
        return;
    }
    g_accent_gray = 0;
    const char *seed_a = st->album[0] ? st->album : (st->title_ready ? st->title : "");
    const char *seed_b = st->artist;

    if(strcmp(last_seed_a, seed_a) == 0 && strcmp(last_seed_b, seed_b) == 0) {
        return;
    }

    /* Use the cached per-song album-art accent if we have it (instant, consistent). If not,
     * DON'T flash an arbitrary text-hash colour (that looked "random" between tracks) - keep
     * the current accent until apply_art() applies the real OKLab colour when the cover
     * finishes decoding. So the accent only ever shows a real, album-derived colour. */
    int rgb = mdb_song_accent(st->path);
    if(rgb < 0) return;   /* busy: retain colour and seed so the next tick retries */
    copy_cstr(last_seed_a, sizeof(last_seed_a), seed_a);
    copy_cstr(last_seed_b, sizeof(last_seed_b), seed_b);
    if(rgb){ accent = theme_accent_from_rgb(rgb); apply_accent(); }
}

/* set by clear_art_state / apply_art (main thread); main.c re-pushes the
 * art-dependent surfaces (Home pill / Saver backdrop / Options thumb) when set. */
static int g_art_applied = 0;
static int g_art_displayed_dsc_valid; /* validity of retained small pixels while hidden */

/* Only current small artwork may act as the NP placeholder. */
static int g_np_small_valid, g_np_cover_loading;

/* ---- full-screen album art ------------------------------------------------------------------
 * Local playback shows only the CURRENT track's own artwork, in this order:
 *   1. the sharp 360 px cover (saver.c sharp_cover_*), at 1:1;
 *   2. until it is ready (or when it cannot be made, e.g. art from Online Album Art only): this track's
 *      small cover, scaled to the same 360 px square, so the sharp one replaces it in place;
 *   3. no art: no image (the overlay's canvas, title and artist).
 * Both images are proven current by the art state itself: sharp_cover_get() holds pixels only for the path
 * sharp_cover_set_source() was last given (any other path frees them first), and g_np_small_valid is cleared
 * on every path change and set only when this track's decode (or its album's shared art) lands.
 * Stock's /usr/data/fiio/cover.jpg is not used: stock's online fetch and the receivers write it with no track
 * identity (docs/COMMAND_MAP.md 064b), so it can be another song's picture. */
/* Local and not receiving: a receiver session never updates the sharp cover's source (update_cover_for_path). */
static int fsart_local(void){
    if(playback_source() != PB_SRC_LOCAL) return 0;
    receiver_art_key rk; receiver_art_get(&rk);
    return !rk.session;
}
static void fsart_geometry(int d, int scale){
    lv_obj_set_size(fsart_img, d, d);
    lv_image_set_inner_align(fsart_img, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_pivot(fsart_img, d / 2, d / 2);
    lv_image_set_scale(fsart_img, scale);
    lv_obj_center(fsart_img);
}
static void fsart_reload_img(void){
    if(!fsart_img) return;
    fsart_source = playback_source();
    lv_image_set_src(fsart_img, NULL);                 /* detach before the next source */
    if(!fsart_local()){
        lv_obj_set_size(fsart_img, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_image_set_pivot(fsart_img, LV_PCT(50), LV_PCT(50));
        lv_image_set_scale(fsart_img, 256);
        lv_obj_center(fsart_img);
        if(cover_img) lv_image_set_src(fsart_img, lv_image_get_src(cover_img));
        return;
    }
    const lv_image_dsc_t *sharp = sharp_cover_get();
    if(sharp){
        fsart_geometry(360, 256);                      /* native 360 px: no scaling */
        lv_image_set_src(fsart_img, sharp);
    } else if(g_np_small_valid && coverdsc_valid){
        fsart_geometry(COVER_D, 623);                  /* 148 px RAM copy filling the same 360 px square */
        lv_image_set_src(fsart_img, &g_coverdsc);
    } else if(g_np_small_valid && cover_valid){
        fsart_geometry(COVER_D, 256);                  /* a file BMP is not transformed: shown at its own size */
        lv_image_set_src(fsart_img, cover_src);
    }
}

/* The parent supplies the crop; the provider supplies borrowed sharp pixels. */
void ui_np_cover_changed(void)
{
    if (!cover_img) return;
    bool sharp_art = theme_kit()->sharp_art;
    const lv_image_dsc_t *sharp = sharp_art ? sharp_cover_get() : NULL;
    int d = sharp ? 360 : COVER_D;
    lv_image_set_src(cover_img, NULL);   /* detach even if the next file source fails to open */
    lv_image_set_src(cover_img, sharp ? (const void *)sharp :
                     g_np_small_valid ? (coverdsc_valid ? (const void *)&g_coverdsc : (const void *)cover_src) : NULL);
    lv_obj_set_size(cover_img, d, d);
    lv_image_set_inner_align(cover_img, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_pivot(cover_img, d / 2, d / 2);
    lv_image_set_scale(cover_img, sharp_art && !sharp ? 623 : 256);
    lv_obj_center(cover_img);
    set_cover_fallback(!sharp && !g_np_small_valid, g_np_cover_loading != 0);
    if(fsart_on || fsart_fading) fsart_reload_img();
    else if(fsart_img) lv_image_set_src(fsart_img, NULL);
}

int ui_np_sharp_retains_cover(void){
    if(!theme_kit()->sharp_art) return 0;
    if(!theme_engine_active()) return 1;
    if(!cover) return 0;

    lv_obj_t *view = lv_obj_get_parent(cover);
    return !lv_obj_has_flag(view, LV_OBJ_FLAG_HIDDEN) &&
           (screen_current() == SCR_NOWPLAYING ||
            !lv_obj_has_flag(lv_obj_get_parent(view), LV_OBJ_FLAG_HIDDEN));
}

/* Decode only for a visible local consumer. */
static void np_sharp_demand(void){
    if(screen_current() != SCR_NOWPLAYING || !ui_screen_backlight_on()) return;

    bool split_visible = theme_kit()->sharp_art && cover &&
        !lv_obj_has_flag(lv_obj_get_parent(cover), LV_OBJ_FLAG_HIDDEN);
    if(split_visible || (fsart_on && fsart_local()))
        sharp_cover_request();
}
/* main.c: the panel is lit again; a demand skipped while dark is made now */
void ui_np_wake(void){ np_sharp_demand(); }

/* Drop all album-art state to the no-art fallback (used for no-track, empty
 * path, and failed decode) so stale art isn't republished to Home/Saver. */
static void clear_art_state(void)
{
    cover_valid = thumb_valid = backdrop_valid = 0;
    coverdsc_valid = 0;
    last_art_key[0] = '\0';
    if(backdrop) lv_obj_add_flag(backdrop, LV_OBJ_FLAG_HIDDEN);
    if(cover_note) lv_label_set_text(cover_note, LV_SYMBOL_AUDIO);  /* no-art / failed decode = music note */
    g_np_small_valid = g_np_cover_loading = 0;
    ui_np_cover_changed();
    g_art_applied = 1;   /* re-push: clears Home/Saver since validity flags are now 0 */
}

/* ---- album-art worker ---------------------------------------------------
 * art_make_all() forks the artwork helper (hundreds of ms) - running it inline stalled
 * touch/render on every cross-album track change. It now runs on a detached
 * worker thread that ONLY writes the /tmp BMPs (touches no LVGL / g_coverbuf
 * state); the main thread applies the result in ui_art_poll() (LVGL is not
 * thread-safe). A new decode ALWAYS targets the non-displayed buffer
 * (displayed_idx ^ 1), so an in-flight decode can never overwrite the /tmp BMP the
 * shown art (Home pill / Saver backdrop) may still be rendering from. */
typedef struct {
    char track[TRACK_PATH_MAX];
    char protected_previous[TRACK_PATH_MAX];
    int  idx;
    char out[40], tout[40], bout[40];
    char art_key[TRACK_PATH_MAX + 96];       /* request source key; pixel equality is separate */
    art_resolution resolution;
    art_picture_id known;
    int reuse;
    int  is_clear;           /* "no track" - handled on the main thread; worker skips */
    char artist[160], album[160], title[IPC_TITLE_CAPACITY];   /* for the online-art fallback (netart.c) */
    int  online;             /* Online Album Art was on when this was requested (read on the main thread) */
    int  pos, mode;         /* bounded upcoming-track pre-resolution hints */
    int  online_only;        /* committed-title retry after a local miss */
    receiver_art_key receiver;
    int  from_net;           /* (result) the picture came from Online Album Art */
} art_req_t;

/* Serializes the two artwork decoders (the live NP worker below + the background cover prewarm) so
 * they never run two ~19MB image pipelines at once (OOM/stall). Held only around the decoder call. */
static pthread_mutex_t g_decode_mu = PTHREAD_MUTEX_INITIALIZER;
/* Shared by ALL artwork decoders (live NP, prewarm, AND the vinyl saver) so at most one runs at
 * once - two ~19MB pipelines together risk OOM. saver.c wraps its decode with these. */
static _Atomic unsigned g_decode_waiting;
void ui_decode_lock(void){
    atomic_fetch_add(&g_decode_waiting, 1); art_spec_cancel();
    pthread_mutex_lock(&g_decode_mu); atomic_fetch_sub(&g_decode_waiting, 1);
}
void ui_decode_unlock(void){ pthread_mutex_unlock(&g_decode_mu); }
int ui_decode_speculative(unsigned *gen){
    *gen=art_spec_gen(); return !g_decode_waiting;
}

/* Album-cover prewarm work queue. The MAIN thread enqueues representative track paths (built with the
 * in-memory album/track caches, which are NOT thread-safe); the prewarm worker only pops + decodes, so
 * no mdb in-memory cache is ever touched off the UI thread. Bounded ring: enqueue fails (0) when full,
 * and the enumerator then pauses rather than dropping albums. */
#define PWQ_MAX 48   /* the worker drains at ~2/s; the seed self-throttles on a full queue (resumes the same album), so a small ring is plenty */
static char demandq[24][TRACK_PATH_MAX];
static int demand_head, demand_tail;
static int pwq_background_paused;
static char            pwq[PWQ_MAX][TRACK_PATH_MAX];
static unsigned char   pwq_prove[PWQ_MAX];
static int             pwq_head, pwq_tail;
static pthread_mutex_t pwq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  pwq_cv;
static pthread_once_t  pwq_once = PTHREAD_ONCE_INIT;
static _Atomic int g_prewarm_mode = 0;   /* cfg mirror: settings (main) writes, worker reads */
static unsigned pwq_mode_seq;                     /* guarded by pwq_mu */
static void pwq_init(void){
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&pwq_cv, &attr);
    pthread_condattr_destroy(&attr);
}
void ui_set_prewarm_mode(int m){                 /* 0=covers only 1=idle 2=idle&charging */
    m = (m<0)?0:(m>2?2:m);
    pthread_once(&pwq_once, pwq_init);
    pthread_mutex_lock(&pwq_mu);
    if(g_prewarm_mode != m){
        g_prewarm_mode = m;
        pwq_mode_seq++;
        pthread_cond_signal(&pwq_cv);
    }
    pthread_mutex_unlock(&pwq_mu);
}
static int pwq_enqueue(const char *path, int prove){
    if(!path || !path[0]) return 1;
    if(strlen(path) >= sizeof pwq[0]) return 1;   /* too long for the ring: skipped as handled, never cut to a prefix */
    int ok = 0;
    pthread_once(&pwq_once, pwq_init);
    pthread_mutex_lock(&pwq_mu);
    if(prove){
        for(int i=demand_head;i!=demand_tail;i=(i+1)%24) if(!strcmp(demandq[i],path)){ ok=1; goto done; }
        int next=(demand_tail+1)%24;
        if(next!=demand_head){
            copy_cstr(demandq[demand_tail],sizeof demandq[0],path); demand_tail=next;
            ok=1; pthread_cond_signal(&pwq_cv);
        }
        goto done;
    }
    /* Promote duplicates even when the ring is full. Album preparation must
     * never downgrade a queued nearby proof. */
    for(int i=pwq_head; i!=pwq_tail; i=(i+1)%PWQ_MAX) if(!strcmp(pwq[i], path)){
        if(prove) pwq_prove[i] = 1;
        ok = 1;
        goto done;
    }
    int nt = (pwq_tail+1) % PWQ_MAX;
    if(nt != pwq_head){
        copy_cstr(pwq[pwq_tail], sizeof pwq[pwq_tail], path);
        pwq_prove[pwq_tail] = prove != 0;
        pwq_tail = nt;
        ok = 1;
        pthread_cond_signal(&pwq_cv);
    }
done:
    pthread_mutex_unlock(&pwq_mu);
    return ok;
}
int ui_prewarm_enqueue(const char *path){
    return pwq_enqueue(path, 0);
}
/* The newest playback neighbourhood replaces obsolete speculative neighbours.
 * Its bounded 16 paths fit independently of an arbitrarily full seed backlog. */
static void pwq_replace_nearby(char paths[][TRACK_PATH_MAX],int n){
    if(n<0) n=0;
    if(n>23) n=23;
    pthread_mutex_lock(&pwq_mu);
    demand_head=demand_tail=0;
    for(int i=0;i<n;i++){
        copy_cstr(demandq[demand_tail],sizeof demandq[0],paths[i]); demand_tail++;
    }
    pthread_cond_signal(&pwq_cv);
    pthread_mutex_unlock(&pwq_mu);
}
static int pwq_pop(char *out, int cap, int *prove){
    int got = 0;
    pthread_mutex_lock(&pwq_mu);
    if(demand_head != demand_tail){
        copy_cstr(out,cap,demandq[demand_head]); demand_head=(demand_head+1)%24; *prove=1; got=1;
    }else if(!pwq_background_paused && pwq_head != pwq_tail){
        copy_cstr(out, cap, pwq[pwq_head]);
        *prove = pwq_prove[pwq_head];
        pwq_head = (pwq_head+1)%PWQ_MAX;
        got = 1;
    }
    pthread_mutex_unlock(&pwq_mu);
    return got;
}
static void pw_sleep(int secs){                    /* idle sleep, but wake early the moment cover work is queued */
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += secs;
    pthread_once(&pwq_once, pwq_init);
    pthread_mutex_lock(&pwq_mu);
    unsigned seq = pwq_mode_seq;
    while(demand_head == demand_tail && (pwq_background_paused || pwq_head == pwq_tail) && seq == pwq_mode_seq){
        /* Mode 0 has no sweep window to recheck. Active modes keep their delay. */
        if(g_prewarm_mode == 0) pthread_cond_wait(&pwq_cv, &pwq_mu);
        else if(pthread_cond_timedwait(&pwq_cv, &pwq_mu, &until) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&pwq_mu);
}

static pthread_mutex_t g_art_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_art_displayed_track[TRACK_PATH_MAX];
static art_resolution g_art_displayed;
static uint64_t g_art_library;
static uint64_t g_art_media;
static int g_art_title_pending;   /* main thread: local work started before title commitment */
static uint64_t g_art_token;
static unsigned g_art_generation;
static art_req_t g_art_target;      /* latest requested decode          (guarded) */
static unsigned  g_art_req      = 0;/* bumps on each request            (guarded) */
static int       g_art_inflight = 0;/* a worker is running              (guarded) */
static int       g_art_ready    = 0;/* a result is waiting for the main thread (guarded) */
static int       g_art_rc       = -1;
static unsigned  g_art_done_req = 0;
static art_req_t g_art_result;      /* the req the waiting result is for (guarded) */
/* g_art_applied is declared above clear_art_state (main-thread only) */

/* main thread only: push a finished decode onto the NP cover + validity flags */
static void apply_art(const art_req_t *job)
{
    if(!job->receiver.session){
        /* Retain the local source proof even when online art filled a local
         * miss. It proves source freshness, never equality of online pixels. */
        g_art_displayed = job->resolution;
        if(job->from_net) memset(&g_art_displayed.picture, 0, sizeof g_art_displayed.picture);
        copy_cstr(g_art_displayed_track, sizeof g_art_displayed_track, job->track);
        if(!job->from_net)
            sharp_cover_set_identity(job->track, &job->resolution.picture, mdb_is_book_path(job->track));
    }
    snprintf(cover_src,    sizeof cover_src,    "A:/tmp/cover%d.bmp",    job->idx);
    snprintf(thumb_src,    sizeof thumb_src,    "A:/tmp/thumb%d.bmp",    job->idx);
    snprintf(backdrop_src, sizeof backdrop_src, "A:/tmp/backdrop%d.bmp", job->idx);
    coverdsc_valid = (load_cover_dsc(job->out) == 0);
    g_art_displayed_dsc_valid = coverdsc_valid;   /* track whether g_coverdsc is THIS track's */
    cover_valid = thumb_valid = backdrop_valid = 1;
    g_np_small_valid = 1; g_np_cover_loading = 0;
    ui_np_cover_changed();
    np_sharp_demand();
    /* accent was computed + cached off the UI thread (art worker / prewarm), so just
     * read it - never run OKLab on the UI thread. If absent (no art, or no usable
     * colour), keep the text-hash accent set by update_accent_seed().
     * In static mode the user picked a fixed accent - never let cached art override it. */
    if(!job->receiver.session && g_accent_mode != 1){
        int acc_rgb = mdb_song_accent(job->track);
        if(acc_rgb > 0){ accent = theme_accent_from_rgb(acc_rgb); apply_accent(); }
    }
    copy_cstr(last_art_key, sizeof last_art_key, job->art_key);   /* verified picture/book key */
    if(backdrop && g_np_backdrop_on) {                /* a theme may keep its own background (ui_np_backdrop_enabled) */
        lv_image_set_src(backdrop, backdrop_src);
        lv_obj_remove_flag(backdrop, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_background(backdrop);
    }
    displayed_idx = job->idx;   /* this buffer is now the one on screen */
    g_art_applied = 1;          /* main.c re-pushes Home/Saver/npmenu art next loop */
}

static void *art_worker(void *arg)
{
    (void)arg;
    for(;;){
        art_req_t job; unsigned my_req, my_gen;
        pthread_mutex_lock(&g_art_mu);
        job = g_art_target; my_req = g_art_req;
        my_gen = art_cancel_gen();   /* capture the cancel token WITH the request: art_cancel() is only called
                                      * by the setter under g_art_mu, so it can't interleave this snapshot */
        pthread_mutex_unlock(&g_art_mu);

        const char *playing_pins[]={job.track,job.protected_previous};
        artcache_protect(0,playing_pins,2);
        int rc, from_net = 0;                             /* from_net: the picture came from Online Album Art */
        char fp0[128] = "";                                /* the cover's fingerprint (for the accent's freshness) */
        if(job.is_clear){
            pthread_mutex_lock(&g_art_mu);
            if(my_req == g_art_req){ g_art_inflight = 0; pthread_mutex_unlock(&g_art_mu); return NULL; }
            pthread_mutex_unlock(&g_art_mu); continue;
        }
        else if(job.receiver.session){
            ui_decode_lock();
            rc=art_receiver_decode(&job.receiver,job.out,job.tout,job.bout,my_gen);
            ui_decode_unlock();
        }
        else {
            ui_decode_lock();
            rc = job.online_only ? -1 : artcache_resolve(job.track, job.out, job.tout, job.bout,
                                                       1, my_gen, &job.known, &job.resolution);
            if(rc == ART_ID_REUSED){ job.reuse = 1; rc = 0; }
            if(job.resolution.state == ART_PRESENT)
                artcache_accent_key(&job.resolution.picture,fp0,sizeof fp0);
            char np[300];
            if(rc != 0 && rc != -2 && job.online && netart_have(job.artist, job.album, job.title, np, sizeof np)){
                if(netart_touch(np)){
                    rc = art_make_all_ex_gen(np, job.out, job.tout, job.bout, 1, my_gen);
                    from_net = rc == 0;
                    int ex = art_last_exit();
                    if(rc != 0 && (ex == 3 || ex == 4 || ex == 5)) netart_reject(np);
                }
            }
            ui_decode_unlock();
        }

        /* compute + cache the OKLab accent HERE (off the UI thread) so apply_art()
         * never blocks: by the time the main thread applies this decode, the accent
         * is already in the DB and is just read back. Skipped in static-accent mode. */
        if(rc == 0 && !job.reuse && !from_net && !job.is_clear && !ui_accent_is_static() && fp0[0] && !mdb_song_accent_fresh(job.track, fp0)){
            uint8_t *buf = malloc(CBMP*CBMP*4);
            if(buf){
                uint32_t rgb;
                if(read_cover_bmp(job.out, buf) == 0 && accent_from_buf(buf, &rgb))
                    mdb_set_song_accent(job.track, (int)(rgb & 0xFFFFFF), fp0);
                free(buf);
            }
        }

        job.from_net = from_net;
        pthread_mutex_lock(&g_art_mu);
        if(g_art_req == my_req){            /* still the latest request -> publish + stop */
            g_art_rc = rc; g_art_result = job; g_art_done_req = my_req;
            g_art_ready = 1; g_art_inflight = 0;
            pthread_mutex_unlock(&g_art_mu);
            ui_notify(UI_WAKE_ART);
            if((rc == 0 || job.resolution.state == ART_ABSENT) && !job.receiver.session && !job.from_net && job.track[0]){
                /* 16 paths of up to TRACK_PATH_MAX bytes: heap, not this worker's stack (default-size thread stack) */
                char (*nearby)[TRACK_PATH_MAX] = malloc(16 * sizeof *nearby);
                int n = nearby ? mdb_art_nearby(job.track, job.pos, job.mode, nearby, 16) : 0;
                const char *pins[16]; for(int i=0;i<n;i++) pins[i]=nearby[i];
                pthread_mutex_lock(&g_art_mu);
                if(my_req==g_art_req){ artcache_protect(1,pins,n); pwq_replace_nearby(nearby,n); }
                pthread_mutex_unlock(&g_art_mu);
                free(nearby);
            }
            return NULL;
        }
        pthread_mutex_unlock(&g_art_mu);    /* a newer request arrived -> loop, serve it */
    }
}

/* main thread: clear art NOW + invalidate any in-flight decode (so a track that
 * was mid-decode can't publish stale art after a no-track / clear). */
static void art_request_clear(void)
{
    g_art_title_pending = 0;
    g_np_small_valid = 0;
    sharp_cover_set_source("");
    clear_art_state();
    pthread_mutex_lock(&g_art_mu);
    g_art_req++;
    memset(&g_art_target, 0, sizeof g_art_target);
    g_art_target.is_clear = 1;
    pthread_mutex_unlock(&g_art_mu);
    art_cancel();   /* kill any in-flight decode so it can't publish stale art */
}

/* Wake validation has its own short-lived worker: it must not wait behind
 * prewarming's thermal/idle gates or start a decoder on an unchanged source. */
static pthread_mutex_t art_wake_mu = PTHREAD_MUTEX_INITIALIZER;
static int art_wake_pending, art_wake_running;
static char art_wake_track[TRACK_PATH_MAX];
static art_resolution art_wake_displayed;
static void art_wake_check(const char *track, const art_resolution *displayed){
    sd_io_check_media();
    uint64_t media = sd_io_generation();
    if(artcache_revalidate(track, displayed) && media == sd_io_generation())
        sd_io_invalidate();
}
static void *art_wake_worker(void *unused){
    (void)unused;
    for(;;){
        char track[TRACK_PATH_MAX]; art_resolution displayed;
        pthread_mutex_lock(&art_wake_mu);
        if(!art_wake_pending){
            art_wake_running = 0;
            pthread_mutex_unlock(&art_wake_mu); return NULL;
        }
        copy_cstr(track, sizeof track, art_wake_track); displayed = art_wake_displayed;
        art_wake_pending = 0;
        pthread_mutex_unlock(&art_wake_mu);
        art_wake_check(track, &displayed);
    }
}
static void ui_art_wake(const char *track, const art_resolution *displayed){
    pthread_mutex_lock(&art_wake_mu);
    copy_cstr(art_wake_track, sizeof art_wake_track, track);
    art_wake_displayed = *displayed; art_wake_pending = 1;
    if(!art_wake_running){
        pthread_t thread;
        art_wake_running = 1;
        if(!pthread_create(&thread, NULL, art_wake_worker, NULL)) pthread_detach(thread);
        else {
            art_wake_running = art_wake_pending = 0;
            sd_io_invalidate(); /* Fail closed if source verification cannot run. */
        }
    }
    pthread_mutex_unlock(&art_wake_mu);
}

/* UI-owned metadata: only refresh/update may accept mail; setters share this snapshot. */
static bookmeta *g_bookmeta;
static int g_bookmeta_started;
static uint64_t g_book_token;
static unsigned g_book_player_generation;
static bookmeta_key g_book_key;
static const chapter_t *g_chaps;
static int g_nchaps;
static void ui_bookmeta_request(const track_state_t *st)
{
    int book = st && st->have_track && ui_view_is_book(st->path);
    if(book && !g_bookmeta_started){
        g_bookmeta_started = 1;
        g_bookmeta = bookmeta_create();
    }
    if(!g_bookmeta) return;
    if(book && (strcmp(g_book_key.path, st->path) || g_book_token != st->playback_token ||
                g_book_player_generation != st->player_generation)){
        g_book_key.playback_generation++;
        copy_cstr(g_book_key.path, sizeof g_book_key.path, st->path);
        g_book_token = st->playback_token; g_book_player_generation = st->player_generation;
    }
    g_book_key.library_revision = ipc_library_epoch();
    g_book_key.media_generation = sd_io_generation();
    bookmeta_request(g_bookmeta, book ? &g_book_key : NULL, book);
}
void ui_art_retry(void);
int ui_bookmeta_refresh(const track_state_t *st)
{
    /* NULL resets the metadata request/token before polling: neither a cached
     * snapshot nor pre-wake mail can publish. Artwork has its own source check;
     * waking alone says nothing about SD ownership or media identity. */
    if(!st){
        albumwall_wake();
        artcache_maintenance_wake();
        g_book_wake_generation++; /* Retire book gestures/controls captured before darkness. */
        art_resolution proof = {0};
        if(!strcmp(last_path, g_art_displayed_track)) proof = g_art_displayed;
        /* No reusable artwork proof: retry artwork alone. A speculative retry
         * must not race the book wake request with another SD-generation bump. */
        if(last_path[0] && !proof.revision[0] && !artcache_resolution(last_path, &proof)) ui_art_retry();
        ui_art_wake(last_path, &proof);
    }
    ui_bookmeta_request(st);
    return bookmeta_poll(g_bookmeta);
}
const bookmeta_snapshot *ui_bookmeta_snapshot(const track_state_t *st)
{
    const bookmeta_snapshot *m = bookmeta_snapshot_get(g_bookmeta);
    if(!m || !st || !st->have_track || strcmp(m->key.path, st->path) ||
       g_book_token != st->playback_token || g_book_player_generation != st->player_generation ||
       m->key.library_revision != ipc_library_epoch() ||
       m->key.media_generation != sd_io_generation() || !sd_io_allowed())
        return NULL;
    return m;
}
void ui_bookmeta_retry(const track_state_t *st)
{
    ui_bookmeta_request(st); /* submit only: leave mail/dirty publication to the update */
    const bookmeta_snapshot *m = ui_bookmeta_snapshot(st);
    if(m && m->state != BOOKMETA_PENDING &&
       (m->state != BOOKMETA_COMPLETE ||
        (m->result.chapters != BOOK_META_OK && m->result.chapters != BOOK_META_ABSENT)))
        bookmeta_retry(g_bookmeta);
}
static int book_metadata_ready(const track_state_t *st)
{
    const bookmeta_snapshot *m = ui_bookmeta_snapshot(st);
    return m && m->state == BOOKMETA_COMPLETE &&
        (m->result.chapters == BOOK_META_OK || m->result.chapters == BOOK_META_ABSENT);
}

/* Slice 15b: a book path is a book only while the LOCAL player owns playback. The Cast sink has no -15/+30 or chapter seek (next/prev go to the receiver
 * queue), so a Cast track that happens to be a .m4b gets the plain music Now Playing / Song Info / menus, never the chapter UI. */
int ui_view_is_book(const char *path){ return !ui_receiver_active() && playback_source() == PB_SRC_LOCAL && mdb_is_book_path(path); }

/* Build the Now Playing secondary line for a BOOK. Returns 1 if st is a book (out is set - possibly
 * empty when the book carries no chapters), 0 if it isn't a book (caller shows the album line). */
static int book_meta_line(const track_state_t *st, char *out, int cap)
{
    if(!ui_view_is_book(st->path)) return 0;
    const bookmeta_snapshot *m = ui_bookmeta_snapshot(st);
    if(!book_metadata_ready(st)){
        snprintf(out, cap, "%s", tr(m && m->state == BOOKMETA_PENDING ?
                 "Loading chapters..." : "Chapters unavailable"));
        return 1;
    }
    if(g_nchaps <= 0){ out[0] = '\0'; return 1; }    /* a book without chapters: show nothing, not an album */
    int cur = 0;
    for(int i = 0; i < g_nchaps; i++){ if(g_chaps[i].start_ms <= st->position_ms) cur = i; else break; }
    /* Untitled chapters get a localized number. Keep titles supplied by the book. */
    if(g_chaps[cur].generated_title)
        snprintf(out, cap, tr("Chapter %d/%d"), cur + 1, g_nchaps);
    else
        snprintf(out, cap, "%d/%d  \xC2\xB7  %s", cur + 1, g_nchaps, g_chaps[cur].title);   /* 2/3 [U+00B7] Into the Future */
    return 1;
}

/* Swap the prev/next transport glyphs between music (track skip) and audiobook (-15s/+30s). Only
 * touches the widgets when the mode actually changes, so it's cheap to call every update. */
static int g_np_bookmode = -1;   /* -1 unknown, 0 music, 1 book */
static void np_transport_glyphs(int book)
{
    if(book == g_np_bookmode) return;
    g_np_bookmode = book;
    lv_obj_set_style_text_font(btn_prev, book ? TF(UI_22) : TF(UI_28), LV_PART_MAIN);
    lv_obj_set_style_text_font(btn_next, book ? TF(UI_22) : TF(UI_28), LV_PART_MAIN);
    lv_label_set_text(btn_prev, book ? "-15" : LV_SYMBOL_PREV);
    lv_label_set_text(btn_next, book ? "+30" : LV_SYMBOL_NEXT);
}

/* ---- audiobook sleep timer (moon on Now Playing) --------------------------------------------- */
/* End of the chapter that currently contains the playback position (in book ms), for "End of chapter"
 * sleep. Uses the metadata snapshot installed by ui_update. */
static long book_cur_chapter_end(const track_state_t *st)
{
    if(!book_metadata_ready(st)) return -1;
    const bookmeta_snapshot *m = ui_bookmeta_snapshot(st);
    int n = m->result.count;
    if(n <= 0) return st->duration_ms;
    int cur = 0;
    for(int i = 0; i < n; i++){ if(m->chapters[i].start_ms <= st->position_ms) cur = i; else break; }
    if(cur + 1 < n) return m->chapters[cur+1].start_ms;
    return st->duration_ms > 0 ? st->duration_ms : m->chapters[cur].start_ms;   /* last chapter ends at the book end */
}

/* The [start,end] ms window of the chapter currently under the position, for a book with chapters.
 * Returns 1 (window set) or 0 (not a chaptered book -> caller uses the whole track). Reuses g_chaps. */
static int book_chapter_window(const track_state_t *st, long *lo, long *hi)
{
    if(!ui_view_is_book(st->path)) return 0;
    if(!book_metadata_ready(st)) return 0;
    if(g_nchaps <= 0) return 0;
    int cur = 0;
    for(int i = 0; i < g_nchaps; i++){ if(g_chaps[i].start_ms <= st->position_ms) cur = i; else break; }
    long a = g_chaps[cur].start_ms;
    long b = (cur + 1 < g_nchaps) ? g_chaps[cur+1].start_ms
                                  : (st->duration_ms > 0 ? st->duration_ms : a);
    if(b <= a) return 0;                 /* degenerate chapter -> fall back to the whole track */
    *lo = a; *hi = b;
    return 1;
}

static lv_obj_t *g_sleep_dlg, *g_sleep_eoc;
void ui_np_close_overlays(void){ if(g_sleep_dlg){ lv_obj_del(g_sleep_dlg); g_sleep_dlg = NULL; g_sleep_eoc = NULL; } }
int ui_np_cover_hit(int x, int y){   /* main.c: a press on the (visible) cover is a cover tap, not a seek */
    if(ui_receiver_active() || !cover || lv_obj_has_flag(cover, LV_OBJ_FLAG_HIDDEN)) return 0;
    lv_area_t a; lv_obj_get_coords(cover, &a);
    return x >= a.x1 && x <= a.x2 && y >= a.y1 && y <= a.y2;
}
int  ui_np_overlay_active(void){ return g_sleep_dlg != NULL; }   /* 1 while the sleep popover is up (main loop suppresses the ring/nav gesture) */

static void sleep_opt_cb(lv_event_t *e)
{
    if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int v = (int)(intptr_t)lv_event_get_user_data(e);   /* minutes; 0 = off; -1 = end of chapter */
    if(v == -1){
        track_state_t st; ipc_get_state(&st);
        if(!mdb_is_book_path(st.path) || !book_metadata_ready(&st)){
            ui_np_close_overlays(); return; /* unavailable action preserves the armed timer */
        }
        long tgt = book_cur_chapter_end(&st);
        int at_end = (st.duration_ms > 0 && tgt >= st.duration_ms);   /* book_cur_chapter_end returns EXACTLY the duration only for the last / chapterless chapter -> the target is the file end (a rollover may fulfil it); a mid-book boundary is < duration */
        if(tgt > st.position_ms){ ui_set_sleep_eoc(tgt, st.path, at_end); ui_toast("Sleep at end of chapter"); }
        else { ui_set_sleep_timer(0); ui_toast("Sleep timer off"); }
    } else if(v > 0){
        ui_set_sleep_timer(v);
        char b[96]; snprintf(b, sizeof b, tr("Sleep in %d min"), v); ui_toast(b);
    } else {
        ui_set_sleep_timer(0); ui_toast("Sleep timer off");
    }
    ui_np_close_overlays();
}
static void sleep_scrim_cb(lv_event_t *e){ if(lv_event_get_code(e) == LV_EVENT_CLICKED) ui_np_close_overlays(); }

static void sleep_click_cb(lv_event_t *e)
{
    if(ui_receiver_active()) return;
    if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if(g_sleep_dlg){ ui_np_close_overlays(); return; }              /* tap the moon again to dismiss */
    lv_obj_t *scrim = lv_obj_create(lv_layer_top());               /* full-screen dim; tap outside closes */
    kit_tag(scrim, KIT_SCRIM);
    g_sleep_dlg = scrim;
    lv_obj_remove_style_all(scrim);
    lv_obj_set_size(scrim, 360, 360); lv_obj_center(scrim);
    lv_obj_set_style_bg_color(scrim, TC(SCRIM), 0);
    lv_obj_set_style_bg_opa(scrim, LV_OPA_60, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
    ui_on(scrim, sleep_scrim_cb, LV_EVENT_CLICKED, NULL, "ui.sleep_scrim", UI_CORE);

    lv_obj_t *panel = lv_obj_create(scrim);
    kit_tag_fill(panel, KIT_POPUP, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 204, 272); lv_obj_center(panel);   /* corners ~10 px inside the round glass (212x288 grazed it) */
    lv_obj_set_style_radius(panel, 16, 0);
    lv_obj_set_style_bg_color(panel, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, TC(BORDER), 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(panel, 6, 0);
    lv_obj_set_style_pad_ver(panel, 12, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(panel);
    lv_label_set_text(hdr, tr("Sleep Timer"));
    lv_obj_set_style_text_font(hdr, TF(UI_16), 0);
    lv_obj_set_style_text_color(hdr, TC(TEXT_PRIMARY), 0);
    const theme_engine_t *engine = theme_engine_active();
    if(engine ? engine->figure_title : theme_reference_is("blueprint")){
        char figure[96];
        kit_figure_title(hdr, tr("Sleep Timer"), figure, sizeof figure);
        lv_point_t size;
        lv_text_get_size(&size, figure, TF(UI_16), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if(size.x <= 188) lv_label_set_text(hdr, figure); /* keep the translated title when a prefix would dot */
        if(!engine) lv_obj_set_style_text_color(hdr, TC(ACCENT_PRIMARY), 0);
        else if(engine->other_title_role != THEME_ENGINE_SCREEN)
            lv_obj_set_style_text_color(hdr, theme_engine_ink(engine->other_title_role, accent), 0);
    }

    static const char *OPT_T[] = { "15 min", "30 min", "45 min", "60 min", "End of chapter", "Off" };
    static const int   OPT_V[] = { 15, 30, 45, 60, -1, 0 };
    for(unsigned i = 0; i < sizeof OPT_V / sizeof OPT_V[0]; i++){
        lv_obj_t *b = lv_button_create(panel);
        kit_tag_fill(b, KIT_BUTTON, KIT_FILL_NEUTRAL);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 188, 32);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_bg_color(b, TC(SURFACE_RAISED), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, TC(RAISED_PRESSED), LV_STATE_PRESSED);
        ui_on(b, sleep_opt_cb, LV_EVENT_CLICKED, (void *)(intptr_t)OPT_V[i], "ui.sleep_opt", UI_CORE);
        if(OPT_V[i] == -1){
            track_state_t st; ipc_get_state(&st);
            g_sleep_eoc = b;
            if(!book_metadata_ready(&st)) lv_obj_add_state(b, LV_STATE_DISABLED);
            lv_obj_set_style_opa(b, LV_OPA_40, LV_STATE_DISABLED);
        }
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, tr(OPT_T[i]));
        lv_obj_set_style_text_font(l, TF(UI_16), 0);
        lv_obj_set_style_text_color(l, OPT_V[i] == -1 ? accent : TC(TEXT_PRIMARY), 0);
        lv_obj_center(l);
    }
}

/* Content authorizes reuse; a book additionally owns its full path. Unknown
 * is path-scoped and can never equal a verified key. No I/O on this path. */
static void make_art_key(const track_state_t *st, char *out, int cap)
{
    art_resolution r;
    if(!artcache_resolution(st->path, &r) || r.state != ART_PRESENT){
        snprintf(out, cap, "unknown:%s", st->path); return;
    }
    char hex[65];
    for(int i=0;i<32;i++) snprintf(hex+i*2, 3, "%02x", r.picture.sha256[i]);
    snprintf(out, cap, "%s:%llu:%s", hex, (unsigned long long)r.picture.length,
             mdb_is_book_path(st->path) ? st->path : "");
}

/* The SD card opened for diskOS (the launch gate passed): a cover requested before that - a UI started mid-song,
 * e.g. by a theme change - failed and is never retried for the same song. Forget the path so the next track-state
 * update requests it again. */
static int g_art_force;   /* main thread only: run ui_update on the next loop (no player frame needed) */
void ui_art_retry(void){ artcache_resolution_invalidate(); sharp_cover_invalidate(); last_path[0] = '\0'; last_art_key[0] = '\0'; g_art_force = 1; }
/* redo the current song's cover from scratch (no same-album reuse): Online Album Art was switched */
void ui_art_redo(void){ ui_art_retry(); }
/* main.c: 1 once after a redo/landed picture, so the main loop runs its update even without a player frame */
void ui_refresh_next(void){ g_art_force = 1; }
int ui_take_art_force(void){ int f = g_art_force; g_art_force = 0; return f; }

/* Entry also handles unchanged state after a fresh theme process or SD denial. */
void ui_np_enter(void)
{
    if (!g_np_small_valid && (!theme_kit()->sharp_art || !sharp_cover_get())) ui_art_retry();
    g_art_force = 1;
    ui_np_cover_changed();
    np_sharp_demand();
}

/* Two independent state pieces: last_path owns local decoding/display; the token,
 * generation and pending flag own the title-dependent online request.
 * Invariant: a title ready on the first snapshot (non-Opus, CUE/SACD,
 * streams) preserves the pre-Opus PATH lifecycle exactly: same path means
 * no restart, loading state or refetch. Only a pending identity adds work:
 * local/path work starts immediately; netart_* waits for its committed title
 * and is submitted once for that playback identity after a local miss.
 *
 * path    identity    title             local/decode       action
 * changed any         ready (even empty) any                normal path request
 * changed any         pending           any                local only; arm online
 * same    changed     ready (even empty) any                keep path; disarm online
 * same    changed     pending           any                keep path; arm new identity
 * same    same        pending           any                wait for commitment
 * same    same        committed         running/unconsumed wait for local result
 * same    same        committed         present/cancelled  disarm; keep cover
 * same    same        committed         absent             disarm; online only once
 * Commitment before/after decode uses the same consumed-result barrier.
 * Empty ready titles retain netart's existing artist/album fallbacks. */
static void update_cover_for_path(const track_state_t *st)
{
    receiver_art_key receiver; receiver_art_get(&receiver);
    if(receiver.session) return;
    uint64_t library = ipc_library_epoch(), media = sd_io_generation();
    if(library != g_art_library || media != g_art_media){
        artcache_resolution_invalidate(); sharp_cover_invalidate();
        last_path[0] = 0; last_art_key[0] = 0;
        g_art_library = library; g_art_media = media;
    }
    int path_changed = strcmp(last_path, st->path) != 0;
    int identity_changed = st->playback_token != g_art_token ||
                           st->player_generation != g_art_generation;
    art_resolution resolved = {0};
    if(!artcache_resolution(st->path, &resolved) &&
       g_art_displayed.state == ART_PRESENT &&
       !strcmp(st->path, g_art_displayed_track) &&
       artcache_resolution_current(st->path, &g_art_displayed)){
        /* The bounded lookup table may evict the playing track. Its applied
         * proof remains usable only in the same resolution/media epoch.
         * Restore it before constructing the key or feeding sharp artwork. */
        resolved = g_art_displayed;
    }
    char art_key[TRACK_PATH_MAX + 96]; make_art_key(st, art_key, sizeof art_key);
    /* Supersede success AND failure before the verified reuse branch. */
    if(path_changed){
        pthread_mutex_lock(&g_art_mu);
        g_art_req++; g_art_ready = 0;
        memset(&g_art_target, 0, sizeof g_art_target); g_art_target.is_clear = 1;
        if(g_art_inflight) art_cancel();
        pthread_mutex_unlock(&g_art_mu);
    }
    int equal = last_art_key[0] && g_art_displayed.state == ART_PRESENT && resolved.state == ART_PRESENT &&
                art_picture_equal(&resolved.picture, &g_art_displayed.picture) &&
                !strcmp(last_art_key, art_key);
    sharp_cover_set_identity(st->path, resolved.state == ART_PRESENT ? &resolved.picture : NULL, mdb_is_book_path(st->path));
    if(path_changed || identity_changed){
        g_art_token = st->playback_token;
        g_art_generation = st->player_generation;
        g_art_title_pending = st->have_track && !st->title_ready &&
                              cfg_get_int("online_art", 0);
    }
    int online_only = 0;
    if(!path_changed){
        if(!g_art_title_pending) return;
        if(!st->have_track){ g_art_title_pending = 0; return; }
        if(!st->title_ready) return;
        pthread_mutex_lock(&g_art_mu);
        int waiting = g_art_inflight || g_art_ready;
        int missed = g_art_rc != 0 && g_art_rc != -2;
        pthread_mutex_unlock(&g_art_mu);
        if(waiting) return;   /* finish and apply local work before reconciling */
        g_art_title_pending = 0;
        if(!missed || !cfg_get_int("online_art", 0)) return;
        online_only = 1;
    }
    np_sharp_demand();
    copy_cstr(want_art_key, sizeof want_art_key, art_key);   /* what the live track wants now */

    /* Already verified equal: retain every descriptor and its pixels. */
    if(equal) {
        cover_valid = thumb_valid = backdrop_valid = 1;
        coverdsc_valid = g_art_displayed_dsc_valid;
        if(backdrop && g_np_backdrop_on) lv_obj_remove_flag(backdrop, LV_OBJ_FLAG_HIDDEN);
        g_art_applied = 1;
        g_art_displayed = resolved;
        copy_cstr(g_art_displayed_track, sizeof g_art_displayed_track, st->path);
        g_art_title_pending = 0;
        copy_cstr(last_path, sizeof(last_path), st->path);
        /* This picture is verified for the current track - ensure it is shown (recovers
         * if a previous in-flight load had swapped in the loading glyph and then a
         * same-album track arrived before that decode landed). */
        if(cover_note) lv_label_set_text(cover_note, LV_SYMBOL_AUDIO);
        g_np_small_valid = 1; g_np_cover_loading = 0;
        ui_np_cover_changed();
        return;
    }

    copy_cstr(last_path, sizeof(last_path), st->path);

    if(!st->path[0]) { art_request_clear(); return; }

    /* New album/art incoming: hide the now-wrong NP cover and show a loading glyph
     * while the worker decodes, so the previous album's art doesn't masquerade as
     * this track's. apply_art() (success) or clear_art_state() (fail) restores it.
     * Hide the previous song on every consumer while identity is unresolved.
     * Its allocated small pixels can be restored only after a full-byte match. */
    if(cover_note) lv_label_set_text(cover_note, LV_SYMBOL_REFRESH);
    g_np_small_valid = 0; g_np_cover_loading = 1;
    ui_np_cover_changed();
    coverdsc_valid = 0;
    cover_valid = thumb_valid = backdrop_valid = 0;
    if(backdrop) lv_obj_add_flag(backdrop, LV_OBJ_FLAG_HIDDEN);
    g_art_applied = 1; /* push hidden art even on a same-path redo/rescan */

    /* ALWAYS target the non-displayed buffer so an in-flight decode never
     * overwrites the /tmp BMP the shown art may still reference. */
    int nidx = displayed_idx ^ 1;
    art_req_t job; memset(&job, 0, sizeof job);
    job.idx = nidx;
    /* The allocated previous pixels may be retained while hidden; only the
     * worker's full-byte match may restore them for this new source. Books
     * cannot borrow a different book's pixels. */
    if(last_art_key[0] && (!mdb_is_book_path(st->path) || !strcmp(st->path, g_art_displayed_track)))
        job.known = g_art_displayed.picture;
    copy_cstr(job.track, sizeof job.track, st->path);
    copy_cstr(job.art_key, sizeof job.art_key, art_key);
    copy_cstr(job.artist, sizeof job.artist, st->artist);
    copy_cstr(job.album,  sizeof job.album,  st->album);
    copy_cstr(job.title,  sizeof job.title,  st->title_ready ? st->title : "");
    job.pos = st->pos_id; job.mode = ui_play_mode_now();
    job.online_only = online_only;
    job.online = st->title_ready && cfg_get_int("online_art", 0);
    snprintf(job.out,  sizeof job.out,  "/tmp/cover%d.bmp",    nidx);
    snprintf(job.tout, sizeof job.tout, "/tmp/thumb%d.bmp",    nidx);
    snprintf(job.bout, sizeof job.bout, "/tmp/backdrop%d.bmp", nidx);

    int launch = 0;
    pthread_mutex_lock(&g_art_mu);
    if(job.online_only && g_art_done_req==g_art_req &&
       !strcmp(g_art_result.track,job.track))
        job.resolution=g_art_result.resolution;
    g_art_req++;
    copy_cstr(job.protected_previous,sizeof job.protected_previous,g_art_displayed_track);
    g_art_target = job;
    if(!g_art_inflight){ g_art_inflight = 1; launch = 1; }
    else art_cancel();   /* a worker is mid-decode on a now-stale track -> kill its decoder so it serves this
                          * one. Done UNDER g_art_mu (not after unlocking): otherwise the worker could read
                          * the NEW target and start its decoder in the gap, and this cancel would kill THAT
                          * valid decode instead (leaving art missing). Deadlock-free: no path holds g_pid_mu
                          * (which art_cancel takes) while acquiring g_art_mu, and kill() doesn't block. */
    pthread_mutex_unlock(&g_art_mu);

    if(launch){
        pthread_t th;
        if(pthread_create(&th, NULL, art_worker, NULL) == 0){
            pthread_detach(th);
        } else {                            /* no worker (memory pressure): show the no-art placeholder */
            /* Never decode on the UI thread: waiting for the decode lock plus a decode could freeze the screen
             * for many seconds. The next track change tries to start a worker again. */
            pthread_mutex_lock(&g_art_mu); g_art_inflight = 0; pthread_mutex_unlock(&g_art_mu);
            clear_art_state();
        }
    }
    /* else: a worker is already running; it will pick up g_art_target when it loops */
}

/* Called only by the existing visible-screen artwork poll. Dark updates merely
 * replace the bounded notice; wake schedules only the latest received notice.
 * Its key tracks receipt order, not the cover file's item provenance. */
static void receiver_art_sync(void){
    static receiver_art_key previous;
    ipc_receiver_meta meta; receiver_get_metadata(&meta);
    receiver_art_key key; receiver_art_get(&key);
    if(receiver_art_equal(&previous,&key)) return;
    int owned=previous.session || key.session;
    previous=key;
    if(!owned) return;
    art_request_clear(); last_path[0]=0;
    if(!key.present) return;
    art_req_t job={0}; job.receiver=key; job.idx=displayed_idx^1;
    snprintf(job.out,sizeof job.out,"/tmp/cover%d.bmp",job.idx);
    snprintf(job.tout,sizeof job.tout,"/tmp/thumb%d.bmp",job.idx);
    snprintf(job.bout,sizeof job.bout,"/tmp/backdrop%d.bmp",job.idx);
    pthread_mutex_lock(&g_art_mu);
    g_art_target=job; g_art_req++;
    int launch=!g_art_inflight;
    if(launch) g_art_inflight=1;
    else art_cancel();
    pthread_mutex_unlock(&g_art_mu);
    if(launch){
        pthread_t thread;
        if(!pthread_create(&thread,NULL,art_worker,NULL)) pthread_detach(thread);
        else { pthread_mutex_lock(&g_art_mu); g_art_inflight=0; pthread_mutex_unlock(&g_art_mu); }
    }
}

/* main-thread timer: apply a finished decode (or re-clear) */
void ui_art_poll(lv_timer_t *t)
{
    static int g_art_wait_network;
    (void)t;
    if(g_art_wait_network && wifi_connectivity() == 1){
        g_art_wait_network = 0;
        if(cfg_get_int("online_art", 0)) ui_art_retry();
    }
    receiver_art_sync();
    receiver_art_key current_receiver; receiver_art_get(&current_receiver);
    uint64_t library = ipc_library_epoch(), media = sd_io_generation();
    if(!current_receiver.session && (g_art_library != library || g_art_media != media)){
        ui_art_retry(); /* remount/rescan must revalidate even with no new player frame */
        g_art_library = library; g_art_media = media; /* also settle an idle/no-track context */
    }
    if(g_art_title_pending){
        track_state_t raw, st; ipc_get_state(&raw); playback_display_state(&st, &raw); update_cover_for_path(&st);   /* 15c: the view (a copy of raw while LOCAL) */
    }
    { char got[TRACK_PATH_MAX];                        /* Online Album Art saved a picture: redo that song's cover if it's on */
      if(netart_take_ready(got, sizeof got) && cfg_get_int("online_art", 0) && strcmp(got, last_path) == 0) ui_art_retry(); }
    int ready = 0, rc = -1; art_req_t res; unsigned done_req = 0, cur_req = 0;
    pthread_mutex_lock(&g_art_mu);
    if(g_art_ready){
        ready = 1; g_art_ready = 0;
        rc = g_art_rc; res = g_art_result; done_req = g_art_done_req; cur_req = g_art_req;
    }
    pthread_mutex_unlock(&g_art_mu);
    if(!ready) return;
    if(done_req != cur_req) return;        /* superseded - a newer decode is in flight */
    if(res.receiver.session){
        if(!receiver_art_current(&res.receiver)) return;
        if(rc==0){ g_receiver_cover_key=res.receiver; apply_art(&res); }
        else clear_art_state();
        return;
    }
    if(res.resolution.epoch){
        if(res.resolution.media != sd_io_generation() || g_art_library != ipc_library_epoch()) return;
        if(!artcache_resolution_current(res.track, &res.resolution)) return;
    }
    if(strcmp(res.art_key, want_art_key)) return;
    if(res.is_clear)      clear_art_state();/* main already cleared; idempotent */
    else if(rc == 0 && res.from_net && !cfg_get_int("online_art", 0)){
        clear_art_state();                  /* an online picture that landed after the setting was turned off */
    }
    else if(rc == 0){
        /* only apply if the live track still wants this album - guards the rare
         * A(X)->B(Y, decoding)->C(X) race where Y would otherwise stomp correct X art. */
        if(strcmp(res.art_key, want_art_key) == 0){
            if(res.reuse){
                /* No BMP copy, decode or descriptor rebinding for equal bytes. */
                cover_valid = thumb_valid = backdrop_valid = 1;
                coverdsc_valid = g_art_displayed_dsc_valid;
                g_np_small_valid = 1; g_np_cover_loading = 0;
                g_art_displayed = res.resolution;
                copy_cstr(g_art_displayed_track, sizeof g_art_displayed_track, res.track);
                track_state_t key_state = {0}; copy_cstr(key_state.path, sizeof key_state.path, res.track);
                make_art_key(&key_state, last_art_key, sizeof last_art_key);
                sharp_cover_set_identity(res.track, &res.resolution.picture, mdb_is_book_path(res.track));
                ui_np_cover_changed(); np_sharp_demand(); g_art_applied = 1;
                if(backdrop && g_np_backdrop_on) lv_obj_remove_flag(backdrop, LV_OBJ_FLAG_HIDDEN);
            } else {
                if(!res.from_net){
                    track_state_t key_state = {0}; copy_cstr(key_state.path, sizeof key_state.path, res.track);
                    make_art_key(&key_state, res.art_key, sizeof res.art_key);
                }
                apply_art(&res);
            }
            /* an online picture may be one song's own (not its album's) and must disappear when the setting goes off:
             * never reuse it for the next track of the album */
            if(res.from_net) last_art_key[0] = '\0';
        }
    }
    else {
        clear_art_state();
        /* no cover of its own: look it up online in the background (Settings > Library > Online Album Art) */
        if(rc != -2 && res.online && cfg_get_int("online_art", 0) && strcmp(res.art_key, want_art_key) == 0){
            if(wifi_connectivity() == 1) netart_request(res.track, res.artist, res.album, res.title);
            else g_art_wait_network = 1;
        }
    }
}

/* main.c calls this each loop: returns 1 once after art was (re)applied so the
 * dependent surfaces (Home pill / Saver backdrop / Options thumb) get re-pushed. */
int ui_take_art_applied(void)
{
    if(!g_art_applied) return 0;
    g_art_applied = 0;
    return 1;
}

/* Settings hook: apply the chosen accent mode/colour immediately (main thread). */
void ui_set_accent_config(int mode, int rgb){
    g_accent_mode  = mode ? 1 : 0;
    g_accent_color = (uint32_t)rgb & 0xFFFFFF;
    if(g_accent_mode){
        accent = theme_accent_from_rgb(g_accent_color);   /* paint the fixed colour now */
        g_accent_gray = 0;
    } else {
        last_seed_a[0] = '\0'; last_seed_b[0] = '\0';   /* force dynamic recompute next ui_update */
    }
    apply_accent();
    g_static_last = g_accent_mode ? g_accent_color : 0xFFFFFFFFu;   /* config just repainted; keep the guard in sync */
    g_art_applied = 1;   /* re-push Home/Saver/npmenu accent surfaces */
}

/* ---- background art prewarm (user-gated, heat-safe) ------------------------
 * Fills the SD cover cache (+ DB accent, dynamic mode only) so song-switching is
 * instant even on first play. The earlier always-on version overheated the device
 * to 50C, so this only works while the user-chosen window holds AND the battery is
 * cool, and it paces hard. Modes: 0=covers only (album covers preload; no per-track sweep) 1=+per-track sweep when idle 2=+sweep when idle AND charging. */

static int pw_temp_dc(void){            /* battery temp, tenths-C; -1 on read failure */
    FILE *f=fopen("/sys/class/power_supply/cw221X-bat/temp","r"); if(!f) return -1;
    int t=-1; if(fscanf(f,"%d",&t)!=1) t=-1; fclose(f); return t;
}
static int pw_charging(void){
    /* The same answer as the Home bolt and the idle power-off hold (power.h power_charging): the stock player's
     * charging report, before the first one the gauge's current_now. Unknown counts as not charging. */
    return power_charging(NULL, NULL) > 0;
}
/* 1 if the user-selected window currently allows background work. IDLE is mandatory
 * for every active mode: never decode while the user is actively looking at the screen
 * (heat-/UX-safety), even on charge. m1=when idle, m2=idle AND charging. */
int ui_prewarm_enabled(void){ return g_prewarm_mode != 0; }
static int pw_window_open(void){
    if(!sd_io_allowed()) return 0;
    int m=g_prewarm_mode; if(m==0) return 0;
    if(!ui_main_is_idle()) return 0;   /* screen dimmed/off required */
    if(m==2) return pw_charging();     /* idle & charging */
    return 1;                          /* m==1: when idle */
}

/* Block until heat + the live decode allow another decode. Shared by both prewarm phases. */
static void pw_wait_window(int *hot){
    for(;;){
        if(!sd_io_allowed()){ usleep(200000); continue; }
        int t = pw_temp_dc();                       /* battery temp, tenths-C; fail-closed if unreadable */
        if(t < 0){ sleep(15); continue; }
        if(*hot){ if(t < 400) *hot=0; else { sleep(15); continue; } }   /* hysteresis: pause >=42C, resume <40C */
        else if(t >= 420){ *hot=1; sleep(15); continue; }
        int busy; pthread_mutex_lock(&g_art_mu); busy=g_art_inflight; pthread_mutex_unlock(&g_art_mu);
        if(busy){ usleep(300*1000); continue; }     /* never a 2nd decoder while the user's decode runs */
        return;
    }
}

/* PHASE 1 (boot): proactively decode ONE cover per album so the Album (cover flow) view is populated
 * without playing every album first. Per-album (hundreds) not per-track (thousands), and strictly
 * battery-temp throttled, so it fills in a couple of minutes on first boot and is near-instant on later
 * boots (the SD cache persists). Runs regardless of the idle gate - users want covers ready while they
 * browse - but yields to the live decode and to heat. DB access is safe: g_db is opened FULLMUTEX. */
static void *art_prewarm_worker(void *arg)
{
    (void)arg;
    nice(15);                 /* lowest CPU priority */
    const char *PC="/tmp/pw_cover.bmp", *PT="/tmp/pw_thumb.bmp", *PB="/tmp/pw_backdrop.bmp";
    int id = 0, hot = 0, did_work = 0;   /* hot = temp hysteresis latch */
    for(;;){
        /* PHASE 1: album-cover prewarm. The MAIN thread enqueues representative track paths (built with
         * the non-thread-safe album/track caches); the worker only pops + decodes here, so no mdb
         * in-memory cache is touched off the UI thread. Runs regardless of the idle gate (users want
         * covers while browsing) but stays temp-throttled and serialized with the live NP decoder. */
        pthread_mutex_lock(&pwq_mu); pwq_background_paused = !pw_window_open(); pthread_mutex_unlock(&pwq_mu);
        char qpath[TRACK_PATH_MAX]; int prove=0;
        if(pwq_pop(qpath, sizeof qpath, &prove)){
            pw_wait_window(&hot);                        /* heat gate + yields to the live decode */
            char fp0[24];
            int cached = artcache_lookup(qpath, fp0, sizeof fp0);   /* one fingerprint: hit, or the key to store under */
            art_resolution resolution;
            if(cached == 1 && artcache_resolution(qpath, &resolution)){ usleep(15*1000); continue; }
            /* Album preparation may trust a matching disk record. Nearby requests
             * still establish RAM proofs for same-picture playback transitions. */
            if(!prove && cached >= 0 && artcache_prepared(qpath, fp0)){ usleep(15*1000); continue; }
            if(cached == 1) cached = 0;   /* already cached (the UI thread no longer checks) */
            if(cached == 0){
                pthread_mutex_lock(&g_decode_mu);
                unsigned spec = art_spec_gen();
                int r = -2;
                if(!g_decode_waiting && (prove || pw_window_open()))
                    r = artcache_resolve_if(fp0, qpath, PC, PT, PB, prove?3:2, spec, NULL, &resolution);
                pthread_mutex_unlock(&g_decode_mu);
                (void)r;
            }
            usleep(120*1000);                            /* light pace; the temp gate is the real limiter */
            continue;
        }
        /* PHASE 2: per-track idle sweep (accents + any remaining covers), gated on the user setting. */
        if(!pw_window_open()){ id=0; did_work=0; pw_sleep(5); continue; }   /* not allowed now -> wait (wake for queued covers) */

        /* temp throttle: fail-closed if unreadable; hysteresis pause >=42C, resume <40C. */
        int t = pw_temp_dc();
        if(t < 0){ sleep(15); continue; }
        if(hot){ if(t < 400) hot=0; else { sleep(15); continue; } }
        else if(t >= 420){ hot=1; sleep(15); continue; }

        /* never run a 2nd decoder while the live (user) decode is in flight */
        { int busy; pthread_mutex_lock(&g_art_mu); busy=g_art_inflight; pthread_mutex_unlock(&g_art_mu);
          if(busy){ usleep(300*1000); continue; } }

        /* Finish bounded migration batches before our own accent writes change
         * song.db's stamp. Demand interrupts between every one-set transaction. */
        if(artcache_maintenance()){ usleep(120000); continue; }
        char path[TRACK_PATH_MAX];
        if(!mdb_prewarm_next(id, &id, path, sizeof path)){   /* swept the whole library */
            id=0; pw_sleep(did_work?60:1800); did_work=0; continue;   /* rest longer if nothing pending (wake for queued covers) */
        }
        if(!path[0]) continue;

        char prepared_key[24];
        if(artcache_key(path,prepared_key,sizeof prepared_key)){ usleep(15000); continue; }
        if(artcache_background_skip(path,prepared_key)){ usleep(15000); continue; }
        int have_art = artcache_has(path);
        char acc_fp[128]="";
        int have_identity=artcache_accent_candidate(path,prepared_key,acc_fp,sizeof acc_fp);
        int need_acc=!ui_accent_is_static() && (!have_identity || !mdb_song_accent_fresh(path,acc_fp));
        if(have_art && !need_acc){ usleep(15*1000); continue; }   /* already done -> light skip */

        if(!have_art || !have_identity){
            char fp0[24];
            if(artcache_key(path, fp0, sizeof fp0) != 0){ usleep(300*1000); continue; }
            pthread_mutex_lock(&g_decode_mu);
            art_resolution resolved; unsigned spec = art_spec_gen();
            int r = !g_decode_waiting && pw_window_open() ?
                artcache_resolve_if(fp0, path, PC, PT, PB, 2, spec, NULL, &resolved) : -2;
            pthread_mutex_unlock(&g_decode_mu);
            if(r != 0){ usleep(300*1000); continue; }
            artcache_accent_key(&resolved.picture,acc_fp,sizeof acc_fp);
            have_art=0;                  /* undecodable -> skip */
        }
        if(need_acc){
            /* Materialise THIS path's cover before reading it. If the cached read fails (SD vanished mid-
             * sweep), PC still holds the PREVIOUS track's image; computing+storing an accent from it would
             * mislabel this path permanently (a nonzero accent skips future correction). Only proceed on a
             * confirmed fresh cover for this path (a just-decoded !have_art cover is already in PC). */
            int cover_ready = have_art ? (artcache_get_cover_background(path, PC) == 0) : 1;   /* the accent reads only the cover */
            if(cover_ready){
                uint8_t *buf = malloc(CBMP*CBMP*4);
                if(buf){
                    uint32_t rgb;
                    if(read_cover_bmp(PC, buf) == 0 && accent_from_buf(buf, &rgb))
                        mdb_set_song_accent(path, (int)(rgb & 0xFFFFFF), acc_fp);
                    free(buf);
                }
            }
        }
        did_work = 1;
        sleep(3);     /* hard pace between decodes: keep heat low */
    }
    return NULL;
}

/* main.c calls this once at startup. The worker self-gates on g_prewarm_mode, so
 * it's safe to always spawn (it just sleeps while mode==off). */
void ui_start_art_prewarm(void)
{
    pthread_t th;
    if(pthread_create(&th, NULL, art_prewarm_worker, NULL) == 0) pthread_detach(th);
}

/* Expose the current decoded cover to other surfaces (e.g. the Home pill).
 * Returns the "A:/tmp/coverN.bmp" path, or NULL when there's no usable art. */
const char *ui_current_cover_src(void)
{
    return cover_valid ? cover_src : NULL;
}

/* Rotatable RAM cover (ARGB8888 dsc) for the vinyl screensaver - the file-BMP
 * renders black when rotated, this one transforms fine. NULL if no art. */
const void *ui_current_cover_dsc(void)
{
    return coverdsc_valid ? (const void *)&g_coverdsc : NULL;   /* NULL if RAM decode failed (no stale art) */
}

/* Native-size 42px thumb path for the Home pill, or NULL when no art. */
const char *ui_current_thumb_src(void)
{
    return thumb_valid ? thumb_src : NULL;
}

/* Full-screen blurred backdrop path (for the screensaver), or NULL. */
const char *ui_current_backdrop_src(void)
{
    return backdrop_valid ? backdrop_src : NULL;
}

/* Montserrat covers Latin + Latin-Extended only; it has no Cyrillic/Greek (issue #3:
 * "Cyrillic metadata" rendered as boxes) and no CJK ("CJK metadata"). Build a per-size fallback chain:
 *   Montserrat(size) -> font_intl(size) [Cyrillic/Greek/Latin-ext, Noto, uncompressed]
 *                    -> stock TTC [CJK, matched size] -> Source Han 16 -> supplement.
 * The intl fonts are generated at matched ascent/descent (base_line 4/5/6 == Montserrat's)
 * so fallback glyphs sit on the same baseline; LVGL uses the PRIMARY font's line-height, and
 * each intl line-height (20/23/28) fits within Montserrat's (20/24/28) so nothing clips.
 * We keep mutable copies because .fallback must be set on non-const fonts. */
static lv_font_t s_cjk; /* existing subset plus the small music-metadata supplement */
static lv_font_t s_ft[41], s_font[41], s_intl[41];
static const lv_font_t *ui_intl_font(int px)
{
    switch(px) {
    /* Sizes with no full face carry just the Polish letters: the next font in the chain, the stock TTC, lacks most of
     * them (12 px small text and the Small font size step; 22-32 px theme titles and large text) */
    case 12: return &font_pl_12;
    case 22: return &font_pl_22;
    case 24: return &font_pl_24;
    case 28: return &font_pl_28;
    case 32: return &font_pl_32;
    case 14: return &font_intl_14;
    case 16: return &font_intl_16;
    case 18: return &font_intl_18;
    case 20: return &font_intl_20;
    default: return NULL;
    }
}
static void ui_fonts_init(void)
{
    if(s_cjk.get_glyph_dsc) return;
    s_cjk = lv_font_source_han_16_cjk; s_cjk.fallback = &font_cjk_extra_16;
}

/* Public accessor for the fallback-chained text font (Montserrat -> intl -> CJK) so other screens
 * render user text (track/album/artist names) with full glyph coverage. */
const lv_font_t *ui_text_font(int px){
    return ui_font_cjk(px);
}

/* Shared CJK-capable chain at each available Montserrat role size. */
const lv_font_t *ui_font_cjk(int size)
{
    ui_fonts_init();
    if(size != 10 && size != 12 && size != 14 && size != 16 && size != 18 && size != 20 &&
       size != 22 && size != 24 && size != 28 && size != 32 && size != 36 && size != 40) size = 16;
    const lv_font_t *base = theme_font_base(size);
    if(!s_font[size].get_glyph_dsc) {
        const lv_font_t *intl = ui_intl_font(size);
        const lv_font_t *ft = fontft_font(size);
        const lv_font_t *next = &s_cjk;
        if(ft) { s_ft[size] = *ft; s_ft[size].fallback = next; next = &s_ft[size]; }
        if(intl) { s_intl[size] = *intl; s_intl[size].fallback = next; next = &s_intl[size]; }
        s_font[size] = *base;
        s_font[size].fallback = next;
    }
    indic_font_register(&s_font[size], size);
    return &s_font[size];
}

/* Receiver presentation owns a separate Default composition. Theme-created local
 * widgets live under g_local_view and cannot receive input while it is hidden. */
static lv_color_t rx_color(theme_color_role_t role){   /* a theme with a receiver hook is drawn in its own colours */
    const theme_engine_t *engine = theme_engine_active();
    return (engine ? !engine->rx_base : theme_kit()->receiver != NULL) ?
           theme_color(role) : theme_preset_color(0, role);
}
#define RXC(role) rx_color(THEME_CLR_##role)
static lv_obj_t *g_local_view, *g_rx_view, *g_rx_arc, *g_rx_text[5], *g_rx_art, *g_rx_note;
static lv_obj_t *g_rx_keys[5], *g_rx_labels[5], *g_rx_frame, *g_rx_icon, *g_rx_warn, *g_rx_fill, *g_rx_elapsed, *g_rx_remain;
static rp_t g_rx_rp;            /* the progress model: LVGL thread only */
static int g_rx_arc_v = -1;
#ifndef RX_NOW_MS
static uint64_t rx_now_ms(void){   /* the clock ipc.c stamps receiver frames with */
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
#endif
#ifdef DISKOS_HOST
/* host renders: ui_host_receiver() forces what the receiver module would report */
static struct { int on, pending, failed, wifi, art; uint64_t now; receiver_snapshot r; ipc_receiver_meta m;
               lv_image_dsc_t dsc; uint32_t px[148 * 148]; } g_rxh;
#define rx_snapshot(p) (g_rxh.on ? (void)(*(p) = g_rxh.r) : receiver_get_snapshot(p))
#define rx_metadata(p) (g_rxh.on ? (void)(*(p) = g_rxh.m) : receiver_get_metadata(p))
#define rx_now() (g_rxh.on ? g_rxh.now : rx_now_ms())
#define rx_pending() (g_rxh.on ? g_rxh.pending : ui_source_switch_pending())
#define rx_failed() (g_rxh.on ? g_rxh.failed : ui_source_switch_failed())
#define rx_wifi() (g_rxh.on ? g_rxh.wifi : wifi_connectivity())
#else
#define rx_snapshot(p) receiver_get_snapshot(p)
#define rx_metadata(p) receiver_get_metadata(p)
#define rx_now() rx_now_ms()
#define rx_pending() ui_source_switch_pending()
#define rx_failed() ui_source_switch_failed()
#define rx_wifi() wifi_connectivity()
#endif
static lv_timer_t *g_rx_timer;
static receiver_art_key g_rx_shown_art;
static int g_rx_visible, g_rx_return, g_rx_retry, g_rx_recovery;
int ui_receiver_active(void){
    receiver_snapshot r; rx_snapshot(&r);
    return r.target == RECEIVER_SOURCE_AIRPLAY || r.source == RECEIVER_SOURCE_AIRPLAY ||
        g_rx_visible;
}
/* Confirm departure from observed or dispatched AirPlay reception.
 * Pending/failed presentation state does not prove reception has ended. */
static lv_obj_t *g_rx_dlg;
static int rx_exit_needs_confirm(void){
#ifdef DISKOS_HOST
    if(g_rxh.on)
        return !g_rx_return &&
            (g_rxh.r.source == RECEIVER_SOURCE_AIRPLAY ||
             g_rxh.r.target == RECEIVER_SOURCE_AIRPLAY);
#endif
    return !g_rx_return && ui_receiver_exit_needs_confirm();
}
static void rx_exit_close(void){
    if(g_rx_dlg){ lv_obj_t *d = g_rx_dlg; g_rx_dlg = NULL; lv_obj_delete_async(d); }
}
static void rx_return_now(void){
    receiver_snapshot r; rx_snapshot(&r);
    g_rx_return = 1; g_rx_recovery = 0;
    if(r.phase == RECEIVER_PENDING_ARM || r.phase == RECEIVER_PENDING) receiver_uncertain();
    if(screen_current() != SCR_NOWPLAYING) screen_show(SCR_NOWPLAYING);   /* the receiver view shows "Returning to Local..." */
}
static void rx_exit_cancel_cb(lv_event_t *e){
    if(lv_event_get_code(e) == LV_EVENT_CLICKED){
        g_rx_retry = 0;
        rx_exit_close();
    }
}
static void rx_exit_ok_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED || !g_rx_dlg) return;   /* a second tap finds no prompt */
    rx_exit_close();
    if(rx_exit_needs_confirm()) rx_return_now();   /* reception already ended some other way: nothing to act on */
}
static void rx_exit_open(void){
    if(g_rx_dlg) return;   /* re-tapping while the prompt is up never opens a second one */
    ui_dialog_cfg_t cfg = { .width = 280, .margin = 8, .scrim = 1, .actions = 1, .fit_width = 1 };
    ui_dialog_t d = ui_dialog_create(lv_layer_top(), &cfg);
    g_rx_dlg = d.scrim;
    ui_on(g_rx_dlg, rx_exit_cancel_cb, LV_EVENT_CLICKED, NULL, "receiver.exit_cancel", UI_CORE);
    lv_obj_t *t = ui_dialog_label(&d, tr("Stop receiving and return to the Disc's music?"));
    lv_obj_set_style_text_font(t, TF(UI_18), 0);
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);
    ui_dialog_button(&d, tr("Cancel"), THEME_CLR_TEXT_SECONDARY, rx_exit_cancel_cb, "receiver.exit_cancel");
    ui_dialog_button(&d, tr("Return"), THEME_CLR_ACCENT_EMPHASIS, rx_exit_ok_cb, "receiver.exit_ok");
    ui_dialog_finalize(&d);
}
void ui_receiver_return(void){
    if(rx_exit_needs_confirm()) rx_exit_open();
    else rx_return_now();
}
void ui_receiver_sleep_expired(void){ g_rx_retry = 0; }
static const void *rx_cover(void){
#ifdef DISKOS_HOST
    if(g_rxh.on) return g_rxh.art ? (const void *)&g_rxh.dsc : NULL;
#endif
    return receiver_art_current(&g_receiver_cover_key) && cover_valid ? ui_current_cover_dsc() : NULL;
}
static rx_parts_t g_rx_parts;
/* The one receiver transport path (the receiving view, Home, Quick Settings): fixed toggle frames, sent only for a
 * selected AirPlay session on a live network. 0 = sent, -1 = refused or not a transport command. */
int ui_receiver_transport(const char *cmd){
    static const char *const frames[] = {"0201000C0002", "0201000C0000", "0201000C0001"};   /* prev, play/pause, next */
    int key = 0;
    while(cmd && key < 3 && strcmp(cmd, frames[key])) key++;
    if(key == 3) return -1;
    receiver_snapshot r; rx_snapshot(&r);
    if(r.phase != RECEIVER_SELECTED || r.source != RECEIVER_SOURCE_AIRPLAY ||
       rx_wifi() != 1 || g_rx_return || rx_pending()) return -1;
    ui_defer_sleep();
    return ipc_send_automatic(frames[key], r.generation) == 0 ? 0 : -1;
}
/* The receiver's state byte (0 = playing) while receiving; otherwise the view's play state (the Cast facade while beaming, else the
 * local inference, which is frozen while receiving and never consulted then). */
int ui_transport_playing(void){
    if(!ui_receiver_active()) return ui_view_playing();
    ipc_receiver_meta m; rx_metadata(&m);
    return m.transport_valid && (m.transport_state & 0xff) == 0;
}
/* Home's capsule and the Quick Settings transport follow the receiver while it is shown (home.c ignores main.c meanwhile). */
static void receiver_shared_sync(const ipc_receiver_meta *m, int on){
    static char title[IPC_TITLE_CAPACITY + 1], artist[160];
    static int shown, last_playing;
    if(!on){ if(shown) home_release_receiver(); shown = 0; return; }
    const char *t = m->title[0] ? m->title : "AirPlay";   /* the brand name, short enough for the capsule */
    int playing = ui_transport_playing();
    if(shown && playing == last_playing && !strcmp(title, t) && !strcmp(artist, m->artist)) return;
    if(!shown) home_set_art_src(NULL);   /* the retained local thumbnail is not what is playing */
    snprintf(title, sizeof title, "%s", t); snprintf(artist, sizeof artist, "%s", m->artist);
    shown = 1; last_playing = playing;
    home_set_receiver(title, artist, accent, playing);
    quicksettings_refresh(playing);
}
static void receiver_key_cb(lv_event_t *e){
    int key = (int)(intptr_t)lv_event_get_user_data(e);
    if(key == 3){
        if(rx_wifi() != 1) wifi_open();
        else { g_rx_retry = 1; ui_receiver_return(); }
    } else if(key == 4) ui_receiver_return();
    else (void)ui_receiver_transport((const char *[]){"0201000C0002", "0201000C0000", "0201000C0001"}[key]);
}
static void receiver_show(lv_obj_t *o, int on){
    if(on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}
static void receiver_view_tick(lv_timer_t *timer){
    (void)timer;
    receiver_snapshot r; rx_snapshot(&r);
    if(g_rx_dlg && !rx_exit_needs_confirm()) rx_exit_close();   /* reception ended another way: no stale prompt */
    int active = r.target == RECEIVER_SOURCE_AIRPLAY || r.source == RECEIVER_SOURCE_AIRPLAY ||
        g_rx_return || (g_rx_visible && ui_get_source_mode() != 0);
    if(g_rx_return && !rx_pending()){
        if(ui_get_source_mode() == 0 && !rx_failed()){
            g_rx_return = 0;
            if(g_rx_retry){ g_rx_retry = 0; (void)ui_set_source_mode(SOURCE_AIRPLAY); }
        } else if(g_rx_return == 1){
            if(ui_set_source_mode(0) == 0) g_rx_return = 2;
            else { g_rx_return = g_rx_retry = 0; g_rx_recovery = 1; }
        } else { g_rx_return = g_rx_retry = 0; g_rx_recovery = 1; }
    }
    if(!active && !g_rx_visible) return;
    if(active != g_rx_visible){
        receiver_show(g_local_view, !active); receiver_show(g_rx_view, active);
        g_rx_visible = active;
        ui_set_np_style(active ? 0 : cfg_get_int("np_style", 0));
        if(active){
            ui_np_close_overlays(); ui_np_fsart_close();
            if(theme_kit()->sharp_art) sharp_cover_release_unused();
            g_track_dur = 0; g_seek_on = g_seek_cand = g_scrubbing = 0;
            g_seek_hold_until = 0; g_np_curpath[0] = 0; g_favp_active = 0;
            if(screen_current() == SCR_WORKMODE) screen_show(SCR_NOWPLAYING);
        } else { g_art_force = 1; receiver_shared_sync(NULL, 0); return; }
    }
    if(!active) return;
    ipc_receiver_meta m; rx_metadata(&m);
    receiver_shared_sync(&m, 1);
    int pending = rx_pending();
    int failed = rx_failed() || r.phase == RECEIVER_UNCERTAIN;
    int wifi = rx_wifi() == 1;
    int receiving = !pending && !failed && wifi && !g_rx_return &&
        r.source == RECEIVER_SOURCE_AIRPLAY && (m.item_revision || m.transport_valid);
    /* The receiver state byte (a202 {"state":N}): 0 = PLAYING, nonzero = PAUSED. Capture airplay-a103-2026-10-16: state 0
     * while a103 flows (19:31:00), 1 then 2 at the owner's pause (a103 silent 19:31:44-19:32:02), 0 again on resume
     * (ap.strace:1066,1199,1220,1242). An earlier reading of the stock UI glyph test as "nonzero = playing" was backwards.
     * ui_is_playing() is the LOCAL position heuristic and stays frozen while receiving, so it is never consulted. */
    int transport_known = m.transport_valid;
    int playing = transport_known && (m.transport_state & 0xff) == 0;
    int paused = receiving && transport_known && !playing;
    /* Progress: only a receiving view runs the model (no state byte yet: a103 only flows while playing, so playing). */
    rp_out po; memset(&po, 0, sizeof po);
    if(receiving){
        uint64_t now = rx_now();
        rp_sync(&g_rx_rp, &m, !transport_known || playing, now);
        rp_get(&g_rx_rp, now, &po);
    }
    if(screen_current() != SCR_NOWPLAYING || !ui_screen_backlight_on()) return;   /* dimmed still shows: only a dark screen skips drawing */
    const char *heading = g_rx_return || (pending && r.target == RECEIVER_SOURCE_LOCAL) ? "Returning to Local..." :
        pending ? "Starting AirPlay..." : !wifi ? "Wi-Fi disconnected" :
        failed ? (g_rx_recovery ? "Player state uncertain" : "Couldn't start AirPlay") : "AirPlay Receiving";
    const char *text[] = { receiving ? "AIRPLAY" : "", receiving ? (m.title[0] ? m.title : tr("Audio from your Apple device")) : tr(heading),
        receiving ? m.artist : (!pending && !failed && wifi ? "SNOWSKY DISC" : ""),
        receiving ? m.album : (!pending && !failed && wifi ? tr("Select this Disc on your iPhone or Mac") : ""),
        paused ? tr("Paused") : "" };
    int waiting = !receiving && !pending && !failed && wifi && !g_rx_return;   /* mockup: waiting heading is 22 px */
    const void *src = receiving ? rx_cover() : NULL;
    /* A theme with a receiver hook lays out receiving, paused and waiting itself; every other state is Default's. */
    rx_state_t st = { .mode = receiving ? (paused ? RX_PAUSED : RX_RECEIVING) : waiting ? RX_WAITING : RX_OTHER,
                      .has_title = m.title[0] != 0, .frame = receiving, .icon = !receiving && wifi && !failed,
                      .show = po.show, .fraction = po.fraction, .elapsed_ms = po.elapsed_ms, .duration_ms = po.duration_ms };
    if(po.show){
        mmss(po.elapsed_ms, st.elapsed, sizeof st.elapsed);
        char left[14]; mmss(po.duration_ms - po.elapsed_ms, left, sizeof left); snprintf(st.remain, sizeof st.remain, "-%s", left);
    }
    for(int i=0;i<5;i++) snprintf(st.text[i], sizeof st.text[i], "%s", i == 0 ? tr(text[i]) : text[i]);
    const theme_kit_t *kit = theme_kit();
    if(!kit->receiver && po.show && !paused) snprintf(st.text[4], sizeof st.text[4], "%s / %s", st.elapsed, st.remain);
    if(kit->receiver) kit->receiver(&g_rx_parts, &st);
    int own = kit->receiver && st.mode != RX_OTHER;
    for(int i=0;i<5;i++){
        set_label_text_changed(g_rx_text[i], st.text[i]);
        if(!own) lv_obj_set_y(g_rx_text[i], receiving ? (int[]){26,202,230,251,i == 4 && st.show && !paused ? 326 : 330}[i] : (int[]){26,164,204,238,330}[i]);   /* the wider times clear the ring's inner edge at 326 */
    }
    if(!own){
        lv_obj_set_style_text_font(g_rx_text[1], ui_font_cjk(receiving && !m.title[0] ? 18 : waiting ? 22 : 20), 0);
        lv_label_set_long_mode(g_rx_text[1],
            receiving && !m.title[0] && !m.artist[0] && !m.album[0] ?
            LV_LABEL_LONG_WRAP : LV_LABEL_LONG_DOT);
        if(receiving && !m.title[0]) lv_obj_set_y(g_rx_text[1],214);
        /* a long album is one line with an ellipsis (wrapped it ran into the keys); only the waiting hint wraps */
        lv_label_long_mode_t album_mode = receiving ? LV_LABEL_LONG_DOT : LV_LABEL_LONG_WRAP;
        if(lv_label_get_long_mode(g_rx_text[3]) != album_mode) lv_label_set_long_mode(g_rx_text[3], album_mode);
        if(!receiving && (pending || failed || !wifi)) lv_obj_set_y(g_rx_text[1], pending ? 188 : 156);
    }
    for(int i = 0; i < 5; i++){
        lv_obj_t *l = g_rx_text[i];
        if(lv_obj_get_style_max_height(l, 0) < LV_COORD_MAX) continue;   /* a theme capped its height (a title of up to N lines) */
        int32_t h = lv_label_get_long_mode(l) == LV_LABEL_LONG_WRAP ?
            LV_SIZE_CONTENT :
            indic_line_height(st.text[i],lv_obj_get_style_text_font(l, 0)) +
            lv_obj_get_style_pad_top(l, 0) +
            lv_obj_get_style_pad_bottom(l, 0);
        if(lv_obj_get_style_height(l, 0) != h) lv_obj_set_height(l, h);
    }
    if(receiving) indic_stack_fit(g_rx_text[1],g_rx_text[2],g_rx_text[3]);
    /* Default's fill is the ring (a theme draws its own from the parts); no trusted model: no fill, no times. */
    set_label_text_changed(g_rx_elapsed, st.elapsed); set_label_text_changed(g_rx_remain, st.remain);
    if(!kit->receiver){
        int shown = st.show && receiving, v = shown ? st.fraction : 0;
        if(v != g_rx_arc_v){ lv_arc_set_value(g_rx_arc, v); g_rx_arc_v = v; }
        lv_opa_t opa = !shown ? LV_OPA_TRANSP : paused ? LV_OPA_50 : LV_OPA_COVER;   /* paused: dimmed, frozen */
        if(lv_obj_get_style_arc_opa(g_rx_arc, LV_PART_INDICATOR) != opa) lv_obj_set_style_arc_opa(g_rx_arc, opa, LV_PART_INDICATOR);
    }
    if(src && !receiver_art_equal(&g_rx_shown_art, &g_receiver_cover_key)){
        lv_image_set_src(g_rx_art, src); g_rx_shown_art = g_receiver_cover_key;
    }
    receiver_show(g_rx_frame, st.frame);
    receiver_show(g_rx_art, src != NULL); receiver_show(g_rx_note, receiving && !src);
    receiver_show(g_rx_icon, st.icon);
    receiver_show(g_rx_warn, !receiving && (!wifi || failed));
    lv_obj_set_style_text_color(g_rx_warn, !wifi ? RXC(STATUS_WARNING) : RXC(ACCENT_PRIMARY), 0);
    set_label_text_changed(g_rx_warn, !wifi ? LV_SYMBOL_WIFI : LV_SYMBOL_WARNING);
    if(!own) lv_obj_set_y(g_rx_icon, pending ? 126 : 96);
    lv_obj_set_style_opa(g_rx_art, paused ? 191 : LV_OPA_COVER, 0);   /* 75%, as in the mockup */
    for(int i=0;i<3;i++){ receiver_show(g_rx_keys[i], receiving); if(!own) lv_obj_set_y(g_rx_keys[i], m.title[0] ? 282 : 270); }
    set_label_text_changed(g_rx_labels[1], playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    int returning = g_rx_return || (pending && r.target == RECEIVER_SOURCE_LOCAL);
    receiver_show(g_rx_keys[3], !returning && !pending && (!wifi || failed));
    receiver_show(g_rx_keys[4], !returning && (pending || !wifi || failed));
    set_label_text_changed(g_rx_labels[3], tr(!wifi ? "Wi-Fi Settings" : "Retry"));
    set_label_text_changed(g_rx_labels[4], tr(pending ? "Cancel" : "Return to Local"));
    lv_obj_set_y(g_rx_keys[4], pending ? 252 : 264);
    lv_obj_set_width(g_rx_keys[4], pending ? 120 : 180);
}
static void receiver_view_create(lv_obj_t *root){
    g_rx_visible = g_rx_return = g_rx_retry = g_rx_recovery = 0;
    memset(&g_rx_shown_art, 0, sizeof g_rx_shown_art);
    rp_init(&g_rx_rp); g_rx_arc_v = -1;
    g_local_view = lv_obj_create(root); lv_obj_remove_style_all(g_local_view);
    lv_obj_set_size(g_local_view,360,360);
    while(lv_obj_get_child(root,0) != g_local_view) lv_obj_set_parent(lv_obj_get_child(root,0),g_local_view);
    g_rx_view = lv_obj_create(root); lv_obj_remove_style_all(g_rx_view);
    lv_obj_set_size(g_rx_view,360,360); lv_obj_set_style_bg_color(g_rx_view,RXC(CANVAS),0);
    lv_obj_set_style_bg_opa(g_rx_view,LV_OPA_COVER,0);
    kit_keep(g_rx_view);   /* a screen ground, not a card; children still take their theme */
    const theme_engine_t *engine = theme_engine_active();
    if(engine && engine->rx_base) lv_obj_set_user_data(g_rx_view, (void *)&engine->rx_base);
    if(theme_kit()->receiver && (!engine || !engine->rx_base)){   /* the theme's own ground: its texture, unless it draws Now Playing plain */
        theme_screen_bg(g_rx_view);
        if(theme_screen_plain(THEME_PLAIN_NOWPLAYING)) theme_screen_solid(g_rx_view);
    }
    lv_obj_t *arc = g_rx_arc = lv_arc_create(g_rx_view); lv_obj_set_size(arc,344,344); lv_obj_center(arc);
    lv_arc_set_bg_angles(arc,0,360); lv_arc_set_range(arc,0,1000); lv_arc_set_value(arc,0); lv_arc_set_rotation(arc,270);   /* fill from 12 o'clock, clockwise */
    lv_obj_set_style_arc_color(arc,RXC(CONTROL_TRACK),LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc,8,LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc,RXC(ACCENT_PRIMARY),LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(arc,8,LV_PART_INDICATOR); lv_obj_set_style_arc_opa(arc,LV_OPA_TRANSP,LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc,LV_OPA_TRANSP,LV_PART_KNOB);
    lv_obj_remove_flag(arc,LV_OBJ_FLAG_CLICKABLE);
    const lv_font_t *fonts[] = {ui_font_cjk(12),ui_font_cjk(20),ui_font_cjk(16),ui_font_cjk(14),ui_font_cjk(12)};
    for(int i=0;i<5;i++){
        g_rx_text[i] = indic_label_create(g_rx_view); lv_obj_set_width(g_rx_text[i],i==3?230:280);
        style_text(g_rx_text[i],fonts[i],(i==0?RXC(ACCENT_PRIMARY):i==1?RXC(TEXT_PRIMARY):RXC(TEXT_SECONDARY)));
        lv_label_set_long_mode(g_rx_text[i],i==3?LV_LABEL_LONG_WRAP:LV_LABEL_LONG_DOT);
        lv_obj_align(g_rx_text[i],LV_ALIGN_TOP_MID,0,0);
    }
    g_rx_icon = lv_obj_create(g_rx_view); lv_obj_remove_style_all(g_rx_icon); lv_obj_set_size(g_rx_icon,56,48);
    lv_obj_align(g_rx_icon,LV_ALIGN_TOP_MID,0,96);
    static const lv_point_precise_t monitor[]={{10,34},{4,34},{4,4},{52,4},{52,34},{46,34}};
    static const lv_point_precise_t triangle[]={{28,28},{40,44},{16,44},{28,28}};
    for(int i=0;i<2;i++){ lv_obj_t *line=lv_line_create(g_rx_icon);
        lv_line_set_points(line,i?triangle:monitor,i?4:6); lv_obj_set_style_line_width(line,3,0);
        lv_obj_set_style_line_color(line,RXC(ACCENT_PRIMARY),0); }
    g_rx_warn=lv_label_create(g_rx_view); style_text(g_rx_warn,ui_font_cjk(40),RXC(STATUS_WARNING));
    lv_obj_align(g_rx_warn,LV_ALIGN_TOP_MID,0,96);
    g_rx_frame=lv_obj_create(g_rx_view); lv_obj_remove_style_all(g_rx_frame); lv_obj_set_size(g_rx_frame,148,148);
    lv_obj_set_pos(g_rx_frame,106,44); lv_obj_set_style_radius(g_rx_frame,14,0);
    lv_obj_set_style_clip_corner(g_rx_frame,1,0); lv_obj_set_style_bg_color(g_rx_frame,RXC(ART_PLACEHOLDER),0);
    lv_obj_set_style_bg_opa(g_rx_frame,LV_OPA_COVER,0);
    g_rx_art = lv_image_create(g_rx_frame); lv_obj_center(g_rx_art);
    g_rx_note = lv_label_create(g_rx_frame); style_text(g_rx_note,ui_font_cjk(40),RXC(ACCENT_PRIMARY));
    lv_label_set_text(g_rx_note,LV_SYMBOL_AUDIO); lv_obj_center(g_rx_note);
    for(int i=0;i<5;i++){
        g_rx_keys[i] = lv_button_create(g_rx_view); lv_obj_remove_style_all(g_rx_keys[i]);
        lv_obj_set_size(g_rx_keys[i],i<3?44:180,44);
        lv_obj_align(g_rx_keys[i],LV_ALIGN_TOP_MID,i<3?(i-1)*80:0,i<3?282:210);
        if(i>=3) kit_tag_fill(g_rx_keys[i], KIT_BUTTON, i == 3 ? KIT_FILL_PRIMARY : KIT_FILL_NEUTRAL);
        if(i>=3){ lv_obj_set_style_radius(g_rx_keys[i],22,0); lv_obj_set_style_bg_opa(g_rx_keys[i],LV_OPA_COVER,0);
            lv_obj_set_style_bg_color(g_rx_keys[i],(i==3?RXC(ACCENT_PRIMARY):RXC(SURFACE)),0); }
        g_rx_labels[i] = lv_label_create(g_rx_keys[i]);
        style_text(g_rx_labels[i],i<3?ui_font_cjk(28):ui_font_cjk(16),(i==1?RXC(ACCENT_PRIMARY):i==3?RXC(ON_ACCENT):i<3?RXC(TEXT_MUTED):RXC(TEXT_PRIMARY)));
        lv_label_set_text(g_rx_labels[i],i==0?LV_SYMBOL_PREV:i==2?LV_SYMBOL_NEXT:""); lv_obj_center(g_rx_labels[i]);
        ui_on(g_rx_keys[i],receiver_key_cb,LV_EVENT_CLICKED,(void*)(intptr_t)i,
              (const char*[]){"receiver.prev","receiver.pp","receiver.next","receiver.retry","receiver.return"}[i],UI_CORE);
    }
    g_rx_fill = lv_obj_create(g_rx_view); lv_obj_remove_style_all(g_rx_fill); lv_obj_set_size(g_rx_fill,0,0);
    lv_obj_set_style_bg_opa(g_rx_fill,LV_OPA_COVER,0); lv_obj_add_flag(g_rx_fill,LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_rx_fill,LV_OBJ_FLAG_CLICKABLE);
    g_rx_elapsed = lv_label_create(g_rx_view); g_rx_remain = lv_label_create(g_rx_view);
    for(int i=0;i<2;i++){ lv_obj_t *l = i ? g_rx_remain : g_rx_elapsed;
        style_text(l,ui_font_cjk(12),RXC(TEXT_MUTED)); lv_obj_add_flag(l,LV_OBJ_FLAG_HIDDEN); }
    g_rx_parts = (rx_parts_t){ g_rx_view, g_rx_arc, { g_rx_text[0], g_rx_text[1], g_rx_text[2], g_rx_text[3], g_rx_text[4] },
        g_rx_frame, g_rx_art, g_rx_note, g_rx_icon, g_rx_warn,
        { g_rx_keys[0], g_rx_keys[1], g_rx_keys[2], g_rx_keys[3], g_rx_keys[4] },
        { g_rx_labels[0], g_rx_labels[1], g_rx_labels[2], g_rx_labels[3], g_rx_labels[4] }, g_rx_fill, g_rx_elapsed, g_rx_remain };
    if(theme_kit()->receiver){ rx_state_t st = { .mode = RX_OTHER, .first = 1 }; theme_kit()->receiver(&g_rx_parts, &st); }
    receiver_show(g_rx_view,0);
    if(g_rx_timer) lv_timer_delete(g_rx_timer);
    g_rx_timer = lv_timer_create(receiver_view_tick,100,NULL);
}

#ifdef DISKOS_HOST
/* host renders: force a receiver scene (receiving, paused, waiting, nometa, long, noart, wifilost) */
void ui_host_receiver(const char *scene){
    if(!strcmp(scene, "local")){
        memset(&g_rxh, 0, sizeof g_rxh);
        return;
    }
    memset(&g_rxh, 0, sizeof g_rxh); g_rxh.on = g_rxh.wifi = 1;
    if(!strcmp(scene, "wifilost")) g_rxh.wifi = 0;   /* receiving, then the Wi-Fi drops (RX_OTHER) */
    g_rxh.r = (receiver_snapshot){ .phase = RECEIVER_SELECTED, .source = RECEIVER_SOURCE_AIRPLAY,
                                   .target = RECEIVER_SOURCE_AIRPLAY, .generation = 1 };
    int wait = !strcmp(scene, "waiting");
    g_rxh.m.transport_valid = !wait;
    g_rxh.m.item_revision = !wait && strcmp(scene, "nometa");
    /* progress scenes: a103 sample 200 ms old at 2:31, the item 10 s old with a trusted 4:04 duration (two reports) */
    int prog = !strncmp(scene, "progress", 8);
    g_rxh.now = 100000;
    if(prog){
        g_rxh.m.transport_state = !strcmp(scene, "progresspaused");
        g_rxh.m.generation = 1; g_rxh.m.session_revision = 1; g_rxh.m.item_revision = 1; g_rxh.m.item_rx_ms = 90000;
        g_rxh.m.dur_rx_ms = 95000; g_rxh.m.dur_seq = 2; g_rxh.m.duration_ms = strcmp(scene, "progressunknown") ? 244000 : 0;
        g_rxh.m.pos_rx_ms = 99800; g_rxh.m.pos_seq = 1; g_rxh.m.pos_item_revision = 1; g_rxh.m.progress_valid = 1;
        g_rxh.m.position_ms = 151000;
    } else g_rxh.m.transport_state = !strcmp(scene, "paused") ? 1 : 0;
    memset(&g_rx_rp, 0, sizeof g_rx_rp); rp_init(&g_rx_rp);
    if(g_rxh.m.item_revision){
        int lng = !strcmp(scene, "long");
        snprintf(g_rxh.m.title, sizeof g_rxh.m.title, "%s", lng ? "A Very Long Title That Cannot Possibly Fit On One Line" : "Glass Harbour");
        snprintf(g_rxh.m.artist, sizeof g_rxh.m.artist, "%s", lng ? "The Extraordinarily Long Named Lanterns Ensemble" : "The Lanterns");
        snprintf(g_rxh.m.album, sizeof g_rxh.m.album, "%s", lng ? "Night Ferry To The Far Side Of The Harbour Deluxe Edition" : "Night Ferry");
    }
    const char *override = getenv("RTL_RECEIVER_TITLE");
    if(override && g_rxh.m.item_revision) {
        snprintf(g_rxh.m.title,sizeof g_rxh.m.title,"%s",override);
        snprintf(g_rxh.m.artist,sizeof g_rxh.m.artist,"%s",getenv("RTL_RECEIVER_ARTIST") ? getenv("RTL_RECEIVER_ARTIST") : override);
        snprintf(g_rxh.m.album,sizeof g_rxh.m.album,"%s",override);
    }
    for(int i = 0; i < 148 * 148; i++) g_rxh.px[i] = 0xff000000u | (uint32_t)(i % 148 + 60) << 16 | (uint32_t)(i / 148 + 40) << 8 | 110u;
    g_rxh.dsc.header = (lv_image_header_t){ .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888, .w = 148, .h = 148, .stride = 592 };
    g_rxh.dsc.data = (const uint8_t *)g_rxh.px; g_rxh.dsc.data_size = sizeof g_rxh.px;
    g_rxh.art = strcmp(scene, "noart") != 0; g_receiver_cover_key.present = g_rxh.art;
    memset(&g_rx_shown_art, 0, sizeof g_rx_shown_art);
}
/* host renders: tap the receiver's Return to Local (the return confirmation opens over the receiving view) */
void ui_host_receiver_exit(void){ ui_receiver_return(); }
#endif

typedef struct {
    lv_obj_t *backdrop;
    lv_obj_t *ring;
    lv_obj_t *cover;
    lv_obj_t *cover_img;
    lv_obj_t *cover_note;
    lv_obj_t *spindle;
    lv_obj_t *btn_fav;
    lv_obj_t *fav_icon;
    lv_obj_t *btn_sleep;
    lv_obj_t *sleep_icon;
    lv_obj_t *btn_mode;
    lv_obj_t *mode_icon;
    lv_obj_t *mode_one;
    lv_obj_t *btn_beam;
    lv_obj_t *beam_icon;
    lv_obj_t *title;
    lv_obj_t *artist;
    lv_obj_t *album;
    lv_obj_t *album_pos;
    lv_obj_t *btn_prev;
    lv_obj_t *btn_pp;
    lv_obj_t *btn_next;
    lv_obj_t *t_elapsed;
    lv_obj_t *t_remain;
} np_view_t;

static void sample_seek_line(lv_obj_t *bar){
    if(!bar) return;
    lv_bar_set_range(bar, 0, 1000);
    lv_bar_set_value(bar, 500, LV_ANIM_OFF);
}

static void np_widgets_create(lv_obj_t *scr, np_view_t *view, bool sample)
{
    const theme_engine_t *engine = theme_engine_active();
    lv_color_t accent = ui_current_accent();

    /* full-screen blurred album-art backdrop (created first = behind everything) */
    view->backdrop = lv_image_create(scr);
    lv_obj_set_size(view->backdrop, 360, 360);
    lv_obj_align(view->backdrop, LV_ALIGN_CENTER, 0, 0);
    /* darken the blurred art so foreground text/controls stay readable */
    lv_obj_set_style_image_recolor(view->backdrop, TC(IMAGE_TINT), LV_PART_MAIN);
    lv_obj_set_style_image_recolor_opa(view->backdrop, 150, LV_PART_MAIN);
    lv_obj_add_flag(view->backdrop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(view->backdrop, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    view->ring = lv_arc_create(scr);
    if(!sample) ring = view->ring;
    int diameter = engine ? engine->arc_diameter : theme_trait(THEME_TRAIT_NP_BIG_PLAY) ? 352 : g_ring_d;
    if(!sample) g_ring_d = diameter;
    int ring_width = engine ? engine->arc_width : 6;
    if(engine && !engine->arc_rounded) {
        lv_obj_set_style_arc_rounded(view->ring, false, LV_PART_MAIN);
        lv_obj_set_style_arc_rounded(view->ring, false, LV_PART_INDICATOR);
    }
    lv_obj_set_size(view->ring, diameter, diameter);
    lv_obj_align(view->ring, LV_ALIGN_CENTER, 0, 0);
    lv_arc_set_range(view->ring, 0, 1000);
    lv_arc_set_value(view->ring, 0);
    lv_arc_set_bg_angles(view->ring, 0, ARC_SWEEP);
    lv_arc_set_rotation(view->ring, ARC_ROT);
    lv_arc_set_mode(view->ring, LV_ARC_MODE_NORMAL);
    lv_obj_set_style_arc_width(view->ring, ring_width, LV_PART_MAIN);
    lv_obj_set_style_arc_color(view->ring, engine ? theme_engine_ink(engine->arc_track, accent) : TC(CONTROL_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(view->ring, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_width(view->ring, ring_width, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(view->ring, engine ? theme_engine_ink(engine->arc_fill, accent) : accent, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(view->ring, LV_OPA_COVER, LV_PART_INDICATOR);
    /* draggable seek: a small knob thumb + scrub handler */
    lv_obj_set_style_bg_color(view->ring, TC(CONTROL_KNOB), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(view->ring, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_pad_all(view->ring, engine ? engine->arc_knob_pad : 5, LV_PART_KNOB);
    lv_obj_clear_flag(view->ring, LV_OBJ_FLAG_SCROLLABLE);
    /* display-only: seek is driven by the NP recognizer (ui_np_seek_*) fed from
     * main.c's raw touch loop, so nav swipes / drawer pulls never grab the arc */
    lv_obj_clear_flag(view->ring, LV_OBJ_FLAG_CLICKABLE);
#ifdef DISKOS_HOST
    if(theme_trait(THEME_TRAIT_MATRIX_CLOCK)) some_ring_create(scr);
    if(!engine && hifi_np_active()) kit_bezel_create(scr, &g_hifi_ticks, TC(DOT_GRID));
#endif
    if(engine && (engine->bezel_progress || engine->dotted_progress)) theme_engine_progress_create(view->ring);

    view->cover = lv_obj_create(scr);
    lv_obj_remove_style_all(view->cover);
    lv_obj_set_size(view->cover, COVER_D, COVER_D);
    lv_obj_align(view->cover, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_set_style_radius(view->cover, engine ? engine->cover_radius : 14, LV_PART_MAIN);
    lv_obj_set_style_clip_corner(view->cover, true, LV_PART_MAIN);
    lv_obj_set_style_bg_color(view->cover, TC(ART_PLACEHOLDER), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(view->cover, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(view->cover, engine ? engine->cover_border_width : 0, LV_PART_MAIN);
    if(engine && engine->cover_border_width)
        lv_obj_set_style_border_color(view->cover, theme_engine_ink(engine->cover_border_role, accent), LV_PART_MAIN);
    lv_obj_clear_flag(view->cover, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(view->cover, LV_OBJ_FLAG_CLICKABLE);   /* tap art -> Song Info */
    lv_obj_add_event_cb(view->cover, cover_click_cb, LV_EVENT_PRESSED, NULL);
    ui_on(view->cover, cover_click_cb, LV_EVENT_CLICKED, NULL, "ui.cover", UI_DECORATIVE);   /* tap only guards against a seek */

    view->cover_img = lv_image_create(view->cover);
    lv_obj_set_size(view->cover_img, COVER_D, COVER_D);
    lv_obj_center(view->cover_img);
    /* CENTER (not STRETCH): the BMP is already COVER_D, and STRETCH forces the
     * pivot to (0,0) which would break the vinyl spin. Pivot at centre. */
    lv_image_set_inner_align(view->cover_img, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_pivot(view->cover_img, COVER_D/2, COVER_D/2);
    lv_obj_add_flag(view->cover_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(view->cover_img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    view->cover_note = lv_label_create(view->cover);
    style_text(view->cover_note, TF(UI_28), TC(TEXT_PRIMARY));
    lv_label_set_text(view->cover_note, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_opa(view->cover_note, LV_OPA_90, LV_PART_MAIN);
    lv_obj_center(view->cover_note);
    lv_obj_clear_flag(view->cover_note, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    theme_kit()->np_cover_state(view->cover, view->cover_note, true, false);

    /* vinyl centre label: accent disc with a small spindle hole, on top of the
     * art. Shown only in Vinyl style. */
    /* A round record draws its label outside the clip, once over both masked halves. */
    view->spindle = lv_obj_create(theme_kit()->square_vinyl ? view->cover : scr);
    if(theme_kit()->square_vinyl) kit_tag(view->spindle, KIT_CARD);
    else kit_keep(view->spindle);
    lv_obj_remove_style_all(view->spindle);
    lv_obj_set_size(view->spindle, 34, 34);
    lv_obj_center(view->spindle);
    lv_obj_set_style_radius(view->spindle, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(view->spindle, accent, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(view->spindle, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(view->spindle, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *hole = lv_obj_create(view->spindle);
    if(!theme_kit()->square_vinyl) kit_keep(hole);
    lv_obj_remove_style_all(hole);
    lv_obj_set_size(hole, 8, 8);
    lv_obj_clear_flag(hole, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(hole);
    lv_obj_set_style_radius(hole, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(hole, TC(CANVAS), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(hole, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(view->spindle, LV_OBJ_FLAG_HIDDEN);

    /* The Playback (tuning) and Options menus moved off this screen - they're
     * reached by a right-edge swipe (-> SCR_NPHUB); back is a left-edge swipe.
     * The seek ring fills the screen, so the ring previews a seek anywhere you
     * drag, but the actual seek is only COMMITTED on release if the gesture
     * wasn't a deliberate edge swipe (see ui_seek_commit/ui_seek_cancel, driven
     * by the main loop). So seek works everywhere except a bezel-edge flick. */

    /* Favorites heart - upper-right, just outside the cover's right edge */
    view->btn_fav = lv_button_create(scr);
    lv_obj_remove_style_all(view->btn_fav);
    lv_obj_set_size(view->btn_fav, 44, 44);
    lv_obj_align(view->btn_fav, LV_ALIGN_TOP_MID, 118, 126);
    lv_obj_add_flag(view->btn_fav, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(view->btn_fav, fav_click_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(view->btn_fav, fav_click_cb, LV_EVENT_PRESS_LOST, NULL);
    ui_on(view->btn_fav, fav_click_cb, LV_EVENT_CLICKED, NULL, "ui.fav", UI_CORE);
    view->fav_icon = lv_label_create(view->btn_fav);
    lv_obj_set_style_text_font(view->fav_icon, TF(ICON_28), LV_PART_MAIN);
    lv_obj_set_style_text_color(view->fav_icon, TC(TEXT_MUTED), LV_PART_MAIN);
    lv_label_set_text(view->fav_icon, HEART_OUTLINE);
    lv_obj_center(view->fav_icon);
    lv_obj_add_flag(view->btn_fav, LV_OBJ_FLAG_HIDDEN);   /* shown once a track loads */

    /* Audiobook sleep-timer moon - occupies the heart slot for books (heart is hidden for them). */
    view->btn_sleep = lv_button_create(scr);
    lv_obj_remove_style_all(view->btn_sleep);
    lv_obj_set_size(view->btn_sleep, 44, 44);
    lv_obj_align(view->btn_sleep, LV_ALIGN_TOP_MID, 118, 126);
    lv_obj_add_flag(view->btn_sleep, LV_OBJ_FLAG_CLICKABLE);
    ui_on(view->btn_sleep, sleep_click_cb, LV_EVENT_CLICKED, NULL, "ui.sleep", UI_CORE);
    view->sleep_icon = lv_label_create(view->btn_sleep);
    lv_obj_set_style_text_font(view->sleep_icon, TF(ICON_28), LV_PART_MAIN);
    lv_obj_set_style_text_color(view->sleep_icon, TC(TEXT_MUTED), LV_PART_MAIN);
    lv_label_set_text(view->sleep_icon, MOON_ICON);
    lv_obj_center(view->sleep_icon);
    lv_obj_add_flag(view->btn_sleep, LV_OBJ_FLAG_HIDDEN);   /* shown only for audiobooks */

    /* Play-mode toggle - left side, mirrors the heart */
    view->btn_mode = lv_button_create(scr);
    lv_obj_remove_style_all(view->btn_mode);
    lv_obj_set_size(view->btn_mode, 44, 44);
    lv_obj_align(view->btn_mode, LV_ALIGN_TOP_MID, -118, 126);
    lv_obj_add_flag(view->btn_mode, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(view->btn_mode, mode_click_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(view->btn_mode, mode_click_cb, LV_EVENT_PRESS_LOST, NULL);
    ui_on(view->btn_mode, mode_click_cb, LV_EVENT_CLICKED, NULL, "ui.mode", UI_CORE);
    view->mode_icon = lv_label_create(view->btn_mode);
    lv_obj_set_style_text_font(view->mode_icon, TF(ICON_28), LV_PART_MAIN);
    lv_label_set_text(view->mode_icon, MODE_ARROW);
    lv_obj_center(view->mode_icon);
    view->mode_one = lv_label_create(view->btn_mode);
    lv_obj_set_style_text_font(view->mode_one, TF(UI_10), LV_PART_MAIN);
    lv_obj_set_style_text_color(view->mode_one, TC(TEXT_PRIMARY), LV_PART_MAIN);
    lv_label_set_text(view->mode_one, "1");
    lv_obj_center(view->mode_one);   /* sits between the loop arrows */
    lv_obj_add_flag(view->mode_one, LV_OBJ_FLAG_HIDDEN);
    if(sample) lv_obj_set_style_text_color(view->mode_icon, TC(TEXT_MUTED), 0);
    else {
        btn_mode = view->btn_mode;
        mode_icon = view->mode_icon;
        mode_one = view->mode_one;
        mode_refresh(cfg_get_int("work_mode", 0));
    }

    /* Beam button - right column under the heart (r3 frame 1); a 44 px box, the glyph is the custom Beam icon */
    view->btn_beam = lv_button_create(scr);
    lv_obj_remove_style_all(view->btn_beam);
    lv_obj_set_size(view->btn_beam, 44, 44);
    lv_obj_align(view->btn_beam, LV_ALIGN_TOP_MID, 118, 170);
    lv_obj_add_flag(view->btn_beam, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(view->btn_beam, beam_click_cb, LV_EVENT_PRESSED, NULL);
    ui_on(view->btn_beam, beam_click_cb, LV_EVENT_CLICKED, NULL, "ui.beam", UI_CORE);
    view->beam_icon = lv_label_create(view->btn_beam);
    lv_obj_set_style_text_font(view->beam_icon, TF(ICON_28), LV_PART_MAIN);
    lv_obj_set_style_text_color(view->beam_icon, TC(TEXT_MUTED), LV_PART_MAIN);
    lv_label_set_text(view->beam_icon, BEAM_GLYPH);
    lv_obj_center(view->beam_icon);

    view->title = indic_label_create(scr);
    if(!sample) g_title_scroll_mode = LV_LABEL_LONG_CLIP;
    lv_obj_set_width(view->title, 260);
    style_text(view->title, engine ? theme_engine_font(engine->np_title) : TF(USER_20), TC(TEXT_PRIMARY));
    if(engine) lv_obj_set_style_text_letter_space(view->title, engine->np_tracking, 0);
    lv_label_set_long_mode(view->title, sample ? LV_LABEL_LONG_CLIP : LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(view->title, tr("No Track"));
    lv_obj_align(view->title, LV_ALIGN_TOP_MID, 0, engine ? engine->rows_y[0] : 198);

    view->artist = indic_label_create(scr);
    lv_obj_set_width(view->artist, 238);
    style_text(view->artist, TF(USER_16), TC(TEXT_SECONDARY));
    theme_label_one_line(view->artist);
    lv_label_set_text(view->artist, "");
    lv_obj_align(view->artist, LV_ALIGN_TOP_MID, 0, engine ? engine->rows_y[1] : 226);

    view->album = indic_label_create(scr);
    lv_obj_set_width(view->album, 218);
    style_text(view->album, TF(USER_14), TC(TEXT_MUTED));
    theme_label_one_line(view->album);
    lv_label_set_text(view->album, "");
    lv_obj_align(view->album, LV_ALIGN_TOP_MID, 0, engine ? engine->rows_y[2] : 246);

    view->album_pos = lv_label_create(scr);
    style_text(view->album_pos, TF(USER_14), TC(TEXT_MUTED));
    theme_label_one_line(view->album_pos);
    lv_label_set_text(view->album_pos, "");
    lv_obj_add_flag(view->album_pos, LV_OBJ_FLAG_HIDDEN);

    int transport_dx = engine ? engine->transport_dx : 60, transport_y = engine ? engine->transport_y : 284;
    lv_color_t transport_ink = engine ? theme_engine_ink(engine->transport_role, accent) : TC(TEXT_MUTED);
    view->btn_prev = lv_label_create(scr);
    style_text(view->btn_prev, TF(UI_28), transport_ink);
    lv_label_set_text(view->btn_prev, LV_SYMBOL_PREV);
    lv_obj_align(view->btn_prev, LV_ALIGN_TOP_MID, -transport_dx, transport_y);

    view->btn_pp = lv_label_create(scr);
    style_text(view->btn_pp, engine ? theme_engine_font(engine->np_play) : TF(UI_32),
               engine ? theme_engine_ink(engine->play_role, accent) : accent);
    ui_pp_glyph(view->btn_pp, 0);
    lv_obj_align(view->btn_pp, LV_ALIGN_TOP_MID, 0, 280);

    view->btn_next = lv_label_create(scr);
    style_text(view->btn_next, TF(UI_28), transport_ink);
    lv_label_set_text(view->btn_next, LV_SYMBOL_NEXT);
    lv_obj_align(view->btn_next, LV_ALIGN_TOP_MID, transport_dx, transport_y);

#ifdef DISKOS_HOST
    if(theme_trait(THEME_TRAIT_NP_BIG_PLAY)){
        /* assets/reference/something/nowplaying_dark.png: dot-matrix title, a filled accent play circle */
        style_text(view->title, TF(HEADER), TC(TEXT_PRIMARY));
        lv_obj_align(view->title, LV_ALIGN_TOP_MID, 0, 194);   /* the taller dot face: tighter text block */
        lv_obj_align(view->artist, LV_ALIGN_TOP_MID, 0, 224);
        lv_obj_align(view->album, LV_ALIGN_TOP_MID, 0, 242);
        lv_obj_set_size(view->btn_pp, 52, 52);
        kit_disc_face(view->btn_pp, view->btn_pp, accent, TC(ON_ACCENT));
        lv_obj_set_style_text_align(view->btn_pp, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(view->btn_pp, 9, 0);
        lv_obj_align(view->btn_pp, LV_ALIGN_TOP_MID, 0, 264);   /* clear of the album line, above the times */
        lv_obj_set_style_text_color(view->btn_prev, TC(TEXT_PRIMARY), 0);
        lv_obj_set_style_text_color(view->btn_next, TC(TEXT_PRIMARY), 0);
        lv_obj_align(view->btn_prev, LV_ALIGN_TOP_MID, -70, 274);
        lv_obj_align(view->btn_next, LV_ALIGN_TOP_MID, 70, 274);
    }
#endif
    make_clickable(view->btn_prev, "0201000C0002");
    make_clickable(view->btn_pp,   "0201000C0000");
    make_clickable(view->btn_next, "0201000C0001");

    /* Times sit as a centered pair below the transport buttons, inside the
     * arc's bottom gap so they never clash with the green progress fill. */
    view->t_elapsed = lv_label_create(scr);
    lv_obj_set_width(view->t_elapsed, 80);   /* fits -999:59:59 at Montserrat 14 */
    style_text(view->t_elapsed, TF(UI_14), TC(TEXT_MUTED));
    lv_label_set_text(view->t_elapsed, "0:00");
    lv_obj_align(view->t_elapsed, LV_ALIGN_TOP_MID, -46, 318);

    lv_obj_t *t_sep = lv_label_create(scr);
    style_text(t_sep, TF(UI_14), TC(TEXT_SEPARATOR));
    lv_label_set_text(t_sep, "/");
    lv_obj_align(t_sep, LV_ALIGN_TOP_MID, 0, 318);

    view->t_remain = lv_label_create(scr);
    lv_obj_set_width(view->t_remain, 80);   /* fits -999:59:59 at Montserrat 14 */
    style_text(view->t_remain, TF(UI_14), TC(TEXT_MUTED));
    lv_label_set_text(view->t_remain, "0:00");
    lv_obj_align(view->t_remain, LV_ALIGN_TOP_MID, 46, 318);

    /* page dots - Now Playing is the left page, the hub (right swipe) the right */
    lv_obj_t *dots[2];
    for(int i=0;i<2;i++){
        lv_obj_t *dot = dots[i] = lv_obj_create(scr);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 7, 7);
        lv_obj_align(dot, LV_ALIGN_BOTTOM_MID, i==0 ? -8 : 8, -14);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, (i==0 ? TC(PAGE_DOT_ACTIVE) : TC(PAGE_DOT_DIM)), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, i==0 ? LV_OPA_COVER : LV_OPA_60, LV_PART_MAIN);
    }

    if(theme_kit()->nowplaying){                   /* the active theme lays Now Playing out its own way */
        np_parts_t np = { scr, view->backdrop, view->ring, view->cover, view->cover_img, view->cover_note, view->btn_fav, view->fav_icon, view->btn_sleep, view->sleep_icon,
                          view->btn_mode, view->mode_icon, view->mode_one, view->title, view->artist, view->album, view->btn_prev, view->btn_pp, view->btn_next, view->t_elapsed,
                          t_sep, view->t_remain, { dots[0], dots[1] }, view->album_pos, view->btn_beam, sample ? sample_seek_line : ui_np_seek_line };
        theme_kit()->nowplaying(&np);
    }
}

void ui_theme_np_sample(lv_obj_t *root){
    if(theme_screen_plain(THEME_PLAIN_NOWPLAYING)) theme_screen_solid(root);
    np_view_t view;
    np_widgets_create(root, &view, true);
    lv_label_set_text(view.title, "Glass Harbour");
    lv_label_set_text(view.artist, "The Lanterns");
    lv_label_set_text(view.t_elapsed, "2:01");
    lv_label_set_text(view.t_remain, "-2:01");
    lv_obj_remove_flag(view.btn_fav, LV_OBJ_FLAG_HIDDEN);
    ui_pp_glyph(view.btn_pp, 1);
    if(theme_kit()->np_state) theme_kit()->np_state(view.title, 1, 1);
    indic_stack_fit(view.title, view.artist, view.album);
    const theme_engine_t *engine = theme_engine_active();
    if(engine->segmented_progress || engine->bezel_progress || engine->dotted_progress)
        theme_engine_progress_update(view.ring, 500);
    else lv_arc_set_value(view.ring, 500);
    kit_pass(root);
}

void ui_create(lv_obj_t *root)
{
    memset(g_np_control, 0, sizeof g_np_control);
    lv_obj_t *scr = root;
    const theme_engine_t *engine = theme_engine_active();
    if(engine) g_np_backdrop_on = engine->np_backdrop && !engine->np_key_value;
    if(theme_screen_plain(THEME_PLAIN_NOWPLAYING)) theme_screen_solid(scr);   /* the theme draws Now Playing plain */

    ui_fonts_init();
    lin_lut_init();   /* seed the OKLab sRGB LUT once, up front: dynamic accent compute
                       * (art worker) needs it whether or not the prewarm ever runs. */
    /* settings_apply_startup() ran before us and already loaded g_accent_mode/g_accent_color
     * from cfg, so honor a saved STATIC accent here - otherwise Home/Saver (created right
     * after, and now reading the live accent) would paint the default until the first
     * ui_update() corrected them. Dynamic mode keeps the default until an album accent lands. */
    accent = (g_accent_mode == 1) ? theme_accent_from_rgb(g_accent_color) : TC(ACCENT_PRIMARY);
    last_path[0] = '\0';
    last_art_key[0] = '\0';
    want_art_key[0] = '\0';
    last_seed_a[0] = '\0';
    last_seed_b[0] = '\0';
    cover_src[0] = '\0';
    cover_valid = 0;
    coverdsc_valid = 0;
    thumb_src[0] = '\0';
    thumb_valid = 0;
    backdrop_valid = 0;
    displayed_idx = 0;
    shown_progress = 0;
    g_seek_shown = 0;

    lv_obj_clean(scr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, TC(CANVAS), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);

    backdrop_src[0] = '\0';
    np_view_t view;
    np_widgets_create(scr, &view, false);
    backdrop = view.backdrop;
    ring = view.ring;
    cover = view.cover;
    cover_img = view.cover_img;
    cover_note = view.cover_note;
    spindle = view.spindle;
    btn_fav = view.btn_fav;
    fav_icon = view.fav_icon;
    btn_sleep = view.btn_sleep;
    sleep_icon = view.sleep_icon;
    btn_mode = view.btn_mode;
    mode_icon = view.mode_icon;
    mode_one = view.mode_one;
    btn_beam = view.btn_beam;
    beam_icon = view.beam_icon;
    title = view.title;
    artist = view.artist;
    album = view.album;
    album_pos = view.album_pos;
    btn_prev = view.btn_prev;
    btn_pp = view.btn_pp;
    btn_next = view.btn_next;
    t_elapsed = view.t_elapsed;
    t_remain = view.t_remain;
    g_album_hid = lv_obj_has_flag(album, LV_OBJ_FLAG_HIDDEN);   /* a theme that hides the album line shows it only while beaming */

    /* ---- full-screen album-art overlay (hidden until the cover is tapped) ---- */
    fsart_on = fsart_fading = 0;
    fsart = lv_obj_create(scr);
    lv_obj_remove_style_all(fsart);
    lv_obj_set_size(fsart, 360, 360);
    lv_obj_set_pos(fsart, 0, 0);
    lv_obj_set_style_bg_color(fsart, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(fsart, LV_OPA_COVER, 0);
    lv_obj_add_flag(fsart, LV_OBJ_FLAG_CLICKABLE);          /* tap anywhere -> close */
    lv_obj_clear_flag(fsart, LV_OBJ_FLAG_SCROLLABLE);
    ui_on(fsart, fsart_click_cb, LV_EVENT_CLICKED, NULL, "ui.fsart", UI_CORE);
    lv_obj_add_flag(fsart, LV_OBJ_FLAG_HIDDEN);
    /* the theme pass must not restyle the overlay: a theme's container border (1 px Terminal, 2 px Zine) inset the
     * picture and drew a line where the square meets the round glass */
    kit_isolate(fsart);

    fsart_img = lv_image_create(fsart);                    /* the 364px stock cover, centred (bezel crops) */
    lv_obj_center(fsart_img);
    lv_obj_clear_flag(fsart_img, LV_OBJ_FLAG_CLICKABLE);

    /* bottom scrim so title/artist stay legible over any cover */
    lv_obj_t *scrim = lv_obj_create(fsart);
    lv_obj_remove_style_all(scrim);
    lv_obj_set_size(scrim, 360, 130);
    lv_obj_align(scrim, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(scrim, TC(SCRIM), 0);
    lv_obj_set_style_bg_grad_color(scrim, TC(SCRIM), 0);
    lv_obj_set_style_bg_grad_dir(scrim, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_opa(scrim, LV_OPA_TRANSP, 0);  /* transparent at top */
    lv_obj_set_style_bg_grad_opa(scrim, LV_OPA_80, 0);      /* darker at the bottom */
    lv_obj_set_style_bg_opa(scrim, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scrim, LV_OBJ_FLAG_CLICKABLE);

    fsart_title = indic_label_create(fsart);
    lv_obj_set_width(fsart_title, 240);   /* round-screen chord at y~310 is ~249px wide; 300 overran the bezel */
    style_text(fsart_title, TF(USER_20), TC(TEXT_PRIMARY));
    lv_obj_set_style_text_align(fsart_title, LV_TEXT_ALIGN_CENTER, 0);
    theme_label_one_line(fsart_title);
    lv_obj_align(fsart_title, LV_ALIGN_BOTTOM_MID, 0, -50);
    lv_obj_clear_flag(fsart_title, LV_OBJ_FLAG_CLICKABLE);

    fsart_artist = indic_label_create(fsart);
    lv_obj_set_width(fsart_artist, 176);   /* chord at y~334 is only ~186px wide; 280 was clipped by the bezel */
    style_text(fsart_artist, TF(USER_16), TC(TEXT_SECONDARY));
    lv_obj_set_style_text_align(fsart_artist, LV_TEXT_ALIGN_CENTER, 0);
    theme_label_one_line(fsart_artist);
    lv_obj_align(fsart_artist, LV_ALIGN_BOTTOM_MID, 0, -26);
    lv_obj_clear_flag(fsart_artist, LV_OBJ_FLAG_CLICKABLE);


    apply_accent();
    ui_set_np_style(cfg_get_int("np_style", 0));
    receiver_view_create(scr);
}

void ui_record_play(const track_state_t *st)
{
    if(!st || !st->have_track){ g_stat_path[0] = 0; return; }
    int played = st->state==2 && (playback_source() == PB_SRC_LOCAL || (playback_source() == PB_SRC_CAST && g_cast_played));
    if(played && st->path[0] && strcmp(g_stat_path, st->path) != 0){
        if(!mdb_is_book_path(st->path) && !mdb_record_play(st->path)) return;
        copy_cstr(g_stat_path, sizeof g_stat_path, st->path);
    }
}

void ui_update(const track_state_t *st)
{
    char elapsed_buf[12];   /* room for H:MM:SS (audiobook-length) - mmss now emits hours */
    char remain_core[12];
    char remain_buf[14];    /* "-" + H:MM:SS */
    long dur;
    long pos;
    long remain;
    int32_t progress;

    receiver_view_tick(NULL);
    if(ui_receiver_active()) return;
    np_identity identity = np_identity_of(st);
    if(!np_identity_equal(&g_np_identity, &identity)){
        if(g_seek_cand){ g_seek_blocked = 1; g_seek_on = g_scrubbing = 0; }
        g_seek_hold_until = 0; g_seek_target_ms = -1;
        g_np_identity = identity;
    }
    ui_bookmeta_refresh(st);
    chapters_update(st);
    if(g_sleep_eoc){
        if(book_metadata_ready(st)) lv_obj_remove_state(g_sleep_eoc, LV_STATE_DISABLED);
        else lv_obj_add_state(g_sleep_eoc, LV_STATE_DISABLED);
    }
    const bookmeta_snapshot *meta = ui_bookmeta_snapshot(st);
    g_chaps = meta ? meta->chapters : NULL;
    g_nchaps = meta && meta->state == BOOKMETA_COMPLETE ? meta->result.count : 0;
    int seek_available = !(st && st->have_track && ui_view_is_book(st->path)) || book_metadata_ready(st);
    if(seek_available != g_seek_available){
        g_seek_available = seek_available;
        lv_opa_t opa = seek_available ? LV_OPA_COVER : LV_OPA_40;
        if(g_seek_bar) lv_obj_set_style_opa(g_seek_bar, opa, 0);
        /* Segmented progress is drawn with sibling arcs; the bezel themes use dots/ticks. */
        lv_obj_t *parent = lv_obj_get_parent(ring);
        for(unsigned i = 0; i < lv_obj_get_child_count(parent); i++){
            lv_obj_t *o = lv_obj_get_child(parent, i);
            if(lv_obj_check_type(o, &lv_arc_class)) lv_obj_set_style_opa(o, opa, 0);
        }
#ifdef DISKOS_HOST
        for(int i = 0; i < SOME_RING_DOTS; i++)
            if(g_some_ring_dot[i]) lv_obj_set_style_opa(g_some_ring_dot[i], opa, 0);
#endif
        if(theme_engine_active()) theme_engine_progress_opa(ring, opa);
#ifdef DISKOS_HOST
        else if(hifi_np_active()) kit_bezel_opa(&g_hifi_ticks, opa);
#endif
    }
    mode_refresh(cfg_get_int("work_mode", 0));   /* keep in sync with Tune menu */
    beam_refresh();

    if(st == NULL || !st->have_track) {
        last_path[0] = '\0';
        update_accent_seed(st);   /* no-track -> neutral light grey (resets seed + applies once via the gate) */

        /* the player reports a track whose path this build cannot carry: say so, never keep the previous song */
        set_label_text_changed(title, tr(st && st->path_unavailable ? "Track unavailable" : "No Track"));
        set_label_text_changed(artist, st && st->path_unavailable ? tr("Path too long") : "");
        set_label_text_changed(album, "");
        if(album_pos) set_label_text_changed(album_pos, "");
        album_beam_style(0, 0);
        set_label_text_changed(t_elapsed, "0:00");
        set_label_text_changed(t_remain, "0:00");
        ui_pp_glyph(btn_pp, 0);
        if(theme_kit()->np_state) theme_kit()->np_state(title, 0, 0);
        receiver_art_key receiver; receiver_art_get(&receiver);
        if(!receiver.session) art_request_clear();
        g_np_curpath[0] = '\0'; g_favp_active = 0;   /* no track -> drop any optimistic-favourite hold */
        fav_refresh(0, 0);
        if(btn_sleep) lv_obj_add_flag(btn_sleep, LV_OBJ_FLAG_HIDDEN);   /* no track -> hide the sleep moon too */
        ui_np_close_overlays();   /* no track -> dismiss any open sleep popover */
        g_track_dur = 0;
        set_progress_changed(0);
        return;
    }

    update_cover_for_path(st);   /* first: invalidates stale RAM art on a new album */
    update_accent_seed(st);      /* then: art-accent if THIS track's cover is ready, else text-hash */

    int metadata_changed = set_label_text_changed(title, ipc_display_title(st)[0] ? ipc_display_title(st) : tr("Untitled"));
    metadata_changed |= set_label_text_changed(artist, st->artist[0] ? st->artist : "");
    /* keep the full-screen art view fresh while it's open: text every update, image only on a
     * genuine track change (a PNG decode is too costly to do every position tick). */
    if(fsart_on){
        fsart_refresh_text();
        if(fsart_source != playback_source() || strcmp(fsart_path, st->path) != 0){ copy_cstr(fsart_path, sizeof fsart_path, st->path); fsart_reload_img(); }
    }
    /* Secondary line. For a BOOK it shows the current chapter (an album tag is meaningless for an
     * audiobook, and the all-songs queue position is noise); for music it's the album, carrying the
     * track position as "Album [U+00B7] N/M". */
    {
        char ab[240];
        char suffix[sizeof st->playing_num + sizeof "  \xC2\xB7  "] = "";
        int pos_own_line = album_pos && !lv_obj_has_flag(album_pos, LV_OBJ_FLAG_HIDDEN);
        const char *pos_text = "";
        int beaming = cast_ui_status(ab, sizeof ab);
        if(beaming){}                                  /* 17b, decision 86: while beaming the line says where the sound goes ("Beaming to X" / "Paused - X"), in place of the album */
        else if(!book_meta_line(st, ab, sizeof ab)){   /* not a book -> album + position */
            const char *alb = st->album;
            pos_text = st->playing_num;
            if(pos_own_line){                                                              /* Album, then N/M below */
                snprintf(ab, sizeof ab, "%s", alb);
            } else if(alb[0] && st->playing_num[0]){
                snprintf(suffix, sizeof suffix, "  \xC2\xB7  %s", st->playing_num);
                snprintf(ab, sizeof ab, "%s%s", alb, suffix);
            } else if(alb[0])
                snprintf(ab, sizeof ab, "%s", alb);                                         /* Album */
            else if(st->playing_num[0]){
                const char *sl = strchr(st->playing_num, '/');
                if(sl && sl[1]) snprintf(ab, sizeof ab, "%.*s / %s", (int)(sl - st->playing_num), st->playing_num, sl + 1);  /* 3 / 19 */
                else            snprintf(ab, sizeof ab, "%s", st->playing_num);
            } else ab[0] = '\0';
        }
        if(ui_label_input_changed(album, ab)){
            if(!pos_own_line && pos_text[0] && !g_album_hid)
                album_fit_queue(ab, sizeof ab, st->album, suffix, pos_text);
            lv_label_set_text(album, ab);
            metadata_changed = 1;
        }
        album_beam_style(beaming, ui_view_is_book(st->path));
        if(pos_own_line) album_queue_position(pos_text);
    }
    if (metadata_changed) {
        bool strip_above_title = g_album_hid &&
            lv_obj_get_style_align(album, LV_PART_MAIN) == LV_ALIGN_TOP_MID &&
            lv_obj_get_style_align(title, LV_PART_MAIN) == LV_ALIGN_TOP_MID &&
            lv_obj_get_style_y(album, LV_PART_MAIN) < lv_obj_get_style_y(title, LV_PART_MAIN);
        if (strip_above_title)
            indic_stack_fit(album, title, artist);
        else
            indic_stack_fit(title, artist, album);
    }
    /* honour an optimistic-favourite hold so a1 position frames don't bounce the heart back */
    snprintf(g_np_curpath, sizeof g_np_curpath, "%s", st->path);
    int fav_show = st->is_favorite;
    if(g_favp_active){
        if(strcmp(g_favp_path, st->path) != 0)          g_favp_active = 0;   /* different track -> drop hold */
        else if(st->is_favorite == g_favp_val)          g_favp_active = 0;   /* player confirmed the value */
        else if(lv_tick_elaps(g_favp_set) > 4000)       g_favp_active = 0;   /* no confirm in 4s -> give up */
        else                                            fav_show = g_favp_val;
    }
    fav_refresh(fav_show, 1);

    /* Audiobook transport: -15/+30 skips instead of track prev/next, and no shuffle or favourite
     * (they make no sense for a book; the freed space is reserved for the sleep control later). */
    {
        int is_book = ui_view_is_book(st->path);
        np_transport_glyphs(is_book);
        if(is_book){
            lv_obj_add_flag(btn_fav, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(btn_mode, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(btn_sleep, LV_OBJ_FLAG_HIDDEN);   /* moon replaces the heart for books */
            int armed = ui_sleep_state(NULL);                   /* accent the moon while a timer is set */
            lv_obj_set_style_text_color(sleep_icon, armed ? accent : TC(TEXT_MUTED), LV_PART_MAIN);
        } else {
            lv_obj_remove_flag(btn_mode, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(btn_sleep, LV_OBJ_FLAG_HIDDEN);
            ui_np_close_overlays();   /* not a book -> dismiss any open sleep popover (its context is gone) */
        }
    }

    dur = st->duration_ms;
    g_track_dur = dur;
    pos = st->position_ms;
    if(dur < 0) dur = 0;
    if(pos < 0) pos = 0;
    if(g_ret_until){
        if((int32_t)(lv_tick_get() - g_ret_until) >= 0) g_ret_until = 0;
        else if(!strcmp(st->path, g_ret_path)){
            if(pos + 3000 < g_ret_ms) pos = g_ret_ms; else g_ret_until = 0;
        }
    }
    if(dur > 0 && pos > dur) pos = dur;

    /* Seek/progress window: a book's ring + times track the CURRENT CHAPTER (the whole-book
     * ring is unusable - 1 degree can be minutes on a long book). Music uses the whole track. */
    if(!book_chapter_window(st, &g_seek_lo, &g_seek_hi)){ g_seek_lo = 0; g_seek_hi = dur; }
    long span = g_seek_hi - g_seek_lo;
    long rel  = pos - g_seek_lo;
    if(rel < 0) rel = 0;
    if(span > 0 && rel > span) rel = span;

    progress = (span > 0) ? (int32_t)(((long long)rel * 1000LL) / (long long)span) : 0;

    /* seek echo-suppression: while the post-seek hold is active and the player
     * is still streaming a stale (far-from-target) position, keep the arc and
     * times pinned at the seeked target instead of snapping back. */
    if(g_seek_hold_until) {
        long d = pos - g_seek_target_ms; if(d < 0) d = -d;   /* ABSOLUTE ms gap - unaffected by a chapter-window flip at a seek-to-boundary */
        if(lv_tick_get() < g_seek_hold_until && d > 3000) {
            ui_pp_glyph(btn_pp, ui_pp_icon_playing(st->state == 2));
            if(theme_kit()->np_state) theme_kit()->np_state(title, ui_pp_icon_playing(st->state == 2), 1);   /* keep the words with the glyph */
            return;   /* ignore this stale echo */
        }
        g_seek_hold_until = 0; g_seek_target_ms = -1;   /* caught up or window lapsed */
    }

    if(!g_scrubbing){
        mmss(rel, elapsed_buf, sizeof(elapsed_buf));   /* elapsed within the window (chapter for a book) */
        set_label_text_changed(t_elapsed, elapsed_buf);

        if(span > 0) {
            remain = span - rel;
            if(remain < 0) remain = 0;
            mmss(remain, remain_core, sizeof(remain_core));
            snprintf(remain_buf, sizeof(remain_buf), "-%s", remain_core);
        } else {
            snprintf(remain_buf, sizeof(remain_buf), "0:00");
        }
        set_label_text_changed(t_remain, remain_buf);
        set_progress_changed(progress);
    }

    ui_pp_glyph(btn_pp, ui_pp_icon_playing(st->state == 2));
    if(theme_kit()->np_state) theme_kit()->np_state(title, ui_pp_icon_playing(st->state == 2), 1);
}

/* ---- volume overlay: a draggable arc on lv_layer_top (shows over any screen).
 * It appears on a hardware-volume change (a714) and is also touch-adjustable -
 * dragging the arc calls ui_set_volume() so you can set the level on-screen
 * instead of hammering the buttons (which double-press into next/prev). */
static lv_obj_t *g_vol_panel, *g_vol_arc, *g_vol_num;
static lv_timer_t *g_vol_timer;
static int g_vol_suppress;   /* 1 while we set the arc programmatically (no echo loop) */
static uint32_t g_vol_last_send;  /* throttle: tick of the last 0715 we sent */
static lv_obj_t *g_vol_target;
static int g_vol_pending;         /* 1 if a value changed but was throttled (commit on release) */
static int g_vol_sent = -1;       /* the local level the dial last sent this drag (-1 none): a finger held past Max
                                   * Volume keeps producing the same clamped level, sent once */
static void vol_target_set(const char *target);
/* Local: the dial sits at a Max Volume below the full scale (the arc already says "full" at 120). */
static int vol_at_cap(int v){ int cap = ui_volume_cap(); return cap >= 0 && cap < VOL_MAX && v >= cap; }
static void vol_hide_cb(lv_timer_t *t){
    lv_timer_pause(t);
    if(g_vol_arc && lv_obj_has_state(g_vol_arc, LV_STATE_PRESSED)) return;
    if(g_vol_panel) lv_obj_add_flag(g_vol_panel, LV_OBJ_FLAG_HIDDEN);
}
static void vol_arc_reset_cb(lv_event_t *e){
    lv_arc_t *arc = (lv_arc_t *)lv_event_get_current_target(e);
    arc->dragging = false;
    g_vol_pending = 0;
    g_vol_sent = -1;
    if(g_vol_timer){
        lv_timer_reset(g_vol_timer);
        lv_timer_resume(g_vol_timer);
    }
}

void ui_volume_cancel_touch(lv_indev_t *in){
    if(!in || !g_vol_arc || in->pointer.act_obj != g_vol_arc) return;
    lv_indev_reset(in, g_vol_arc);
    lv_indev_wait_release(in);
}
/* Throttle volume commits to <=1 per 120ms while dragging (the arc fires
 * VALUE_CHANGED every step - sending each one hammers the player). The on-screen
 * Local number tracks the finger; remote number shows the reported receiver
 * level. The final value is always committed on RELEASED. */
static void vol_arc_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if(g_vol_suppress) return;                       /* programmatic update, ignore */
    int ended = code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST;
    if(ended && g_vol_timer){
        lv_timer_reset(g_vol_timer);
        lv_timer_resume(g_vol_timer);
    }
    int v = lv_arc_get_value(g_vol_arc);
    char b[12];
    int remote = playback_source() != PB_SRC_LOCAL;
    if(!remote && !g_vol_pending && ended){
        g_vol_sent = -1;   /* a touch that changed nothing: keep the level as reported (even above the limit), send nothing */
        return;
    }
    if(remote){
        int receiver = ui_beam_volume();
        if(receiver < 0) snprintf(b, sizeof b, "--");
        else snprintf(b, sizeof b, "%d%%", receiver);
    }
    else {
        /* Max Volume: the finger never draws or sends a level above the user's limit (the player does not cap 0715) */
        int c = ui_volume_clamp(v);
        if(c != v){ g_vol_suppress = 1; lv_arc_set_value(g_vol_arc, c); g_vol_suppress = 0; v = c; }
        snprintf(b, sizeof b, "%d/%d", v, VOL_MAX);
        vol_target_set(vol_at_cap(v) ? tr("Max Volume reached") : "");
    }
    lv_label_set_text(g_vol_num, b);
    if(code == LV_EVENT_VALUE_CHANGED){
        if(!remote && v == g_vol_sent){
            g_vol_pending = 0;                       /* the level already sent (held at the limit): nothing new */
        } else if(lv_tick_elaps(g_vol_last_send) >= 120){
            int rc = playback_volume(v, ui_set_volume);
            if(rc < 0 && remote) ui_toast("Receiver volume is unavailable");
            g_vol_sent = !remote && rc >= 0 ? v : -1;
            g_vol_last_send = lv_tick_get(); g_vol_pending = 0;
        } else {
            g_vol_pending = 1;                       /* defer to release */
        }
        if(g_vol_timer){ lv_timer_reset(g_vol_timer); lv_timer_resume(g_vol_timer); }
    } else if(ended){
        /* commit the throttled final value on release OR press-lost (LVGL clears
         * LV_STATE_PRESSED on both - without this a deferred value never sends). */
        if(g_vol_pending){
            if(playback_volume(v, ui_set_volume) < 0 && remote) ui_toast("Receiver volume is unavailable");
            g_vol_pending = 0; g_vol_last_send = lv_tick_get();
        }
        g_vol_sent = -1;
        if(remote) ui_show_volume(0);
    }
}
void ui_show_volume(int vol)
{
    int remote = playback_source() != PB_SRC_LOCAL, receiver = remote ? ui_beam_volume() : -1;
    if(remote) vol = receiver < 0 ? 0 : receiver * VOL_MAX / 100;
    if(!g_vol_panel){
        lv_obj_t *top = lv_layer_top();
        /* translucent circular backdrop, centred */
        g_vol_panel = lv_obj_create(top);
        lv_obj_remove_style_all(g_vol_panel);
        lv_obj_set_size(g_vol_panel, 200, 200);
        lv_obj_center(g_vol_panel);
        lv_obj_set_style_radius(g_vol_panel, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(g_vol_panel, TC(CANVAS), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(g_vol_panel, 240, LV_PART_MAIN);   /* 205 let the track title show through and clash
                                                                      * with the level in every theme: now a faint hint */
        lv_obj_clear_flag(g_vol_panel, LV_OBJ_FLAG_SCROLLABLE);
        kit_keep(g_vol_panel);   /* the round volume dial stays round in every theme; its arc and number take the theme */

        g_vol_arc = lv_arc_create(g_vol_panel);
        lv_obj_set_size(g_vol_arc, 184, 184);
        lv_obj_center(g_vol_arc);
        lv_arc_set_rotation(g_vol_arc, 135);
        lv_arc_set_bg_angles(g_vol_arc, 0, 270);
        lv_arc_set_range(g_vol_arc, 0, VOL_MAX);
        lv_obj_set_style_arc_width(g_vol_arc, 10, LV_PART_MAIN);
        lv_obj_set_style_arc_width(g_vol_arc, 10, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(g_vol_arc, TC(CONTROL_TRACK_STRONG), LV_PART_MAIN);
        lv_obj_set_style_arc_color(g_vol_arc, TC(CONTROL_FILL), LV_PART_INDICATOR);
        /* the knob in the theme's accent: unset, it fell back to LVGL's own default (blue in Default dark, red in light) */
        lv_obj_set_style_bg_color(g_vol_arc, TC(ACCENT_PRIMARY), LV_PART_KNOB);
        ui_on(g_vol_arc, vol_arc_cb, LV_EVENT_VALUE_CHANGED, NULL, "ui.vol_arc.value", UI_CORE);
        lv_obj_add_event_cb(g_vol_arc, vol_arc_cb, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(g_vol_arc, vol_arc_cb, LV_EVENT_PRESS_LOST, NULL);
        lv_obj_add_event_cb(g_vol_arc, vol_arc_reset_cb, LV_EVENT_INDEV_RESET, NULL);

        lv_obj_t *spk = lv_label_create(g_vol_panel);
        lv_label_set_text(spk, LV_SYMBOL_VOLUME_MAX);
        lv_obj_align(spk, LV_ALIGN_CENTER, 0, -22);
        lv_obj_set_style_text_color(spk, TC(TEXT_SECONDARY), LV_PART_MAIN);

        g_vol_num = lv_label_create(g_vol_panel);
        lv_obj_align(g_vol_num, LV_ALIGN_CENTER, 0, 10);
        lv_obj_set_style_text_font(g_vol_num, TF(UI_28), LV_PART_MAIN);
        lv_obj_set_style_text_color(g_vol_num, TC(TEXT_PRIMARY), LV_PART_MAIN);

        g_vol_target = lv_label_create(g_vol_panel);
        /* Fit the entire two-line box within the arc's 82 px inner radius, with 4 px clearance. */
        int height = 2 * lv_font_get_line_height(TF(UI_12)) + 2;
        int bottom = 48 + (height + 1) / 2;
        int chord = 2 * (int)sqrt(82 * 82 - bottom * bottom) - 8;
        lv_obj_set_size(g_vol_target, chord, height);
        lv_label_set_long_mode(g_vol_target, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_line_space(g_vol_target, 2, 0);
        lv_obj_set_style_text_align(g_vol_target, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(g_vol_target, TF(UI_12), 0);
        lv_obj_set_style_text_color(g_vol_target, TC(TEXT_SECONDARY), 0);
        lv_obj_align(g_vol_target, LV_ALIGN_CENTER, 0, 48);
        kit_keep(g_vol_target);   /* keep the measured face and line spacing in every theme */

        g_vol_timer = lv_timer_create(vol_hide_cb, 1800, NULL);
        lv_timer_pause(g_vol_timer);
    }
    if(vol < 0) vol = 0;
    if(vol > VOL_MAX) vol = VOL_MAX;
    /* Don't yank the arc out from under an active finger drag: while the arc is
     * pressed, vol_arc_cb already tracks the live value, and a lagging a714 echo
     * would jump it back. Skip the programmatic value/number set in that case. */
    if(!(lv_obj_get_state(g_vol_arc) & LV_STATE_PRESSED)){
        g_vol_suppress = 1;
        lv_arc_set_value(g_vol_arc, vol);
        g_vol_suppress = 0;
        char b[12];
        if(remote){ if(receiver < 0) snprintf(b, sizeof b, "--"); else snprintf(b, sizeof b, "%d%%", receiver); }
        else snprintf(b, sizeof b, "%d/%d", vol, VOL_MAX);
        lv_label_set_text(g_vol_num, b);
    }
    lv_obj_remove_flag(g_vol_panel, LV_OBJ_FLAG_HIDDEN);
    /* Local: the reported level stays truthful (a level set above the limit before it existed is shown as it is);
     * at or above a Max Volume below 120 the small line names the setting that stops the dial. */
    int shown = lv_obj_get_state(g_vol_arc) & LV_STATE_PRESSED ? lv_arc_get_value(g_vol_arc) : vol;
    vol_target_set(remote ? (receiver < 0 ? tr("Volume unavailable") : ui_cast_device()) :
                   vol_at_cap(shown) ? tr("Max Volume reached") : "");
    lv_obj_move_foreground(g_vol_panel);
    lv_timer_reset(g_vol_timer);
    lv_timer_resume(g_vol_timer);
}

/* the dial's small two-line label: the receiver name, "Volume unavailable" or "Max Volume reached" (split to fit) */
static void vol_target_set(const char *target){
    if(!g_vol_target) return;
    char fitted[1024];
    const lv_font_t *font = lv_obj_get_style_text_font(g_vol_target, 0);
    int tracking = lv_obj_get_style_text_letter_space(g_vol_target, 0);
    int room = lv_obj_get_style_width(g_vol_target, 0);
    if(header_width(target, font, tracking) > room &&
       header_split(target, fitted, sizeof fitted, font, tracking, room, 1)) target = fitted;
    if(strcmp(lv_label_get_text(g_vol_target), target)) lv_label_set_text(g_vol_target, target);
}
/* The player's a710 can arrive after the a714 that opened the dial: re-check the "Max Volume reached" line on IPC
 * wake-ups while the local dial is visible, without moving the arc, reopening the panel or extending its timer. */
void ui_refresh_volume_cap(void){
    if(!g_vol_panel || lv_obj_has_flag(g_vol_panel, LV_OBJ_FLAG_HIDDEN) || playback_source() != PB_SRC_LOCAL) return;
    vol_target_set(vol_at_cap(lv_arc_get_value(g_vol_arc)) ? tr("Max Volume reached") : "");
}

void ui_refresh_remote_volume(void){
    if(g_vol_panel && lv_obj_is_valid(g_vol_panel) && !lv_obj_has_flag(g_vol_panel, LV_OBJ_FLAG_HIDDEN) && playback_source() != PB_SRC_LOCAL) ui_show_volume(0);
}

/* Lifecycle gating only. Active receiver transitions continue in darkness. */
void ui_receiver_poll_sync(void){
    if(!g_rx_timer)return;
    receiver_snapshot r;rx_snapshot(&r);
    int active=r.target==RECEIVER_SOURCE_AIRPLAY || r.source==RECEIVER_SOURCE_AIRPLAY ||
        g_rx_return || g_rx_visible || rx_pending();
    if(active){
        /* Preserve the former dark 200-ms observation cadence once settled;
         * transitions keep their 100-ms deadline even with the panel off. */
        lv_timer_set_period(g_rx_timer,ui_screen_backlight_on() || rx_pending() || g_rx_return ? 100 : 200);
        lv_timer_resume(g_rx_timer);
    }else lv_timer_pause(g_rx_timer);
}

/* The volume overlay sits on the top layer and is clickable, but it is a status readout, not a dialog: it must not take a
 * gesture that starts outside it. ui_volume_panel_is names it for screen_dialog_open; ui_volume_hit = it is up under (x,y). */
int ui_volume_panel_is(const lv_obj_t *o){ return o && o == g_vol_panel; }
int ui_volume_hit(int x, int y){
    lv_point_t p = { .x = x, .y = y };
    return g_vol_panel && lv_obj_is_valid(g_vol_panel) && !lv_obj_has_flag(g_vol_panel, LV_OBJ_FLAG_HIDDEN) &&
           lv_obj_hit_test(g_vol_panel, &p);
}
