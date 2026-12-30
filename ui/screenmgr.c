/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "screens.h"
#include "device_names_ui.h"
#include "theme.h"
#include "theme_kit.h"
#include "folderbrowser.h"
#include "custom_picker_ui.h"
#include "custom_saver_overlay.h"
#include "books.h"
#include "anim.h"
#include "frame_clock.h"
#include "touch_scroll.h"
#include "config.h"
#include "power.h"
#include "motion.h"
#include "musicdb.h"
#include "ipc.h"
#include "playback.h"
#include "cast_ui.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void mclock_sync(int backlight_on);
int ui_screen_backlight_on(void);
void ui_np_title_scroll(int visible);

#define SCR_W 360

static lv_obj_t *s_roots[SCR_COUNT];
static lv_obj_t *s_scrim;        /* depth overlay dimming the screen beneath the moving panel */
static lv_obj_t *s_scrim_panel;
static bool s_scrim_strip;       /* the grid supplies its own tint over the covered list */

/* The opaque sliding panel replaces these pixels. Clip only the scrim's main
 * draw; LVGL restores the layer clip before post drawing and siblings. */
static void scrim_clip(lv_event_t *e)
{
    lv_obj_t *o = s_scrim_panel;
    if (!o || (!s_scrim_strip && (lv_obj_get_style_bg_opa(o, 0) != LV_OPA_COVER ||
        lv_obj_get_style_opa_recursive(o, 0) != LV_OPA_COVER ||
        lv_obj_get_style_opa_layered(o, 0) != LV_OPA_COVER ||
        lv_obj_get_style_radius(o, 0) != 0))) return;
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (a.y1 <= layer->_clip_area.y1 && a.y2 >= layer->_clip_area.y2 &&
        a.x2 >= layer->_clip_area.x2 && a.x1 <= layer->_clip_area.x2)
        layer->_clip_area.x2 = a.x1 - 1;
}
static int s_current = SCR_HOME;
static uint64_t s_coverflow_when_covered;
typedef struct {
    bool receiver, book;
    char beam[96];
} hub_view_t;
static hub_view_t s_hub_view;
/* Permanent drawing figures. Keep existing assignments when adding screens. */
static const unsigned char s_figure[SCR_COUNT] = {
    [SCR_HOME] = 1, [SCR_LIBRARY] = 2, [SCR_NOWPLAYING] = 3,
    [SCR_SETTINGS] = 4, [SCR_SEARCH] = 5, [SCR_APPS] = 6,
    [SCR_WEATHER] = 7, [SCR_UPNEXT] = 8, [SCR_LYRICS] = 9,
    [SCR_SONGINFO] = 10, [SCR_NPMENU] = 11, [SCR_NPHUB] = 12,
    [SCR_TUNE] = 13, [SCR_EQ] = 14, [SCR_SAVER] = 15,
    [SCR_FOLDER] = 16, [SCR_ALBUMWALL] = 17, [SCR_PLPICK] = 18,
    [SCR_PLVIEW] = 19, [SCR_BOOKS] = 20, [SCR_CHAPTERS] = 21,
    [SCR_SETTING_DETAIL] = 22, [SCR_SETLIST] = 23, [SCR_QUICK] = 24,
    [SCR_QSCONFIG] = 25, [SCR_COLORPICK] = 26, [SCR_DATETIME] = 27,
    [SCR_WIFI] = 28, [SCR_WIFI_INFO] = 29, [SCR_BT] = 30,
    [SCR_BT_INFO] = 31, [SCR_WORKMODE] = 32, [SCR_LASTFM] = 33,
    [SCR_DEBUG] = 34, [SCR_CASTPICK] = 40, [SCR_CUSTOM_PICKER] = 35, [SCR_CUSTOM_PAGE] = 36,
    [SCR_CUSTOM_OVERLAYS] = 37, [SCR_CUSTOM_FONT] = 38, [SCR_CUSTOM_PREVIEW] = 39, [SCR_DEVICE_NAMES] = 41, [SCR_ADDAPP] = 42, [SCR_APPSTORES] = 43,
};
int screen_figure_number(int which){
    return which >= 0 && which < SCR_COUNT ? s_figure[which] : 0;
}
/* the screens among which the Custom presentation draft lives; leaving them by ANY route (header Back, swipe, Home, drawer, saver) drops it.
 * A plain dim or screen-off without the saver leaves the screen current, so it keeps the draft (slice 17d rule). */
static int custom_area(int s){ return s == SCR_CUSTOM_PAGE || s == SCR_CUSTOM_OVERLAYS || s == SCR_CUSTOM_FONT || s == SCR_CUSTOM_PICKER || s == SCR_CUSTOM_PREVIEW; }
static int s_stack[16];
static int s_sp = 0;
#define PUSH_MS 300   /* entrance (cubic ease-out: covers distance fast, settles gently) */
#define POP_MS  240   /* exit faster than entrance - a premium-motion reflex */
static int s_anim = 1;   /* slide transitions; disabled by /usr/data/anim_off */

static lv_obj_t *screen_make_root(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(root, 0, 0);
    theme_screen_bg(root);   /* canvas colour (+ the theme's dot grid, if it has one) */
    /* full black square; the physical round bezel masks the shape. Clipping to a
     * circle here just exposed the lighter screen behind at the corners. */
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    /* Slide is the only GPU-less-smooth transition (a blit, not a resample). Each root carries a
     * 1px leading-edge hairline so the sliding boundary reads as a card edge. */
    anim_panel_shadow(root);
    return root;
}

/* Reset a root to its rest state (x=0, full opacity, 100% scale) - used by the up-front cleanup and
 * the completion callbacks so a screen left mid-zoom by an interrupt is always normalized. */
static void root_rest(lv_obj_t *o)
{
    lv_obj_set_x(o, 0);
    lv_obj_set_style_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_transform_scale_x(o, 256, 0);
    lv_obj_set_style_transform_scale_y(o, 256, 0);
}


static void show_raw(int which)
{
    if (which < 0 || which >= SCR_COUNT) return;

    for (int i = 0; i < SCR_COUNT; i++) {
        if (s_roots[i]) lv_obj_add_flag(s_roots[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (which == SCR_HOME) apps_prepare_landing();

    if (s_roots[which]) {
        lv_obj_clear_flag(s_roots[which], LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_roots[which]);
    }
    ui_np_title_scroll(ui_screen_backlight_on());
}

/* hide + reset the depth scrim (transition finished or was interrupted). Delete any live scrim
 * fade FIRST: with the anim-cap snap path a fade can still be alive here and would otherwise
 * rewrite the opacity back to 36 after this reset, breaking the hidden-rest invariant. */
static void scrim_off(void)
{
    s_scrim_panel = NULL;
    s_scrim_strip = false;
    if (s_scrim) {
        lv_anim_delete(s_scrim, NULL);
        lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_opa(s_scrim, LV_OPA_TRANSP, 0);
    }
}

static void anim_done_hide(lv_anim_t *a)
{
    lv_obj_t *o = (lv_obj_t *)a->var;
    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    root_rest(o);        /* it faded/scaled out - restore rest state for next time it's shown */
    if (s_current == SCR_HOME && o == s_roots[SCR_APPS]) apps_prepare_landing();
    ui_np_title_scroll(ui_screen_backlight_on());
    scrim_off();
}

/* Forward-push completion: the incoming screen finished sliding in on top, so hide the screen it
 * now fully covers (tracked in s_push_hide). lv_anim_delete never fires a completed-cb, so an
 * interrupted push leaves the stale index unused until the next push overwrites it - and the
 * up-front straggler cleanup hides any covered root in that case. */
static int s_push_hide = -1;
static void anim_done_push(lv_anim_t *a)
{
    (void)a;
    int h = s_push_hide; s_push_hide = -1;
    if (h >= 0 && h < SCR_COUNT && s_roots[h]) {
        lv_obj_add_flag(s_roots[h], LV_OBJ_FLAG_HIDDEN);
        root_rest(s_roots[h]);
        if (s_current == SCR_HOME && h == SCR_APPS) apps_prepare_landing();
    }
    ui_np_title_scroll(ui_screen_backlight_on());
    scrim_off();
}

/* Leave hooks also run for entries discarded by a history unwind. */
static void screen_leave(int from, int to)
{
    /* Any screen change dismisses transient lv_layer_top popups (e.g. the duplicate-add
     * confirm dialog) so they can't survive onto another screen and act on stale state. */
    npmenu_close_transients();
    ui_np_close_overlays();   /* dismiss the sleep-timer popover so it can't float onto another screen */
    static int saver_custom;   /* the saver temporarily covers the custom area */
    if ((custom_area(from) || (from == SCR_SAVER && saver_custom)) &&
        !custom_area(to) && to != SCR_SAVER) custom_ov_draft_discard();
    if (to != SCR_SAVER) saver_custom = 0;
    else if (from != SCR_SAVER) saver_custom = custom_area(from);
    if (from == SCR_FOLDER && to != from) { folderbrowser_cancel_pending(); folderbrowser_save(); }
    if (from == SCR_SETTING_DETAIL && to != from) settings_theme_leave();
    if (from == SCR_CUSTOM_PREVIEW && to != from) custom_preview_leave();   /* every way off the Preview: STOP */
    if (from == SCR_CUSTOM_PICKER && to != from) custom_picker_leave();   /* every way off the image list: timer and scan end */
    if (from == SCR_SAVER && to != SCR_SAVER) saver_leave();   /* every way off the saver: wake, screen off, Back, a screen_show; deletes Custom (slice 14) */

    if (from == SCR_CASTPICK && to != from) cast_ui_leave();   /* 17a: every exit stops discovery */
    if(from == SCR_NPHUB && to != from) nphub_poll_sync(0);
    if(from == SCR_ALBUMWALL && to == SCR_LIBRARY) s_coverflow_when_covered = mdb_catalog_generation();
}

/* Slide between screens. dir = +1 push (new from right), -1 pop (new from left). */
static int s_bd_noslide;          /* set while an interactive Back commits: the screen is already off to the right */
static int s_qs_prepared;          /* the opening preview already built and themed the incoming sheet */
static void backdrag_interrupt(void);

static hub_view_t hub_view_read(void)
{
    hub_view_t view = {.receiver = ui_receiver_active()};
    if (view.receiver) return view;
    track_state_t raw, track;
    ipc_get_state(&raw);
    playback_display_state(&track, &raw);
    view.book = track.path[0] && ui_view_is_book(track.path);
    if (ui_cast_phase()) snprintf(view.beam, sizeof view.beam, "%s", ui_cast_device());
    return view;
}

void screen_nphub_rebuilt(int receiver, int book, const char *beam)
{
    s_hub_view.receiver = receiver;
    s_hub_view.book = book;
    snprintf(s_hub_view.beam, sizeof s_hub_view.beam, "%s", beam);
}

static bool deep_origin_ready(int origin)
{
    if (origin == SCR_ALBUMWALL) return s_coverflow_when_covered == mdb_catalog_generation();
    if (origin != SCR_NPHUB) return true;
    hub_view_t now = hub_view_read();
    return now.receiver == s_hub_view.receiver && now.book == s_hub_view.book &&
           !strcmp(now.beam, s_hub_view.beam);
}
static lv_obj_t *s_slide;

bool screen_page_moving(void)
{
    return anim_slide_running(s_slide);
}

static void transition(int from, int to, int dir)
{
    touch_scroll_cancel();
    if(from == SCR_ALBUMWALL) albumwall_drag_cancel();
    backdrag_interrupt();          /* any navigation while the screen follows the finger ends that drag first */
    lv_obj_t *nw = (to >= 0 && to < SCR_COUNT) ? s_roots[to] : NULL;
    lv_obj_t *od = (from >= 0 && from < SCR_COUNT) ? s_roots[from] : NULL;

    screen_leave(from, to);

    /* Re-sync screens built once, on EVERY entry incl. back-navigation (screen_back also
     * routes through here - screen_show alone missed the back case, leaving stale labels
     * e.g. after editing Custom EQ / a setting detail page). */
    if (to == SCR_CASTPICK && to != from) cast_ui_enter();
    if (to == SCR_SETTINGS) settings_refresh_list();
    else if (to == SCR_SETLIST) setlist_refresh();          /* one category's rows, rebuilt per entry */
    else if (to == SCR_SETTING_DETAIL) setting_detail_refresh();  /* stay live if changed elsewhere (e.g. drawer EQ) */
    else if (to == SCR_QSCONFIG) qsconfig_refresh();        /* tile picker, rebuilt per entry */
    else if (to == SCR_QUICK && !s_qs_prepared) quicksettings_build();
    else if (to == SCR_EQ) eqcustom_refresh();              /* re-resolve edited USER slot */
    else if (to == SCR_ALBUMWALL) albumwall_refresh();      /* cover-flow album browser */
    else if (to == SCR_TUNE)  tune_refresh();
    else if (to == SCR_UPNEXT) upnext_refresh();   /* the live queue, read on every entry */
    else if (to == SCR_DATETIME) datetime_refresh();   /* starts from the current time on every entry */
    else if (to == SCR_CUSTOM_PAGE) settings_custom_refresh();   /* the draft survives the picker; saved-image state is read fresh */
    else if (to == SCR_CUSTOM_OVERLAYS) settings_overlays_refresh();   /* from the draft, which the Custom page owns */
    else if (to == SCR_CUSTOM_FONT) settings_font_refresh();
    else if (to == SCR_CUSTOM_PREVIEW) custom_preview_enter();   /* reads the draft; never begins one explicitly (a read begins one only if none exists) */
    else if (to == SCR_CUSTOM_PICKER) custom_picker_enter();   /* a fresh scan of CustomCover on every entry */
    else if (to == SCR_NPHUB) nphub_refresh();
    else if (to == SCR_NOWPLAYING) ui_np_enter();
    else if (to == SCR_SAVER) saver_show_sync();
    else if (to == SCR_PLVIEW) plview_refresh();   /* fresh song list every entry (no stale tap positions) */
    else if (to == SCR_LIBRARY) library_enter(); /* pick up playlists created (NP New Playlist) or imported
                                                    * (Settings) elsewhere, without needing a restart */

    if (to == SCR_QUICK && s_qs_prepared) quicksettings_refresh(ui_transport_playing());
    else kit_pass(nw);   /* the active theme styles anything new on the incoming screen (no-op for Default) */
    if (to == SCR_WORKMODE) modes_fit_rows();
    else if (to == SCR_PLVIEW) plview_fit_transport();
    mclock_sync(ui_screen_backlight_on()); /* set the incoming colon before its root becomes visible */
    kit_cursor_sync(ui_screen_backlight_on());

    /* Cancel any in-flight animation on BOTH screens + reset their offset up front, so a
     * stale anim_done_hide from a prior fast transition can't fire later and hide the new
     * current screen. Covers every path below incl. show_raw and the NP/hub special case. */
    if (nw) { lv_anim_delete(nw, NULL); root_rest(nw); }
    if (od) { lv_anim_delete(od, NULL); root_rest(od); }

    /* Also normalize any OTHER root a prior interrupted transition left mid-flight (e.g. a screen
     * still scaling/fading on top): delete its anim, hide it, restore rest state. Runs BEFORE every
     * path below so a stray root can never linger over - or steal input from - the new screen. */
    for (int i = 0; i < SCR_COUNT; i++) {
        if (i == to || i == from || !s_roots[i]) continue;
        lv_anim_delete(s_roots[i], NULL);
        lv_obj_add_flag(s_roots[i], LV_OBJ_FLAG_HIDDEN);
        root_rest(s_roots[i]);
    }
    if (to == SCR_HOME && from != SCR_APPS) apps_prepare_landing();
    if (s_scrim) { lv_anim_delete(s_scrim, NULL); scrim_off(); }   /* scrim unused by zoom; keep clear */

    if (!nw || to == from || !s_anim || s_bd_noslide) { show_raw(to); return; }
    /* Full-screen overlays (screensaver, quick-settings pulldown) are takeovers, not hierarchical
     * navigation - show/hide instantly. */
    if (to == SCR_SAVER || from == SCR_SAVER) { show_raw(to); return; }
    if (to == SCR_QUICK || from == SCR_QUICK) { show_raw(to); return; }

    /* ---- UNIFIED push/pop - ONE motion language for the whole UI ----------------------------
     * The top screen SLIDES horizontally over a STATIC screen beneath (a blit - the only smooth
     * motion on this GPU-less renderer; scale/zoom resamples and stutters). Leading-edge hairline
     * + a subtle depth scrim on the covered screen. Only ONE screen moves; the changing scrim
     * still redraws the scene beneath. Expo-out easing;
     * exit faster than entrance. Forward: new screen in from the right. Back: current out to the
     * right, revealing the previous. */
    if (dir > 0) {                                  /* FORWARD: `nw` slides in over static `od` */
        s_scrim_panel = nw;
        if (od) { lv_obj_set_x(od, 0); lv_obj_clear_flag(od, LV_OBJ_FLAG_HIDDEN); }
        if (s_scrim && od) {                        /* dim the covered screen: recedes into depth */
            lv_obj_set_style_opa(s_scrim, LV_OPA_TRANSP, 0);
            lv_obj_clear_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_scrim);        /* scrim above od, below nw */
            anim_scrim_fade(s_scrim, 1, PUSH_MS);
        }
        lv_obj_set_x(nw, SCR_W);
        lv_obj_clear_flag(nw, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(nw);                 /* incoming on top: gets input */
        s_push_hide = (od && from != to) ? from : -1;   /* hide the covered screen when the slide ends */
        anim_page_slide(nw, SCR_W, 0, PUSH_MS, anim_done_push);
        s_slide = nw;
        if(screen_page_moving()) frame_clock_activity();
    } else {                                        /* BACK: `od` slides out, revealing static `nw` */
        s_scrim_panel = od;
        lv_obj_set_x(nw, 0);
        lv_obj_clear_flag(nw, LV_OBJ_FLAG_HIDDEN);
        if (s_scrim) {                              /* revealed screen lifts out of depth */
            lv_obj_set_style_opa(s_scrim, 36, 0);
            lv_obj_clear_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_scrim);        /* scrim above nw, below od */
            anim_scrim_fade(s_scrim, 0, POP_MS);
        }
        if (od) {
            lv_obj_set_x(od, 0);
            lv_obj_clear_flag(od, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(od);             /* outgoing on top slides away to the right */
            anim_page_slide(od, 0, SCR_W, POP_MS, anim_done_hide);
            s_slide = od;
            if(screen_page_moving()) frame_clock_activity();
        } else {
            lv_obj_move_foreground(nw);
        }
    }
    ui_np_title_scroll(ui_screen_backlight_on());
}

/* These views describe the one playback session, including receiver playback
 * on the NP root and its Beam picker. Browsers, source/output settings and
 * temporary takeovers (Quick Settings and saver) retain ordinary push behavior. */
static int screen_single_instance(int which)
{
    switch (which) {
    case SCR_NOWPLAYING: case SCR_UPNEXT: case SCR_LYRICS: case SCR_CHAPTERS:
    case SCR_SONGINFO: case SCR_NPMENU: case SCR_NPHUB: case SCR_TUNE:
    case SCR_EQ: case SCR_CASTPICK:
        return 1;
    default:
        return 0;
    }
}

/* Discard a suffix without entering or drawing the screens in between. Leave
 * hooks are idempotent: covered screens have already left once, but resources
 * such as BT info can remain live until their history entry is removed. */
static void screen_unwind(int depth, int which)
{
    int from = s_current;
    if (from == SCR_BT_INFO) bt_info_close();
    for (int i = s_sp - 1; i > depth; i--) {
        int removed = s_stack[i];
        if (removed == SCR_BT_INFO) bt_info_close();
        screen_leave(removed, which);
    }
    s_sp = depth;
    s_current = which;
    transition(from, which, -1);
}

void screen_show(int which)
{
    if (which < 0 || which >= SCR_COUNT) return;
    if (screen_single_instance(which) && which != s_current) {
        for (int i = s_sp - 1; i >= 0; i--) {
            if (s_stack[i] == which) { screen_return_to(which); return; }
        }
    }
    int from = s_current;
    if (which != s_current) {
        int cap = (int)(sizeof(s_stack)/sizeof(s_stack[0]));
        if (s_sp >= cap) {            /* full: keep the root (s_stack[0]) so Back still
                                       * reaches Home; drop the 2nd-oldest instead */
            for (int i = 2; i < cap; i++) s_stack[i-1] = s_stack[i];
            s_sp = cap - 1;
        }
        s_stack[s_sp++] = s_current;
    }
    s_current = which;
    transition(from, which, +1);
}

void screen_apps_open(void)
{
    if (s_current != SCR_HOME) return;
    apps_reload();
    screen_show(SCR_APPS);
}

/* Explicit returns also support ordinary screens: use their nearest occurrence. */
void screen_return_to(int which)
{
    if (which < 0 || which >= SCR_COUNT) return;
    if (which == s_current) { screen_show(which); return; }
    for (int i = s_sp - 1; i >= 0; i--) {
        if (s_stack[i] != which) continue;
        screen_unwind(i, which);
        return;
    }
    screen_show(which);
}

/* Pop the nav stack (swipe / back gesture). Home is the root: no-op. */
void screen_back(void)
{
    if (s_current == SCR_SETTING_DETAIL && settings_theme_back()) return;
    if (s_current == SCR_CUSTOM_PICKER && custom_picker_back()) return;   /* a preview is open: Back closes it, the list stays */
    if (s_sp <= 0) return;
    screen_unwind(s_sp - 1, s_stack[s_sp - 1]);
}

/* Home swipe: close every screen above Home in one step. The current screen goes the way a Back takes it (its
 * leave hooks run in transition) and Home is revealed directly, so no screen in between is drawn. Screens further
 * down get leave cleanup without being entered or drawn. Library reopens at its top level. Refused like Back
 * while the image list applies a picture. Returns 1 when it went Home. */
int screen_home(void)
{
    if (s_current == SCR_HOME) return 0;
    if (s_current == SCR_CUSTOM_PICKER && custom_picker_busy()) return 0;
    library_reset_top();
    screen_unwind(0, SCR_HOME);
    return 1;
}

/* Something visible on the top layer that takes touch owns the screen (the same rule the update check uses; toasts and
 * the touch dot take none). The charge-off dialog lives on the system layer and owns it too. */
int screen_modal_open(void)
{
    if (power_chargeoff_active()) return 1;
    lv_obj_t *top = lv_layer_top();
    uint32_t n = lv_obj_get_child_count(top);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *o = lv_obj_get_child(top, (int32_t)i);
        if (!lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) && lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) return 1;
    }
    return 0;
}

/* A dialog, menu or other panel that takes touch: screen_modal_open() without the volume overlay, which is a status
 * readout that must not stop a ring seek, rim scroll or cover-flow drag that starts outside it. */
int screen_dialog_open(void)
{
    if (power_chargeoff_active()) return 1;   /* the charge-off dialog (system layer) */
    lv_obj_t *top = lv_layer_top();
    uint32_t n = lv_obj_get_child_count(top);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *o = lv_obj_get_child(top, (int32_t)i);
        if (ui_volume_panel_is(o)) continue;
        if (!lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) && lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) return 1;
    }
    return 0;
}

/* The press landed on a control that owns a drag of its own: a slider, an arc or roller, or a container that scrolls
 * sideways (the Custom EQ strip). Such a press keeps today's time-limited Back rule: a fast slide still goes Back, a
 * slow one is the control's. */
int screen_on_drag_control(int x, int y)
{
    lv_point_t p = { x, y };
    lv_obj_t *o = lv_indev_search_obj(lv_layer_top(), &p);
    if (!o) o = lv_indev_search_obj(lv_screen_active(), &p);
    for (; o; o = lv_obj_get_parent(o)) {
        if (lv_obj_check_type(o, &lv_slider_class) || lv_obj_check_type(o, &lv_arc_class) ||
            lv_obj_check_type(o, &lv_roller_class)) return 1;
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_SCROLLABLE) && (lv_obj_get_scroll_dir(o) & LV_DIR_HOR) &&
            (lv_obj_get_scroll_left(o) > 0 || lv_obj_get_scroll_right(o) > 0)) return 1;
    }
    return 0;
}

/* ---- interactive Back ----------------------------------------------
 * A rightward drag that starts at the left edge moves the current screen with the finger over the previous one. Both
 * roots already exist (show_raw only hides them), so nothing is copied: no snapshot, no extra frame buffer. The revealed
 * screen shows what it last drew; its entry hooks run at the commit, through the normal pop (screen_unwind), with the
 * slide suppressed. History and s_current stay unchanged until then.
 * Position: x = clamp(finger - press, 0, 360) while tracking. Lift: Back when vx >= -500 px/s and (x > 180 or
 * vx > 500), else the screen returns. Both settles are the critically damped spring of motion.c with the finger's
 * velocity, shown inside [0, 360]. Scrim 36 -> 0 with x, the values of today's pop. Edge, by canvas luminance
 * (theme_canvas_dark): dark canvas = a 1 px white line at 12 % on the moving screen's first column for the whole slide
 * (it replaces the root's static hairline meanwhile) plus a 10 px white glow left of it, 6 % x (1 - x/360) at the edge;
 * light canvas = a 10 px black shadow, 30 % x (1 - x/360) at the edge, the static hairline kept. Both fall off
 * quadratically. Animations off: tracking stays 1:1 and the settle ends at once.
 * Home opens Apps to the left. Library may move a level or the alphabet grid
 * over the list. Now Playing keeps its ring seek. Drag controls, dialogs and
 * takeovers keep their own rules. */
#define BD_CLAIM_DX     10       /* claim: dx >= 10 and dx > 2 * |dy| */
#define BD_COMMIT_X     180.0
#define BD_COMMIT_V     500.0    /* px/s */
#define BD_SCRIM_OPA    36
#define BD_EDGE_W       10
#define BD_LINE_OPA     31       /* round(0.12 * 255) */
#define BD_GLOW_PEAK    0.06
#define BD_SHADOW_PEAK  0.30
#define QS_START_Y      40
#define QS_CLAIM_DY     10
#define QS_COMMIT_Y     180.0
#define QS_COMMIT_V     400.0    /* px/s */
enum { BD_IDLE, BD_ARMED, BD_TRACK, BD_SETTLE, BD_SPENT };
static struct {
    int state;
    int from, to;               /* current screen and commit destination */
    lv_obj_t *moving, *stationary;
    int px, py;                 /* press point */
    int back_armed, sheet_armed, apps_armed;
    int sheet_dir;              /* 1 opens, -1 closes, 0 for horizontal motion */
    bool apps_open;
    bool library_preview;
    enum library_back_route library_route;
    int sheet_prev;             /* predecessor at the press on Quick Settings */
    uint32_t t0;                /* press tick: sample times are microseconds after it */
    int lx, ly;                 /* newest sample */
    double x, vx, pending_x;               /* shown position; the lift velocity */
    int commit;                 /* settle target: 1 = 360 (Back), 0 = 0 (return) */
    int dark;
    lv_opa_t line_opa;          /* the moving root's static hairline opacity, restored at the end */
    motion_track_t track;
    motion_t m;
    lv_timer_t *timer;
    lv_obj_t *edge;
} s_bd;
static int (*s_bd_gate)(void);
static int (*s_qs_gate)(void);
static int (*s_apps_gate)(void);

static int64_t bd_us(uint32_t t_ms){ return (int64_t)(uint32_t)(t_ms - s_bd.t0) * 1000; }
static double bd_clamp(double x){ return x < 0 ? 0 : x > SCR_W ? SCR_W : x; }

/* Side-effect free: the current screen may follow the finger back to the one under it now. */
static int backdrag_eligible(void)
{
    if (s_current == SCR_LIBRARY) {
        enum library_back_route route = library_back_route();
        if (route == LIB_BACK_GRID || route == LIB_BACK_PAGE) return 1;
    }
    if (s_sp <= 0) return 0;
    int cur = s_current, prev = s_stack[s_sp - 1];
    if (prev == cur || prev < 0 || prev >= SCR_COUNT || !s_roots[prev] || !s_roots[cur]) return 0;
    if (prev == SCR_QUICK || prev == SCR_SAVER) return 0;   /* takeovers show at once, never slide */
    switch (cur) {
    case SCR_HOME: case SCR_QUICK: case SCR_SAVER: case SCR_NOWPLAYING: return 0;
    case SCR_SETTING_DETAIL: return !settings_theme_subpage();
    case SCR_FOLDER: return folderbrowser_at_root();   /* below it the release goes up one folder */
    case SCR_CUSTOM_PICKER: return !custom_picker_busy() && !custom_picker_preview_open();
    default: return 1;
    }
}

static double preview_panel_x(void){ return s_bd.apps_open ? SCR_W - s_bd.x : s_bd.x; }

static void bd_edge_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target(e), &a);
    int xi = a.x1 + BD_EDGE_W;                  /* the moving screen's first column */
    if (xi <= 0) return;
    double f = 1.0 - preview_panel_x() / SCR_W;
    double peak = (s_bd.dark ? BD_GLOW_PEAK : BD_SHADOW_PEAK) * (f > 0 ? f : 0);
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = theme_back_edge_color(s_bd.dark);
    for (int dist = 1; dist <= BD_EDGE_W; dist++) {   /* dist px left of the edge */
        double k = 1.0 - (double)(dist - 1) / BD_EDGE_W;
        long opa = lrint(255.0 * peak * k * k);
        if (opa <= 0) continue;
        lv_area_t c = { xi - dist, a.y1, xi - dist, a.y2 };
        d.bg_opa = (lv_opa_t)opa;
        lv_draw_rect(layer, &d, &c);
    }
    if (s_bd.dark && xi < SCR_W) {
        lv_area_t c = { xi, a.y1, xi, a.y2 };
        d.bg_opa = BD_LINE_OPA;
        lv_draw_rect(layer, &d, &c);
    }
}

static double preview_travel(int x, int y)
{
    if (s_bd.sheet_dir) return s_bd.sheet_dir * (y - s_bd.py);
    return s_bd.apps_open ? s_bd.px - x : x - s_bd.px;
}

static void backdrag_set(double x)
{
    x = bd_clamp(x);
    s_bd.x = x;
    long xi = lrint(x);
    if (s_bd.sheet_dir) {
        lv_obj_set_y(s_bd.moving, s_bd.sheet_dir > 0 ? (int32_t)xi - SCR_W : -(int32_t)xi);
        return;
    }
    double panel_x = preview_panel_x();
    xi = lrint(panel_x);
    lv_obj_set_x(s_bd.moving, (int32_t)xi);
    if (s_scrim) lv_obj_set_style_bg_opa(s_scrim, (lv_opa_t)lrint(BD_SCRIM_OPA * (1.0 - panel_x / SCR_W)), 0);
    if (s_bd.edge) { lv_obj_set_x(s_bd.edge, (int32_t)xi - BD_EDGE_W); lv_obj_invalidate(s_bd.edge); }
}

/* At the claim: the screen beneath is shown at x = 0 under the scrim; the current screen and its edge go on top. */
static void backdrag_track(double x)
{
    if(!frame_clock_installed()){
        backdrag_set(x);
        return;
    }
    x = bd_clamp(x);
    if(x == s_bd.pending_x) return;
    s_bd.pending_x = x;
    frame_clock_activity();
}

static void preview_normalize(int from, int to)
{
    /* the same up-front normalisation as transition(): no slide or fade still running, nothing else visible */
    for (int i = 0; i < SCR_COUNT; i++) {
        if (!s_roots[i]) continue;
        lv_anim_delete(s_roots[i], NULL);
        root_rest(s_roots[i]);
        if (i != from && i != to) lv_obj_add_flag(s_roots[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (from == SCR_HOME && to != SCR_APPS) apps_prepare_landing();
    s_push_hide = -1;
}

static bool horizontal_preview_begin(int from, int to, bool apps_open)
{
    lv_obj_t *mv = NULL, *rv = NULL;
    if (from == SCR_LIBRARY) {
        s_bd.library_route = library_back_route();
        if (s_bd.library_route == LIB_BACK_DEEP && !deep_origin_ready(to)) return false;
        if (!library_back_preview_begin(&mv, &rv)) return false;
        s_bd.library_preview = true;
        if (mv) to = from;
    }
    if (!mv) {
        mv = s_roots[apps_open ? to : from];
        rv = s_roots[apps_open ? from : to];
    }
    preview_normalize(from, to);
    if (s_scrim) lv_anim_delete(s_scrim, NULL);
    s_bd.from = from; s_bd.to = to;
    s_bd.moving = mv; s_bd.stationary = rv;
    s_bd.apps_open = apps_open;
    if (apps_open && !lv_obj_has_flag(mv, LV_OBJ_FLAG_HIDDEN)) {
        /* Complete the landing preparation if a new slide interrupts an Apps pop. */
        lv_obj_add_flag(mv, LV_OBJ_FLAG_HIDDEN);
        apps_prepare_landing();
    }
    lv_obj_clear_flag(rv, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(rv);
    if (s_scrim) {
        lv_obj_t *parent = lv_obj_get_parent(mv);
        if (lv_obj_get_parent(s_scrim) != parent) lv_obj_set_parent(s_scrim, parent);
        /* the fill carries the opacity (object opacity is scaled twice by x * y >> 8 and drops out below 5) */
        lv_obj_set_style_opa(s_scrim, LV_OPA_COVER, 0);
        lv_obj_clear_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_scrim);       /* above the revealed screen */
        s_scrim_panel = mv;                    /* the opaque panel clips the scrim's draw */
        s_scrim_strip = s_bd.library_preview && s_bd.library_route == LIB_BACK_GRID;
    }
    lv_obj_clear_flag(mv, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(mv);
    s_bd.dark = theme_canvas_dark();
    s_bd.line_opa = lv_obj_get_style_border_opa(mv, 0);
    if (s_bd.dark) lv_obj_set_style_border_opa(mv, LV_OPA_TRANSP, 0);   /* the 12 % line replaces it */
    lv_obj_t *ed = lv_obj_create(lv_obj_get_parent(mv));
    lv_obj_remove_style_all(ed);
    lv_obj_clear_flag(ed, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ed, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_size(ed, BD_EDGE_W + 1, LV_PCT(100));
    lv_obj_set_pos(ed, -BD_EDGE_W, 0);
    lv_obj_add_event_cb(ed, bd_edge_draw, LV_EVENT_DRAW_MAIN, NULL);
    s_bd.edge = ed;
    backdrag_set(0);
    return true;
}

static void bd_scrim_rest(void)
{
    if (s_scrim) lv_obj_set_style_bg_opa(s_scrim, LV_OPA_COVER, 0);   /* the slides animate the object opacity */
    scrim_off();
    if (s_scrim && s_roots[SCR_HOME]) {
        lv_obj_t *parent = lv_obj_get_parent(s_roots[SCR_HOME]);
        if (lv_obj_get_parent(s_scrim) != parent) lv_obj_set_parent(s_scrim, parent);
    }
}

static int qsdrag_valid(int direction, int prev)
{
    if (s_current != s_bd.from || (s_qs_gate && !s_qs_gate())) return 0;
    if (direction > 0) return s_current != SCR_QUICK && s_current != SCR_SAVER;
    return s_current == SCR_QUICK && s_sp > 0 && s_stack[s_sp - 1] == prev &&
           prev != SCR_QUICK && s_roots[prev];
}

static int qsdrag_begin(int direction)
{
    if (!qsdrag_valid(direction, s_bd.sheet_prev)) return 0;
    s_bd.sheet_dir = direction;
    s_bd.to = direction > 0 ? SCR_QUICK : s_bd.sheet_prev;
    lv_obj_t *sheet = s_roots[SCR_QUICK];
    lv_obj_t *under = s_roots[direction > 0 ? s_bd.from : s_bd.to];
    s_bd.moving = sheet; s_bd.stationary = under;
    preview_normalize(s_bd.from, s_bd.to);
    bd_scrim_rest();
    if (direction > 0) {
        quicksettings_build();
        kit_pass(sheet);
    }
    backdrag_set(0);
    lv_obj_clear_flag(under, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(sheet, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(sheet);
    return 1;
}

static void bd_timer_stop(void)
{
    if (s_bd.timer) { lv_timer_delete(s_bd.timer); s_bd.timer = NULL; }
}

/* Put both roots back the way they were before the claim (no Back). */
static void backdrag_restore(bool commit)
{
    bd_timer_stop();
    if (s_bd.edge) { lv_obj_delete(s_bd.edge); s_bd.edge = NULL; }
    lv_obj_t *mv = s_bd.moving, *rv = s_bd.stationary;
    if (!s_bd.sheet_dir) lv_obj_set_style_border_opa(mv, s_bd.line_opa, 0);
    lv_obj_set_pos(mv, 0, 0);
    lv_obj_set_pos(rv, 0, 0);
    if (s_bd.to != s_current) lv_obj_add_flag(s_roots[s_bd.to], LV_OBJ_FLAG_HIDDEN);
    bd_scrim_rest();
    if (s_bd.from == s_current) {
        lv_obj_t *current = s_roots[s_bd.from];
        lv_obj_clear_flag(current, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(current);
    }
    if (s_bd.library_preview) library_back_preview_end(commit);
    s_bd.x = 0;
}

/* The settle reached its end: pop exactly once (the starting screen, its predecessor and the live gates rechecked), or
 * return. */
static int backdrag_valid(void)
{
    if (s_bd.sheet_dir) return qsdrag_valid(s_bd.sheet_dir, s_bd.sheet_prev);
    if (s_bd.apps_open) return s_current == SCR_HOME && s_bd.moving == s_roots[SCR_APPS] &&
        s_bd.stationary == s_roots[SCR_HOME] && (!s_apps_gate || s_apps_gate());
    if (s_bd.library_preview && !library_back_preview_valid()) return 0;
    if (s_bd.library_preview && s_bd.library_route == LIB_BACK_DEEP && !deep_origin_ready(s_bd.to)) return 0;
    if (s_bd.library_preview && s_bd.from == s_bd.to)
        return s_current == s_bd.from && (!s_bd_gate || s_bd_gate());
    return s_current == s_bd.from && s_sp > 0 && s_stack[s_sp - 1] == s_bd.to &&
           backdrag_eligible() && (!s_bd_gate || s_bd_gate());
}

static void backdrag_finish(int commit)
{
    int ok = commit && backdrag_valid();
    s_bd.state = BD_IDLE;
    if (!ok) { backdrag_restore(false); return; }
    if (s_bd.sheet_dir) {
        int opening = s_bd.sheet_dir > 0;
        backdrag_restore(false);
        if (opening) {
            s_qs_prepared = 1;
            screen_show(SCR_QUICK);
            s_qs_prepared = 0;
        } else screen_unwind(s_sp - 1, s_bd.to);
        return;
    }
    if (s_bd.library_preview && s_bd.from == s_bd.to) {
        backdrag_restore(true);
        if (s_bd.library_route == LIB_BACK_PAGE) kit_cursor_sync(ui_screen_backlight_on());
        return;
    }
    bd_timer_stop();
    if (s_bd.edge) { lv_obj_delete(s_bd.edge); s_bd.edge = NULL; }
    lv_obj_set_style_border_opa(s_bd.moving, s_bd.line_opa, 0);
    bd_scrim_rest();
    s_bd_noslide = 1;
    if (s_bd.apps_open) screen_apps_open();
    else {
        if (s_bd.library_preview) library_back_preview_end(true);
        screen_unwind(s_sp - 1, s_bd.to);  /* leave and entry hooks, stack and s_current as any Back */
    }
    s_bd_noslide = 0;
    s_bd.x = 0;
}

static void bd_tick(lv_timer_t *t)
{
    (void)t;
    if (s_bd.state != BD_SETTLE) { bd_timer_stop(); return; }
    if (!backdrag_valid()) { backdrag_finish(0); return; }
    double target = s_bd.commit ? SCR_W : 0;
    double x = bd_clamp(motion_step(&s_bd.m, bd_us(lv_tick_get())));
    if (!motion_running(&s_bd.m) || (!s_bd.sheet_dir && fabs(x - target) < MOTION_SETTLE_PX)) {
        backdrag_finish(s_bd.commit);
        return;
    }
    backdrag_set(x);
}

/* Another navigation started (a timer, a launched app, Home): end the drag at once without a Back. */
static void backdrag_interrupt(void)
{
    if (s_bd_noslide) return;                   /* our own commit */
    if (s_bd.state == BD_TRACK || s_bd.state == BD_SETTLE) {
        backdrag_restore(false);
        s_bd.state = s_bd.state == BD_TRACK ? BD_SPENT : BD_IDLE;
    } else if (s_bd.state == BD_ARMED) s_bd.state = BD_IDLE;
}

static void bd_sample(int x, int y, uint32_t t_ms, int lift)
{
    if (!lift && x == s_bd.lx && y == s_bd.ly) return;   /* the loop can see one report more than once */
    motion_track_add(&s_bd.track, bd_us(t_ms), x, y);
    s_bd.lx = x; s_bd.ly = y;
}

void screen_backdrag_set_gate(int (*gate)(void)){ s_bd_gate = gate; }

static void preview_arm(int x, int y, uint32_t t_ms)
{
    s_bd.state = BD_ARMED;
    s_bd.from = s_current;
    s_bd.px = s_bd.lx = x;
    s_bd.py = s_bd.ly = y;
    s_bd.t0 = t_ms;
    motion_track_reset(&s_bd.track);
    motion_track_add(&s_bd.track, 0, x, y);
}

int screen_backdrag_press(int x, int y, uint32_t t_ms, int may_arm)
{
    if (s_bd.state == BD_SETTLE) return 0;
    if (s_bd.state == BD_TRACK) backdrag_interrupt();
    s_bd.state = BD_IDLE;
    s_bd.sheet_armed = s_bd.sheet_dir = 0;
    s_bd.apps_armed = s_bd.apps_open = false;
    s_bd.library_preview = false;
    s_bd.back_armed = may_arm && backdrag_eligible();
    if (!s_bd.back_armed) return 0;
    preview_arm(x, y, t_ms);
    return 1;
}

int screen_qsdrag_arm(int x, int y, uint32_t t_ms, int (*gate)(void))
{
    if (s_bd.state != BD_IDLE && s_bd.state != BD_ARMED) return 0;
    int direction = s_current == SCR_QUICK ? -1 : y < QS_START_Y ? 1 : 0;
    int prev = s_sp > 0 ? s_stack[s_sp - 1] : SCR_QUICK;
    if (!direction || (gate && !gate()) || s_current == SCR_SAVER ||
        (direction < 0 && (prev == SCR_QUICK || !s_roots[prev]))) return 0;
    if (s_bd.state == BD_IDLE) preview_arm(x, y, t_ms);
    s_qs_gate = gate;
    s_bd.sheet_armed = direction;
    s_bd.sheet_prev = prev;
    return 1;
}

int screen_appsdrag_arm(int x, int y, uint32_t t_ms, int (*gate)(void))
{
    if ((s_bd.state != BD_IDLE && s_bd.state != BD_ARMED) || s_current != SCR_HOME ||
        !s_roots[SCR_HOME] || !s_roots[SCR_APPS] || (gate && !gate())) return 0;
    if (s_bd.state == BD_IDLE) preview_arm(x, y, t_ms);
    s_apps_gate = gate;
    s_bd.apps_armed = true;
    return 1;
}

int screen_backdrag_claim(int x, int y)
{
    if (s_bd.state != BD_ARMED) return 0;
    int dx = x - s_bd.px, dy = y - s_bd.py;
    int travel = dy * s_bd.sheet_armed;
    if (travel >= QS_CLAIM_DY && travel > 2 * abs(dx)) {
        if (!qsdrag_begin(s_bd.sheet_armed)) return 0;
    } else if (s_bd.apps_armed && dx <= -BD_CLAIM_DX && -dx > 2 * abs(dy) &&
               s_current == SCR_HOME && (!s_apps_gate || s_apps_gate())) {
        if (!horizontal_preview_begin(SCR_HOME, SCR_APPS, true)) return 0;
    } else if (s_bd.back_armed && dx >= BD_CLAIM_DX && dx > 2 * abs(dy) && backdrag_eligible()) {
        int prev = s_sp > 0 ? s_stack[s_sp - 1] : s_current;
        if (!horizontal_preview_begin(s_current, prev, false)) {
            s_bd.state = BD_IDLE;
            return 0;
        }
    }
    else return 0;
    s_bd.state = BD_TRACK;
    s_bd.pending_x = 0;
    backdrag_track(preview_travel(x, y));
    return 1;
}

int screen_backdrag_move(int x, int y, uint32_t t_ms, int may_claim)
{
    if (s_bd.state == BD_SPENT) return 1;
    if (s_bd.state == BD_TRACK) {
        if (!backdrag_valid()) {
            backdrag_interrupt();
            return 1;
        }
        bd_sample(x, y, t_ms, 0);
        backdrag_track(preview_travel(x, y));
        return 1;
    }
    if (s_bd.state != BD_ARMED) return 0;
    if (!may_claim) {
        s_bd.state = BD_IDLE;
        return 0;
    }
    bd_sample(x, y, t_ms, 0);
    return screen_backdrag_claim(x, y);
}

int screen_backdrag_release(int x, int y, uint32_t t_ms, int may_claim)
{
    if (s_bd.state == BD_SPENT) { s_bd.state = BD_IDLE; return 1; }
    if (s_bd.state == BD_ARMED) {
        if (!may_claim || !screen_backdrag_claim(x, y)) {
            s_bd.state = BD_IDLE;
            return 0;
        }
    } else if (s_bd.state != BD_TRACK) return 0;
    if (!backdrag_valid()) {
        backdrag_finish(0);
        return 1;
    }
    bd_sample(x, y, t_ms, 1);
    double vy, xl = bd_clamp(preview_travel(x, y));
    motion_track_velocity(&s_bd.track, &s_bd.vx, &vy);
    if (s_bd.sheet_dir) s_bd.vx = s_bd.sheet_dir * vy;
    else if (s_bd.apps_open) s_bd.vx = -s_bd.vx;
    double speed = s_bd.sheet_dir ? QS_COMMIT_V : BD_COMMIT_V;
    double halfway = s_bd.sheet_dir ? QS_COMMIT_Y : BD_COMMIT_X;
    s_bd.commit = s_bd.vx >= -speed && (xl > halfway || s_bd.vx > speed);
    backdrag_track(xl);
    s_bd.state = BD_SETTLE;
    motion_spring_to(&s_bd.m, bd_us(t_ms), xl, s_bd.vx, s_bd.commit ? SCR_W : 0, !s_anim);
    if (!s_anim || !motion_running(&s_bd.m) || (!s_bd.sheet_dir && xl == (s_bd.commit ? SCR_W : 0))) {
        backdrag_finish(s_bd.commit);
        return 1;
    }
    if(frame_clock_installed()) frame_clock_activity();
    else s_bd.timer = lv_timer_create(bd_tick, LV_DEF_REFR_PERIOD, NULL);
    return 1;
}

void screen_backdrag_frame(void)
{
    if(s_bd.state == BD_TRACK && !backdrag_valid()) backdrag_interrupt();
    else if(s_bd.state == BD_TRACK && s_bd.x != s_bd.pending_x) backdrag_set(s_bd.pending_x);
    else if(s_bd.state == BD_SETTLE) bd_tick(NULL);
}

void screen_backdrag_abort(void){ backdrag_interrupt(); }
int screen_backdrag_owned(void){ return s_bd.state == BD_TRACK || s_bd.state == BD_SPENT; }
int screen_backdrag_settling(void){ return s_bd.state == BD_SETTLE; }
lv_obj_t *screen_backdrag_root(void){ return s_bd.state == BD_SPENT ? NULL : s_bd.moving; }
int32_t screen_backdrag_position(void){ return (int32_t)lrint(preview_panel_x()); }
/* host probes: state (0 idle, 1 armed, 2 tracking, 3 settling, 4 spent), shown x, lift velocity, commit, dark edge */
int screen_backdrag_probe(double *x, double *vx, int *commit, int *dark)
{
    if (x) *x = s_bd.x;
    if (vx) *vx = s_bd.vx;
    if (commit) *commit = s_bd.commit;
    if (dark) *dark = s_bd.dark;
    return s_bd.state;
}

lv_obj_t *screen_get_root(int which)
{
    if (which < 0 || which >= SCR_COUNT) return NULL;
    return s_roots[which];
}

int screen_current(void){ return s_current; }

void screens_init(void)
{
    if (s_roots[SCR_HOME]) {
        screen_show(SCR_HOME);
        return;
    }

    s_anim = cfg_get_int("anim", 1);
    if (access("/usr/data/anim_off", 0) == 0) s_anim = 0;   /* legacy override */

    kit_install();                                   /* the theme's styling pass, before any screen is shown */
    lv_obj_t *parent = lv_screen_active();
    lv_obj_set_style_bg_color(parent, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    /* The screen container must not scroll: during a slide, the incoming screen sits off-screen
     * to the right (x=+360), which overflows the parent and makes LVGL draw a horizontal
     * scrollbar along the bottom that slides in with it. Fixed container -> no stray bar. */
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(parent, LV_SCROLLBAR_MODE_OFF);

    s_roots[SCR_HOME] = screen_make_root(parent);
    s_roots[SCR_LIBRARY] = screen_make_root(parent);
    s_roots[SCR_NOWPLAYING] = screen_make_root(parent);
    s_roots[SCR_SETTINGS] = screen_make_root(parent);
    s_roots[SCR_SETTING_DETAIL] = screen_make_root(parent);
    s_roots[SCR_SEARCH] = screen_make_root(parent);
    s_roots[SCR_SAVER] = screen_make_root(parent);
    s_roots[SCR_QUICK] = screen_make_root(parent);
    s_roots[SCR_SONGINFO] = screen_make_root(parent);
    s_roots[SCR_NPMENU] = screen_make_root(parent);
    s_roots[SCR_TUNE] = screen_make_root(parent);
    s_roots[SCR_EQ] = screen_make_root(parent);
    s_roots[SCR_APPS] = screen_make_root(parent);
    s_roots[SCR_NPHUB] = screen_make_root(parent);
    s_roots[SCR_PLPICK] = screen_make_root(parent);
    s_roots[SCR_PLVIEW] = screen_make_root(parent);
    s_roots[SCR_WIFI] = screen_make_root(parent);
    s_roots[SCR_WIFI_INFO] = screen_make_root(parent);
    s_roots[SCR_BT] = screen_make_root(parent);
    s_roots[SCR_BT_INFO] = screen_make_root(parent);
    s_roots[SCR_WEATHER] = screen_make_root(parent);
    s_roots[SCR_LYRICS] = screen_make_root(parent);
    s_roots[SCR_COLORPICK] = screen_make_root(parent);
    s_roots[SCR_LASTFM] = screen_make_root(parent);
    s_roots[SCR_WORKMODE] = screen_make_root(parent);
    s_roots[SCR_DEBUG] = screen_make_root(parent);
    s_roots[SCR_FOLDER] = screen_make_root(parent);
    s_roots[SCR_BOOKS] = screen_make_root(parent);
    s_roots[SCR_CHAPTERS] = screen_make_root(parent);
    s_roots[SCR_SETLIST] = screen_make_root(parent);
    s_roots[SCR_QSCONFIG] = screen_make_root(parent);
    s_roots[SCR_ALBUMWALL] = screen_make_root(parent);
    s_roots[SCR_UPNEXT] = screen_make_root(parent);
    s_roots[SCR_DATETIME] = screen_make_root(parent);
    s_roots[SCR_CASTPICK] = screen_make_root(parent);
    s_roots[SCR_CUSTOM_PICKER] = screen_make_root(parent);
    s_roots[SCR_CUSTOM_PAGE] = screen_make_root(parent);
    s_roots[SCR_CUSTOM_OVERLAYS] = screen_make_root(parent);
    s_roots[SCR_CUSTOM_FONT] = screen_make_root(parent);
    s_roots[SCR_CUSTOM_PREVIEW] = screen_make_root(parent);
    s_roots[SCR_DEVICE_NAMES] = screen_make_root(parent);
    s_roots[SCR_ADDAPP] = screen_make_root(parent);
    s_roots[SCR_APPSTORES] = screen_make_root(parent);

    /* depth scrim: a full-screen translucent-black overlay, created LAST so it sits above the
     * roots in sibling order; re-parented in z during a transition to dim the screen beneath the
     * moving panel. Hidden at rest. */
    s_scrim = lv_obj_create(parent);
    lv_obj_remove_style_all(s_scrim);
    lv_obj_set_size(s_scrim, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(s_scrim, 0, 0);
    lv_obj_set_style_bg_color(s_scrim, TC(SCRIM), 0);
    lv_obj_set_style_bg_opa(s_scrim, LV_OPA_COVER, 0);   /* object opacity (animated) gates visibility */
    lv_obj_set_style_opa(s_scrim, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_scrim, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_scrim, scrim_clip, LV_EVENT_DRAW_MAIN_BEGIN, NULL);

    home_create(s_roots[SCR_HOME]);
    weather_app_create(s_roots[SCR_WEATHER]);
    lyrics_create(s_roots[SCR_LYRICS]);
    library_create(s_roots[SCR_LIBRARY]);
    ui_create(s_roots[SCR_NOWPLAYING]);
    settings_create(s_roots[SCR_SETTINGS]);
    setting_detail_create(s_roots[SCR_SETTING_DETAIL]);
    setlist_create(s_roots[SCR_SETLIST]);
    qsconfig_create(s_roots[SCR_QSCONFIG]);
    albumwall_create(s_roots[SCR_ALBUMWALL]);
    search_create(s_roots[SCR_SEARCH]);
    saver_create(s_roots[SCR_SAVER]);
    quicksettings_create(s_roots[SCR_QUICK]);
    songinfo_create(s_roots[SCR_SONGINFO]);
    npmenu_create(s_roots[SCR_NPMENU]);
    tune_create(s_roots[SCR_TUNE]);
    eqcustom_create(s_roots[SCR_EQ]);
    colorpick_create(s_roots[SCR_COLORPICK]);
    modes_create(s_roots[SCR_WORKMODE]);
    debug_create(s_roots[SCR_DEBUG]);
    folderbrowser_create(s_roots[SCR_FOLDER]);
    books_create(s_roots[SCR_BOOKS]);
    chapters_create(s_roots[SCR_CHAPTERS]);
    upnext_create(s_roots[SCR_UPNEXT]);
    datetime_create(s_roots[SCR_DATETIME]);
    cast_ui_create(s_roots[SCR_CASTPICK]);
    custom_picker_create(s_roots[SCR_CUSTOM_PICKER]);
    settings_custom_create(s_roots[SCR_CUSTOM_PAGE]);
    settings_overlays_create(s_roots[SCR_CUSTOM_OVERLAYS]);
    settings_font_create(s_roots[SCR_CUSTOM_FONT]);
    custom_preview_create(s_roots[SCR_CUSTOM_PREVIEW]);
    dnui_create(s_roots[SCR_DEVICE_NAMES]);
    apps_create(s_roots[SCR_APPS]);
    addapp_create(s_roots[SCR_ADDAPP]);
    appstores_create(s_roots[SCR_APPSTORES]);
    nphub_create(s_roots[SCR_NPHUB]);
    plpick_create(s_roots[SCR_PLPICK]);
    plview_create(s_roots[SCR_PLVIEW]);
    wifi_create(s_roots[SCR_WIFI]);
    wifi_info_create(s_roots[SCR_WIFI_INFO]);
    bt_create(s_roots[SCR_BT]);
    bt_info_create(s_roots[SCR_BT_INFO]);
    lastfm_create(s_roots[SCR_LASTFM]);

    screen_show(SCR_HOME);
    kit_pass(s_roots[SCR_APPS]);
}

void screen_set_anim(int on){ s_anim = on ? 1 : 0; }
int screen_anim_on(void){ return s_anim; }
